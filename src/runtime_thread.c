/* Guest threads on host pthreads. Each guest thread owns a FreeBSD-style TCB
 * (variant II: static TLS below the TCB). The loader rewrites the eboot's
 * `mov rax, fs:[0]` into `mov rax, gs:[0]`, so GS base = guest TCB while glibc
 * keeps FS. Priorities/affinity are recorded, not enforced by a PS4 scheduler.
 * Windows: GS is the TEB and cannot be moved. The guest TCB lives in a TLS slot of the TEB
 * instead, and the loader rewrites the load to `mov rax, gs:[0x1480+8*slot]` (TlsSlots),
 * the same 9-byte instruction with another displacement. */
#define _GNU_SOURCE
#include "runtime.h"
#include "guest_boundary.h"
#include "runtime_stop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <asm/prctl.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define ATTR_MAGIC UINT32_C(0x41545452)
#define STACK_MARGIN (256*1024)
#define MIN_STACK (64*1024)
#define DEFAULT_STACK (1024*1024)
#define DEFAULT_PRIO 700

typedef void *(ABI *GuestEntry)(void *);
typedef struct ThreadAttr {
    uint32_t magic;
    int detached, policy, prio, inherit;
    uint64_t stack, guard, affinity;
    struct ThreadAttr *next;
} ThreadAttr;
typedef struct GuestThread {
    /* Guest-visible TCB is allocated separately; this is the ScePthread handle. */
    uint64_t *tcb;
    unsigned char *tls_block;
    pthread_t host;
    GuestEntry entry;
    void *argument, *result;
    ThreadAttr attr;
    char name[32];
    int detached, finished, joined, host_owned;
#ifdef GOW3_UWP
    HANDLE native_exit; /* owned handle to the OS thread; survives pthread_detach */
    int host_detached; /* host callback thread explicitly relinquished its guest TLS */
    int native_reaped; /* joinable pthread has been joined by the coordinator */
#ifdef GOW3_EMBEDDED_HOST
    RuntimeStopThread stop;
    int join_in_progress;
    int exit_boundary_armed; /* accessed exclusively by owning native thread */
    int startup_state; /* 0 pending, 1 TLS + native handle ready, -1 failed */
    int startup_admission; /* 0 pending parent, 1 run, -1 return without guest entry */
#endif
#endif
    /* What the thread waits for (runtime_wait_begin), for runtime_wait_report. */
    const char *wait_kind;
    char wait_object[40];
    const void *wait_address, *wait_holder;
    uintptr_t wait_caller;
    uint64_t wait_since;
#ifdef _WIN32
    spartanport_jmp_buf exit_jump; /* no SEH unwinding through guest frames */
#else
    jmp_buf exit_jump;
#endif
    struct GuestThread *next;
} GuestThread;

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static ThreadAttr *attributes;
static GuestThread *threads;
static _Thread_local GuestThread *current;
static _Thread_local int32_t guest_errno;
static const unsigned char *tls_template;
static uint64_t tls_filesz, tls_memsz, tls_align=16;
static size_t created, joined_count, exited;
#ifdef GOW3_UWP
static int guest_admission_closed;
static size_t pending_guest_creates;
static int thread_records_released;

/* Only the session coordinator may close admission, once the guest has been
 * asked to stop. This does not cancel running threads or callbacks. */
void runtime_thread_close_guest_admission(void) {
    pthread_mutex_lock(&lock);
    guest_admission_closed=1;
    pthread_mutex_unlock(&lock);
}

void runtime_thread_drain_status(RuntimeThreadDrainStatus *out) {
    if (!out) return;
    pthread_mutex_lock(&lock);
    *out=(RuntimeThreadDrainStatus){0};
    out->admission_closed=guest_admission_closed;
    out->pending_creates=pending_guest_creates;
    for (GuestThread *t=threads;t;t=t->next) {
        if (t->host_owned) {
            ++out->host_records;
            if (!t->host_detached) ++out->host_attached;
            continue;
        }
        if (!t->native_exit) ++out->unknown_native_exit;
        else if (WaitForSingleObject(t->native_exit,0)==WAIT_OBJECT_0) ++out->native_exited;
        else ++out->native_not_exited;
    }
    pthread_mutex_unlock(&lock);
}

#ifdef GOW3_EMBEDDED_HOST
/* Observation only: unlike reaping, this retains all handles and TLS for
 * the later ordered teardown. Caller excludes new external host callbacks. */
int runtime_thread_all_drained(void) {
    pthread_mutex_lock(&lock);
    int ok=guest_admission_closed && !pending_guest_creates;
    for(GuestThread *t=threads;ok && t;t=t->next) {
        if(t->host_owned) ok=t->host_detached;
        else ok=t->finished && t->native_exit &&
            WaitForSingleObject(t->native_exit,0)==WAIT_OBJECT_0;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
#endif
/* Close tracking handles only after native exits are proven. This is NOT
 * permission to free guest TLS, joinable pthread state or host callbacks. */
int runtime_thread_release_exit_tracking(void) {
    pthread_mutex_lock(&lock);
    int ok=guest_admission_closed&&!pending_guest_creates;
    for (GuestThread *t=threads;ok&&t;t=t->next)
        if (!t->host_owned&&(!t->native_exit||WaitForSingleObject(t->native_exit,0)!=WAIT_OBJECT_0))
            ok=0;
    if (ok) for (GuestThread *t=threads;t;t=t->next)
        if (!t->host_owned&&t->native_exit) { CloseHandle(t->native_exit); t->native_exit=NULL; }
    pthread_mutex_unlock(&lock);
    return ok;
}
#endif

void runtime_set_main_tls(const void *data,uint64_t filesz,uint64_t memsz,uint64_t align) {
    tls_template=data; tls_filesz=filesz; tls_memsz=memsz; tls_align=align ? align : 16;
}
static void set_host_name(const char *name);
static uint64_t tls_offset(void) { return (tls_memsz+tls_align-1)&~(tls_align-1); }
#ifdef _WIN32
/* TEB TlsSlots[64] start at gs:0x1480; slots 64+ live elsewhere and cannot be used. */
static DWORD tls_slot=TLS_OUT_OF_INDEXES;
int runtime_thread_try_tcb_offset(uint32_t *offset) {
    if (tls_slot==TLS_OUT_OF_INDEXES) {
        DWORD candidate=TlsAlloc();
        if (candidate>=64) {
            fprintf(stderr,"STOP: no TEB TLS slot below 64 (got %lu)\n",candidate);
            if (candidate!=TLS_OUT_OF_INDEXES) TlsFree(candidate);
            return 0;
        }
        tls_slot=candidate;
    }
    if (offset) *offset=0x1480+8*(uint32_t)tls_slot;
    return 1;
}
uint32_t runtime_thread_tcb_offset(void) {
    uint32_t offset;
    if (!runtime_thread_try_tcb_offset(&offset)) RUNTIME_HOST_FATAL(21);
    return offset;
}
static int set_gs(void *base) {
    if (!runtime_thread_try_tcb_offset(NULL)) return 0;
    if (!TlsSetValue(tls_slot,base)) {
        fprintf(stderr,"STOP: TlsSetValue failed (%lu)\n",GetLastError());
        return 0;
    }
    return 1;
}
#define tls_block_alloc(size) _aligned_malloc(size,64)
#else
static int set_gs(void *base) {
    if (syscall(SYS_arch_prctl,ARCH_SET_GS,(unsigned long)base)) {
        perror("STOP: arch_prctl(ARCH_SET_GS)"); return 0;
    }
    return 1;
}
#define tls_block_alloc(size) aligned_alloc(64,size)
#endif
#ifdef GOW3_EMBEDDED_HOST
/* The game packs stack addresses in 40 bits. Check the actual native stack,
 * not the preferred image base or the DLL's ignored PE stack settings. */
static int guest_stack_address_valid(void) {
    const NT_TIB *tib=(const NT_TIB*)NtCurrentTeb();
    const uintptr_t top=(uintptr_t)tib->StackBase;
    const uintptr_t bottom=(uintptr_t)tib->StackLimit;
    if(bottom>=top || top>UINT64_C(0x10000000000)) {
        fprintf(stderr,"STOP: native guest stack outside 40-bit range (%p..%p)\n",
                (void*)bottom,(void*)top);
        return 0;
    }
    return 1;
}
#endif
/* Build TCB/static TLS for the calling host thread and point GS at it. */
static int attach_checked(GuestThread *t) {
#ifdef GOW3_EMBEDDED_HOST
    if(!guest_stack_address_valid()) return 0;
#endif
    uint64_t offset=tls_offset();
    size_t total=offset+256;
    unsigned char *block=tls_block_alloc((total+63)&~(size_t)63);
    if (!block) { fputs("Cannot allocate guest TLS\n",stderr); return 0; }
    memset(block,0,total);
    if (tls_filesz) memcpy(block,tls_template,tls_filesz);
    uint64_t *tcb=(uint64_t *)(block+offset);
    static uint64_t dtv[3];
    tcb[0]=(uint64_t)(uintptr_t)tcb;         /* tcb_self */
    tcb[1]=(uint64_t)(uintptr_t)dtv;         /* tcb_dtv (static module only) */
    tcb[2]=(uint64_t)(uintptr_t)t;           /* tcb_thread */
    if (!set_gs(tcb)) {
#ifdef _WIN32
        _aligned_free(block);
#else
        free(block);
#endif
        return 0;
    }
#ifdef GOW3_EMBEDDED_HOST
    if (!runtime_stop_thread_enter(&t->stop)) {
        fputs("STOP: guest thread cannot be registered for a terminal stop\n",stderr);
        set_gs(NULL);
        _aligned_free(block);
        return 0;
    }
#endif
    t->tls_block=block; t->tcb=tcb;
    current=t;
    return 1;
}
static void attach(GuestThread *t) {
    if (!attach_checked(t)) RUNTIME_HOST_FATAL(21);
}
static GuestThread *new_thread(void) {
    GuestThread *t=calloc(1,sizeof(*t));
    if (!t) return NULL;
    t->attr=(ThreadAttr){.magic=ATTR_MAGIC,.policy=1,.prio=DEFAULT_PRIO,.stack=DEFAULT_STACK,.affinity=0x7f};
    return t;
}
static void publish(GuestThread *t) {
    pthread_mutex_lock(&lock); t->next=threads; threads=t; pthread_mutex_unlock(&lock);
}
/* Host threads that call into guest code without being created by the guest
 * (the main thread, test threads) get a record on first use. */
GuestThread *runtime_thread_current(void) {
    if (current) return current;
#ifdef GOW3_EMBEDDED_HOST
    /* Embedded callers must explicitly attach through checked admission.
     * A query must not allocate TLS or publish a new record during drain. */
    return NULL;
#else
    GuestThread *t=new_thread();
    if (!t) { fputs("Cannot allocate guest thread\n",stderr); exit(1); }
    t->host=pthread_self(); t->host_owned=1;
    snprintf(t->name,sizeof(t->name),"host");
    attach(t); publish(t);
    return t;
#endif
}
/* Host threads that call guest code (HLE decoders invoking guest callbacks) need
 * a TCB/TLS like guest threads; the record lives until process exit. */
#ifdef GOW3_EMBEDDED_HOST
/* Reserve admission before allocating TLS. The drain gate cannot pass
 * while a callback worker is between creation and registry publication. */
int runtime_thread_attach_host_checked(const char *name) {
    if(current) return !runtime_guest_stop_requested();
    pthread_mutex_lock(&lock);
    if(guest_admission_closed || thread_records_released || runtime_guest_stop_requested()) {
        pthread_mutex_unlock(&lock); return 0;
    }
    ++pending_guest_creates;
    pthread_mutex_unlock(&lock);
    GuestThread *t=new_thread();
    int ready=0;
    if(t) {
        t->host=pthread_self(); t->host_owned=1;
        snprintf(t->name,sizeof(t->name),"%s",name ? name : "host");
        ready=attach_checked(t);
    }
    pthread_mutex_lock(&lock);
    if(ready) { t->next=threads; threads=t; }
    --pending_guest_creates;
    const int admit=ready && !guest_admission_closed && !runtime_guest_stop_requested();
    pthread_mutex_unlock(&lock);
    if(!ready) { free(t); return 0; }
    if(!admit) {
        /* Publish and relinquish TLS on this thread, never let the
         * coordinator free an unregistered active attachment. */
        runtime_thread_detach_host_current();
        return 0;
    }
    return 1;
}
#endif
void runtime_thread_attach_host(const char *name) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_thread_attach_host_checked(name))
        fputs("Runtime: unchecked host attachment rejected\n",stderr);
#else
    GuestThread *t=runtime_thread_current();
    snprintf(t->name,sizeof(t->name),"%s",name ? name : "host");
#endif
}
void runtime_thread_attach_main(void) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_thread_attach_main_checked())
        fputs("Runtime: unchecked main attachment rejected\n",stderr);
#else
    GuestThread *t=runtime_thread_current();
    snprintf(t->name,sizeof(t->name),"main");
    set_host_name(t->name);
#endif
}
#ifdef GOW3_UWP
/* Only dedicated loader worker, before native module initialization. */
int runtime_thread_attach_main_checked(void) {
    if (current) return 0;
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_thread_attach_host_checked("main")) return 0;
    set_host_name("main");
    return 1;
#else
    GuestThread *t=new_thread();
    if (!t) return 0;
    t->host=pthread_self(); t->host_owned=1;
    snprintf(t->name,sizeof(t->name),"main");
    if (!attach_checked(t)) { free(t); return 0; }
    publish(t);
    set_host_name(t->name);
    return 1;
#endif
}
#endif
#ifdef GOW3_UWP
/* Host-owned guest callers must invoke this on their own thread, outside all
 * guest frames and after their final guest callback. No guest destructors are
 * run here: a caller that owns guest pthread keys must run them beforehand.
 * Retain the record until all guest/HLE references are gone. */
#ifdef GOW3_EMBEDDED_HOST
/* A natural guest exit with held non-robust locks cannot safely continue
 * gameplay: the owner is about to disappear. Publish failure and stop
 * before attempting owner-only cleanup, never silently unlock a live game. */
static int cleanup_current_guest_locks(void) {
    if(!runtime_guest_stop_requested() &&
       (runtime_mutex_has_held_current() || runtime_rwlock_has_held_current())) {
        fputs("STOP: guest thread returned with outstanding locks\n",stderr);
        runtime_guest_fault_publish(-25);
        runtime_request_guest_stop();
    }
    if(!runtime_guest_stop_requested()) return 1;
    const int mutex_ok=runtime_mutex_release_held_current();
    const int rwlock_ok=runtime_rwlock_release_held_current();
    if(!mutex_ok || !rwlock_ok) {
        fprintf(stderr,"STOP: guest owner lock cleanup failed (mutex=%d rwlock=%d)\n",mutex_ok,rwlock_ok);
        return 0;
    }
    return 1;
}
#endif
int runtime_thread_detach_host_current(void) {
    GuestThread *t=current;
    if (!t) return 1;
    if (!t->host_owned) return 0;
#ifdef GOW3_EMBEDDED_HOST
    if(!cleanup_current_guest_locks()) return 0;
#endif
    if (tls_slot!=TLS_OUT_OF_INDEXES && !TlsSetValue(tls_slot,NULL)) return 0;
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_thread_leave();
    compat_sleep_release_current();
#endif
    runtime_thread_release_module_tls_current();
    runtime_thread_clear_key_values_current();
    runtime_fault_recover=NULL;
    guest_errno=0;
    current=NULL;
    pthread_mutex_lock(&lock);
    t->host_detached=1;
    pthread_mutex_unlock(&lock);
    return 1;
}

/* Terminal reaping after admission has closed AND every caller of the
 * guest/HLE/thread APIs is quiescent. Never run concurrently with a callback,
 * join, detach, diagnostic traversal or the guest main thread. A detached
 * host record proves TLS relinquishment, not that its native thread exited. */
int runtime_thread_reap_quiescent(void) {
    pthread_mutex_lock(&lock);
    if (!guest_admission_closed || pending_guest_creates) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    if (thread_records_released) { pthread_mutex_unlock(&lock); return 1; }
    for (GuestThread *t=threads;t;t=t->next) {
        if (t->host_owned ? !t->host_detached :
            (!t->native_exit || WaitForSingleObject(t->native_exit,0)!=WAIT_OBJECT_0 || !t->finished)) {
            pthread_mutex_unlock(&lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&lock);
    /* Native exit is proven; reap pthreads that were never joined/detached.
     * No lock across pthread_join and no freeing on partial failure. */
    for (GuestThread *t=threads;t;t=t->next) {
        if (!t->host_owned && !t->detached && !t->joined && !t->native_reaped) {
            if (pthread_join(t->host,NULL)) return 0;
            t->native_reaped=1;
        }
    }
    pthread_mutex_lock(&lock);
    if (tls_slot!=TLS_OUT_OF_INDEXES) {
        if (!TlsFree(tls_slot)) { pthread_mutex_unlock(&lock); return 0; }
        tls_slot=TLS_OUT_OF_INDEXES;
    }
    while (threads) {
        GuestThread *t=threads;
        threads=t->next;
        if (t->native_exit) CloseHandle(t->native_exit);
        _aligned_free(t->tls_block);
        free(t);
    }
    while (attributes) {
        ThreadAttr *a=attributes;
        attributes=a->next;
        free(a);
    }
    tls_template=NULL;
    tls_filesz=tls_memsz=0;
    tls_align=16;
    thread_records_released=1;
    pthread_mutex_unlock(&lock);
    return 1;
}
#endif
/* The calling thread's record (NULL for host threads that never ran guest code): owners of guest locks. */
void *runtime_thread_self(void) { return current; }
static uint64_t monotonic_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;
}
/* A blocking call notes what it waits for: the kind, the object's name and address, the thread holding it (if
 * known) and the guest code that called. runtime_wait_end clears it when the call returns. */
void runtime_wait_begin(const char *kind,const char *object,const void *address,const void *holder,uintptr_t caller) {
    GuestThread *t=current;
    if (!t) return;
    snprintf(t->wait_object,sizeof(t->wait_object),"%s",object ? object : "");
    t->wait_address=address; t->wait_holder=holder; t->wait_caller=caller;
    t->wait_since=monotonic_ns();
    __atomic_store_n(&t->wait_kind,kind,__ATOMIC_RELEASE);
}
void runtime_wait_end(void) {
    GuestThread *t=current;
    if (t) __atomic_store_n(&t->wait_kind,(const char *)NULL,__ATOMIC_RELEASE);
}
static void cpu_report(void);
/* Every guest thread and what it waits for, then the CPU time of every thread: a hang shows as threads waiting
 * for each other, for something nothing delivers, or as one thread busy in a loop. */
void runtime_wait_report(void) {
    const uint64_t now=monotonic_ns();
    pthread_mutex_lock(&lock);
    printf("Thread report:\n");
    for (GuestThread *t=threads;t;t=t->next) {
        if (t->finished) continue;
        const char *kind=__atomic_load_n(&t->wait_kind,__ATOMIC_ACQUIRE);
        if (!kind) { printf("  %-24s running\n",t->name); continue; }
        char holder[48]="";
        for (GuestThread *o=threads;t->wait_holder && o;o=o->next)
            if (o==t->wait_holder) { snprintf(holder,sizeof(holder),", held by %s",o->name); break; }
        const uint64_t since=t->wait_since; /* a wait that began during the report counts as new */
        printf("  %-24s waits %.1f s for %s%s%s at %p%s, called from %p\n",t->name,since<now ? (double)(now-since)/1e9 : 0.0,kind,
               t->wait_object[0] ? " " : "",t->wait_object,t->wait_address,holder,(void *)t->wait_caller);
    }
    pthread_mutex_unlock(&lock);
    cpu_report();
    fflush(stdout);
}
static GuestThread *find_thread(void *handle) {
    GuestThread *found=NULL;
    pthread_mutex_lock(&lock);
    for (GuestThread *t=threads;t;t=t->next) if (t==handle) { found=t; break; }
    pthread_mutex_unlock(&lock);
    return found;
}
static ThreadAttr *find_attr(ThreadAttr **slot) {
    if (!slot || !*slot) return NULL;
    ThreadAttr *found=NULL;
    pthread_mutex_lock(&lock);
    for (ThreadAttr *a=attributes;a;a=a->next) if (a==*slot && a->magic==ATTR_MAGIC) { found=a; break; }
    pthread_mutex_unlock(&lock);
    return found;
}

static ABI void *thread_self(void) { return runtime_thread_current(); }
static ABI int32_t *guest_error(void) { return &guest_errno; }
int32_t *runtime_errno(void) { return &guest_errno; }

static ABI int32_t attr_init(ThreadAttr **out) {
    if (!out) return ERR(22);
    ThreadAttr *a=calloc(1,sizeof(*a));
    if (!a) return ERR(12);
    *a=(ThreadAttr){.magic=ATTR_MAGIC,.policy=1,.prio=DEFAULT_PRIO,.inherit=4,.stack=DEFAULT_STACK,.guard=4096,.affinity=0x7f};
    pthread_mutex_lock(&lock); a->next=attributes; attributes=a; pthread_mutex_unlock(&lock);
    *out=a; return 0;
}
static ABI int32_t attr_destroy(ThreadAttr **slot) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    pthread_mutex_lock(&lock);
    ThreadAttr **link=&attributes;
    while (*link!=a) link=&(*link)->next;
    *link=a->next; a->magic=0;
    pthread_mutex_unlock(&lock);
    free(a); *slot=NULL; return 0;
}
static ABI int32_t attr_get(void *thread,ThreadAttr **out) {
    ThreadAttr *a=find_attr(out);
    if (!a || !thread) return ERR(22);
    GuestThread *t=find_thread(thread);
    if (!t) return ERR(3);
    ThreadAttr *next=a->next;
    *a=t->attr; a->magic=ATTR_MAGIC; a->next=next;
    a->detached=t->detached;
    return 0;
}
static ABI int32_t attr_set_stack(ThreadAttr **slot,uint64_t size) {
    ThreadAttr *a=find_attr(slot);
    if (!a || size<16384) return ERR(22);
#ifdef GOW3_EMBEDDED_HOST
    if (size>SIZE_MAX-STACK_MARGIN) return ERR(22);
#endif
    a->stack=size; return 0;
}
static ABI int32_t attr_get_stack(ThreadAttr **slot,uint64_t *size) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !size) return ERR(22);
    *size=a->stack; return 0;
}
static ABI int32_t attr_set_detach(ThreadAttr **slot,int state) {
    ThreadAttr *a=find_attr(slot);
    if (!a || (state!=0 && state!=1)) return ERR(22);
    a->detached=state; return 0;
}
static ABI int32_t attr_get_detach(ThreadAttr **slot,int *state) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !state) return ERR(22);
    *state=a->detached; return 0;
}
static ABI int32_t attr_set_policy(ThreadAttr **slot,int policy) {
    ThreadAttr *a=find_attr(slot);
    if (!a || policy<1 || policy>3) return ERR(22);
    a->policy=policy; return 0;
}
static ABI int32_t attr_set_inherit(ThreadAttr **slot,int inherit) {
    ThreadAttr *a=find_attr(slot);
    if (!a || (inherit!=0 && inherit!=4)) return ERR(22);
    a->inherit=inherit; return 0;
}
static ABI int32_t attr_set_param(ThreadAttr **slot,const int *param) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !param) return ERR(22);
    a->prio=*param; return 0;
}
static ABI int32_t attr_get_param(ThreadAttr **slot,int *param) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !param) return ERR(22);
    *param=a->prio; return 0;
}
static ABI int32_t attr_set_affinity(ThreadAttr **slot,uint64_t mask) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    a->affinity=mask; return 0;
}
static ABI int32_t attr_affinity(ThreadAttr **slot,uint64_t *mask) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !mask) return ERR(22);
    *mask=a->affinity; return 0;
}
static ABI int32_t attr_set_guard(ThreadAttr **slot,uint64_t size) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    a->guard=size; return 0;
}

/* Linux thread names hold 15 characters; longer ones would be rejected. */
static void set_host_name(const char *name) {
    char host[16]={0};
    memcpy(host,name,strnlen(name,sizeof(host)-1));
    pthread_setname_np(pthread_self(),host);
#ifdef _WIN32
    /* winpthreads only names the thread for an attached debugger; the CPU report reads this. */
    wchar_t wide[32];
    if (MultiByteToWideChar(CP_UTF8,0,name,-1,wide,32)) SetThreadDescription(GetCurrentThread(),wide);
#endif
}
/* The game's job workers take their queue with a bare spinlock (0x5a57f0: lock cmpxchg, no pause
 * or yield). On a 4-thread host the holder gets preempted and the others spin whole quanta,
 * starving the GPU command processor (#209: GPU 17% -> 72% with the workers below normal).
 * The game's own scePthreadSetprio (it raises them to 256) stays recorded only.
 * Threads the game creates with a high PS4 priority (below 400: brbDriver, the sound driver at 306,
 * and Fios I/O) run above normal, or the audio output starves on 4 threads (48 ms gaps). */
enum { HIGH_GUEST_PRIO = 400 };
static void set_host_priority(const char *name,int guest_prio) {
    int lower=!strncmp(name,"WorkerThread",12);
    if (!lower && guest_prio>=HIGH_GUEST_PRIO) return;
#ifdef _WIN32
    if (!SetThreadPriority(GetCurrentThread(),lower ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_ABOVE_NORMAL))
        printf("Runtime: cannot change the priority of '%s' (%lu)\n",name,GetLastError());
#else
    /* Raising needs CAP_SYS_NICE; without it the thread keeps the normal priority. */
    if (setpriority(PRIO_PROCESS,(id_t)syscall(SYS_gettid),lower ? 5 : -5) && lower)
        printf("Runtime: cannot change the priority of '%s' (%d)\n",name,errno);
#endif
}
#ifdef _WIN32
#define exit_setjmp(t) spartanport_setjmp((t)->exit_jump)
#define exit_longjmp(t) spartanport_longjmp((t)->exit_jump,1)
#else
#define exit_setjmp(t) setjmp((t)->exit_jump)
#define exit_longjmp(t) longjmp((t)->exit_jump,1)
#endif
static void *host_start(void *p) {
    GuestThread *t=p;
#ifdef GOW3_UWP
    HANDLE native=NULL;
    if (!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),
                         &native,SYNCHRONIZE,FALSE,0)) native=NULL;
    pthread_mutex_lock(&lock); t->native_exit=native; pthread_mutex_unlock(&lock);
#endif
#ifdef GOW3_EMBEDDED_HOST
    // Do not execute a guest instruction until the creator has received a
    // valid TLS attachment and an owned native-exit handle. Failure is a
    // normal pthread_create error, never exit() on the new host thread.
    const int ready=native && attach_checked(t);
    __atomic_store_n(&t->startup_state,ready ? 1 : -1,__ATOMIC_RELEASE);
    int admitted;
    while (!(admitted=__atomic_load_n(&t->startup_admission,__ATOMIC_ACQUIRE))) Sleep(1);
    if (ready && admitted>0) {
        set_host_name(t->name);
        set_host_priority(t->name,t->attr.prio);
        if (!runtime_guest_stop_requested()) {
            if (!exit_setjmp(t)) {
                t->exit_boundary_armed=1;
                runtime_stop_set_entry(t->exit_jump);
                /* A stop between startup admission and setjmp need not
                 * execute even a single additional guest instruction. */
                if (!runtime_guest_stop_requested()) t->result=t->entry(t->argument);
            }
            runtime_stop_set_entry(NULL);
            t->exit_boundary_armed=0;
            /* On process stop, the guest's destructors may call already
             * canceled imports or re-enter exit. Drop keys in ordered teardown. */
            if (!runtime_guest_stop_requested()) runtime_thread_keys_cleanup();
            else runtime_thread_clear_key_values_current();
        }
    }
#else
    attach(t);
    set_host_name(t->name);
    set_host_priority(t->name,t->attr.prio);
    if (!exit_setjmp(t)) t->result=t->entry(t->argument);
    runtime_thread_keys_cleanup();
#endif
#ifdef GOW3_UWP
#ifdef GOW3_EMBEDDED_HOST
    /* The last guest instruction of this thread has run. */
    runtime_stop_thread_leave();
    compat_sleep_release_current();
    if(!cleanup_current_guest_locks()) return t->result;
#endif
    runtime_thread_release_module_tls_current();
    /* TCB remains valid until every guest/HLE user has drained. */
#ifdef GOW3_EMBEDDED_HOST
    if(current && tls_slot!=TLS_OUT_OF_INDEXES && !TlsSetValue(tls_slot,NULL)) {
        fputs("STOP: guest worker TLS clear failed\n",stderr);
        runtime_guest_fault_publish(-26);
        return t->result; // no false finished/drained publication
    }
#else
    if (tls_slot!=TLS_OUT_OF_INDEXES) TlsSetValue(tls_slot,NULL);
#endif
    current=NULL;
#endif
    pthread_mutex_lock(&lock); t->finished=1; ++exited; pthread_mutex_unlock(&lock);
    return t->result;
}
static int32_t create(GuestThread **out,ThreadAttr **attr_slot,GuestEntry entry,void *argument,const char *name) {
    if (!out || !entry) return ERR(22);
    ThreadAttr *a=NULL;
    if (attr_slot && !(a=find_attr(attr_slot))) return ERR(22);
    GuestThread *t=new_thread();
    if (!t) return ERR(12);
    if (a) { t->attr=*a; t->attr.next=NULL; }
    t->entry=entry; t->argument=argument; t->detached=t->attr.detached;
    snprintf(t->name,sizeof(t->name),"%s",name ? name : "guest");
#ifdef GOW3_UWP
    pthread_mutex_lock(&lock);
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_guest_stop_requested()) { pthread_mutex_unlock(&lock); free(t); return ERR(85); }
#endif
    if (guest_admission_closed || thread_records_released) { pthread_mutex_unlock(&lock); free(t); return ERR(35); }
    ++pending_guest_creates;
    pthread_mutex_unlock(&lock);
#endif
    pthread_attr_t host;
    uint64_t stack=t->attr.stack<MIN_STACK ? MIN_STACK : t->attr.stack;
#ifdef GOW3_EMBEDDED_HOST
    if (stack>SIZE_MAX-STACK_MARGIN) {
        pthread_mutex_lock(&lock); --pending_guest_creates; pthread_mutex_unlock(&lock);
        *out=NULL; free(t); return ERR(22);
    }
    if (pthread_attr_init(&host)) {
        pthread_mutex_lock(&lock); --pending_guest_creates; pthread_mutex_unlock(&lock);
        *out=NULL; free(t); return ERR(35);
    }
#else
    pthread_attr_init(&host);
#endif
    /* Stacks below 1 TiB as on PS4; guest code may pack stack addresses. */
    size_t stack_bytes=(size_t)stack+STACK_MARGIN;
#ifdef _WIN32
    /* Windows places the stack itself (low: no high-entropy ASLR) and commits all of it:
     * guest code has no stack probes and would step over the guard page. */
#ifdef GOW3_EMBEDDED_HOST
    /* Never silently fall back to the host's default (possibly too small)
     * stack when the guest's explicit request cannot be represented. */
    if (pthread_attr_setstacksize(&host,stack_bytes)) {
        pthread_attr_destroy(&host);
        pthread_mutex_lock(&lock); --pending_guest_creates; pthread_mutex_unlock(&lock);
        *out=NULL; free(t); return ERR(22);
    }
#else
    pthread_attr_setstacksize(&host,stack_bytes);
#endif
#else
    void *stack_memory=runtime_low_map(stack_bytes,PROT_READ|PROT_WRITE);
    if (stack_memory) pthread_attr_setstack(&host,stack_memory,stack_bytes);
    else pthread_attr_setstacksize(&host,stack_bytes);
#endif
    publish(t);
    /* Embedded worker waits until the parent has validated startup and
     * published its handle. Standalone retains original behavior. */
#ifndef GOW3_EMBEDDED_HOST
    *out=t;
#endif
    int e=pthread_create(&t->host,&host,host_start,t);
    pthread_attr_destroy(&host);
    if (e) {
#ifdef GOW3_UWP
        pthread_mutex_lock(&lock);
        GuestThread **at=&threads;
        while (*at&&*at!=t) at=&(*at)->next;
        if (*at==t) *at=t->next;
        --pending_guest_creates;
        pthread_mutex_unlock(&lock);
        *out=NULL;
        free(t);
        return ERR(35);
#else
        fprintf(stderr,"STOP: host pthread_create failed: %d\n",e); exit(21);
#endif
    }
#ifdef GOW3_EMBEDDED_HOST
    int ready;
    while (!(ready=__atomic_load_n(&t->startup_state,__ATOMIC_ACQUIRE))) Sleep(1);
    pthread_mutex_lock(&lock);
    const int canceled=guest_admission_closed || runtime_guest_stop_requested();
    int admit=ready>0 && !canceled;
    if (admit && t->detached && pthread_detach(t->host)) admit=0;
    if (admit) {
        *out=t;
        ++created;
        --pending_guest_creates;
        __atomic_store_n(&t->startup_admission,1,__ATOMIC_RELEASE);
        pthread_mutex_unlock(&lock);
        return 0;
    }
    // No successful detach has occurred on this path. The record was never
    // exposed to the guest. Join outside the registry lock before reclaiming.
    t->detached=0;
    __atomic_store_n(&t->startup_admission,-1,__ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
    int joined_ok=pthread_join(t->host,NULL)==0;
    pthread_mutex_lock(&lock);
    if (joined_ok) {
        GuestThread **at=&threads;
        while (*at && *at!=t) at=&(*at)->next;
        if (*at==t) *at=t->next;
        if (t->native_exit) CloseHandle(t->native_exit);
        _aligned_free(t->tls_block);
        free(t);
    }
    --pending_guest_creates;
    pthread_mutex_unlock(&lock);
    *out=NULL;
    // On failed join retain ownership for terminal drainage. Never detach
    // or free a possibly live native worker.
    return canceled ? ERR(85) : ERR(35);
#else
    if (t->detached) pthread_detach(t->host);
    pthread_mutex_lock(&lock);
    ++created;
#ifdef GOW3_UWP
    --pending_guest_creates;
#endif
    pthread_mutex_unlock(&lock);
    printf("Runtime: guest thread '%s' created (stack=%llu, prio=%d)\n",t->name,(unsigned long long)stack,t->attr.prio);
    return 0;
#endif
}
static ABI int32_t thread_create(GuestThread **out,ThreadAttr **attr,GuestEntry entry,void *argument,const char *name) {
    return create(out,attr,entry,argument,name);
}
static ABI int32_t thread_join(GuestThread *t,void **result) {
    if (!find_thread(t) || t->host_owned) return ERR(3);
    if (t==current) return ERR(11);
#ifdef GOW3_EMBEDDED_HOST
    pthread_mutex_lock(&lock);
    if(t->detached || t->joined || t->join_in_progress) {
        pthread_mutex_unlock(&lock); return ERR(22);
    }
    t->join_in_progress=1;
    pthread_mutex_unlock(&lock);
    runtime_wait_begin("thread end",t->name,t,t,(uintptr_t)__builtin_return_address(0));
    int32_t result_code=0;
    for(;;) {
        pthread_mutex_lock(&lock);
        HANDLE native=t->native_exit;
        int finished=t->finished;
        pthread_mutex_unlock(&lock);
        if(native) {
            DWORD status=WaitForSingleObject(native,20);
            if(status==WAIT_OBJECT_0) break;
            if(status!=WAIT_TIMEOUT) { result_code=ERR(22); break; }
        } else {
            if(finished) { result_code=ERR(22); break; }
            Sleep(20);
        }
        if(runtime_guest_stop_requested()) { result_code=ERR(85); break; }
    }
    if(!result_code) {
        void *value=NULL;
        if(pthread_join(t->host,&value)) result_code=ERR(22);
    }
    runtime_wait_end();
    pthread_mutex_lock(&lock);
    t->join_in_progress=0;
    if(!result_code) {
        t->joined=1;
        ++joined_count;
        if(result) *result=t->result;
    }
    pthread_mutex_unlock(&lock);
    return result_code;
#else
    if (t->detached || t->joined) return ERR(22);
    t->joined=1;
    void *value=NULL;
    runtime_wait_begin("thread end",t->name,t,t,(uintptr_t)__builtin_return_address(0));
    int e=pthread_join(t->host,&value);
    runtime_wait_end();
    if (e) { fprintf(stderr,"STOP: host pthread_join failed: %d\n",e); exit(21); }
    if (result) *result=t->result;
    pthread_mutex_lock(&lock); ++joined_count; pthread_mutex_unlock(&lock);
    return 0;
#endif
}
static ABI int32_t thread_detach(GuestThread *t) {
    if (!find_thread(t)) return ERR(3);
#ifdef GOW3_EMBEDDED_HOST
    pthread_mutex_lock(&lock);
    if(t->host_owned || t->detached || t->joined || t->join_in_progress) {
        pthread_mutex_unlock(&lock); return ERR(22);
    }
    int e=pthread_detach(t->host);
    if(!e) t->detached=1;
    pthread_mutex_unlock(&lock);
    return e ? ERR(22) : 0;
#else
    if (t->detached) return ERR(22);
    t->detached=1;
    if (!t->host_owned) pthread_detach(t->host);
    return 0;
#endif
}
#ifdef GOW3_EMBEDDED_HOST
void runtime_thread_exit_guest_current(void *value) {
    GuestThread *t=current;
    if (!t || t->host_owned || !t->exit_boundary_armed) return;
    t->result=value;
    exit_longjmp(t);
}
#endif
static ABI __attribute__((noreturn)) void thread_exit(void *value) {
#ifdef GOW3_EMBEDDED_HOST
    // A nested callback must return through its own HLE owner, not skip
    // that owner's stack and locks. Escalate callback pthread_exit to terminal
    // process stop; the outer guest entry will be drained separately.
    if (runtime_guest_callback_target()) {
        runtime_request_guest_stop();
        runtime_guest_callback_exit();
    }
    runtime_thread_exit_guest_current(value);
    /* Main is the only host-owned thread with an explicit native entry
     * boundary; callback threads must never jump through their owner. */
    gow3_probe_exit_main(0);
    fputs("STOP: pthread_exit outside guest entry boundary\n",stderr);
    RUNTIME_HOST_FATAL(21);
#else
    GuestThread *t=runtime_thread_current();
    if (t->host_owned) { fputs("STOP: pthread_exit on host-owned/main thread\n",stderr); exit(21); }
    t->result=value;
    /* No host unwinder: guest frames have no registered FDEs. */
    exit_longjmp(t);
#endif
}
static ABI int32_t thread_yield(void) {
    runtime_thread_count_yield(0);
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested()) {
        runtime_guest_stop_poll_safe();
        return ERR(85);
    }
#endif
    sched_yield(); return 0;
}
static ABI int32_t thread_get_prio(GuestThread *t,int *prio) {
    if (!find_thread(t)) return ERR(3);
    if (!prio) return ERR(22);
    *prio=t->attr.prio; return 0;
}
static ABI int32_t thread_set_prio(GuestThread *t,int prio) {
    if (!find_thread(t)) return ERR(3);
    t->attr.prio=prio; return 0;
}
static ABI int32_t thread_set_affinity(GuestThread *t,uint64_t mask) {
    if (!find_thread(t)) return ERR(3);
    t->attr.affinity=mask; return 0;
}
static ABI int32_t thread_get_affinity(GuestThread *t,uint64_t *mask) {
    if (!find_thread(t)) return ERR(3);
    if (!mask) return ERR(22);
    *mask=t->attr.affinity; return 0;
}
static ABI int32_t thread_rename(GuestThread *t,const char *name) {
    if (!find_thread(t)) return ERR(3);
    if (!name) return ERR(22);
    snprintf(t->name,sizeof(t->name),"%s",name);
    if (t==current) { set_host_name(t->name); set_host_priority(t->name,t->attr.prio); }
    return 0;
}
static ABI int32_t thread_equal(GuestThread *a,GuestThread *b) { return a==b; }

/* POSIX (libScePosix) variants return positive errno values. */
static int32_t posix(int32_t r) { return r ? (int32_t)((uint32_t)r&0xffff) : 0; }
static ABI int32_t posix_attr_init(ThreadAttr **a) { return posix(attr_init(a)); }
static ABI int32_t posix_attr_destroy(ThreadAttr **a) { return posix(attr_destroy(a)); }
static ABI int32_t posix_attr_set_detach(ThreadAttr **a,int s) { return posix(attr_set_detach(a,s)); }
static ABI int32_t posix_attr_set_stack(ThreadAttr **a,uint64_t s) { return posix(attr_set_stack(a,s)); }
static ABI int32_t posix_attr_set_param(ThreadAttr **a,const int *p) { return posix(attr_set_param(a,p)); }
static ABI int32_t posix_create(GuestThread **t,ThreadAttr **a,GuestEntry e,void *arg) { return posix(create(t,a,e,arg,"posix")); }
static ABI int32_t posix_create_name(GuestThread **t,ThreadAttr **a,GuestEntry e,void *arg,const char *name) { return posix(create(t,a,e,arg,name)); }
static ABI int32_t posix_join(GuestThread *t,void **r) { return posix(thread_join(t,r)); }

uintptr_t runtime_thread_resolve(const char *name) {
    static const struct { const char *nid; void *fn; } table[]={
        {"aI+OeCz8xrQ#libkernel",thread_self}, {"EotR8a3ASf4#libkernel",thread_self},
        {"9BcDykPmo1I#libkernel",guest_error},
        {"nsYoNRywwNg#libkernel",attr_init}, {"62KCwEMmzcM#libkernel",attr_destroy},
        {"x1X76arYMxU#libkernel",attr_get}, {"8+s5BzZjxSg#libkernel",attr_affinity},
        {"UTXzJbWhhTE#libkernel",attr_set_stack}, {"-Wreprtu0Qs#libkernel",attr_set_detach},
        {"4+h9EzwKF4I#libkernel",attr_set_policy}, {"DzES9hQF4f4#libkernel",attr_set_param},
        {"3qxgM4ezETA#libkernel",attr_set_affinity}, {"eXbUSpEaTsA#libkernel",attr_set_inherit},
        {"JaRMy+QcpeU#libkernel",attr_get_detach}, {"-fA+7ZlGDQs#libkernel",attr_get_stack},
        {"FXPWHNk8Of0#libkernel",attr_get_param}, {"El+cQ20DynU#libkernel",attr_set_guard},
        {"6UgtwV+0zb4#libkernel",thread_create}, {"onNY9Byn-W8#libkernel",thread_join},
        {"4qGrR6eoP9Y#libkernel",thread_detach}, {"3kg7rT0NQIs#libkernel",thread_exit},
        {"T72hz6ffq08#libkernel",thread_yield}, {"1tKyG7RlMJo#libkernel",thread_get_prio},
        {"W0Hpm2X0uPE#libkernel",thread_set_prio}, {"bt3CTBKmGyI#libkernel",thread_set_affinity}, {"rcrVFJsQWRY#libkernel",thread_get_affinity},
        {"GBUY7ywdULE#libkernel",thread_rename}, {"3PtV6p3QNX4#libkernel",thread_equal},
        {"wtkt-teR1so#libkernel",posix_attr_init}, {"zHchY8ft5pk#libkernel",posix_attr_destroy},
        {"E+tyo3lp5Lw#libkernel",posix_attr_set_detach}, {"2Q0z6rnBrTE#libkernel",posix_attr_set_stack},
        {"euKRgm0Vn2M#libkernel",posix_attr_set_param}, {"OxhIB8LB-PQ#libkernel",posix_create},
        {"Jmi+9w9u0E4#libkernel",posix_create_name}, {"h9CcP3J0oVM#libkernel",posix_join},
        {"FJrT5LuUBAU#libkernel",thread_exit},
    };
    for (size_t i=0;i<sizeof(table)/sizeof(*table);++i)
        if (!strcmp(name,table[i].nid)) return (uintptr_t)table[i].fn;
    return 0;
}
/* ---- CPU time per host thread (#209: which threads keep 4-thread CPUs at 100%) ---- */
static uint64_t guest_yields, guest_zero_sleeps;
void runtime_thread_count_yield(int zero_sleep) {
    __atomic_fetch_add(zero_sleep ? &guest_zero_sleeps : &guest_yields,1,__ATOMIC_RELAXED);
}
static struct timespec session_start;
#ifdef GOW3_EMBEDDED_HOST
/* Do not reopen on a partially destroyed registry. Called exclusively
 * after complete release, before installing a new guest TLS template. */
int runtime_thread_reset_quiescent(void) {
    pthread_mutex_lock(&lock);
    int ok=thread_records_released && guest_admission_closed &&
           !pending_guest_creates && !threads && !attributes &&
           tls_slot==TLS_OUT_OF_INDEXES && !current;
    if(ok) {
        thread_records_released=0;
        /* Keep admission closed until every other subsystem has rearmed. */
        created=joined_count=exited=0;
        __atomic_store_n(&guest_yields,0,__ATOMIC_RELAXED);
        __atomic_store_n(&guest_zero_sleeps,0,__ATOMIC_RELAXED);
        clock_gettime(CLOCK_MONOTONIC,&session_start);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
int runtime_thread_reopen_quiescent(void) {
    pthread_mutex_lock(&lock);
    int ok=!thread_records_released && guest_admission_closed &&
           !pending_guest_creates && !threads && !attributes &&
           tls_slot==TLS_OUT_OF_INDEXES && !current && runtime_guest_stop_requested();
    if(ok) guest_admission_closed=0;
    pthread_mutex_unlock(&lock);
    return ok;
}
#endif
__attribute__((constructor)) static void mark_session_start(void) { clock_gettime(CLOCK_MONOTONIC,&session_start); }
static double seconds_since(const struct timespec *t) {
    struct timespec now; clock_gettime(CLOCK_MONOTONIC,&now);
    return (double)(now.tv_sec-t->tv_sec)+(double)(now.tv_nsec-t->tv_nsec)/1e9;
}
typedef struct { char name[32]; double ms; } ThreadCpu;
enum { CPU_REPORT_MAX = 1024, CPU_REPORT_SHOWN = 15 };
static int by_cpu_desc(const void *a,const void *b) {
    double x=((const ThreadCpu *)a)->ms, y=((const ThreadCpu *)b)->ms;
    return (x<y)-(x>y);
}
/* Live threads of this process with their CPU time; threads that already exited are not listed. */
static size_t live_thread_cpu(ThreadCpu *out,size_t max) {
    size_t n=0;
#ifdef _WIN32
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snap==INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 entry={.dwSize=sizeof(entry)};
    DWORD pid=GetCurrentProcessId();
    for (BOOL ok=Thread32First(snap,&entry);ok && n<max;ok=Thread32Next(snap,&entry)) {
        if (entry.th32OwnerProcessID!=pid) continue;
        HANDLE h=OpenThread(THREAD_QUERY_LIMITED_INFORMATION,FALSE,entry.th32ThreadID);
        if (!h) continue;
        FILETIME c,e,k,u;
        if (GetThreadTimes(h,&c,&e,&k,&u)) {
            ThreadCpu *t=&out[n++];
            uint64_t ticks=(((uint64_t)k.dwHighDateTime<<32)|k.dwLowDateTime)+(((uint64_t)u.dwHighDateTime<<32)|u.dwLowDateTime);
            t->ms=(double)ticks/1e4;
            PWSTR wide=NULL;
            t->name[0]=0;
            if (SUCCEEDED(GetThreadDescription(h,&wide)) && wide) {
                WideCharToMultiByte(CP_UTF8,0,wide,-1,t->name,sizeof(t->name),NULL,NULL);
                LocalFree(wide);
            }
            if (!t->name[0]) snprintf(t->name,sizeof(t->name),"tid %lu",entry.th32ThreadID);
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
#else
    DIR *dir=opendir("/proc/self/task");
    if (!dir) return 0;
    long hz=sysconf(_SC_CLK_TCK);
    for (struct dirent *d;(d=readdir(dir)) && n<max;) {
        if (d->d_name[0]=='.') continue;
        char path[64], line[1024];
        snprintf(path,sizeof(path),"/proc/self/task/%s/stat",d->d_name);
        FILE *f=fopen(path,"r");
        if (!f) continue;
        size_t len=fread(line,1,sizeof(line)-1,f); fclose(f);
        line[len]=0;
        char *open=strchr(line,'('), *close=strrchr(line,')');
        unsigned long utime, stime;
        /* After "(comm)": state, then fields 4..13, then utime and stime (proc(5)). */
        if (!open || !close || sscanf(close+2,"%*c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %lu %lu",&utime,&stime)!=2) continue;
        ThreadCpu *t=&out[n++];
        t->ms=(double)(utime+stime)*1000.0/(double)(hz>0 ? hz : 100);
        snprintf(t->name,sizeof(t->name),"%.*s",(int)(close-open-1),open+1);
    }
    closedir(dir);
#endif
    return n;
}
static void cpu_report(void) {
    static ThreadCpu list[CPU_REPORT_MAX];
    size_t n=live_thread_cpu(list,CPU_REPORT_MAX);
    double wall=seconds_since(&session_start), total=0;
    for (size_t i=0;i<n;++i) total+=list[i].ms;
    qsort(list,n,sizeof(*list),by_cpu_desc);
    /* The affinity mask, so `start /affinity F` or taskset emulating a 4-thread CPU shows 4. */
    long hw=0;
#ifdef _WIN32
    DWORD_PTR process_mask=0, system_mask=0;
    if (GetProcessAffinityMask(GetCurrentProcess(),&process_mask,&system_mask)) hw=__builtin_popcountll(process_mask);
#else
    cpu_set_t set; CPU_ZERO(&set);
    if (!sched_getaffinity(0,sizeof(set),&set)) hw=CPU_COUNT(&set);
#endif
    printf("Runtime: CPU time by thread: session %.0f s, %zu live threads, %.0f s CPU (%.0f%% of %ld hardware threads)\n",
           wall,n,total/1000.0,wall>0 && hw>0 ? total/10.0/wall/(double)hw : 0.0,hw);
    for (size_t i=0;i<n && i<CPU_REPORT_SHOWN;++i)
        printf("Runtime:   %-24s %9.0f ms (%5.1f%% of one thread)\n",list[i].name,list[i].ms,wall>0 ? list[i].ms/10.0/wall : 0.0);
    printf("Runtime: yields guest=%llu, zero sleeps=%llu\n",
           (unsigned long long)__atomic_load_n(&guest_yields,__ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&guest_zero_sleeps,__ATOMIC_RELAXED));
}
void runtime_thread_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: guest threads created=%zu, exited=%zu, joined=%zu\n",created,exited,joined_count);
    pthread_mutex_unlock(&lock);
    cpu_report();
}

