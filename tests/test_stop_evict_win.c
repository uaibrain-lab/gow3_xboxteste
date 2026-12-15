/* Runs the production terminal-stop implementation against synthetic x86-64
 * guest loops on real threads. No game data, renderer or package needed. */
#include "stop_test_compat.h"
#include "runtime_stop.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL %s:%d: %s (session %d, error %lu)\n",__FILE__,__LINE__,#x,session,GetLastError()); fflush(stderr); ExitProcess(1); } } while(0)
static volatile LONG stopped;
static int session;
__thread sigjmp_buf *runtime_fault_recover;
int runtime_guest_stop_requested(void) { return InterlockedCompareExchange(&stopped,0,0)!=0; }
int runtime_request_guest_stop(void) { InterlockedExchange(&stopped,1); return 1; }

static void leave_if_stopped(void);
void runtime_guest_stop_poll_safe(void) { leave_if_stopped(); }
enum { SPIN, CROSS_PAGE, CALL_HOST, DIRTY_STATE, HOST_WAIT, NESTED, UNARMED, KINDS };
static unsigned char *code;
static volatile LONG64 host_calls;
static HANDLE release_host;
static ABI void guest_import(void) { InterlockedIncrement64(&host_calls); }
/* An import that ignores the stop flag until it is released, then returns to
 * a guest loop: the pass that finds it in host code must leave it alone. */
static ABI void guest_blocking_import(void) { WaitForSingleObject(release_host,INFINITE); }
static unsigned char *emit_call_loop(unsigned char *p,void *target,int once) {
    /* sub rsp,8; mov rax,imm64; call rax; jmp (back to the mov, or self) */
    const unsigned char head[]={0x48,0x83,0xec,0x08,0x48,0xb8};
    memcpy(p,head,6); memcpy(p+6,&target,8);
    p[14]=0xff; p[15]=0xd0; p[16]=0xeb; p[17]=once ? 0xfe : (unsigned char)-14;
    return p+18;
}
static void (ABI *loop[KINDS])(void);
static void build_code(void) {
    code=VirtualAlloc(NULL,16384,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(code);
    memset(code,0xcc,16384);
    code[0]=0xeb; code[1]=0xfe;
    code[4095]=0xeb; code[4096]=0xfe; /* the instruction spans two pages */
    runtime_stop_write_import_gate(code+1024,(void *)guest_import,(const int *)&stopped);
    emit_call_loop(code+256,code+1024,0); /* as the loader binds every import */
    /* std; fld1 x3; spin: direction flag and x87 stack must not leak */
    const unsigned char dirty[]={0xfd,0xd9,0xe8,0xd9,0xe8,0xd9,0xe8,0xeb,0xfe};
    memcpy(code+512,dirty,sizeof(dirty));
    emit_call_loop(code+768,(void *)guest_blocking_import,1);
    DWORD old;
    CHECK(VirtualProtect(code,16384,PAGE_EXECUTE_READ,&old));
    FlushInstructionCache(GetCurrentProcess(),code,16384);
    loop[SPIN]=(void (ABI *)(void))code;
    loop[CROSS_PAGE]=(void (ABI *)(void))(code+4095);
    loop[CALL_HOST]=(void (ABI *)(void))(code+256);
    loop[DIRTY_STATE]=(void (ABI *)(void))(code+512);
    loop[HOST_WAIT]=(void (ABI *)(void))(code+768);
    loop[NESTED]=loop[UNARMED]=(void (ABI *)(void))code;
}
typedef struct {
    int kind;
    HANDLE native;
    CRITICAL_SECTION host_lock;
    RuntimeStopThread record;
    unsigned long long entry[32];
    volatile LONG running,callback_left,entry_left,bad_state;
    Gow3GuestBoundary boundary;
} Worker;
static __thread unsigned long long *own_entry;
static void leave_if_stopped(void) { if(own_entry) spartanport_longjmp(own_entry,1); }
/* A host function that calls the guest while it owns a lock. */
static __attribute__((noinline)) void callback_owner(Worker *w) {
    EnterCriticalSection(&w->host_lock);
    Gow3GuestBoundary boundary={0};
    runtime_stop_set_callback(&boundary);
    if(!spartanport_setjmp(boundary.jump)) {
        if(w->kind==NESTED) boundary.armed=1;
        InterlockedExchange(&w->running,1);
        loop[w->kind]();
    }
    boundary.armed=0;
    runtime_stop_set_callback(NULL);
    LeaveCriticalSection(&w->host_lock);
    InterlockedExchange(&w->callback_left,1);
}
static DWORD WINAPI worker(void *argument) {
    Worker *w=argument;
    if(!runtime_stop_thread_enter(&w->record)) return 2;
    /* As the game's spinning job workers (runtime_thread.c). At normal priority
     * each new thread would first wait out the quanta of all spinning ones. */
    SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
    if(!spartanport_setjmp(w->entry)) {
        runtime_stop_set_entry(w->entry);
        own_entry=w->entry;
        if(w->kind>=NESTED) {
            callback_owner(w);
            loop[SPIN](); /* back in the outer guest code, stop already set */
        }
        InterlockedExchange(&w->running,1);
        loop[w->kind]();
    }
    runtime_stop_set_entry(NULL);
    unsigned short fpu; unsigned long long flags;
    __asm__ volatile("fnstsw %0":"=m"(fpu));
    __asm__ volatile("pushfq\n popq %0":"=r"(flags));
    if((flags&0x400) || (fpu&0x3800 && w->kind!=DIRTY_STATE)) w->bad_state=1;
    /* An x87 load faults silently into NaN if the stack were still full. */
    double one=0; for(int i=0;i<8;++i) __asm__ volatile("fld1\n");
    __asm__ volatile("fstpl %0\n fstp %%st(0)\n fstp %%st(0)\n fstp %%st(0)\n fstp %%st(0)\n"
                     "fstp %%st(0)\n fstp %%st(0)\n fstp %%st(0)\n":"=m"(one));
    if(one!=1.0) w->bad_state=1;
    InterlockedExchange(&w->entry_left,1);
    runtime_stop_thread_leave();
    return 0;
}
static void start(Worker *w,int kind) {
    memset(w,0,sizeof(*w));
    w->kind=kind;
    InitializeCriticalSection(&w->host_lock);
    w->native=CreateThread(NULL,0,worker,w,0,NULL);
    CHECK(w->native);
    while(!w->running) Sleep(0);
}
static void finish(Worker *w) {
    DWORD status=1;
    CHECK(WaitForSingleObject(w->native,5000)==WAIT_OBJECT_0);
    CHECK(GetExitCodeThread(w->native,&status) && status==0);
    CHECK(w->entry_left && !w->bad_state);
    /* The owner's own frame released its lock. */
    CHECK(TryEnterCriticalSection(&w->host_lock));
    LeaveCriticalSection(&w->host_lock);
    DeleteCriticalSection(&w->host_lock);
    CloseHandle(w->native);
}
static int request_until_done(ULONGLONG limit) {
    const ULONGLONG end=GetTickCount64()+limit;
    while(!runtime_stop_request_terminal()) if(GetTickCount64()>=end) return 0;
    return 1;
}
#ifndef THREADS
#define THREADS 48
#endif
#ifndef SESSIONS
#define SESSIONS 50
#endif
static Worker workers[THREADS];
static ULONGLONG slowest;
static void full_session(int nested) {
    CHECK(runtime_stop_register_exec(code,16384));
    CHECK(!runtime_stop_evict_guest(0)); /* never before the stop is published */
    for(int i=0;i<THREADS;++i) {
        static const int kinds[]={SPIN,CROSS_PAGE,CALL_HOST,DIRTY_STATE,NESTED};
        start(&workers[i],nested ? NESTED : kinds[i%5]);
    }
    const ULONGLONG began=GetTickCount64();
    CHECK(request_until_done(2000));
    for(int i=0;i<THREADS;++i) finish(&workers[i]);
    const ULONGLONG took=GetTickCount64()-began;
    if(took>slowest) slowest=took;
    CHECK(!runtime_stop_begin_mutation());
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    build_code();
    /* Every fifth session, all of them return from a callback to a spinning guest. */
    for(session=1;session<=SESSIONS;++session) full_session(session%5==0);
    printf("evict: %d sessions x %d threads, slowest stop %llu ms\n",session-1,THREADS,slowest);

    /* A thread blocked in host code is not touched, and leaves once it returns. */
    session=100;
    CHECK(runtime_stop_register_exec(code,16384));
    release_host=CreateEventW(NULL,TRUE,FALSE,NULL);
    start(&workers[0],HOST_WAIT);
    Sleep(50);
    CHECK(!runtime_stop_request_terminal() && runtime_guest_stop_requested());
    CHECK(WaitForSingleObject(workers[0].native,100)==WAIT_TIMEOUT);
    SetEvent(release_host);
    CHECK(request_until_done(5000));
    finish(&workers[0]);
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);
    puts("evict: host wait left alone, then evicted on return");

    /* An unfinished save defers the exit and leaves the game running. */
    session=101;
    CHECK(runtime_stop_register_exec(code,16384));
    start(&workers[0],SPIN);
    CHECK(runtime_stop_begin_mutation());
    CHECK(!runtime_stop_request_terminal() && !runtime_guest_stop_requested());
    CHECK(WaitForSingleObject(workers[0].native,50)==WAIT_TIMEOUT);
    CHECK(runtime_stop_begin_mutation()); runtime_stop_end_mutation(); /* still admitted */
    runtime_stop_end_mutation();
    CHECK(request_until_done(5000));
    finish(&workers[0]);
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);
    puts("evict: save deferral keeps the game running");

    /* The player's explicit discard stops with the lease still held. */
    session=102;
    CHECK(runtime_stop_register_exec(code,16384));
    start(&workers[0],SPIN);
    CHECK(runtime_stop_begin_mutation());
    CHECK(runtime_stop_request_discard() || request_until_done(5000));
    finish(&workers[0]);
    CHECK(!runtime_stop_begin_mutation());
    CHECK(!runtime_stop_reset_quiescent()); /* the lease owner has not ended it */
    runtime_stop_end_mutation();
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);

    /* A fault published the stop during a save: the exit must not deadlock. */
    session=103;
    CHECK(runtime_stop_register_exec(code,16384));
    start(&workers[0],SPIN);
    CHECK(runtime_stop_begin_mutation());
    InterlockedExchange(&stopped,1);
    CHECK(request_until_done(5000));
    finish(&workers[0]);
    runtime_stop_end_mutation();
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);
    puts("evict: explicit discard and crash during a save both exit");

    /* An unarmed callback is never bypassed to the outer entry. This thread
     * cannot leave, so it must be the last case. */
    session=104;
    CHECK(runtime_stop_register_exec(code,16384));
    start(&workers[0],UNARMED);
    CHECK(!runtime_stop_request_terminal() && !runtime_stop_request_terminal());
    CHECK(WaitForSingleObject(workers[0].native,50)==WAIT_TIMEOUT);
    CHECK(!workers[0].entry_left && !workers[0].callback_left);
    puts("evict: unarmed callback not bypassed");
    puts("PASS: terminal stop");
    fflush(stdout);
    ExitProcess(0);
}
