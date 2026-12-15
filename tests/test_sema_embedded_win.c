/* Exercise the actual embedded semaphore implementation without a game,
 * renderer or UWP package. Run this on the Windows engineering runner. */
#include "runtime.h"
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

static volatile LONG stopping;
#ifdef GOW3_SEMA_TEST_CLOSE_EVENT
static volatile LONG fail_next_event_close;
static HANDLE failed_event;
BOOL gow3_sema_test_close_event(HANDLE event) {
    if(InterlockedExchange(&fail_next_event_close,0)) {
        failed_event=event; /* Keep the actual event open until checks finish. */
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return CloseHandle(event);
}
#endif
/* Model a waiter which has not observed the newly published flag yet.
 * The signalling thread must nevertheless cancel it, not grant a token. */
static DWORD stop_observer;
int runtime_guest_stop_requested(void) {
    return InterlockedCompareExchange(&stopping,0,0)!=0 &&
           (!stop_observer || GetCurrentThreadId()==stop_observer);
}
void runtime_wait_begin(const char *kind,const char *object,const void *address,
                        const void *holder,uintptr_t caller) {
    (void)kind; (void)object; (void)address; (void)holder; (void)caller;
}
void runtime_wait_end(void) {}
/* This fixture has no guest execution boundary. Verify ordinary cancellation. */
void runtime_guest_stop_poll_safe(void) {}

typedef int32_t (ABI *Create)(uint32_t *,const char *,uint32_t,int32_t,int32_t,const void *);
typedef int32_t (ABI *Wait)(uint32_t,int32_t,uint32_t *);
typedef int32_t (ABI *Count)(uint32_t,int32_t);
typedef int32_t (ABI *Delete)(uint32_t);
static Create create;
static Wait wait_sema;
static Count signal_sema,poll_sema;
static Delete delete_sema;
typedef struct {uint32_t id; int32_t result; uint32_t timeout; int timed;} Job;
static DWORD WINAPI waiter(void *arg) {
    Job *j=arg;
    j->result=wait_sema(j->id,1,j->timed?&j->timeout:NULL);
    return 0;
}
#define CHECK(expr) do { if(!(expr)) { fprintf(stderr,"sema regression: line %d\n",__LINE__); return 1; } } while(0)
static int enrolled(uint32_t id) {
    for(unsigned i=0;i<2000;++i) {
        if(runtime_sema_waiters(id)==1) return 1;
        Sleep(1);
    }
    return 0;
}
static int joined(HANDLE t) {
    if(WaitForSingleObject(t,3000)!=WAIT_OBJECT_0) return 0;
    return CloseHandle(t)!=0;
}
int main(void) {
    create=(Create)runtime_sema_resolve("188x57JYp0g#libkernel");
    wait_sema=(Wait)runtime_sema_resolve("Zxa0VhQVTsk#libkernel");
    signal_sema=(Count)runtime_sema_resolve("4czppHBiriw#libkernel");
    poll_sema=(Count)runtime_sema_resolve("12wOHk8ywb0#libkernel");
    delete_sema=(Delete)runtime_sema_resolve("R1Jvn8bSCW8#libkernel");
    CHECK(create && wait_sema && signal_sema && poll_sema && delete_sema);
    /* Even an empty session must complete release before rearm. */
    CHECK(runtime_sema_request_stop());
    CHECK(!runtime_sema_reset_quiescent());
    CHECK(runtime_sema_release_quiescent());
    CHECK(runtime_sema_reset_quiescent());
    for(int cycle=0;cycle<8;++cycle) {
        uint32_t id=0;
        CHECK(create(&id,"embedded",1,0,2,NULL)==0);
        Job j={id,99,5000000,1};
        HANDLE t=CreateThread(NULL,0,waiter,&j,0,NULL);
        CHECK(t && enrolled(id));
        CHECK(signal_sema(id,1)==0 && joined(t) && j.result==0);
        CHECK(j.timeout<=5000000 && runtime_sema_waiters(id)==0);
        CHECK((uint32_t)poll_sema(id,1)==0x80020010u);
        uint32_t timeout=1000;
        CHECK((uint32_t)wait_sema(id,1,&timeout)==0x8002003cu && timeout==0);
        j=(Job){id,99,0,0};
        t=CreateThread(NULL,0,waiter,&j,0,NULL);
        CHECK(t && enrolled(id));
        CHECK(delete_sema(id)==0 && joined(t));
        CHECK((uint32_t)j.result==0x8002000du);
        CHECK(create(&id,"stop",1,0,2,NULL)==0);
        j=(Job){id,99,0,0};
        t=CreateThread(NULL,0,waiter,&j,0,NULL);
        CHECK(t && enrolled(id));
        /* No wake notification: even a bare terminal flag must release the
         * native wait in a bounded time. Then exercise ordered rearm. */
        InterlockedExchange(&stopping,1);
        CHECK(joined(t) && (uint32_t)j.result==0x80020055u);
        /* A bare guest flag is not the module's terminal seal. */
        CHECK(!runtime_sema_release_quiescent());
        CHECK(!runtime_sema_reset_quiescent());
        uint32_t rejected=0;
        CHECK((uint32_t)create(&rejected,"blocked",1,0,2,NULL)==0x80020055u);
        CHECK(rejected==0);
        CHECK(runtime_sema_request_stop());
        /* Even after all waiters leave, reset must not skip release. */
        CHECK(!runtime_sema_reset_quiescent());
        CHECK(runtime_sema_release_quiescent());
        CHECK(runtime_sema_reset_quiescent());
        InterlockedExchange(&stopping,0);
        uint32_t fresh=0;
        CHECK(create(&fresh,"second boot",1,1,2,NULL)==0);
        CHECK(fresh>id);
        CHECK((uint32_t)poll_sema(id,1)==0x80020003u);
        CHECK(poll_sema(fresh,1)==0);
        CHECK(delete_sema(fresh)==0);
    }
    /* Deterministic publication race: only the signalling thread sees the
     * terminal flag until the waiter joins. No coordinator stop yet. */
    uint32_t race=0;
    CHECK(create(&race,"terminal signal",1,0,2,NULL)==0);
    stop_observer=GetCurrentThreadId();
    Job pending={race,99,0,0};
    HANDLE worker=CreateThread(NULL,0,waiter,&pending,0,NULL);
    CHECK(worker && enrolled(race));
    InterlockedExchange(&stopping,1);
    CHECK(signal_sema(race,1)==0);
    CHECK(joined(worker) && (uint32_t)pending.result==0x80020055u);
    CHECK(!runtime_sema_release_quiescent());
    CHECK(runtime_sema_request_stop());
    CHECK(runtime_sema_release_quiescent());
    CHECK(runtime_sema_reset_quiescent());
    InterlockedExchange(&stopping,0);
    stop_observer=0;
#ifdef GOW3_SEMA_TEST_CLOSE_EVENT
    /* Last scenario: poison is intentionally irreversible in this process.
     * The injected failure applies to the module event, not the test thread. */
    uint32_t poison=0, denied=0;
    CHECK(create(&poison,"close failure",1,0,2,NULL)==0);
    Job closing={poison,99,0,0};
    worker=CreateThread(NULL,0,waiter,&closing,0,NULL);
    CHECK(worker && enrolled(poison));
    InterlockedExchange(&fail_next_event_close,1);
    CHECK(signal_sema(poison,1)==0 && joined(worker));
    CHECK(closing.result==0 && failed_event!=NULL);
    CHECK(runtime_sema_waiters(poison)==0);
    /* No further wait or create may claim success after a lost native close.
     * The completed token acquisition remains successful, not rolled back. */
    CHECK((uint32_t)create(&denied,"denied",1,0,1,NULL)==0x80020005u);
    CHECK(denied==0);
    CHECK((uint32_t)poll_sema(poison,1)==0x80020005u);
    CHECK(signal_sema(poison,1)==0 && delete_sema(poison)==0);
    CHECK(runtime_sema_request_stop());
    CHECK(!runtime_sema_release_quiescent());
    CHECK(!runtime_sema_reset_quiescent());
    /* Only the fixture knows the handle was deliberately kept open.
     * Production must never retry an ambiguously failed close blindly. */
    CHECK(CloseHandle(failed_event));
    CHECK(!runtime_sema_release_quiescent());
    CHECK(!runtime_sema_reset_quiescent());
#endif
    puts("PASS: embedded semaphore wake, timeout, delete, flag-only stop, rearm and close failure");
    return 0;
}
