#include "runtime_terminal.h"
#ifdef GOW3_EMBEDDED_HOST
#include <windows.h>
#include <stdio.h>
#ifndef GOW3_TERMINAL_WAIT_MS
#define GOW3_TERMINAL_WAIT_MS 30000
#endif
static Gow3TerminalSink terminal_sink;
static void *terminal_context;
static int terminal_reported;
int gow3_uwp_bind_terminal_v1(Gow3TerminalSink sink,void *context) {
    if(__atomic_load_n(&terminal_reported,__ATOMIC_ACQUIRE)) return 0;
    terminal_context=context;
    __atomic_store_n(&terminal_sink,sink,__ATOMIC_RELEASE);
    return 1;
}
void runtime_host_terminal(int status) {
    const int first=!__atomic_exchange_n(&terminal_reported,1,__ATOMIC_ACQ_REL);
    Gow3TerminalSink sink=__atomic_load_n(&terminal_sink,__ATOMIC_ACQUIRE);
    /* Before the log: another stopped thread may own the stdio lock. */
    if(first && sink) sink(terminal_context,status);
    if(!sink && !first) Sleep(INFINITE); /* the first one is ending the process */
    if(first) {
        fprintf(stderr,"STOP: engine cannot continue, status %d (thread %lu)\n",status,GetCurrentThreadId());
        fflush(stderr);
    }
    if(sink) Sleep(GOW3_TERMINAL_WAIT_MS);
    TerminateProcess(GetCurrentProcess(),(UINT)(status ? status : 1));
    for(;;) Sleep(INFINITE);
}
#endif
