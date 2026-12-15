/* Guest mutex handles backed by host pthreads. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <stddef.h>
#include <limits.h>
typedef struct { int type; } GuestAttr;
/* Linked libc marks its heap mutex at guest offset 0x20. Guest fields must not
 * overlap the host pthread object, whose size and layout vary by platform. */
typedef struct GuestMutex {
    unsigned char guest_reserved[0x20];
    uint32_t libc_flags;
    pthread_mutex_t native;
    void *owner;   /* the guest thread holding it, for the thread report (runtime_wait_report) */
    char name[32];
#ifdef GOW3_EMBEDDED_HOST
    struct GuestMutex *next;
    unsigned leases;
#endif
} GuestMutex;
_Static_assert(offsetof(GuestMutex,libc_flags)==0x20,"Guest libc mutex flags offset");
static size_t created, locks, unlocks;
#ifdef GOW3_EMBEDDED_HOST
static pthread_mutex_t sync_registry_lock=PTHREAD_MUTEX_INITIALIZER;
static GuestMutex *mutex_registry;
/* One node per mutex held by this native thread. Reserve the record
 * BEFORE locking; allocation failure cannot create an untracked lease.
 * cond_wait retains this record while temporarily releasing native ownership. */
typedef struct HeldMutex {
    GuestMutex *mutex;
    unsigned depth;
    struct HeldMutex *next;
} HeldMutex;
static _Thread_local HeldMutex *held_mutexes;
static HeldMutex **held_link(GuestMutex *m) {
    HeldMutex **at=&held_mutexes;
    while (*at && (*at)->mutex!=m) at=&(*at)->next;
    return at;
}
static int held_prepare(GuestMutex *m) {
    HeldMutex **at=held_link(m);
    if (*at) return (*at)->depth==UINT_MAX ? EAGAIN : 0;
    HeldMutex *h=calloc(1,sizeof(*h));
    if (!h) return ENOMEM;
    h->mutex=m; h->next=held_mutexes; held_mutexes=h;
    return 0;
}
static void held_finish(GuestMutex *m,int acquired) {
    HeldMutex **at=held_link(m);
    HeldMutex *h=*at;
    if (acquired) {
        ++h->depth;
        __atomic_add_fetch(&m->leases,1,__ATOMIC_RELAXED);
        __atomic_store_n(&m->owner,runtime_thread_self(),__ATOMIC_RELEASE);
    } else if (!h->depth) {
        *at=h->next; free(h);
    }
}
/* Caller owns the native mutex. Publish owner/depth before the final unlock
 * so a new owner cannot have its metadata erased by this thread. Roll back
 * on native failure. The lease remains visible until unlock succeeds. */
static int held_unlock(GuestMutex *m) {
    HeldMutex **at=held_link(m);
    HeldMutex *h=*at;
    if (!h || !h->depth) return EPERM;
    if (h->depth==1) __atomic_store_n(&m->owner,NULL,__ATOMIC_RELEASE);
    int e=pthread_mutex_unlock(&m->native);
    if (e) {
        __atomic_store_n(&m->owner,runtime_thread_self(),__ATOMIC_RELEASE);
        return e;
    }
    __atomic_sub_fetch(&m->leases,1,__ATOMIC_RELEASE);
    if (!--h->depth) { *at=h->next; free(h); }
    return 0;
}
/* Only on the owning native thread after all its guest frames have returned.
 * A failed unlock is never converted into a successful drain. */
int runtime_mutex_has_held_current(void) { return held_mutexes!=NULL; }
int runtime_mutex_release_held_current(void) {
    int ok=1;
    HeldMutex **link=&held_mutexes;
    while(*link) {
        HeldMutex *h=*link;
        GuestMutex *m=h->mutex;
        // A failed lock remains tracked. Continue releasing independent
        // locks on this owner, without retrying a failed unlock forever.
        for(;;) {
            const unsigned depth=h->depth;
            if(!depth || held_unlock(m)) {
                ok=0;
                link=&h->next;
                break;
            }
            if(depth==1) break; // h was freed; link now points to next
        }
    }
    return ok;
}
static void register_mutex(GuestMutex *m) {
    pthread_mutex_lock(&sync_registry_lock);
    m->next=mutex_registry;
    mutex_registry=m;
    pthread_mutex_unlock(&sync_registry_lock);
}
static void unregister_mutex(GuestMutex *m) {
    pthread_mutex_lock(&sync_registry_lock);
    GuestMutex **at=&mutex_registry;
    while(*at && *at!=m) at=&(*at)->next;
    if(*at) *at=m->next;
    pthread_mutex_unlock(&sync_registry_lock);
}
#endif

#ifdef GOW3_EMBEDDED_HOST
/* Bounded native waits preserve pthread ownership and original absolute
 * deadlines. Cancellation returns through the normal guest API, not longjmp. */
static int stop_slice(struct timespec *slice,const struct timespec *end) {
    if(runtime_guest_stop_requested()) return ECANCELED;
    if(clock_gettime(CLOCK_REALTIME,slice)) return EINVAL;
    slice->tv_nsec+=20000000;
    if(slice->tv_nsec>=1000000000) { ++slice->tv_sec; slice->tv_nsec-=1000000000; }
    if(end && (end->tv_sec<slice->tv_sec ||
        (end->tv_sec==slice->tv_sec && end->tv_nsec<=slice->tv_nsec))) {
        *slice=*end;
        return 0;
    }
    return 1;
}
#endif

static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
#ifdef GOW3_EMBEDDED_HOST
    case ECANCELED: code=85; break;
#endif
#ifdef GOW3_EMBEDDED_HOST
    case ETIMEDOUT: code=60; break;
    default: fprintf(stderr,"Runtime: unmapped host pthread error %d\n",e); code=22; break;
#else
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
#endif
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = calloc(1,sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
    if (name) snprintf(mutex->name, sizeof(mutex->name), "%s", name);
#ifdef GOW3_EMBEDDED_HOST
    register_mutex(mutex);
#endif
    *out = mutex; ++created; return 0;
}
#ifdef GOW3_EMBEDDED_HOST
/* These imports are called by the guest only, and their bookkeeping is done:
 * leave the game here instead of handing it an error it never sees in play.
 * A loop that lives inside an import would otherwise rarely be caught with its
 * instruction pointer in guest code. Returns when no boundary is armed. */
static int canceled_wait(int e) { runtime_guest_stop_poll_safe(); return e; }
#endif
/* Waits that block are noted for the thread report; the owner is the thread that got the lock last. */
static int lock_noting(GuestMutex *m, const struct timespec *end, uintptr_t caller) {
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested()) return canceled_wait(ECANCELED);
    int prepare=held_prepare(m);
    if (prepare) return prepare;
#endif
    int e = pthread_mutex_trylock(&m->native);
    if (e == EBUSY) {
        runtime_wait_begin("mutex", m->name, m, __atomic_load_n(&m->owner,__ATOMIC_ACQUIRE), caller);
#ifdef GOW3_EMBEDDED_HOST
        for (;;) {
            struct timespec slice;
            int more=stop_slice(&slice,end);
            if(more!=0 && more!=1) { e=more; break; }
            e=pthread_mutex_timedlock(&m->native,&slice);
            if(e!=ETIMEDOUT || !more) break;
        }
#else
        e = end ? pthread_mutex_timedlock(&m->native, end) : pthread_mutex_lock(&m->native);
#endif
        runtime_wait_end();
    }
#ifdef GOW3_EMBEDDED_HOST
    held_finish(m,!e);
    if (e==ECANCELED) return canceled_wait(e);
#else
    if (!e) m->owner = runtime_thread_self();
#endif
    return e;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(lock_noting(*mutex, NULL, (uintptr_t)__builtin_return_address(0)));
    if (!e) ++locks;
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested()) return orbis_error(canceled_wait(ECANCELED));
#endif
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
#ifdef GOW3_EMBEDDED_HOST
    int prepare=held_prepare(*mutex);
    if (prepare) return orbis_error(prepare);
    int native=pthread_mutex_trylock(&(*mutex)->native);
    held_finish(*mutex,!native);
    e=orbis_error(native);
    if (!e) ++locks;
#else
    e = orbis_error(pthread_mutex_trylock(&(*mutex)->native));
    if (!e) { ++locks; (*mutex)->owner = runtime_thread_self(); }
#endif
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
#ifdef GOW3_EMBEDDED_HOST
    int32_t e=orbis_error(held_unlock(*mutex));
    if (!e) ++unlocks;
#else
    void *owner = (*mutex)->owner;
    (*mutex)->owner = NULL;
    int32_t e = orbis_error(pthread_mutex_unlock(&(*mutex)->native));
    if (e) (*mutex)->owner = owner;
    if (!e) ++unlocks;
#endif
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
#ifdef GOW3_EMBEDDED_HOST
    if (__atomic_load_n(&(*mutex)->leases,__ATOMIC_ACQUIRE)) return orbis_error(EBUSY);
#endif
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) {
#ifdef GOW3_EMBEDDED_HOST
        unregister_mutex(*mutex);
#endif
        free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2;
    }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(lock_noting(*mutex, &end, (uintptr_t)__builtin_return_address(0)));
    if (!e) ++locks;
    return e;
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
typedef struct GuestCond {
    pthread_cond_t native;
    char name[32];
#ifdef GOW3_EMBEDDED_HOST
    struct GuestCond *next;
    unsigned waiters;
#endif
} GuestCond;
#ifdef GOW3_EMBEDDED_HOST
static GuestCond *cond_registry;
static void register_cond(GuestCond *c) {
    pthread_mutex_lock(&sync_registry_lock);
    c->next=cond_registry;
    cond_registry=c;
    pthread_mutex_unlock(&sync_registry_lock);
}
static void unregister_cond(GuestCond *c) {
    pthread_mutex_lock(&sync_registry_lock);
    GuestCond **at=&cond_registry;
    while(*at && *at!=c) at=&(*at)->next;
    if(*at) *at=c->next;
    pthread_mutex_unlock(&sync_registry_lock);
}
#endif
static size_t conds, waits, wakeups;
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = calloc(1, sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
    if (name) snprintf(c->name, sizeof(c->name), "%s", name);
#ifdef GOW3_EMBEDDED_HOST
    register_cond(c);
#endif
    *out = c; ++conds; return 0;
}
/* The mutex is free while the thread waits; the report names the condition and that mutex. */
static int cond_wait_noting(GuestCond *c, GuestMutex *m, const struct timespec *end, uintptr_t caller) {
#ifdef GOW3_EMBEDDED_HOST
    // pthread_cond_wait requires exactly one acquisition; a recursive
    // depth > 1 cannot be reliably released/reacquired by the host.
    HeldMutex *h=*held_link(m);
    if (!h || h->depth!=1) return EPERM;
#endif
    char object[80];
    snprintf(object, sizeof(object), "%s%s%s", c->name, m->name[0] ? " with mutex " : "", m->name);
    runtime_wait_begin(end ? "condition (timed)" : "condition", object, c, NULL, caller);
    __atomic_store_n(&m->owner,NULL,__ATOMIC_RELEASE);
#ifdef GOW3_EMBEDDED_HOST
    /* Keep the mutex lease through cond_wait, which reacquires the native
     * mutex before returning, even when the stop request cancels the wait. */
    __atomic_add_fetch(&c->waiters,1,__ATOMIC_RELAXED);
    int e;
    for (;;) {
        struct timespec slice;
        int more=stop_slice(&slice,end);
        if(more!=0 && more!=1) { e=more; break; }
        e=pthread_cond_timedwait(&c->native,&m->native,&slice);
        if(e!=ETIMEDOUT || !more) break;
    }
#else
    const int e = end ? pthread_cond_timedwait(&c->native, &m->native, end) : pthread_cond_wait(&c->native, &m->native);
#endif
#ifdef GOW3_EMBEDDED_HOST
    __atomic_sub_fetch(&c->waiters,1,__ATOMIC_RELAXED);
#endif
    __atomic_store_n(&m->owner,runtime_thread_self(),__ATOMIC_RELEASE);
    runtime_wait_end();
#ifdef GOW3_EMBEDDED_HOST
    /* Leaves holding the mutex, as the wait contract says; the thread's owner
     * releases everything it still holds. */
    if (e==ECANCELED) return canceled_wait(e);
#endif
    return e;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    int e = pthread_cond_destroy(&(*cond)->native);
    if (!e) {
#ifdef GOW3_EMBEDDED_HOST
        unregister_cond(*cond);
#endif
        free(*cond); *cond = NULL;
    }
    return orbis_error(e);
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    ++waits;
    return orbis_error(cond_wait_noting(*cond, *mutex, NULL, (uintptr_t)__builtin_return_address(0)));
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end, uintptr_t caller) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    ++waits;
    return timed_error(cond_wait_noting(*cond, *mutex, end, caller));
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end, (uintptr_t)__builtin_return_address(0));
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    ++wakeups; return orbis_error(pthread_cond_signal(&(*cond)->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    ++wakeups; return orbis_error(pthread_cond_broadcast(&(*cond)->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end, (uintptr_t)__builtin_return_address(0));
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
static ABI int32_t condattr_init(void **attr) {
    if (!attr) return (int32_t)0x80020016; /* EINVAL */
    *attr=calloc(1,16);
    return *attr ? 0 : (int32_t)0x8002000C; /* ENOMEM */
}
static ABI int32_t condattr_destroy(void **attr) {
    if (!attr || !*attr) return (int32_t)0x80020016;
    free(*attr); *attr=NULL; return 0;
}
#ifdef GOW3_EMBEDDED_HOST
/* The coordinator proves all native and HLE callers have stopped before
 * invoking this. Never destroy a held mutex or a condition with waiters.
 * Keep a failed native object registered for an explicit retry. */
int runtime_mutex_release_quiescent(void) {
    if(!runtime_guest_stop_requested()) return 0;
    pthread_mutex_lock(&sync_registry_lock);
    for(GuestMutex *m=mutex_registry;m;m=m->next)
        if(__atomic_load_n(&m->leases,__ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&sync_registry_lock); return 0;
        }
    for(GuestCond *c=cond_registry;c;c=c->next)
        if(__atomic_load_n(&c->waiters,__ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&sync_registry_lock); return 0;
        }
    while(cond_registry) {
        GuestCond *c=cond_registry;
        if(pthread_cond_destroy(&c->native)) {
            pthread_mutex_unlock(&sync_registry_lock); return 0;
        }
        cond_registry=c->next;
        free(c);
    }
    while(mutex_registry) {
        GuestMutex *m=mutex_registry;
        if(pthread_mutex_destroy(&m->native)) {
            pthread_mutex_unlock(&sync_registry_lock); return 0;
        }
        mutex_registry=m->next;
        free(m);
    }
    created=locks=unlocks=conds=waits=wakeups=0;
    pthread_mutex_unlock(&sync_registry_lock);
    return 1;
}
#endif
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"m5-2bsNfv7s#libkernel")) return (uintptr_t)condattr_init;
    if (!strcmp(name,"waPcxYiR3WA#libkernel")) return (uintptr_t)condattr_destroy;
    if (!strcmp(name,"0TyVk4MSLt0#libkernel")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#libkernel")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#libkernel")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#libkernel")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#libkernel")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#libkernel")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#libkernel")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#libkernel")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#libkernel")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#libkernel")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#libkernel")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#libkernel")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#libkernel")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#libkernel")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#libkernel")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#libkernel")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#libkernel")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#libkernel")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#libkernel")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#libkernel")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#libkernel")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#libkernel")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#libkernel")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#libkernel")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#libkernel")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#libkernel")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#libkernel")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#libkernel")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#libkernel")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#libkernel")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, locks, unlocks);
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, waits, wakeups);
}

