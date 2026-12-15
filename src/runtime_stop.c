/* Terminal stop of native guest code inside a process that keeps running.
 *
 * Guest code is the game's own x86-64, so nothing compiles a poll into its
 * loops. Imports observe the stop flag, but a loop that never calls one (a
 * spinlock whose owner left, a job poll) would run forever. The coordinator
 * therefore pauses each guest thread for a few microseconds and looks at its
 * instruction pointer:
 *
 *   in guest code  No host frame exists above the thread's innermost boundary:
 *                  host code either called the guest through that boundary or
 *                  has already returned. No host lock, allocation or C++
 *                  object can be live there, so the thread is resumed in
 *                  spartanport_longjmp and returns normally to its own owner.
 *   in host code   Left alone. It finishes its import, whose waits observe
 *                  the stop flag, and is caught on its next return to guest.
 *
 * Nothing is terminated, no stack is unwound across host frames, and no page
 * protection changes, so a missed thread costs one more pass. While a thread
 * is paused the coordinator takes no lock and allocates nothing: the paused
 * thread may own the heap or loader lock. */
#ifdef GOW3_STOP_STANDALONE_TEST
#include "stop_test_compat.h"
#else
#include "runtime.h"
#endif
#include "runtime_stop.h"
#ifdef GOW3_EMBEDDED_HOST
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef CONTEXT_EXCEPTION_REQUEST
#define CONTEXT_EXCEPTION_REQUEST 0x40000000L
#endif
#ifndef CONTEXT_EXCEPTION_REPORTING
#define CONTEXT_EXCEPTION_REPORTING 0x80000000L
#endif
#ifndef CONTEXT_EXCEPTION_ACTIVE
#define CONTEXT_EXCEPTION_ACTIVE 0x8000000L
#endif

/* ---- save admission ---- */
static SRWLOCK mutation_lock=SRWLOCK_INIT;
static size_t mutation_leases;
static int mutation_sealed, mutation_accounting_failed;
int runtime_stop_begin_mutation(void) {
    AcquireSRWLockExclusive(&mutation_lock);
    int ok=!mutation_sealed && !mutation_accounting_failed && mutation_leases!=SIZE_MAX;
    if(ok) ++mutation_leases;
    ReleaseSRWLockExclusive(&mutation_lock);
    return ok;
}
void runtime_stop_end_mutation(void) {
    AcquireSRWLockExclusive(&mutation_lock);
    if(mutation_leases) --mutation_leases;
    else mutation_accounting_failed=1;
    ReleaseSRWLockExclusive(&mutation_lock);
}
/* With abandon, running mutations still finish (their threads are drained
 * before any release) but no new one starts, and a dirty stage stays private. */
static int seal_mutation_admission(int abandon) {
    AcquireSRWLockExclusive(&mutation_lock);
    int ok=abandon || (!mutation_leases && !mutation_accounting_failed);
    if(ok) mutation_sealed=1;
    ReleaseSRWLockExclusive(&mutation_lock);
    return ok;
}

/* ---- guest code ---- */
typedef struct { uintptr_t begin,end; } CodeRange;
static SRWLOCK code_lock=SRWLOCK_INIT;
static CodeRange ranges[256];
static size_t range_count;
int runtime_stop_register_exec(void *base,size_t size) {
    const uintptr_t begin=(uintptr_t)base;
    if(!size || size>UINTPTR_MAX-begin) return 0;
    AcquireSRWLockExclusive(&code_lock);
    int ok=range_count<sizeof(ranges)/sizeof(*ranges);
    if(ok) ranges[range_count++]=(CodeRange){begin,begin+size};
    ReleaseSRWLockExclusive(&code_lock);
    return ok;
}
static int guest_pc_locked(uintptr_t pc) {
    for(size_t i=0;i<range_count;++i) if(pc>=ranges[i].begin && pc<ranges[i].end) return 1;
    return 0;
}

/* ---- import gates ---- */
/* Arguments, the vararg count in AL and the target in R11 survive the call. */
void spartanport_import_stopped(void);
__asm__(".text\n.globl spartanport_import_stopped\nspartanport_import_stopped:\n"
        " pushq %rdi\n pushq %rsi\n pushq %rdx\n pushq %rcx\n pushq %r8\n pushq %r9\n"
        " pushq %rax\n pushq %r10\n pushq %r11\n subq $128,%rsp\n"
        " movaps %xmm0,(%rsp)\n movaps %xmm1,16(%rsp)\n movaps %xmm2,32(%rsp)\n movaps %xmm3,48(%rsp)\n"
        " movaps %xmm4,64(%rsp)\n movaps %xmm5,80(%rsp)\n movaps %xmm6,96(%rsp)\n movaps %xmm7,112(%rsp)\n"
        " cld\n callq spartanport_import_stop_poll\n"
        " movaps (%rsp),%xmm0\n movaps 16(%rsp),%xmm1\n movaps 32(%rsp),%xmm2\n movaps 48(%rsp),%xmm3\n"
        " movaps 64(%rsp),%xmm4\n movaps 80(%rsp),%xmm5\n movaps 96(%rsp),%xmm6\n movaps 112(%rsp),%xmm7\n"
        " addq $128,%rsp\n popq %r11\n popq %r10\n popq %rax\n"
        " popq %r9\n popq %r8\n popq %rcx\n popq %rdx\n popq %rsi\n popq %rdi\n jmpq *%r11\n");
__attribute__((used)) ABI void spartanport_import_stop_poll(void) { runtime_guest_stop_poll_safe(); }
void runtime_stop_write_import_gate(unsigned char gate[RUNTIME_STOP_GATE_SIZE],const void *target,const int *stop_flag) {
    static const unsigned char code[]={
        0x49,0xbb,0,0,0,0,0,0,0,0,       /*  0: movabs r11,stop_flag */
        0x41,0x83,0x3b,0x00,             /* 10: cmp dword [r11],0 */
        0x49,0xbb,0,0,0,0,0,0,0,0,       /* 14: movabs r11,target */
        0x75,0x03,                       /* 24: jne 29 */
        0x41,0xff,0xe3,                  /* 26: jmp r11 */
        0xff,0x25,0,0,0,0,0,0,0,0,0,0,0,0 /* 29: jmp [rip]; address */
    };
    void (*stopped)(void)=spartanport_import_stopped;
    memset(gate,0xcc,RUNTIME_STOP_GATE_SIZE);
    memcpy(gate,code,sizeof(code));
    memcpy(gate+2,&stop_flag,8); memcpy(gate+16,&target,8); memcpy(gate+35,&stopped,8);
}

/* ---- guest threads ---- */
static SRWLOCK thread_lock=SRWLOCK_INIT;
static RuntimeStopThread *stop_threads;
static __thread RuntimeStopThread *self;
int runtime_stop_thread_enter(RuntimeStopThread *record) {
    if(!record || self || record->registered) return 0;
    HANDLE native=NULL;
    if(!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),&native,0,FALSE,
                        DUPLICATE_SAME_ACCESS)) return 0;
    ULONG_PTR low=0,high=0;
    GetCurrentThreadStackLimits(&low,&high);
    record->native=native;
    record->stack_low=low; record->stack_high=high;
    record->callback=NULL; record->entry=NULL;
    record->priority_known=record->head_start=0;
    self=record;
    AcquireSRWLockExclusive(&thread_lock);
    record->registered=1;
    record->next=stop_threads; stop_threads=record;
    ReleaseSRWLockExclusive(&thread_lock);
    return 1;
}
void runtime_stop_thread_leave(void) {
    RuntimeStopThread *record=self;
    if(!record) return;
    record->callback=NULL; record->entry=NULL;
    AcquireSRWLockExclusive(&thread_lock);
    RuntimeStopThread **at=&stop_threads;
    while(*at && *at!=record) at=&(*at)->next;
    if(*at) *at=record->next;
    record->next=NULL; record->registered=0;
    ReleaseSRWLockExclusive(&thread_lock);
    CloseHandle(record->native);
    record->native=NULL;
    self=NULL;
}
void runtime_stop_set_entry(unsigned long long *jump) {
    if(self) __atomic_store_n(&self->entry,jump,__ATOMIC_RELEASE);
}
void runtime_stop_set_callback(Gow3GuestBoundary *boundary) {
    if(!self) return;
    __atomic_store_n(&self->callback,boundary,__ATOMIC_RELEASE);
    /* Out of the callback, but its owner may return to a spinning guest: with
     * the head start that would keep every other thread, the coordinator and
     * the host's window included, off this core. */
    if(__atomic_exchange_n(&self->head_start,0,__ATOMIC_ACQ_REL))
        SetThreadPriority(GetCurrentThread(),self->priority);
}

extern IMAGE_DOS_HEADER __ImageBase;
static int engine_code(uintptr_t pc) {
    const uintptr_t base=(uintptr_t)&__ImageBase;
    const IMAGE_NT_HEADERS *nt=(const IMAGE_NT_HEADERS *)(base+(uintptr_t)__ImageBase.e_lfanew);
    return pc>=base && pc-base<nt->OptionalHeader.SizeOfImage;
}
/* The caller proved that the context's RIP is in guest code. */
static int redirect_to_boundary(const RuntimeStopThread *t,CONTEXT *ctx) {
    Gow3GuestBoundary *callback=__atomic_load_n(&t->callback,__ATOMIC_ACQUIRE);
    unsigned long long *target;
    const uintptr_t rsp=(uintptr_t)ctx->Rsp;
    if(rsp<t->stack_low || rsp>=t->stack_high) return 0;
    if(callback) {
        /* Never bypass a callback whose owner has not armed it: that native
         * frame may hold resources an outer entry knows nothing about. */
        const uintptr_t at=(uintptr_t)callback;
        if(at<rsp || at>t->stack_high-sizeof(*callback) || !callback->armed) return 0;
        target=callback->jump;
    } else target=__atomic_load_n(&t->entry,__ATOMIC_ACQUIRE);
    if(!target) return 0;
    /* spartanport_setjmp: RSP after return at 8, return address at 9. */
    const uintptr_t saved=(uintptr_t)target[8];
    if(saved<rsp || saved>=t->stack_high || (saved&15) || !engine_code((uintptr_t)target[9])) return 0;
    ctx->Rcx=(DWORD64)(uintptr_t)target;
    ctx->Rdx=1;
    ctx->Rip=(DWORD64)(uintptr_t)spartanport_longjmp;
    /* Direction, trap and resume flags, and half-used x87 registers, must not
     * leak from the guest into host code. */
    ctx->EFlags&=~(DWORD)(0x400|0x100|0x10000);
    ctx->FltSave.TagWord=0;
    return 1;
}
int runtime_stop_prepare_boundary_redirect(void *exception_info) {
    EXCEPTION_POINTERS *info=exception_info;
    if(!info || !info->ContextRecord || !info->ExceptionRecord || !self ||
       (info->ExceptionRecord->ExceptionFlags&EXCEPTION_NONCONTINUABLE) ||
       runtime_fault_recover) return 0;
#ifndef GOW3_STOP_STANDALONE_TEST
    if(!runtime_memory_fault_boundary_safe()) return 0;
#endif
    return redirect_to_boundary(self,info->ContextRecord);
}

/* Registry and code locks are held by the caller, so the paused thread cannot
 * own either of them. */
static void evict_locked(RuntimeStopThread *t) {
    /* SuspendThread only asks: GetThreadContext waits until the thread has run
     * far enough to stop. One that is merely ready, behind others spinning at
     * its own or a higher priority, would make that wait take whole quanta
     * (up to 180 ms each), so it goes first. */
    if(!t->priority_known) {
        const int priority=GetThreadPriority(t->native);
        if(priority==THREAD_PRIORITY_ERROR_RETURN) return;
        t->priority=priority; t->priority_known=1;
    }
    SetThreadPriority(t->native,THREAD_PRIORITY_TIME_CRITICAL);
    const int suspended=SuspendThread(t->native)!=(DWORD)-1;
    if(suspended) {
        CONTEXT ctx;
        ctx.ContextFlags=CONTEXT_CONTROL|CONTEXT_INTEGER|CONTEXT_FLOATING_POINT|CONTEXT_EXCEPTION_REQUEST;
        /* A thread whose exception is being delivered still shows the faulting
         * guest RIP, but the kernel is about to replace its context. */
        if(GetThreadContext(t->native,&ctx) &&
           !((ctx.ContextFlags&CONTEXT_EXCEPTION_REPORTING) && (ctx.ContextFlags&CONTEXT_EXCEPTION_ACTIVE)) &&
           guest_pc_locked((uintptr_t)ctx.Rip) && redirect_to_boundary(t,&ctx)) {
            ctx.ContextFlags=CONTEXT_CONTROL|CONTEXT_INTEGER|CONTEXT_FLOATING_POINT;
            /* A failure is retried by the next pass. A thread on its way out
             * keeps a head start on those still spinning. */
            if(SetThreadContext(t->native,&ctx)) __atomic_store_n(&t->head_start,1,__ATOMIC_RELEASE);
        }
    }
    /* While it is paused: it takes the head start back by itself. */
    SetThreadPriority(t->native,__atomic_load_n(&t->head_start,__ATOMIC_ACQUIRE) ? THREAD_PRIORITY_HIGHEST : t->priority);
    if(suspended) ResumeThread(t->native);
}
static int evict_pass(void) {
    size_t inside=0;
    AcquireSRWLockShared(&thread_lock);
    AcquireSRWLockShared(&code_lock);
    for(RuntimeStopThread *t=stop_threads;t;t=t->next) {
        if(t==self || (!__atomic_load_n(&t->entry,__ATOMIC_ACQUIRE) &&
                       !__atomic_load_n(&t->callback,__ATOMIC_ACQUIRE))) continue;
        ++inside;
        evict_locked(t);
    }
    ReleaseSRWLockShared(&code_lock);
    ReleaseSRWLockShared(&thread_lock);
    return inside==0;
}
int runtime_stop_evict_guest(unsigned budget_ms) {
    /* Never before the stop is visible: an evicted owner must see it. */
    if(!runtime_guest_stop_requested()) return 0;
    /* Spinning threads can fill every core the app has: without a higher
     * priority the coordinator waits a full quantum behind each of them. */
    const HANDLE me=GetCurrentThread();
    const int priority=GetThreadPriority(me);
    SetThreadPriority(me,THREAD_PRIORITY_TIME_CRITICAL);
    const ULONGLONG end=GetTickCount64()+budget_ms;
    LARGE_INTEGER frequency,began,now;
    QueryPerformanceFrequency(&frequency);
    int done;
    for(;;) {
        /* A guest loop around a short import is almost always found in host
         * code, where it is left alone, so it takes many looks to catch it in
         * its own. One look per Sleep (up to 16 ms) made that take seconds. */
        QueryPerformanceCounter(&began);
        do {
            done=evict_pass();
            if(done) break;
            SwitchToThread();
            QueryPerformanceCounter(&now);
        } while(now.QuadPart-began.QuadPart<frequency.QuadPart/100);
        if(done || GetTickCount64()>=end) break;
        Sleep(1);
    }
    if(priority!=THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(me,priority);
    return done;
}
static int request_stop(int abandon) {
    /* A published stop (guest exit, contained fault) cannot return to the
     * game, so an unfinished save can no longer complete: waiting for it would
     * keep the player on the exit screen forever. */
    if(!seal_mutation_admission(abandon || runtime_guest_stop_requested())) return 0;
    const int canceled=runtime_request_guest_stop();
    return runtime_stop_evict_guest(200) && canceled;
}
int runtime_stop_request_terminal(void) { return request_stop(0); }
int runtime_stop_request_discard(void) { return request_stop(1); }

int runtime_stop_reset_quiescent(void) {
    AcquireSRWLockExclusive(&thread_lock);
    int ok=!stop_threads;
    ReleaseSRWLockExclusive(&thread_lock);
    if(!ok) return 0;
    AcquireSRWLockExclusive(&mutation_lock);
    ok=!mutation_leases && !mutation_accounting_failed;
    if(ok) mutation_sealed=0;
    ReleaseSRWLockExclusive(&mutation_lock);
    if(!ok) return 0;
    AcquireSRWLockExclusive(&code_lock);
    range_count=0;
    ReleaseSRWLockExclusive(&code_lock);
    return 1;
}
#endif
