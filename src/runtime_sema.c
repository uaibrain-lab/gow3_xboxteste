/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#ifdef GOW3_EMBEDDED_HOST
#include <windows.h>
#ifdef GOW3_SEMA_TEST_CLOSE_EVENT
/* Only the standalone fixture supplies this seam, never the embedded DLL. */
extern BOOL gow3_sema_test_close_event(HANDLE event);
#define SEMA_CLOSE_EVENT(event) gow3_sema_test_close_event(event)
#else
#define SEMA_CLOSE_EVENT(event) CloseHandle(event)
#endif
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
typedef struct Waiter {
    int32_t need, result;
    int done;
#ifdef GOW3_EMBEDDED_HOST
    HANDLE event;
#else
    pthread_cond_t event;
#endif
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    char name[32];
    Waiter *first;
    struct Sema *next;
} Sema;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static Sema *registry;
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;
#ifdef GOW3_UWP
static size_t active_waiters; /* includes waits on semaphores already deleted */
static int sema_stop_requested;
static int sema_release_completed;
#ifdef GOW3_EMBEDDED_HOST
static int sema_cleanup_failed;
#endif
#endif
static Sema *find(uint32_t id) {
    for (Sema *s=registry;s;s=s->next) if (s->id==id) return s;
    return NULL;
}
#ifndef GOW3_EMBEDDED_HOST
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
#endif
/* The list and done/result, not the notification, own waiter completion.
 * Embedded waits periodically recheck this state even if SetEvent fails. */
static void notify_waiter(Waiter *w) {
#ifdef GOW3_EMBEDDED_HOST
    if(!SetEvent(w->event))
        fprintf(stderr,"Runtime: semaphore notification failed (%lu)\n",(unsigned long)GetLastError());
#else
    host_check(pthread_cond_signal(&w->event));
#endif
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
#ifdef GOW3_EMBEDDED_HOST
/* Win32 event waits do not need a realtime pthread condition deadline.
 * Use monotonic time, and return an error rather than exit the launcher. */
static int now_ns_checked(uint64_t *out) {
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    *out=(uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
    return 1;
}
#else
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
#endif
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) {
#ifdef GOW3_EMBEDDED_HOST
        return ERR(45); /* EOPNOTSUPP: no fake semaphore options */
#else
        fputs("STOP: semaphore options are not implemented\n",stderr); exit(21);
#endif
    }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    pthread_mutex_lock(&lock);
#ifdef GOW3_UWP
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_guest_stop_requested()) { pthread_mutex_unlock(&lock); free(s); return ERR(85); }
    /* A failed native event close poisons reuse. Do not admit more objects
     * into this session, even before the coordinator publishes stop. */
    if (sema_cleanup_failed) { pthread_mutex_unlock(&lock); free(s); return ERR(5); }
#endif
    if (sema_stop_requested) { pthread_mutex_unlock(&lock); free(s); return ERR(85); }
#endif
    if (next_id==UINT32_MAX) { pthread_mutex_unlock(&lock); free(s); return ERR(28); }
    s->id=next_id++; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    snprintf(s->name,sizeof(s->name),"%s",name);
    s->next=registry; registry=s; *out=s->id; ++created;
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block,uintptr_t caller) {
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
#ifdef GOW3_UWP
#ifdef GOW3_EMBEDDED_HOST
    else if (runtime_guest_stop_requested()) result=ERR(85);
    else if (sema_cleanup_failed) result=ERR(5);
#endif
    else if (sema_stop_requested) result=ERR(85);
#endif
    else if (s->count>=need) { s->count-=need; ++acquired; }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); ++timed_out; }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        if (getenv("SPARTAN_TRACE_SEMA")) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count); /* deadlock diagnosis */
        Waiter w={.need=need};
#ifdef GOW3_EMBEDDED_HOST
        uint64_t deadline=0;
        if(timeout && !now_ns_checked(&deadline)) {
            pthread_mutex_unlock(&lock);
            return ERR(5);
        }
        if(timeout) deadline+=(uint64_t)*timeout*1000;
        w.event=CreateEventW(NULL,FALSE,FALSE,NULL);
        if(!w.event) {
            pthread_mutex_unlock(&lock);
            return ERR(12);
        }
#else
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
#endif
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
#ifdef GOW3_UWP
        ++active_waiters;
#endif
#ifndef GOW3_EMBEDDED_HOST
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
#endif
        runtime_wait_begin(timeout ? "semaphore (timed)" : "semaphore",s->name,(const void *)(uintptr_t)s->id,NULL,caller);
        while (!w.done) {
#ifdef GOW3_EMBEDDED_HOST
            int32_t failure=0;
            DWORD slice=20;
            if(sema_stop_requested || runtime_guest_stop_requested()) failure=ERR(85);
            else if(timeout) {
                uint64_t now;
                if(!now_ns_checked(&now)) failure=ERR(5);
                else if(now>=deadline) failure=ERR(60);
                else {
                    uint64_t ms=(deadline-now+999999)/1000000;
                    if(ms<slice) slice=(DWORD)ms;
                }
            }
            if(!failure) {
                pthread_mutex_unlock(&lock);
                DWORD status=WaitForSingleObject(w.event,slice);
                pthread_mutex_lock(&lock);
                if(w.done) break;
                if(status==WAIT_OBJECT_0 || status==WAIT_TIMEOUT) continue;
                failure=ERR(5);
            }
            // Remove our own still-pending record under the registry lock.
            // No other thread can signal or access it after unlinking.
            Waiter **p=&s->first;
            while(*p && *p!=&w) p=&(*p)->next;
            if(*p==&w) *p=w.next;
            w.result=failure; w.done=1;
            if(failure==ERR(60)) ++timed_out;
#else
            int e=timeout ? pthread_cond_timedwait(&w.event,&lock,&end) : pthread_cond_wait(&w.event,&lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1; ++timed_out;
            } else if (e!=ETIMEDOUT) host_check(e);
#endif
        }
        runtime_wait_end();
        result=w.result;
        if (!result) ++acquired;
        if (timeout) {
#ifdef GOW3_EMBEDDED_HOST
            uint64_t now;
            *timeout=result || !now_ns_checked(&now) || now>=deadline ? 0 : (uint32_t)((deadline-now)/1000);
#else
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
#endif
        }
#ifdef GOW3_EMBEDDED_HOST
        if(!SEMA_CLOSE_EVENT(w.event)) {
            sema_cleanup_failed=1;
            fprintf(stderr,"Runtime: semaphore event close failed (%lu)\n",(unsigned long)GetLastError());
        }
#else
        host_check(pthread_cond_destroy(&w.event));
#endif
        if (!--s->active && s->deleted) free(s);
#ifdef GOW3_UWP
        --active_waiters;
#endif
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int32_t finish_guest_wait(int32_t result) {
#ifdef GOW3_EMBEDDED_HOST
    // Only after wait_count has unlinked its waiter, closed its native
    // event and released the registry lock. Do not jump across a live wait.
    if(result && runtime_guest_stop_requested()) runtime_guest_stop_poll_safe();
#endif
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) { return finish_guest_wait(wait_count(id,need,timeout,1,(uintptr_t)__builtin_return_address(0))); }
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return finish_guest_wait(wait_count(id,need,NULL,0,0)); }
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; ++signaled;
#ifdef GOW3_EMBEDDED_HOST
        /* The terminal guest flag can be published before the coordinator
         * acquires this registry lock. Cleanup may still signal, but it must
         * not grant tokens to a pending waiter after observing that flag. */
        if(sema_stop_requested || runtime_guest_stop_requested()) {
            while(s->first) {
                Waiter *w=s->first;
                s->first=w->next;
                w->result=ERR(85);
                w->done=1;
                notify_waiter(w);
            }
            pthread_mutex_unlock(&lock);
            return 0;
        }
#endif
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1;
            notify_waiter(w);
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; w->done=1; ++count;
        notify_waiter(w);
    }
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    pthread_mutex_lock(&lock);
    Sema *s=find(id);
    int32_t result=0;
    if (!s) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    pthread_mutex_lock(&lock);
    Sema **p=&registry;
    while (*p && (*p)->id!=id) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&lock); return ERR(3); }
    Sema *s=*p; *p=s->next; s->deleted=1; ++deleted;
    wake_all(s,ERR(13));
    if (!s->active) free(s);
    pthread_mutex_unlock(&lock);
    return 0;
}
#ifdef GOW3_UWP
/* Cooperative cancellation, using the same guest ECANCELED result (85)
 * as sceKernelCancelSema. No tokens are invented and no native thread is
 * forcibly stopped. Existing signal/delete/cancel remain usable so guest
 * cleanup can finish. This alone does NOT prove that the guest has stopped. */
int runtime_sema_request_stop(void) {
    pthread_mutex_lock(&lock);
    sema_stop_requested=1;
    int ok=1;
    for (Sema *s=registry;s;s=s->next) {
        Waiter **link=&s->first;
        while (*link) {
            Waiter *w=*link;
            /* With lock held, a successfully signaled waiter cannot observe
             * its result until after done and the list are updated. */
#ifdef GOW3_EMBEDDED_HOST
            // Even a failed notification cannot strand the waiter: its
            // bounded native wait rechecks done and the stop flag.
            notify_waiter(w);
#else
            if (pthread_cond_signal(&w->event)) {
                ok=0;
                link=&w->next;
                continue;
            }
#endif
            *link=w->next;
            w->result=ERR(85);
            w->done=1;
        }
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

/* Caller must prove every guest and HLE producer has exited. In particular,
 * active_waiters also tracks deleted objects until their final waiter returns. */
int runtime_sema_release_quiescent(void) {
    pthread_mutex_lock(&lock);
#ifdef GOW3_EMBEDDED_HOST
    if(sema_cleanup_failed) { pthread_mutex_unlock(&lock); return 0; }
#endif
    if (!sema_stop_requested || active_waiters) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    for (Sema *s=registry;s;s=s->next) {
        if (s->active || s->first) { pthread_mutex_unlock(&lock); return 0; }
    }
    while (registry) {
        Sema *s=registry;
        registry=s->next;
        free(s);
        ++deleted;
    }
    sema_release_completed=1;
    pthread_mutex_unlock(&lock);
    return 1;
}

/* Reopen only after full session teardown, never from a live guest. Keep
 * monotonically increasing IDs to avoid aliasing stale semaphore handles. */
int runtime_sema_reset_quiescent(void) {
    pthread_mutex_lock(&lock);
    int ok=sema_stop_requested && sema_release_completed && !registry && !active_waiters;
#ifdef GOW3_EMBEDDED_HOST
    ok=ok && !sema_cleanup_failed;
#endif
    if (ok) {
        sema_stop_requested=0;
        sema_release_completed=0;
        created=deleted=acquired=signaled=timed_out=0;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
#endif
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    pthread_mutex_lock(&lock);
    Sema *s=find(id); unsigned n=0;
    if (s) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&lock);
    return n;
}
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#libkernel")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#libkernel")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#libkernel")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#libkernel")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#libkernel")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#libkernel")) return (uintptr_t)sem_delete;
    return 0;
}
void runtime_sema_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created,deleted,acquired,signaled,timed_out);
    pthread_mutex_unlock(&lock);
}

