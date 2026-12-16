/* A failure the engine cannot play on from, with the production runtime: the
 * host hears of it once, before any lock the failing thread might wait for;
 * no thread is unwound or ended; and a host that does nothing still ends. */
#include "runtime.h"
#include "guest_boundary.h"
#include "runtime_stop.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL line %d: %s (error %lu)\n",__LINE__,#x,GetLastError()); fflush(stderr); ExitProcess(99); } } while(0)
void gow3_probe_exit_main(int status) { (void)status; }
int runtime_memory_fault_boundary_safe(void) { return 1; }
#include "session_cycle_stubs.h"

static volatile LONG calls,last_status,returned;
static void sink(void *context,int status) {
    InterlockedIncrement(&calls);
    InterlockedExchange(&last_status,status);
    SetEvent((HANDLE)context);
}
static DWORD WINAPI corrupted(void *unused) {
    (void)unused;
    /* What a guest function's epilogue does when its canary is gone. */
    void (ABI *fail)(void)=(void (ABI *)(void))runtime_resolve("Ou3iL1abvng#libkernel",0);
    if(!fail) return 1;
    fail();
    InterlockedIncrement(&returned);
    return 0;
}
static int child(const char *mode) {
    CHECK(runtime_start_checked(1));
    if(!strcmp(mode,"alone")) { corrupted(NULL); return 98; }
    HANDLE heard=CreateEventA(NULL,TRUE,FALSE,NULL);
    CHECK(gow3_uwp_bind_terminal_v1(sink,heard)==1);
    /* Another engine thread stopped while it was writing the log. */
    _lock_file(stderr);
    HANDLE threads[3];
    for(int i=0;i<3;++i) CHECK(threads[i]=CreateThread(NULL,0,corrupted,NULL,0,NULL));
    const DWORD heard_result=WaitForSingleObject(heard,1000);
    Sleep(300);
    _unlock_file(stderr);
    CHECK(heard_result==WAIT_OBJECT_0);
    CHECK(calls==1 && last_status==22 && returned==0);
    for(int i=0;i<3;++i) CHECK(WaitForSingleObject(threads[i],0)==WAIT_TIMEOUT);
    CHECK(!runtime_guest_stop_requested()); /* no false orderly stop */
    CHECK(!gow3_uwp_bind_terminal_v1(NULL,NULL)); /* too late to look away */
    if(!strcmp(mode,"host")) { printf("host restarts the process here\n"); fflush(stdout); TerminateProcess(GetCurrentProcess(),77); }
    Sleep(20000); /* a host that never acts */
    return 97;
}
static DWORD spawn(const char *self,const char *mode) {
    char line[MAX_PATH+32];
    snprintf(line,sizeof(line),"\"%s\" %s",self,mode);
    STARTUPINFOA start={.cb=sizeof(start)};
    PROCESS_INFORMATION process;
    if(!CreateProcessA(NULL,line,NULL,NULL,TRUE,0,NULL,NULL,&start,&process)) return 96;
    DWORD code=95;
    if(WaitForSingleObject(process.hProcess,15000)==WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess,&code);
    else TerminateProcess(process.hProcess,95);
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    return code;
}
int main(int argc,char **argv) {
    if(argc>1) return child(argv[1]);
    char self[MAX_PATH];
    CHECK(GetModuleFileNameA(NULL,self,sizeof(self)));
    const DWORD host=spawn(self,"host"),idle=spawn(self,"idle"),alone=spawn(self,"alone");
    printf("terminal: host %lu, idle host %lu, no host %lu\n",host,idle,alone);
    CHECK(host==77); CHECK(idle==22); CHECK(alone==22);
    puts("PASS: a corrupted guest stack reaches the host once, nothing is unwound, and the process always ends");
    return 0;
}
