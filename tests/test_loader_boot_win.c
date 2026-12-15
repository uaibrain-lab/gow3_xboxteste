/* Boots a tiny synthetic game through the production loader, guest memory,
 * pager, threads, files and native save service, and ends it the ways a real
 * session ends: the player's exit, the game's own exit, a crash, and a crash in
 * the middle of a save. Every boot follows a complete release and rearm, in the
 * order of xbox/platform/main.cpp. No renderer and no game data. */
#include "runtime.h"
#include "runtime_stop.h"
#include "gpu/spartanportgpu.h"
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include "loader_boot_stubs.h"
#ifndef ROUNDS
#define ROUNDS 5
#endif
int gow3_probe_main(int argc,char **argv);
static int boots;
static const char *what="";
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL line %d: %s (boot %d, %s, error %lu)\n",__LINE__,#x,boots,what,GetLastError()); fflush(stderr); ExitProcess(1); } } while(0)

/* ---- the game: position independent, everything through Game ---- */
enum Mode { PLAY, QUIT, CRASH, CRASH_IN_SAVE };
enum Import { I_DMEM_SIZE, I_DMEM_ALLOC, I_DMEM_MAP, I_FLEX_MAP, I_OPEN, I_WRITE, I_READ, I_CLOSE, I_CREATE, I_LOCK,
              I_SAVE_INIT, I_SAVE_MOUNT, I_SAVE_UMOUNT, I_EXIT, IMPORTS };
static const char *const names[IMPORTS]={
    "pO96TwzOm5E#libkernel","rTXw65xmLIA#libkernel","L-Q3LEjIbgA#libkernel","IWIBBdTHit4#libkernel",
    "1G3lF1Gg1k8#libkernel","4wSze92BhLI#libkernel","Cg4srZ6TKbU#libkernel","UK2Tl2DWUns#libkernel",
    "6UgtwV+0zb4#libkernel","9UK1vLZQft4#libkernel","ZkZhskCPXFw#libSceSaveData","32HQAQdwM2o#libSceSaveData",
    "BMR4F-Uek3E#libSceSaveData","uMei1W9uyNo#libc"};
typedef struct { /* in the host, so it outlives the game's memory */
    volatile uint64_t dmem_size,previous_save;
    volatile int64_t error,ready,alive,evicted,verified;
} Report;
typedef struct { int32_t user,pad; const void *title; const char *dir; const void *print; uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } SaveMount;
typedef int64_t (ABI *Fn)();
typedef struct Game {
    Fn import[IMPORTS]; /* relocated by the loader */
    Report *report;
    uint64_t mode,boot;
    char dir[32],file[32],name[16],asset[32];
    SaveMount mount;
    char mounted[64];
    void *mutex,*thread[6];
    uint64_t *direct,*flexible;
    uint64_t value;
} Game;
/* The pager only takes mappings this large, and in them only pages the host
 * filled: those the game touched itself stay resident. */
#define ASSET ((uint64_t)32<<20)
#define ASSET_AT ((uint64_t)16<<20) /* word index in the heap */
#define HEAP ((uint64_t)256<<20)
#define GUEST ABI __attribute__((noinline,section(".guest")))
static GUEST void *guest_spin(Game *g) { for(;;) __atomic_add_fetch(&g->report->alive,1,__ATOMIC_RELAXED); }
static GUEST void *guest_asset(Game *g) { /* every word must survive being paged out and back */
    while(!g->report->evicted) {}
    for(uint64_t i=0;i<ASSET/8;++i) if(g->direct[ASSET_AT+i]!=i*0x9E3779B97F4A7C15u) { g->report->error=22; for(;;) {} }
    g->report->verified=1;
    for(;;) {}
}
/* Nearly always inside the host, which never looks at the stop flag here. */
static GUEST void *guest_import_loop(Game *g) { for(;;) g->import[I_DMEM_SIZE](); }
static GUEST void *guest_memory(Game *g) {
    for(uint64_t i=0;;i+=512) {
        if(g->flexible[i%(2u<<20)]!=~(i%(2u<<20))) g->report->error=20;
        const uint64_t d=i%(8u<<20);
        if(g->direct[d]!=(d^g->boot)) g->report->error=21;
        g->direct[d+1]=i;
    }
}
static GUEST void *guest_contend(Game *g) { for(;;) g->import[I_LOCK](&g->mutex); }
static GUEST void *guest_crash(Game *g) { while(!g->report->ready) {} *(volatile uint64_t *)(uintptr_t)0x18=g->boot; for(;;) ; }
static GUEST void guest_fail(Game *g,int64_t step) { g->report->error=step; for(;;) ; }
static GUEST void guest_main(Game *g) {
    Report *r=g->report;
    r->dmem_size=(uint64_t)g->import[I_DMEM_SIZE]();
    int64_t physical=-1;
    if((int32_t)g->import[I_DMEM_ALLOC]((int64_t)0,(int64_t)r->dmem_size,HEAP,(uint64_t)65536,3,&physical)) guest_fail(g,1);
    if((int32_t)g->import[I_DMEM_MAP](&g->direct,HEAP,3,0,physical,(uint64_t)65536)) guest_fail(g,2);
    if((int32_t)g->import[I_FLEX_MAP](&g->flexible,(uint64_t)16<<20,3,0)) guest_fail(g,3);
    /* New memory is zero, never the previous session's. */
    for(uint64_t i=0;i<(8u<<20);i+=512) { if(g->direct[i]) guest_fail(g,4); g->direct[i]=i^g->boot; }
    for(uint64_t i=0;i<(2u<<20);i+=512) { if(g->flexible[i]) guest_fail(g,5); g->flexible[i]=~i; }
    for(uint64_t i=0;i<(8u<<20);i+=512) if(g->direct[i]!=(i^g->boot)) guest_fail(g,6);
    int32_t asset=(int32_t)g->import[I_OPEN](g->asset,0,0);
    if(asset<0) guest_fail(g,16);
    if(g->import[I_READ](asset,g->direct+ASSET_AT,ASSET)!=(int64_t)ASSET) guest_fail(g,17);
    g->import[I_CLOSE](asset);
    /* Load the last save, then write this boot's number. */
    if((int32_t)g->import[I_SAVE_INIT]((void *)0)) guest_fail(g,7);
    g->mount.user=1; g->mount.dir=g->dir; g->mount.blocks=96;
    g->mount.mode=1;
    if(!(int32_t)g->import[I_SAVE_MOUNT](&g->mount,g->mounted)) {
        int32_t fd=(int32_t)g->import[I_OPEN](g->file,0,0);
        if(fd<0) guest_fail(g,8);
        if(g->import[I_READ](fd,&g->value,(uint64_t)8)!=8) guest_fail(g,9);
        g->import[I_CLOSE](fd);
        r->previous_save=g->value;
        if((int32_t)g->import[I_SAVE_UMOUNT](g->mounted)) guest_fail(g,10);
    }
    g->mount.mode=2|32;
    if((int32_t)g->import[I_SAVE_MOUNT](&g->mount,g->mounted)) guest_fail(g,11);
    int32_t fd=(int32_t)g->import[I_OPEN](g->file,0x601,0644);
    if(fd<0) guest_fail(g,12);
    if(g->import[I_WRITE](fd,&g->boot,(uint64_t)8)!=8) guest_fail(g,13);
    if(g->mode!=CRASH_IN_SAVE) {
        if((int32_t)g->import[I_CLOSE](fd)) guest_fail(g,14);
        if((int32_t)g->import[I_SAVE_UMOUNT](g->mounted)) guest_fail(g,15);
    }
    g->import[I_LOCK](&g->mutex);
    g->import[I_CREATE](&g->thread[0],(void *)0,guest_spin,g,g->name);
    g->import[I_CREATE](&g->thread[1],(void *)0,guest_memory,g,g->name);
    g->import[I_CREATE](&g->thread[2],(void *)0,guest_contend,g,g->name);
    g->import[I_CREATE](&g->thread[5],(void *)0,guest_import_loop,g,g->name);
    g->import[I_CREATE](&g->thread[4],(void *)0,guest_asset,g,g->name);
    if(g->mode==CRASH || g->mode==CRASH_IN_SAVE) g->import[I_CREATE](&g->thread[3],(void *)0,guest_crash,g,g->name);
    r->ready=1;
    if(g->mode==QUIT) g->import[I_EXIT](0);
    for(;;) __atomic_add_fetch(&r->alive,1,__ATOMIC_RELAXED);
}

/* ---- the boot file (G3PROBE2, as scripts/prepare.py writes it) ---- */
static void put64(FILE *f,uint64_t v) { CHECK(fwrite(&v,8,1,f)==1); }
static void write_boot(const char *path,const Game *game) {
    unsigned char *self=(unsigned char *)GetModuleHandleW(NULL),*code=NULL;
    size_t code_size=0;
    const IMAGE_NT_HEADERS *nt=(void *)(self+((IMAGE_DOS_HEADER *)self)->e_lfanew);
    const IMAGE_SECTION_HEADER *s=IMAGE_FIRST_SECTION(nt);
    for(unsigned i=0;i<nt->FileHeader.NumberOfSections;++i) if(!memcmp(s[i].Name,".guest",7)) {
        code=self+s[i].VirtualAddress; code_size=s[i].Misc.VirtualSize;
    }
    CHECK(code && code_size);
    /* Page 0: lea rdi,[rip+data]; jmp guest_main. Then the code, then Game. */
    const size_t data=4096+((code_size+4095)&~(size_t)4095),size=data+((sizeof(Game)+4095)&~(size_t)4095);
    unsigned char *image=calloc(1,size);
    CHECK(image);
    const unsigned char stub[]={0x48,0x8d,0x3d,0,0,0,0,0xe9};
    memcpy(image,stub,sizeof(stub));
    const int32_t to_data=(int32_t)(data-7),to_main=(int32_t)(4096+((unsigned char *)guest_main-code)-12);
    memcpy(image+3,&to_data,4); memcpy(image+8,&to_main,4);
    memcpy(image+4096,code,code_size);
    memcpy(image+data,game,sizeof(*game));
    FILE *f=fopen(path,"wb");
    CHECK(f);
    CHECK(fwrite("G3PROBE2",8,1,f)==1);
    put64(f,size); put64(f,0); put64(f,2); put64(f,IMPORTS); put64(f,IMPORTS); put64(f,1);
    put64(f,0); put64(f,data); put64(f,5);
    put64(f,data); put64(f,size-data); put64(f,6);
    for(int i=0;i<IMPORTS;++i) { char name[128]={0}; snprintf(name,sizeof(name),"%s",names[i]); CHECK(fwrite(name,128,1,f)==1); }
    for(uint64_t i=0;i<IMPORTS;++i) { put64(f,data+8*i); put64(f,1); put64(f,i); put64(f,0); }
    CHECK(fwrite(image,size,1,f)==1 && !fclose(f));
    free(image);
}

static char root[512],boot_path[600];
static int loader_status;
static DWORD WINAPI loader(void *unused) {
    (void)unused;
    char *argv[]={"loader-test",boot_path,"--cpu-only","--app0",root,"--user",root,NULL};
    runtime_memory_start_paging();
    loader_status=gow3_probe_main(7,argv);
    runtime_request_guest_stop();
    int explicit_status=0;
    if(runtime_guest_exit_status(&explicit_status)) loader_status=explicit_status;
    return 0;
}
static uint64_t expected_save;
static ULONGLONG slowest;
static void boot(int mode,unsigned dmem_mb) {
    static const char *const modes[]={"player exit","game exit","crash","crash in a save"};
    ++boots; what=modes[mode];
    char number[16]; snprintf(number,sizeof(number),"%u",dmem_mb);
    CHECK(!_putenv_s("SPARTAN_DMEM_MB",number));
    static Report report;
    memset(&report,0,sizeof(report));
    Game game={.report=&report,.mode=(uint64_t)mode,.boot=(uint64_t)boots,.dir="SLOT00",.file="/savedata0/slot.dat",.name="WorkerThread",.asset="/app0/asset.bin"};
    write_boot(boot_path,&game);
    HANDLE native=CreateThread(NULL,16u<<20,loader,NULL,0,NULL);
    CHECK(native);
    const ULONGLONG start=GetTickCount64();
    while(!report.ready && !report.error && WaitForSingleObject(native,1)!=WAIT_OBJECT_0) CHECK(GetTickCount64()-start<60000);
    if(report.error) fprintf(stderr,"guest step %lld\n",(long long)report.error);
    CHECK(!report.error && report.ready);
    CHECK(report.dmem_size==(uint64_t)dmem_mb<<20);
    CHECK(report.previous_save==expected_save);
    if(mode!=CRASH_IN_SAVE) expected_save=(uint64_t)boots;
    if(mode==PLAY) { /* it keeps running until the player leaves */
        const int64_t alive=report.alive;
        Sleep(30);
        if(memory_pressure) {
            Sleep(100); /* the pager is at work on its own */
        } else {
            CHECK(runtime_memory_page_out(ASSET)>=ASSET*3/4);
        }
        CHECK(!report.error);
        CHECK(report.alive!=alive && WaitForSingleObject(native,0)==WAIT_TIMEOUT);
    } else while(!runtime_guest_stop_requested()) { CHECK(GetTickCount64()-start<60000); Sleep(1); }
    const ULONGLONG began=GetTickCount64();
    while(!runtime_stop_request_terminal()) CHECK(GetTickCount64()-began<10000);
    while(WaitForSingleObject(native,1)!=WAIT_OBJECT_0) CHECK(GetTickCount64()-began<10000);
    CloseHandle(native);
    while(!runtime_thread_all_drained()) { CHECK(GetTickCount64()-began<10000); Sleep(1); }
    if(GetTickCount64()-began>slowest) slowest=GetTickCount64()-began;
    /* A crash reports failure to the library; both kinds of exit do not. */
    CHECK(mode==CRASH || mode==CRASH_IN_SAVE ? loader_status==-27 : loader_status==0);
#define UNTIL(x) do { const ULONGLONG t=GetTickCount64(); while(!(x)) { CHECK(GetTickCount64()-t<10000); Sleep(1); } } while(0)
    UNTIL(runtime_memory_stop_toggle_watcher()==0);
    UNTIL(runtime_memory_stop_paging()==0);
    CHECK(runtime_memory_clear_gpu_hooks_quiescent());
    runtime_services_clear_quiescent();
    runtime_content_clear_quiescent();
    CHECK(runtime_file_shutdown_quiescent());
    CHECK(runtime_savedata_shutdown_quiescent());
    CHECK(runtime_mutex_release_quiescent() && runtime_rwlock_release_quiescent() && runtime_sema_release_quiescent());
    CHECK(gow3_probe_release_loader_quiescent());
    CHECK(runtime_memory_release_guest_windows_quiescent() && runtime_memory_reset_low_cursor_quiescent());
    CHECK(gow3_probe_reset_loader_quiescent());
    CHECK(runtime_memory_reset_guest_windows_quiescent());
    CHECK(runtime_memory_reset_toggle_watcher()==0);
    CHECK(runtime_thread_reset_quiescent() && runtime_sema_reset_quiescent() && runtime_thread_reopen_quiescent());
    runtime_guest_stop_clear_quiescent();
}
static void usage(DWORD *handles,SIZE_T *bytes) {
    PROCESS_MEMORY_COUNTERS_EX m={.cb=sizeof(m)};
    GetProcessHandleCount(GetCurrentProcess(),handles);
    K32GetProcessMemoryInfo(GetCurrentProcess(),(PROCESS_MEMORY_COUNTERS *)&m,sizeof(m));
    *bytes=m.PrivateUsage;
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IONBF,0);
    snprintf(root,sizeof(root),"%s",argc>1 ? argv[1] : "loader-boot-data");
    compat_remove_tree(root);
    CreateDirectoryA(root,NULL);
    snprintf(boot_path,sizeof(boot_path),"%s/boot.bin",root);
    char swap[600],toggles[600];
    snprintf(swap,sizeof(swap),"%s/swap.bin",root); snprintf(toggles,sizeof(toggles),"%s/toggles.txt",root);
    _putenv_s("SPARTAN_UWP_SWAP_FILE",swap); _putenv_s("SPARTAN_TOGGLE_FILE",toggles);
    char asset[600];
    snprintf(asset,sizeof(asset),"%s/asset.bin",root);
    FILE *f=fopen(asset,"wb");
    CHECK(f);
    for(uint64_t i=0;i<ASSET/8;++i) put64(f,i*0x9E3779B97F4A7C15u);
    CHECK(!fclose(f));
    DWORD handles=0,handles_end=0; SIZE_T bytes=0,bytes_end=0;
    for(int round=0;round<ROUNDS;++round) {
        memory_pressure=0; boot(PLAY,5056); boot(QUIT,9216); boot(CRASH,5056); boot(CRASH_IN_SAVE,6144);
        memory_pressure=1; boot(PLAY,5056); boot(CRASH,5056);
        if(round==1) usage(&handles,&bytes);
    }
    usage(&handles_end,&bytes_end);
    printf("loader: %d boots, slowest stop %llu ms, handles %lu -> %lu, private memory %zu -> %zu KiB\n",
           boots,slowest,handles,handles_end,(size_t)bytes>>10,(size_t)bytes_end>>10);
    CHECK(handles_end<=handles+4);
    CHECK(bytes_end<=bytes+(8u<<20));
    compat_remove_tree(root);
    puts("PASS: loader, memory, native saves and crash containment over repeated boots");
    return 0;
}
