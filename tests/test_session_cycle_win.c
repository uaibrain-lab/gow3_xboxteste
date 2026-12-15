/* Boot, play, stop, release and boot again, with the production thread,
 * lock, semaphore, once/TLS and stop modules. The "guest" is C code in its own
 * section, entered and left exactly like the game's (System V ABI, its own
 * import table); every thread ends up stuck in a different way. */
#include "runtime.h"
#include "guest_boundary.h"
#include "runtime_stop.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#ifndef SESSIONS
#define SESSIONS 30
#endif
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL line %d: %s (session %d, error %lu)\n",__LINE__,#x,session,GetLastError()); runtime_wait_report(); fflush(stderr); ExitProcess(1); } } while(0)
static int session;

/* ---- what the loader (probe.c) provides ---- */
static _Thread_local spartanport_jmp_buf *main_jump;
static void set_main(spartanport_jmp_buf *j) { main_jump=j; runtime_stop_set_entry(j ? *j : NULL); }
void gow3_probe_exit_main(int status) { (void)status; if(main_jump) { runtime_request_guest_stop(); spartanport_longjmp(*main_jump,1); } }
int runtime_memory_fault_boundary_safe(void) { return 1; }
#include "session_cycle_stubs.h"

/* ---- the guest ---- */
#define GUEST ABI __attribute__((noinline,section(".guest")))
typedef int32_t (ABI *Fn)();
static struct {
    Fn create,join,self_exit,lock,trylock,unlock,cond_wait,sem_create,sem_wait,sem_signal,usleep,yield,once,key_create,key_set;
} import;
typedef struct { void *held,*busy,*cond_mutex,*cond; uint32_t sem,key; int32_t once_flag; void *threads[16]; volatile int arrived,owned; } Game;
static Game game;
static volatile uint64_t sink;
static GUEST void once_spins(void) { __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) ++sink; }
static GUEST void key_destructor(void *v) { (void)v; for(;;) ++sink; }
static GUEST void *t_spin(void *a) { import.key_set(game.key,a); __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) ++sink; }
static GUEST void *t_owner(void *a) { (void)a; import.lock(&game.held); game.owned=1; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) ++sink; }
static GUEST void *t_contend(void *a) { (void)a; while(!game.owned) import.yield(); __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) import.lock(&game.held); }
static GUEST void *t_trylock(void *a) { (void)a; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) if(!import.trylock(&game.busy)) import.unlock(&game.busy); }
static GUEST void *t_cond(void *a) { (void)a; import.lock(&game.cond_mutex); __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) import.cond_wait(&game.cond,&game.cond_mutex); }
static GUEST void *t_sem(void *a) { (void)a; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) import.sem_wait(game.sem,1,0); }
static GUEST void *t_sleep(void *a) { (void)a; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); for(;;) import.usleep(1000); }
static GUEST void *t_once(void *a) { (void)a; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); import.once(&game.once_flag,once_spins); for(;;) ++sink; }
static GUEST void *t_join(void *a) { __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); import.join(a,0); for(;;) ++sink; }
/* Reacts to a canceled wait like a game would to the impossible: crashes. */
static GUEST void *t_abort(void *a) { (void)a; __atomic_add_fetch(&game.arrived,1,__ATOMIC_SEQ_CST); if(import.sem_wait(game.sem,1,0)) import.self_exit(0); for(;;) ++sink; }
enum { EXPECTED=13 };
/* "WorkerThread" runs below normal, as the game's spinning job workers do. */
static GUEST void guest_entry(void) {
    import.sem_create(&game.sem,"never",1,0,2,0);
    import.key_create(&game.key,key_destructor);
    import.create(&game.threads[0],0,t_spin,&game,"WorkerThread spin");
    import.create(&game.threads[1],0,t_owner,0,"WorkerThread owner");
    import.create(&game.threads[2],0,t_contend,0,"WorkerThread contend");
    import.create(&game.threads[3],0,t_trylock,0,"WorkerThread trylock");
    import.create(&game.threads[4],0,t_trylock,0,"WorkerThread trylock2");
    import.create(&game.threads[5],0,t_cond,0,"WorkerThread cond");
    import.create(&game.threads[6],0,t_sem,0,"WorkerThread sem");
    import.create(&game.threads[7],0,t_sleep,0,"WorkerThread sleep");
    import.create(&game.threads[8],0,t_once,0,"WorkerThread once");
    import.create(&game.threads[9],0,t_once,0,"WorkerThread once2");
    import.create(&game.threads[10],0,t_join,game.threads[0],"WorkerThread join");
    import.create(&game.threads[11],0,t_abort,0,"WorkerThread abort");
    for(;;) ++sink; /* the main thread never calls an import again */
}

static volatile LONG main_ready,main_left;
static DWORD WINAPI loader(void *unused) {
    (void)unused;
    runtime_set_main_tls(NULL,0,0,16);
    if(!runtime_thread_attach_main_checked()) return 2;
    spartanport_jmp_buf leave;
    if(!spartanport_setjmp(leave)) {
        set_main(&leave);
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        InterlockedExchange(&main_ready,1);
        guest_entry();
    }
    set_main(NULL);
    runtime_thread_close_guest_admission();
    runtime_thread_clear_key_values_current();
    runtime_request_guest_stop();
    if(!runtime_thread_detach_host_current()) return 3;
    InterlockedExchange(&main_left,1);
    return 0;
}
static void *need(const char *nid,uintptr_t (*resolve)(const char *)) {
    uintptr_t f=resolve(nid);
    CHECK(f);
    return (void *)f;
}
static void code_range(uintptr_t *low,uintptr_t *high) {
    HMODULE self=GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS *nt=(void *)((char *)self+((IMAGE_DOS_HEADER *)self)->e_lfanew);
    const IMAGE_SECTION_HEADER *s=IMAGE_FIRST_SECTION(nt);
    for(unsigned i=0;i<nt->FileHeader.NumberOfSections;++i) if(!memcmp(s[i].Name,".guest",7)) {
        *low=(uintptr_t)self+s[i].VirtualAddress; *high=*low+s[i].Misc.VirtualSize; return;
    }
    CHECK(!"guest section");
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    import.create=need("6UgtwV+0zb4#libkernel",runtime_thread_resolve);
    import.join=need("onNY9Byn-W8#libkernel",runtime_thread_resolve);
    import.self_exit=need("3kg7rT0NQIs#libkernel",runtime_thread_resolve);
    import.yield=need("T72hz6ffq08#libkernel",runtime_thread_resolve);
    import.lock=need("9UK1vLZQft4#libkernel",runtime_mutex_resolve);
    import.trylock=need("upoVrzMHFeE#libkernel",runtime_mutex_resolve);
    import.unlock=need("tn3VlD0hG60#libkernel",runtime_mutex_resolve);
    import.cond_wait=need("WKAXJ4XBPQ4#libkernel",runtime_mutex_resolve);
    import.sem_create=need("188x57JYp0g#libkernel",runtime_sema_resolve);
    import.sem_wait=need("Zxa0VhQVTsk#libkernel",runtime_sema_resolve);
    import.usleep=need("1jfXLRVzisc#libkernel",runtime_kernel_resolve);
    import.once=need("14bOACANTBo#libkernel",runtime_kernel_resolve);
    import.key_create=need("geDaqgH9lTg#libkernel",runtime_kernel_resolve);
    import.key_set=need("+BzXYkqYeLE#libkernel",runtime_kernel_resolve);
    uintptr_t low=0,high=0;
    code_range(&low,&high);
    DWORD handles_warm=0,handles=0; ULONGLONG slowest=0;
    for(session=1;session<=SESSIONS;++session) {
        memset(&game,0,sizeof(game)); main_ready=main_left=0;
        CHECK(runtime_kernel_begin_session());
        CHECK(runtime_stop_register_exec((void *)low,high-low));
        HANDLE native=CreateThread(NULL,16u<<20,loader,NULL,0,NULL);
        CHECK(native);
        const ULONGLONG boot=GetTickCount64();
        while(__atomic_load_n(&game.arrived,__ATOMIC_SEQ_CST)<EXPECTED) {
            CHECK(GetTickCount64()-boot<20000);
            Sleep(1);
        }
        /* Vary the instant of the stop, including right after start-up. */
        Sleep((DWORD)(session%7));
        const ULONGLONG began=GetTickCount64();
        while(!runtime_stop_request_terminal()) CHECK(GetTickCount64()-began<10000);
        while(WaitForSingleObject(native,1)!=WAIT_OBJECT_0) CHECK(GetTickCount64()-began<10000);
        DWORD status=1;
        CHECK(GetExitCodeThread(native,&status) && status==0 && main_left);
        CloseHandle(native);
        while(!runtime_thread_all_drained()) { CHECK(GetTickCount64()-began<10000); Sleep(1); }
        const ULONGLONG took=GetTickCount64()-began;
        if(took>slowest) slowest=took;
        int guest_status=0;
        CHECK(!runtime_guest_exit_status(&guest_status)); /* a requested exit is not a failure */
        /* Same order as the release and rearm coordinator in main.cpp. */
        CHECK(runtime_mutex_release_quiescent());
        CHECK(runtime_rwlock_release_quiescent());
        CHECK(runtime_sema_release_quiescent());
        CHECK(runtime_thread_reap_quiescent());
        runtime_clear_guest_bindings_quiescent();
        runtime_kernel_clear_guest_callbacks_quiescent();
        CHECK(runtime_stop_reset_quiescent());
        CHECK(runtime_thread_reset_quiescent());
        CHECK(runtime_sema_reset_quiescent());
        CHECK(runtime_thread_reopen_quiescent());
        runtime_guest_stop_clear_quiescent();
        GetProcessHandleCount(GetCurrentProcess(),&handles);
        if(session==5) handles_warm=handles;
    }
    printf("session: %d cycles, slowest stop and drain %llu ms, handles %lu -> %lu\n",SESSIONS,slowest,handles_warm,handles);
    if(SESSIONS>5) CHECK(handles<=handles_warm+4);
    puts("PASS: boot, stop and boot again");
    return 0;
}
