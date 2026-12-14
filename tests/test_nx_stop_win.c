/* Exercise the actual UWP protection/VEH recovery implementation with a
 * synthetic x64 guest loop. No copyrighted image or game is required. */
#ifdef GOW3_NX_STANDALONE_TEST
#include "nx_test_compat.h"
#else
#include "runtime.h"
#endif
#include "runtime_stop.h"
#include "guest_boundary.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>

static _Thread_local Gow3GuestBoundary *boundary;
static volatile LONG stopped, returned, inside;
static HANDLE ready;
static CRITICAL_SECTION host_lock;
static unsigned char *code, *entry_code;
static int callback_case;
__thread sigjmp_buf *runtime_fault_recover;
void runtime_guest_stop_publish(void) { InterlockedExchange(&stopped,1); }
int runtime_request_guest_stop(void) { runtime_guest_stop_publish(); return 1; }
int runtime_guest_stop_requested(void) { return InterlockedCompareExchange(&stopped,0,0)!=0; }
int runtime_guest_callback_active(void) { return callback_case && boundary!=NULL; }
unsigned long long *runtime_guest_callback_target(void) {
    return callback_case && boundary ? boundary->jump : NULL;
}
unsigned long long *gow3_probe_main_boundary(void) {
    return !callback_case && boundary ? boundary->jump : NULL;
}
unsigned long long *runtime_thread_entry_boundary(void) { return NULL; }
static LONG CALLBACK handler(EXCEPTION_POINTERS *info) {
    int r=runtime_stop_handle_execute_fault(info);
    return r>0 ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
static DWORD WINAPI worker(void *arg) {
    (void)arg;
    EnterCriticalSection(&host_lock);
    Gow3GuestBoundary b;
    boundary=&b;
    if(!spartanport_setjmp(b.jump)) {
        SetEvent(ready);
        InterlockedExchange(&inside,1);
        ((void (ABI *)(void))entry_code)();
        boundary=NULL;
        LeaveCriticalSection(&host_lock);
        return 2; // the synthetic guest cannot naturally return
    }
    boundary=NULL;
    if(!runtime_guest_stop_requested()) {
        LeaveCriticalSection(&host_lock);
        return 3;
    }
    LeaveCriticalSection(&host_lock);
    InterlockedExchange(&returned,1);
    return 0;
}
static int run_case(int nested,int cross_page) {
    callback_case=nested;
    InterlockedExchange(&stopped,0);
    InterlockedExchange(&returned,0);
    InterlockedExchange(&inside,0);
    ready=CreateEventW(NULL,TRUE,FALSE,NULL);
    const size_t bytes=cross_page ? 8192 : 4096;
    code=VirtualAlloc(NULL,bytes,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    if(!ready || !code) return 0;
    entry_code=code+(cross_page ? 4095 : 0);
    entry_code[0]=0xeb; entry_code[1]=0xfe; // local infinite loop
    DWORD old;
    if(!VirtualProtect(code,bytes,PAGE_EXECUTE_READ,&old) ||
       !FlushInstructionCache(GetCurrentProcess(),code,bytes) ||
       !runtime_stop_register_exec(code,bytes)) return 0;
    runtime_stop_publish_code();
    PVOID veh=AddVectoredExceptionHandler(1,handler);
    if(!veh || !runtime_stop_begin_mutation()) return 0;
    HANDLE thread=CreateThread(NULL,0,worker,NULL,0,NULL);
    if(!thread || WaitForSingleObject(ready,2000)!=WAIT_OBJECT_0) return 0;
    /* Mutation lease must defer arming and leave the spin running. */
    if(runtime_stop_request_terminal() || runtime_guest_stop_requested() ||
       WaitForSingleObject(thread,20)!=WAIT_TIMEOUT) return 0;
    runtime_stop_end_mutation();
    if(!runtime_stop_request_terminal() || runtime_stop_begin_mutation() ||
       WaitForSingleObject(thread,5000)!=WAIT_OBJECT_0) return 0;
    DWORD exit_code=1;
    if(!GetExitCodeThread(thread,&exit_code) || exit_code || !returned || !inside) return 0;
    /* The HLE caller's host lock must have been released by its own frame. */
    if(!TryEnterCriticalSection(&host_lock)) return 0;
    LeaveCriticalSection(&host_lock);
    CloseHandle(thread); CloseHandle(ready);
    if(!RemoveVectoredExceptionHandler(veh) || !VirtualFree(code,0,MEM_RELEASE) ||
       !runtime_stop_reset_quiescent()) return 0;
    return 1;
}
/* A failed protection range must not prevent later independent code
 * from being revoked. Retry after the failing range becomes valid. */
static int partial_case(void) {
    InterlockedExchange(&stopped,0);
    /* Two protection regions inside ONE registered range. A failure in
     * the first must not leave the executable second region untouched. */
    unsigned char *reserved=VirtualAlloc(NULL,8192,MEM_RESERVE,PAGE_NOACCESS);
    if(!reserved) return 0;
    unsigned char *valid=VirtualAlloc(reserved+4096,4096,MEM_COMMIT,PAGE_READWRITE);
    if(valid!=reserved+4096) return 0;
    valid[0]=0xc3;
    DWORD old;
    if(!VirtualProtect(valid,4096,PAGE_EXECUTE_READ,&old) ||
       !runtime_stop_register_exec(reserved,8192)) return 0;
    runtime_stop_publish_code();
    if(runtime_stop_request_terminal() || !runtime_guest_stop_requested() ||
       !runtime_stop_exec_revoked() || runtime_stop_begin_mutation()) return 0;
    MEMORY_BASIC_INFORMATION info;
    if(!VirtualQuery(valid,&info,sizeof(info)) ||
       (info.Protect&0xff)!=PAGE_READONLY) return 0;
    if(!VirtualAlloc(reserved,4096,MEM_COMMIT,PAGE_READWRITE) ||
       !VirtualProtect(reserved,4096,PAGE_EXECUTE_READ,&old) ||
       !runtime_stop_request_terminal()) return 0;
    if(!VirtualQuery(reserved,&info,sizeof(info)) ||
       (info.Protect&0xff)!=PAGE_READONLY) return 0;
    return VirtualFree(reserved,0,MEM_RELEASE) && runtime_stop_reset_quiescent();
}
int main(void) {
    InitializeCriticalSection(&host_lock);
    if(!run_case(0,0) || !run_case(1,0) || !run_case(0,1) || !run_case(1,1) || !partial_case()) {
        fputs("NX stop test failed\n",stderr);
        return 1;
    }
    /* Untracked executable mappings disable NX, not cooperative stop.
     * An active save lease must still defer even the cooperative fallback. */
    InterlockedExchange(&stopped,0);
    if(!runtime_stop_note_dynamic_exec() || !runtime_stop_begin_mutation() ||
       runtime_stop_request_terminal() || runtime_guest_stop_requested()) {
        fputs("NX stop: unknown-code save admission failed\n",stderr);
        return 1;
    }
    runtime_stop_end_mutation();
    runtime_stop_publish_code();
    if(!runtime_stop_request_terminal() || !runtime_guest_stop_requested() ||
       runtime_stop_exec_revoked() || runtime_stop_begin_mutation() ||
       runtime_stop_note_dynamic_exec() || !runtime_stop_reset_quiescent()) {
        fputs("NX stop: cooperative fallback for unknown code failed\n",stderr);
        return 1;
    }
    DeleteCriticalSection(&host_lock);
    puts("NX stop: spin exit, host lock, mutation gate, second session, partial-arm retry, unknown-code cooperative fallback passed");
    return 0;
}
