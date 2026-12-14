#ifdef GOW3_NX_STANDALONE_TEST
#include "nx_test_compat.h"
#else
#include "runtime.h"
#endif
#include "runtime_stop.h"
#include "guest_boundary.h"
#ifdef GOW3_EMBEDDED_HOST
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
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
static int seal_mutation_admission(void) {
    AcquireSRWLockExclusive(&mutation_lock);
    int ok=!mutation_leases && !mutation_accounting_failed;
    if(ok) mutation_sealed=1;
    ReleaseSRWLockExclusive(&mutation_lock);
    return ok;
}
/* Shared by terminal NX and contained synchronous guest exceptions.
 * Caller must establish instruction provenance before using this helper. */
int runtime_stop_prepare_boundary_redirect(void *exception_info) {
    EXCEPTION_POINTERS *info=exception_info;
    if(!info || !info->ContextRecord || !info->ExceptionRecord ||
       (info->ExceptionRecord->ExceptionFlags&EXCEPTION_NONCONTINUABLE) ||
       runtime_fault_recover) return 0;
#ifndef GOW3_NX_STANDALONE_TEST
    if(!runtime_thread_self() || !runtime_memory_fault_boundary_safe()) return 0;
#endif
    unsigned long long *target=runtime_guest_callback_target();
    // An unarmed inner callback must never be bypassed to an outer
    // entry frame: its native owner might have live resources.
    if(!target && runtime_guest_callback_active()) return 0;
    if(!target) target=gow3_probe_main_boundary();
    const int stack_buffer=target!=NULL;
    if(!target) target=runtime_thread_entry_boundary();
    if(!target) return 0;
    CONTEXT *ctx=info->ContextRecord;
    const NT_TIB *tib=(const NT_TIB*)NtCurrentTeb();
    const uintptr_t lo=(uintptr_t)tib->StackLimit,hi=(uintptr_t)tib->StackBase;
    const uintptr_t rsp=(uintptr_t)ctx->Rsp,buf=(uintptr_t)target;
    /* Callback/main buffers belong to this stack. A worker's buffer is
     * stored in its checked current GuestThread record, not on its stack.
     * In both cases the saved RSP must belong to this native thread. */
    if(lo>=hi || hi-lo<256 || rsp<lo || rsp>=hi || (buf&7)) return 0;
    if(stack_buffer && (buf<rsp || buf>hi-256)) return 0;
    const uintptr_t saved=(uintptr_t)target[8],ret=(uintptr_t)target[9];
    if(saved<rsp || saved>=hi || (saved&15)) return 0;
    MEMORY_BASIC_INFORMATION page;
    if(!VirtualQuery((void*)ret,&page,sizeof(page)) ||
       page.State!=MEM_COMMIT || page.Type!=MEM_IMAGE ||
       (page.Protect&(PAGE_GUARD|PAGE_NOACCESS))) return 0;
    DWORD access=page.Protect&0xff;
    if(access!=PAGE_EXECUTE && access!=PAGE_EXECUTE_READ &&
       access!=PAGE_EXECUTE_READWRITE && access!=PAGE_EXECUTE_WRITECOPY) return 0;
    ctx->Rcx=(DWORD64)buf;
    ctx->Rdx=1;
    ctx->Rip=(DWORD64)(uintptr_t)spartanport_longjmp;
    /* DF, TF and RF from guest execution must not leak into host cleanup. */
    ctx->EFlags&=~(DWORD)(0x400|0x100|0x10000);
    return 1;
}
#ifdef GOW3_EXPERIMENTAL_NX_STOP
/* Experimental until the write admission, callback coverage and UWP
 * execution-fault contract have been validated together. */
typedef struct { uintptr_t begin,end; int dynamic; } CodeRange;
static SRWLOCK code_lock=SRWLOCK_INIT;
static CodeRange *ranges;
static size_t range_count,range_capacity;
static int code_ready;
static int dynamic_exec_seen;
/* The static loader registry cannot describe dynamically mapped code.
 * Reject arming rather than claiming a terminal stop with unknown code. */
int runtime_stop_note_dynamic_exec(void) {
    AcquireSRWLockExclusive(&code_lock);
    int ok=!runtime_guest_stop_requested();
    if(ok) dynamic_exec_seen=1;
    ReleaseSRWLockExclusive(&code_lock);
    return ok;
}
/* 0 inactive, 1 arming, 2 armed, 3 partial. Immutable range registry
 * after publish; phase is visible before the first protection change. */
static int trap_phase;
static int append_range(void *base,size_t size,int dynamic) {
    uintptr_t begin=(uintptr_t)base;
    if(!size || size>UINTPTR_MAX-begin || (begin&4095) || (size&4095)) return 0;
    if(range_count==range_capacity) {
        size_t cap=range_capacity ? range_capacity*2 : 32;
        if(cap<range_capacity || cap>SIZE_MAX/sizeof(*ranges)) return 0;
        CodeRange *p=realloc(ranges,cap*sizeof(*ranges));
        if(!p) return 0;
        ranges=p; range_capacity=cap;
    }
    ranges[range_count++]=(CodeRange){begin,begin+size,dynamic};
    return 1;
}
int runtime_stop_register_exec(void *base,size_t size) {
    AcquireSRWLockExclusive(&code_lock);
    int ok=!code_ready && append_range(base,size,0);
    ReleaseSRWLockExclusive(&code_lock);
    return ok;
}
#ifndef GOW3_NX_STANDALONE_TEST
static int append_dynamic(void *base,size_t size) { return append_range(base,size,1); }
#endif
int runtime_stop_exec_revoked(void) { return __atomic_load_n(&trap_phase,__ATOMIC_ACQUIRE)!=0; }
void runtime_stop_publish_code(void) {
    AcquireSRWLockExclusive(&code_lock);
    code_ready=1;
    ReleaseSRWLockExclusive(&code_lock);
}
static int revoke_execute(CodeRange range) {
    uintptr_t at=range.begin;
    int ok=1;
    while(at<range.end) {
        MEMORY_BASIC_INFORMATION info;
        if(!VirtualQuery((void*)at,&info,sizeof(info)) ||
           (uintptr_t)info.BaseAddress>at ||
           info.RegionSize>UINTPTR_MAX-(uintptr_t)info.BaseAddress) return 0;
        uintptr_t end=(uintptr_t)info.BaseAddress+info.RegionSize;
        if(end>range.end) end=range.end;
        if(end<=at) return 0;
        if(info.State!=MEM_COMMIT) {
            if(!(range.dynamic && info.State==MEM_RESERVE)) ok=0;
            at=end;
            continue;
        }
        DWORD access=info.Protect&0xff, replacement=0;
        if(access==PAGE_EXECUTE || access==PAGE_EXECUTE_READ) replacement=PAGE_READONLY;
        else if(access==PAGE_EXECUTE_READWRITE) replacement=PAGE_READWRITE;
        else if(access==PAGE_EXECUTE_WRITECOPY) replacement=PAGE_WRITECOPY;
        if(replacement) {
            DWORD old;
            replacement|=info.Protect&(PAGE_NOCACHE|PAGE_WRITECOMBINE);
            if((info.Protect&PAGE_GUARD) ||
               !VirtualProtect((void*)at,end-at,replacement,&old)) {
                ok=0;
                at=end;
                continue;
            }
        }
        if(!FlushInstructionCache(GetCurrentProcess(),(void*)at,end-at)) ok=0;
        at=end;
    }
    return ok;
}
int runtime_stop_request_terminal(void) {
    AcquireSRWLockExclusive(&code_lock);
    if(!seal_mutation_admission()) {
        ReleaseSRWLockExclusive(&code_lock);
        return 0;
    }
    /* Low executable mappings outside the VMA inventory cannot safely be
     * revoked by NX. They do not prohibit ordinary cooperative shutdown.
     * Keep mutation admission sealed and never publish an NX trap for them. */
    if(dynamic_exec_seen || !code_ready) {
        int ok=runtime_request_guest_stop();
        ReleaseSRWLockExclusive(&code_lock);
        return ok;
    }
    int ok=1;
    if(__atomic_load_n(&trap_phase,__ATOMIC_ACQUIRE)!=2) {
#ifndef GOW3_NX_STANDALONE_TEST
        /* Freeze the VM table and all pager/GPU protection changes while
         * collecting dynamic executable subpages and publishing the trap.
         * The VEH reads only the immutable snapshot, never the VM lock. */
        runtime_memory_stop_lock();
        if(!runtime_stop_exec_revoked()) {
            const size_t before=range_count;
            if(!runtime_memory_collect_exec_locked(append_dynamic)) {
                range_count=before;
                runtime_memory_stop_unlock();
                // No page has been revoked. An incomplete inventory must
                // disable NX for this session, not reopen save admission
                // or prevent ordinary cooperative termination.
                dynamic_exec_seen=1;
                int cancel=runtime_request_guest_stop();
                ReleaseSRWLockExclusive(&code_lock);
                return cancel;
            }
        }
#endif
        /* Only now is the immutable executable snapshot ready. Publish the
         * flag without taking thread/semaphore locks under the VM lock.
         * Every recovered owner observes stop before it leaves guest code. */
        runtime_guest_stop_publish();
        __atomic_store_n(&trap_phase,1,__ATOMIC_RELEASE);
        for(size_t i=0;i<range_count;++i) {
            if(!revoke_execute(ranges[i])) {
                fprintf(stderr,"GoW3 NX stop: range %zu failed (%lu)\n",i,GetLastError());
                // One failed range must not leave all subsequent guest
                // loops running. Retry the complete immutable inventory on
                // the next request; keep the session irrevocably terminal.
                ok=0;
            }
        }
        /* No rollback after threads may have left. Retry remaining ranges. */
        __atomic_store_n(&trap_phase,ok ? 2 : 3,__ATOMIC_RELEASE);
#ifndef GOW3_NX_STANDALONE_TEST
        runtime_memory_stop_unlock();
#endif
    }
    /* Close admission and wake waiters outside VM lock, including on
     * partial arming. A failed inventory falls back to cooperative stop. */
    int cancel=runtime_request_guest_stop();
    ReleaseSRWLockExclusive(&code_lock);
    return ok && cancel;
}
int runtime_stop_handle_execute_fault(void *exception_info) {
    EXCEPTION_POINTERS *info=exception_info;
    if(!info || !info->ExceptionRecord || !info->ContextRecord) return 0;
    const EXCEPTION_RECORD *rec=info->ExceptionRecord;
    if(!__atomic_load_n(&trap_phase,__ATOMIC_ACQUIRE) ||
       rec->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters<2 ||
       rec->ExceptionInformation[0]!=8) return 0;
    uintptr_t pc=(uintptr_t)info->ContextRecord->Rip;
    uintptr_t fetch=(uintptr_t)rec->ExceptionInformation[1];
    /* An x64 instruction may cross a page boundary. Check both its start
     * and the reported fetch address rather than requiring equality. */
    if(fetch<pc || fetch-pc>=15) return 0;
    int own_pc=0,own_fetch=0,dynamic_fetch=0;
    for(size_t i=0;i<range_count;++i) {
        if(pc>=ranges[i].begin && pc<ranges[i].end) own_pc=1;
        if(fetch>=ranges[i].begin && fetch<ranges[i].end) {
            own_fetch=1;
            if(ranges[i].dynamic) dynamic_fetch=1;
        }
    }
    if(!own_pc || !own_fetch) return 0;
    /* An unrelated execute fault on a still-executable page is not a stop. */
    MEMORY_BASIC_INFORMATION page;
    if(!VirtualQuery((void*)fetch,&page,sizeof(page))) return -1;
    if(page.State==MEM_RESERVE && dynamic_fetch) {
        /* Lazy guest executable page, deliberately never committed on stop. */
    } else {
        if(page.State!=MEM_COMMIT) return -1;
        DWORD access=page.Protect&0xff;
        if(access!=PAGE_READONLY && access!=PAGE_READWRITE && access!=PAGE_WRITECOPY &&
           !(dynamic_fetch && access==PAGE_NOACCESS)) return -1;
    }
    return runtime_stop_prepare_boundary_redirect(info) ? 1 : -1;
}
#else
int runtime_stop_register_exec(void *base,size_t size) { (void)base; (void)size; return 1; }
void runtime_stop_publish_code(void) {}
int runtime_stop_note_dynamic_exec(void) { return 1; }
int runtime_stop_exec_revoked(void) { return 0; }
int runtime_stop_request_terminal(void) {
    /* Cooperative user stop has the same save admission contract as NX. */
    if(!seal_mutation_admission()) return 0;
    return runtime_request_guest_stop();
}
int runtime_stop_handle_execute_fault(void *info) { (void)info; return 0; }
#endif
int runtime_stop_reset_quiescent(void) {
    AcquireSRWLockExclusive(&mutation_lock);
    int ok=!mutation_leases && !mutation_accounting_failed;
    if(ok) mutation_sealed=0;
    ReleaseSRWLockExclusive(&mutation_lock);
    if(!ok) return 0;
#ifdef GOW3_EXPERIMENTAL_NX_STOP
    AcquireSRWLockExclusive(&code_lock);
    __atomic_store_n(&trap_phase,0,__ATOMIC_RELEASE);
    free(ranges); ranges=NULL; range_count=range_capacity=0; code_ready=0; dynamic_exec_seen=0;
    ReleaseSRWLockExclusive(&code_lock);
#endif
    return 1;
}
#endif
