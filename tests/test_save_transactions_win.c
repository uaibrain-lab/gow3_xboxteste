/* Production save service, generation store, file table and save admission on
 * a real Windows directory, with real I/O failures. No game data needed. */
#include "../src/runtime_savedata.c"
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"FAIL line %d: %s (errno %d, error %lu)\n",__LINE__,#x,errno,GetLastError()); fflush(stderr); ExitProcess(1); } } while(0)

static volatile LONG stopped;
int runtime_guest_stop_requested(void) { return InterlockedCompareExchange(&stopped,0,0)!=0; }
void runtime_guest_stop_poll_safe(void) {}
int runtime_request_guest_stop(void) { InterlockedExchange(&stopped,1); return 1; }
__thread sigjmp_buf *runtime_fault_recover;
int runtime_memory_fault_boundary_safe(void) { return 1; }
int runtime_memory_is_mapped(uintptr_t a,uint64_t s) { (void)a; (void)s; return 1; }
void runtime_wait_begin(const char *k,const char *o,const void *a,const void *h,uintptr_t c) { (void)k; (void)o; (void)a; (void)h; (void)c; }
void runtime_wait_end(void) {}
static int32_t guest_errno_value;
int32_t *runtime_errno(void) { return &guest_errno_value; }
int32_t runtime_guest_errno(int e) { return e==ECANCELED ? 85 : e; } /* EXDEV is 18 on both sides */
const char *runtime_symbol(const char *n) { return n; }
uintptr_t runtime_lookup(const RuntimeExport *t,size_t n,const char *name) {
    for(size_t i=0;i<n;++i) if(!strcmp(t[i].name,name)) return (uintptr_t)t[i].function;
    return 0;
}
enum { RD=0, WR=1, RW=2, CREATE=0x200, TRUNC=0x400 }; /* FreeBSD open flags */
static char base_dir[512];
static int32_t open_save(uint32_t mode,MountResult *r) {
    DirName dir={"SLOT00"};
    Mount2 m={.user=1,.dir=&dir,.blocks=96,.mode=mode};
    return save_mount2(&m,r);
}
static void put(const char *mount,const char *name,const char *text) {
    char path[128]; snprintf(path,sizeof(path),"%s/%s",mount,name);
    int fd=(int)runtime_file_open(path,WR|CREATE|TRUNC,0644);
    CHECK(fd>=3);
    CHECK(runtime_file_write(fd,text,strlen(text))==(int64_t)strlen(text));
    CHECK(runtime_file_close(fd)==0);
}
static int holds(const char *name,const char *text) {
    MountResult r;
    if(open_save(MODE_RDONLY,&r)) return 0;
    char path[128],buffer[128]={0}; snprintf(path,sizeof(path),"%s/%s",r.point.data,name);
    int fd=(int)runtime_file_open(path,RD,0);
    int ok=fd>=3 && runtime_file_read(fd,buffer,sizeof(buffer)-1)==(int64_t)strlen(text) && !strcmp(buffer,text);
    if(fd>=3) runtime_file_close(fd);
    CHECK(save_umount(&r.point)==0);
    return ok;
}
static int both(const char *text) { return holds("a.dat",text) && holds("b.dat",text); }
static unsigned generations(void) {
    char pattern[700]; snprintf(pattern,sizeof(pattern),"%s/savedata/1/TEST00001/.arara-save/SLOT00/g-*",base_dir);
    WIN32_FIND_DATAA e; HANDLE h=FindFirstFileA(pattern,&e); unsigned n=0;
    if(h==INVALID_HANDLE_VALUE) return 0;
    do ++n; while(FindNextFileA(h,&e));
    FindClose(h); return n;
}
static void boot(void) {
    runtime_file_configure(base_dir,base_dir);
    runtime_savedata_configure("TEST00001");
    CHECK(save_initialize(NULL)==0);
}
static void teardown(void) {
    CHECK(runtime_file_shutdown_quiescent());
    CHECK(runtime_savedata_shutdown_quiescent());
    CHECK(runtime_stop_reset_quiescent());
    InterlockedExchange(&stopped,0);
}
static void save_all(const char *text) {
    MountResult r;
    CHECK(open_save(MODE_CREATE2|2,&r)==0);
    put(r.point.data,"a.dat",text); put(r.point.data,"b.dat",text);
    CHECK(save_umount(&r.point)==0);
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IONBF,0);
    snprintf(base_dir,sizeof(base_dir),"%s",argc>1 ? argv[1] : "save-test-data");
    compat_remove_tree(base_dir);
    boot();
    MountResult r;

    CHECK(open_save(MODE_RDONLY,&r)==ERR_NOT_FOUND);
    save_all("one");
    CHECK(both("one"));
    puts("save: create and commit two files");

    /* A write fails after the first file was already replaced in the stage. */
    CHECK(open_save(2,&r)==0);
    put(r.point.data,"a.dat","two");
    char path[128]; snprintf(path,sizeof(path),"%s/b.dat",r.point.data);
    int fd=(int)runtime_file_open(path,RD,0);
    CHECK(fd>=3);
    CHECK(runtime_file_write(fd,"two",3)<0); /* host refuses: read-only handle */
    CHECK(runtime_file_close(fd)==0);
    CHECK(save_umount(&r.point)==ERR_INTERNAL);  /* the game is told */
    CHECK(both("one"));                          /* both files, old version */
    save_all("three");                           /* and can save again */
    CHECK(both("three"));
    puts("save: failed write keeps the old version, next save works");

    /* The marker cannot be replaced at the last step of publication. */
    CHECK(open_save(2,&r)==0);
    put(r.point.data,"a.dat","four"); put(r.point.data,"b.dat","four");
    char marker[700]; snprintf(marker,sizeof(marker),"%s/savedata/1/TEST00001/.arara-save/SLOT00/current",base_dir);
    wchar_t wide[700]; MultiByteToWideChar(CP_UTF8,0,marker,-1,wide,700);
    HANDLE hold=CreateFileW(wide,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,0,NULL);
    CHECK(hold!=INVALID_HANDLE_VALUE);
    CHECK(save_umount(&r.point)==ERR_INTERNAL);
    CloseHandle(hold);
    CHECK(both("three"));
    save_all("five");
    CHECK(both("five"));
    puts("save: failed publication keeps the old version, next save works");

    /* An open descriptor is not a commit point. */
    CHECK(open_save(2,&r)==0);
    snprintf(path,sizeof(path),"%s/a.dat",r.point.data);
    fd=(int)runtime_file_open(path,WR|TRUNC,0);
    CHECK(fd>=3 && runtime_file_write(fd,"six",3)==3);
    CHECK(save_umount(&r.point)==ERR_BAD_MOUNTED);
    CHECK(!runtime_stop_request_terminal() && !runtime_guest_stop_requested()); /* exit deferred */
    CHECK(runtime_file_close(fd)==0);
    put(r.point.data,"b.dat","six");
    CHECK(!runtime_stop_request_terminal());   /* closed files, not yet committed */
    CHECK(save_umount(&r.point)==0);
    CHECK(both("six"));
    puts("save: exit waits for the commit, not for idle files");

    /* Renames and aliases stay inside one mount. */
    typedef int32_t (ABI *Rename)(const char *,const char *);
    Rename guest_rename=(Rename)runtime_file_resolve("sceKernelRename");
    CHECK(guest_rename);
    CHECK(open_save(2,&r)==0);
    snprintf(path,sizeof(path),"%s/a.dat",r.point.data);
    CHECK(guest_rename(path,"/data/stolen.dat")==(int32_t)0x80020012); /* EXDEV */
    static const char *const bad[]={"%s/../x","%s/.. /x","%s/a.dat.","%s/a.dat ","%s\\a.dat","%s/a.dat:s"};
    for(size_t i=0;i<sizeof(bad)/sizeof(*bad);++i) {
        snprintf(path,sizeof(path),bad[i],r.point.data);
        CHECK(runtime_file_open(path,WR|CREATE,0644)<0);
    }
    CHECK(save_umount(&r.point)==0);
    CHECK(both("six"));
    puts("save: cross-mount rename and path aliases rejected");

    /* Storage stays bounded over many saves. */
    for(int i=0;i<12;++i) { char t[16]; snprintf(t,sizeof(t),"n%d",i); save_all(t); CHECK(both(t)); }
    printf("save: %u generations on disk after 16 saves\n",generations());
    CHECK(generations()<=3);

    /* A writable descriptor outside a save (a log) does not block the exit. */
    int log=(int)runtime_file_open("/data/session.log",WR|CREATE,0644);
    CHECK(log>=3 && runtime_file_write(log,"x",1)==1);
    CHECK(runtime_stop_request_terminal());
    CHECK(runtime_file_open("/data/late.dat",WR|CREATE,0644)<0);
    CHECK(open_save(2,&r)!=0);
    teardown();
    puts("exit: open log file does not block it");

    /* Second session; the game dies in the middle of a save. */
    boot();
    CHECK(both("n11"));
    CHECK(open_save(2,&r)==0);
    put(r.point.data,"a.dat","lost");
    snprintf(path,sizeof(path),"%s/b.dat",r.point.data);
    fd=(int)runtime_file_open(path,WR|TRUNC,0);
    CHECK(fd>=3);
    InterlockedExchange(&stopped,1);            /* what a contained fault publishes */
    CHECK(runtime_stop_request_terminal());
    teardown();
    boot();
    CHECK(both("n11"));
    save_all("after");
    CHECK(both("after") && generations()<=3);   /* the abandoned stage is gone */
    puts("exit: crash during a save keeps the old version and reaches a third session");

    /* The player leaves an unfinished save behind. */
    CHECK(open_save(2,&r)==0);
    put(r.point.data,"a.dat","unfinished");
    CHECK(!runtime_stop_request_terminal());
    CHECK(runtime_stop_request_discard());
    teardown();
    boot();
    CHECK(both("after"));
    CHECK(runtime_stop_request_terminal());
    teardown();
    compat_remove_tree(base_dir);
    puts("PASS: save transactions");
    return 0;
}
