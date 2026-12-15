/* Linux rwlocks behind PS4 pointer-to-handle ABI. The registry protects
   lifetime, static initialization and ownership; waiting happens outside it. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <limits.h>
#include <time.h>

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

typedef struct Holder {
    pthread_t thread;
    unsigned readers, writer, pending;
    struct Holder *next;
} Holder;
typedef struct Rwlock {
    pthread_rwlock_t native;
    char name[32];
    Holder *holders;
    unsigned inflight;
    struct Rwlock *next;
} Rwlock;
typedef struct { int64_t seconds, nanoseconds; } GuestTime;
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static Rwlock *registry;
static size_t created, reads, writes, unlocks;
static int32_t error(int e) {
    if (!e) return 0;
    unsigned code;
    switch(e) {
    case EPERM: code=1; break;
    case EDEADLK: code=11; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case ETIMEDOUT: code=60; break;
#ifdef GOW3_EMBEDDED_HOST
    case ECANCELED: code=85; break;
#endif
#ifdef GOW3_EMBEDDED_HOST
    default: fprintf(stderr,"Runtime: unmapped rwlock error %d\n",e); code=22; break;
#else
    default: fprintf(stderr,"STOP: unmapped rwlock error %d\n",e); exit(21);
#endif
    }
    return (int32_t)(UINT32_C(0x80020000)|code);
}
/* All helpers ending in _locked require registry_lock. */
static Rwlock *find_locked(Rwlock *handle) {
    for (Rwlock *r=registry; r; r=r->next) if (r==handle) return r;
    return NULL;
}
static int create_locked(Rwlock **out) {
    Rwlock *r=calloc(1,sizeof(*r));
    if (!r) return ENOMEM;
    int e=pthread_rwlock_init(&r->native,NULL);
    if (e) { free(r); return e; }
    r->next=registry; registry=r; *out=r; ++created; return 0;
}
static ABI int32_t rw_init(Rwlock **out, void *const *attr, const char *name) {
    if (!out || (attr && !*attr)) return error(EINVAL);
    if (attr) {
        fputs("Runtime: non-default PS4 rwlock attributes are not implemented\n",stderr);
#ifdef GOW3_EMBEDDED_HOST
        return error(EINVAL);
#else
        exit(21);
#endif
    }
    pthread_mutex_lock(&registry_lock);
    /* POSIX allows uninitialized storage, so never read *out during init. */
    int e=create_locked(out);
    if (!e && name) snprintf((*out)->name,sizeof((*out)->name),"%s",name);
    pthread_mutex_unlock(&registry_lock); return error(e);
}
static void prune_locked(Rwlock *r, Holder *h) {
    if (h->readers || h->writer || h->pending) return;
    Holder **link=&r->holders;
    while (*link!=h) link=&(*link)->next;
    *link=h->next; free(h);
}
enum Operation { READ, WRITE, TRY_READ, TRY_WRITE, TIMED_READ, TIMED_WRITE };
static int32_t acquire(Rwlock **handle, enum Operation op, const GuestTime *time, uintptr_t caller) {
    if (!handle) return error(EINVAL);
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested()) { runtime_guest_stop_poll_safe(); return error(ECANCELED); }
#endif
    int writer=op==WRITE || op==TRY_WRITE || op==TIMED_WRITE;
    int attempt=op==TRY_READ || op==TRY_WRITE;
    int timed=op==TIMED_READ || op==TIMED_WRITE;
    pthread_mutex_lock(&registry_lock);
    int e=0;
    if (!*handle) e=create_locked(handle);
    Rwlock *r=e ? NULL : find_locked(*handle);
    if (!r) { pthread_mutex_unlock(&registry_lock); return error(e ? e : EINVAL); }
    Holder *h=r->holders;
    while (h && !pthread_equal(h->thread,pthread_self())) h=h->next;
    if (h && (h->writer || (writer && h->readers))) {
        pthread_mutex_unlock(&registry_lock); return error(attempt ? EBUSY : EDEADLK);
    }
    if (h && h->readers==UINT_MAX) { pthread_mutex_unlock(&registry_lock); return error(EAGAIN); }
    if (!h) {
        h=calloc(1,sizeof(*h));
        if (!h) { pthread_mutex_unlock(&registry_lock); return error(ENOMEM); }
        h->thread=pthread_self(); h->next=r->holders; r->holders=h;
    }
    ++r->inflight; ++h->pending;
    pthread_mutex_unlock(&registry_lock);
    /* Timed operations first try the lock, matching POSIX timeout validation. */
    /* Every operation tries first; a wait that blocks is noted for the thread report. */
    e=writer ? pthread_rwlock_trywrlock(&r->native) : pthread_rwlock_tryrdlock(&r->native);
    if (!attempt && !timed && e==EBUSY) {
        runtime_wait_begin(writer ? "rwlock (write)" : "rwlock (read)",r->name,r,NULL,caller);
#ifdef GOW3_EMBEDDED_HOST
        do {
            struct timespec slice;
            int more=stop_slice(&slice,NULL);
            if(more!=1) { e=more; break; }
            e=writer ? pthread_rwlock_timedwrlock(&r->native,&slice) : pthread_rwlock_timedrdlock(&r->native,&slice);
        } while(e==ETIMEDOUT);
#else
        e=writer ? pthread_rwlock_wrlock(&r->native) : pthread_rwlock_rdlock(&r->native);
#endif
        runtime_wait_end();
    }
    if (timed && e==EBUSY) {
        if (!time || time->nanoseconds<0 || time->nanoseconds>=1000000000) e=EINVAL;
        else {
            struct timespec deadline={.tv_sec=(time_t)time->seconds,.tv_nsec=(long)time->nanoseconds};
            runtime_wait_begin(writer ? "rwlock (timed write)" : "rwlock (timed read)",r->name,r,NULL,caller);
#ifdef GOW3_EMBEDDED_HOST
            for (;;) {
                struct timespec slice;
                int more=stop_slice(&slice,&deadline);
                if(more!=0 && more!=1) { e=more; break; }
                e=writer ? pthread_rwlock_timedwrlock(&r->native,&slice) : pthread_rwlock_timedrdlock(&r->native,&slice);
                if(e!=ETIMEDOUT || !more) break;
            }
#else
            e=writer ? pthread_rwlock_timedwrlock(&r->native,&deadline) : pthread_rwlock_timedrdlock(&r->native,&deadline);
#endif
            runtime_wait_end();
        }
    }
    pthread_mutex_lock(&registry_lock);
    --r->inflight; --h->pending;
    if (!e) {
        if (writer) { h->writer=1; ++writes; }
        else { ++h->readers; ++reads; }
    }
    prune_locked(r,h);
    pthread_mutex_unlock(&registry_lock);
#ifdef GOW3_EMBEDDED_HOST
    if (e==ECANCELED) runtime_guest_stop_poll_safe(); /* as runtime_mutex.c */
#endif
    return error(e);
}
static ABI int32_t rw_read(Rwlock **r) { return acquire(r,READ,NULL,(uintptr_t)__builtin_return_address(0)); }
static ABI int32_t rw_write(Rwlock **r) { return acquire(r,WRITE,NULL,(uintptr_t)__builtin_return_address(0)); }
static ABI int32_t rw_tryread(Rwlock **r) { return acquire(r,TRY_READ,NULL,0); }
static ABI int32_t rw_trywrite(Rwlock **r) { return acquire(r,TRY_WRITE,NULL,0); }
static ABI int32_t rw_timedread(Rwlock **r,const GuestTime *t) { return acquire(r,TIMED_READ,t,(uintptr_t)__builtin_return_address(0)); }
static ABI int32_t rw_timedwrite(Rwlock **r,const GuestTime *t) { return acquire(r,TIMED_WRITE,t,(uintptr_t)__builtin_return_address(0)); }
static ABI int32_t rw_unlock(Rwlock **handle) {
    if (!handle) return error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Rwlock *r=find_locked(*handle);
    if (!r) { pthread_mutex_unlock(&registry_lock); return error(EINVAL); }
    Holder *h=r->holders;
    while (h && !pthread_equal(h->thread,pthread_self())) h=h->next;
    if (!h || (!h->readers && !h->writer)) { pthread_mutex_unlock(&registry_lock); return error(EPERM); }
    int e=pthread_rwlock_unlock(&r->native);
    if (!e) { if (h->writer) h->writer=0; else --h->readers; ++unlocks; }
    prune_locked(r,h);
    pthread_mutex_unlock(&registry_lock); return error(e);
}
static ABI int32_t rw_destroy(Rwlock **handle) {
    if (!handle) return error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    if (!*handle) { pthread_mutex_unlock(&registry_lock); return 0; }
    Rwlock *r=find_locked(*handle);
    if (!r) { pthread_mutex_unlock(&registry_lock); return error(EINVAL); }
    if (r->inflight || r->holders) { pthread_mutex_unlock(&registry_lock); return error(EBUSY); }
    int e=pthread_rwlock_destroy(&r->native);
    if (!e) {
        Rwlock **link=&registry;
        while (*link!=r) link=&(*link)->next;
        *link=r->next; free(r); *handle=(Rwlock *)(uintptr_t)1;
    }
    pthread_mutex_unlock(&registry_lock); return error(e);
}
#ifdef GOW3_EMBEDDED_HOST
/* Release only holdings of the calling native thread, after its guest
 * frames have left. Existing per-thread Holder records cover recursive reads
 * without a second fixed-capacity tracking structure. */
int runtime_rwlock_has_held_current(void) {
    int found=0;
    pthread_mutex_lock(&registry_lock);
    for(Rwlock *r=registry;r && !found;r=r->next)
        for(Holder *h=r->holders;h;h=h->next)
            if(pthread_equal(h->thread,pthread_self()) && (h->pending || h->writer || h->readers)) { found=1; break; }
    pthread_mutex_unlock(&registry_lock);
    return found;
}
int runtime_rwlock_release_held_current(void) {
    int ok=1;
    pthread_mutex_lock(&registry_lock);
    for (Rwlock *r=registry;r;r=r->next) {
        Holder *h=r->holders;
        while (h && !pthread_equal(h->thread,pthread_self())) h=h->next;
        if (!h) continue;
        if (h->pending) { ok=0; continue; }
        while (h->writer || h->readers) {
            if (pthread_rwlock_unlock(&r->native)) { ok=0; break; }
            if (h->writer) h->writer=0; else --h->readers;
            ++unlocks;
        }
        prune_locked(r,h);
    }
    pthread_mutex_unlock(&registry_lock);
    return ok;
}
/* Reconcile the isolated rwlock teardown with the shared stop flag. */
int runtime_rwlock_release_quiescent(void) {
    pthread_mutex_lock(&registry_lock);
    if(!runtime_guest_stop_requested()) { pthread_mutex_unlock(&registry_lock); return 0; }
    for(Rwlock *r=registry;r;r=r->next)
        if(r->inflight || r->holders) { pthread_mutex_unlock(&registry_lock); return 0; }
    while(registry) {
        Rwlock *r=registry;
        if(pthread_rwlock_destroy(&r->native)) { pthread_mutex_unlock(&registry_lock); return 0; }
        registry=r->next;
        free(r);
    }
    created=reads=writes=unlocks=0;
    pthread_mutex_unlock(&registry_lock);
    return 1;
}
#endif
uintptr_t runtime_rwlock_resolve(const char *name) {
    if (!strcmp(name,"6ULAa0fq4jA#libkernel")) return (uintptr_t)rw_init;
    if (!strcmp(name,"BB+kb08Tl9A#libkernel")) return (uintptr_t)rw_destroy;
    if (!strcmp(name,"Ox9i0c7L5w0#libkernel")) return (uintptr_t)rw_read;
    if (!strcmp(name,"mqdNorrB+gI#libkernel")) return (uintptr_t)rw_write;
    if (!strcmp(name,"XD3mDeybCnk#libkernel")) return (uintptr_t)rw_tryread;
    if (!strcmp(name,"bIHoZCTomsI#libkernel")) return (uintptr_t)rw_trywrite;
    if (!strcmp(name,"+L98PIbGttk#libkernel")) return (uintptr_t)rw_unlock;
    if (!strcmp(name,"iPtZRWICjrM#libkernel")) return (uintptr_t)rw_timedread;
    if (!strcmp(name,"adh--6nIqTk#libkernel")) return (uintptr_t)rw_timedwrite;
    return 0;
}
void runtime_rwlock_report(void) {
    pthread_mutex_lock(&registry_lock);
    printf("Runtime: rwlocks created=%zu, reads=%zu, writes=%zu, unlocks=%zu\n",created,reads,writes,unlocks);
    pthread_mutex_unlock(&registry_lock);
}

