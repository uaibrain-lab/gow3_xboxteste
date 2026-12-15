/* Guest file system: PS4 mount points mapped onto host directories.
 *   /app0, /hostapp  -> game package root (read-only by convention)
 *   /temp0, /download0, /data, and mounts added by SaveData -> user directory
 * Guest descriptors are small integers in our own table; stdio 0-2 pass through.
 * Paths containing ".." components are rejected rather than normalized. */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_stop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
/* 64-bit sizes and times; directories are never opened as CRT descriptors. */
typedef struct _stat64 HostStat;
#define host_stat(path,s) _stat64(path,s)
#define host_fstat(fd,s) _fstat64(fd,s)
#define host_lseek _lseeki64
#define O_DIRECTORY 0x40000000 /* spartanport marker, removed before _open */
#else
typedef struct stat HostStat;
#define host_stat(path,s) stat(path,s)
#define host_fstat(fd,s) fstat(fd,s)
#define host_lseek lseek
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define MAX_FILES 1024
#define MAX_MOUNTS 32

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink;
    uint32_t uid, gid, rdev;
    GuestTimespec atime, mtime, ctime;
    int64_t size, blocks;
    uint32_t blksize, flags, gen;
    int32_t lspare;
    GuestTimespec birthtime;
} GuestStat;
_Static_assert(sizeof(GuestStat)==120,"FreeBSD stat layout");

typedef struct { char *names; size_t count, *offsets; unsigned char *types; } Listing;
typedef struct { int used, host, writable; Listing *dir; size_t position; char path[512]; } File;
typedef struct { char guest[64]; char host[768]; int read_only, save_transaction, dirty_lease, publishing, failed; } Mount;
static File files[MAX_FILES];
static unsigned char file_reserved[MAX_FILES];
static Mount mounts[MAX_MOUNTS];
static size_t mount_count, opens, reads, writes, missing;
static uint64_t bytes_read;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
#ifdef GOW3_EMBEDDED_HOST
/* One operation at a time per guest descriptor, not a global I/O lock.
 * Close cannot recycle the CRT handle while an operation is in flight. */
static SRWLOCK fd_operation[MAX_FILES];
/* Keep used/path published until durable close finishes. This separate
 * marker also prevents a quiescent release from closing an in-flight FD. */
static unsigned char file_closing[MAX_FILES];
/* Mount lifetime covers path translation through actual I/O publication.
 * Lock order: save service -> mount lifetime -> file table -> mutation gate.
 * No file descriptor operation takes the mount lifetime lock. */
static SRWLOCK mount_lifetime=SRWLOCK_INIT;
#endif
#ifdef GOW3_UWP
/* Failed writes, flushes and closes. Diagnostic: each one also marks the save
 * mount it belongs to, whose stage is then discarded instead of published. An
 * error elsewhere (scratch files, a removed USB drive) condemns no save. */
static size_t durable_failures;
static void durable_failure_locked(const char *guest) {
    ++durable_failures;
    for(size_t i=0;i<mount_count;++i) {
        const size_t n=strlen(mounts[i].guest);
        if(mounts[i].save_transaction && !strncmp(guest,mounts[i].guest,n) &&
           (!guest[n] || guest[n]=='/')) mounts[i].failed=1;
    }
}
static void durable_failure(const char *guest) {
    const int saved=errno;
    pthread_mutex_lock(&lock);
    durable_failure_locked(guest);
    pthread_mutex_unlock(&lock);
    errno=saved;
}
#endif

/* Opt-in diagnostics: separate time in the host read from guest-page copying.
 * Totals may overlap across threads; they are not a frame-time decomposition. */
static uint64_t io_calls,io_bytes,io_small,io_host_calls,io_host_small;
static uint64_t io_total_ns,io_host_ns,io_copy_ns,io_mapping_ns,io_max_ns,io_host_max_ns;
static int io_profile_enabled(void) {
    static int state;
    int enabled=__atomic_load_n(&state,__ATOMIC_RELAXED);
    if(!enabled) {
        const char *value=getenv("SPARTAN_IO_STATS");
        enabled=value&&*value=='1' ? 2 : 1;
        __atomic_store_n(&state,enabled,__ATOMIC_RELAXED);
    }
    return enabled==2;
}
static uint64_t io_now(void) {
    if(!io_profile_enabled()) return 0;
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC,&time);
    return (uint64_t)time.tv_sec*UINT64_C(1000000000)+(uint64_t)time.tv_nsec;
}
static void io_max(uint64_t *counter,uint64_t value) {
    uint64_t old=__atomic_load_n(counter,__ATOMIC_RELAXED);
    while(old<value&&!__atomic_compare_exchange_n(counter,&old,value,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}
static void io_finished(uint64_t start,uint64_t requested,int64_t result) {
    if(!start) return;
    const uint64_t elapsed=io_now()-start;
    __atomic_add_fetch(&io_calls,1,__ATOMIC_RELAXED);
    if(result>0) __atomic_add_fetch(&io_bytes,(uint64_t)result,__ATOMIC_RELAXED);
    if(requested<=4096) __atomic_add_fetch(&io_small,1,__ATOMIC_RELAXED);
    __atomic_add_fetch(&io_total_ns,elapsed,__ATOMIC_RELAXED);
    io_max(&io_max_ns,elapsed);
}
void runtime_file_profile_report(void) {
    if(!io_profile_enabled()) return;
#define IO_TAKE(value) __atomic_exchange_n(&(value),0,__ATOMIC_RELAXED)
    const uint64_t calls=IO_TAKE(io_calls),bytes=IO_TAKE(io_bytes),small=IO_TAKE(io_small);
    const uint64_t host_calls=IO_TAKE(io_host_calls),host_small=IO_TAKE(io_host_small);
    const uint64_t total=IO_TAKE(io_total_ns),host=IO_TAKE(io_host_ns),copy=IO_TAKE(io_copy_ns),mapping=IO_TAKE(io_mapping_ns);
    const uint64_t peak=IO_TAKE(io_max_ns),host_peak=IO_TAKE(io_host_max_ns);
    printf("IO profile: t=%.3f reads=%llu bytes=%llu small4K=%llu host_reads=%llu host_small4K=%llu total=%.3f host=%.3f copy=%.3f mapping=%.3f max=%.3f host_max=%.3f ms\n",
        io_now()/1e9,(unsigned long long)calls,(unsigned long long)bytes,(unsigned long long)small,
        (unsigned long long)host_calls,(unsigned long long)host_small,total/1e6,host/1e6,copy/1e6,mapping/1e6,peak/1e6,host_peak/1e6);
#undef IO_TAKE
}

static int mount_access_impl(const char *guest,const char *host,int read_only,int save_transaction,int dirty) {
    if(!guest || !host || !*guest || !*host || strlen(guest)>=64 || strlen(host)>=sizeof(mounts[0].host)) return -1;
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
        /* Never replace a live save mount, even with an identical name. */
        if(save_transaction || mounts[i].save_transaction) { pthread_mutex_unlock(&lock); return -1; }
        snprintf(mounts[i].host,sizeof(mounts[i].host),"%s",host);
        mounts[i].read_only=read_only;
        pthread_mutex_unlock(&lock); return 0;
    }
    if (mount_count==MAX_MOUNTS || strlen(guest)>=64 || strlen(host)>=sizeof(mounts[0].host)) { pthread_mutex_unlock(&lock); return -1; }
#ifdef GOW3_EMBEDDED_HOST
    if(dirty && !runtime_stop_begin_mutation()) { pthread_mutex_unlock(&lock); return -1; }
#endif
    mounts[mount_count]=(Mount){0};
    mounts[mount_count].save_transaction=save_transaction;
    mounts[mount_count].dirty_lease=dirty;
    snprintf(mounts[mount_count].guest,64,"%s",guest);
    snprintf(mounts[mount_count].host,sizeof(mounts[mount_count].host),"%s",host);
    mounts[mount_count].read_only=read_only;
    ++mount_count;
    pthread_mutex_unlock(&lock);
    return 0;
}
int runtime_file_mount_access(const char *guest,const char *host,int read_only) {
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockExclusive(&mount_lifetime);
#endif
    int result=mount_access_impl(guest,host,read_only,0,0);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockExclusive(&mount_lifetime);
#endif
    return result;
}
#ifdef GOW3_EMBEDDED_HOST
int runtime_file_mount_save(const char *guest,const char *host,int read_only,int created) {
    AcquireSRWLockExclusive(&mount_lifetime);
    int result=mount_access_impl(guest,host,read_only,1,created);
    ReleaseSRWLockExclusive(&mount_lifetime);
    return result;
}
static int mark_mount_dirty_locked(Mount *m) {
    if(m->publishing) return EBUSY;
    if(m->read_only) return EROFS;
    if(m->save_transaction && !m->dirty_lease) {
        if(!runtime_stop_begin_mutation()) return ECANCELED;
        m->dirty_lease=1;
    }
    return 0;
}
int runtime_file_mark_save_dirty(const char *guest) {
    int result=ENOENT;
    pthread_mutex_lock(&lock);
    for(size_t i=0;i<mount_count;++i) if(mounts[i].save_transaction && !strcmp(mounts[i].guest,guest)) {
        result=mark_mount_dirty_locked(&mounts[i]); break;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
#endif
int runtime_file_mount(const char *guest,const char *host) {
    return runtime_file_mount_access(guest,host,0);
}
#ifdef GOW3_EMBEDDED_HOST
/* The guest's unmount is the save transaction's commit boundary. Exclude
 * concurrent path I/O and require every descriptor to have closed.
 * EBUSY: still mounted. Any other result unmounts and ends the lease: 0 when
 * a dirty mount was published (or a clean one needed nothing), EIO when its
 * stage must be discarded. A failed save is reported to the game, keeps the
 * previous version, and leaves the player able to save again and to exit. */
int runtime_file_unmount_save(const char *guest,int (*publish)(void *),void *context) {
    int result=ENOENT;
    AcquireSRWLockExclusive(&mount_lifetime);
    pthread_mutex_lock(&lock);
    for(size_t i=0;i<mount_count;++i) {
        Mount *m=&mounts[i];
        if(!m->save_transaction || strcmp(m->guest,guest)) continue;
        result=0;
        const size_t n=strlen(m->guest);
        for(int fd=3;fd<MAX_FILES;++fd) {
            const File *f=&files[fd];
            if(f->used && !strncmp(f->path,m->guest,n) &&
               (!f->path[n] || f->path[n]=='/')) { result=EBUSY; break; }
        }
        if(result) break;
        if(m->dirty_lease) {
            if(!publish || m->failed) result=EIO;
            else {
                /* All mount table writers take mount_lifetime exclusively.
                 * Keep the dirty lease and stable slot while flushing the
                 * generation, but let independent FD operations progress.
                 * Direct read-only translations also reject this mount
                 * until publication completes. */
                m->publishing=1;
                pthread_mutex_unlock(&lock);
                int published=publish(context);
                pthread_mutex_lock(&lock);
                m->publishing=0;
                if(!published) result=EIO;
            }
        }
        if(m->dirty_lease) runtime_stop_end_mutation();
        *m=mounts[--mount_count];
        break;
    }
    pthread_mutex_unlock(&lock);
    ReleaseSRWLockExclusive(&mount_lifetime);
    return result;
}
#endif
void runtime_file_unmount(const char *guest) {
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockExclusive(&mount_lifetime);
#endif
    pthread_mutex_lock(&lock);
    for (size_t i=0;i<mount_count;++i) if (!strcmp(mounts[i].guest,guest)) {
#ifdef GOW3_EMBEDDED_HOST
        if(mounts[i].dirty_lease) runtime_stop_end_mutation();
#endif
        mounts[i]=mounts[--mount_count]; break;
    }
    pthread_mutex_unlock(&lock);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockExclusive(&mount_lifetime);
#endif
}
static char user_root[512]="user";
const char *runtime_file_user_dir(void) { return user_root; }
void runtime_file_configure(const char *app0,const char *user) {
    char path[600];
    snprintf(user_root,sizeof(user_root),"%s",user);
    runtime_file_mount("/app0",app0);
    runtime_file_mount("/hostapp",app0);
    const char *writable[]={"temp0","download0","data"};
    mkdir(user,0755);
    for (int i=0;i<3;++i) {
        snprintf(path,sizeof(path),"%s/%s",user,writable[i]);
        mkdir(path,0755);
        char guest[32]; snprintf(guest,sizeof(guest),"/%s",writable[i]);
        runtime_file_mount(guest,path);
    }
}
/* Resolve a guest path to a host path; returns 0 or a host errno. */
static int translate_mount(const char *guest,char *out,size_t size,int mutation,char mount[64]) {
    if (!guest || !*guest) return ENOENT;
    char buffer[1024];
    int n=guest[0]!='/' ? snprintf(buffer,sizeof(buffer),"/app0/%s",guest)
                       : snprintf(buffer,sizeof(buffer),"%s",guest);
    if(n<0 || (size_t)n>=sizeof(buffer)) return ENAMETOOLONG;
#ifdef _WIN32
    /* Do not let Win32 separators or alternate streams bypass the mount
     * boundary and the save transaction accounting. */
    if(strchr(buffer,'\\') || strchr(buffer,':')) return EACCES;
#endif
    for (const char *p=buffer;(p=strstr(p,".."));p+=2)
        if ((p==buffer || p[-1]=='/') && (p[2]==0 || p[2]=='/')) return EACCES;
#ifdef _WIN32
    /* Win32 drops trailing dots and spaces from a component, so ".. " would
     * still climb out of the mount and "data." would alias "data". */
    for (const char *p=buffer+1;*p;++p)
        if ((*p=='.' || *p==' ') && (!p[1] || p[1]=='/') && !(*p=='.' && p[-1]=='/')) return EACCES;
#endif
    pthread_mutex_lock(&lock);
    size_t best=0; Mount *m=NULL;
    for (size_t i=0;i<mount_count;++i) {
        size_t n=strlen(mounts[i].guest);
        if (!strncmp(buffer,mounts[i].guest,n) && (buffer[n]=='/' || !buffer[n]) && n>best) { best=n; m=&mounts[i]; }
    }
    int result=0;
    if (!m) result=ENOENT;
    else if(m->publishing) result=EBUSY;
    else if(mutation && m->read_only) result=EROFS;
    else if ((size_t)snprintf(out,size,"%s%s",m->host,buffer+best)>=size) result=ENAMETOOLONG;
#ifdef GOW3_EMBEDDED_HOST
    else if(mutation) result=mark_mount_dirty_locked(m);
#endif
    if (!result && mount) snprintf(mount,64,"%s",m->guest);
    pthread_mutex_unlock(&lock);
    if (result==ENOENT) fprintf(stderr,"Runtime: no mount for guest path %s\n",guest);
    return result;
}
static int translate_access(const char *guest,char *out,size_t size,int mutation) {
    return translate_mount(guest,out,size,mutation,NULL);
}
static int translate(const char *guest,char *out,size_t size) { return translate_access(guest,out,size,0); }
static int host_flags(int flags) {
    int r;
    switch (flags&3) { case 0: r=O_RDONLY; break; case 1: r=O_WRONLY; break; default: r=O_RDWR; }
    if (flags&0x4) r|=O_NONBLOCK;
    if (flags&0x8) r|=O_APPEND;
    if (flags&0x80) r|=O_SYNC;
    if (flags&0x200) r|=O_CREAT;
    if (flags&0x400) r|=O_TRUNC;
    if (flags&0x800) r|=O_EXCL;
    if (flags&0x20000) r|=O_DIRECTORY;
#ifdef _WIN32
    r|=O_BINARY;
#endif
    return r|O_CLOEXEC;
}
static void free_listing(Listing *l) { if (l) { free(l->names); free(l->offsets); free(l->types); free(l); } }
static Listing *list_directory(const char *path) {
    DIR *d=opendir(path);
    if (!d) return NULL;
    Listing *l=calloc(1,sizeof(*l));
    if(!l) { closedir(d); errno=ENOMEM; return NULL; }
    size_t capacity=0,bytes=0,cap_names=0;
    struct dirent *e;
    while (l && (e=readdir(d))) {
        size_t n=strlen(e->d_name)+1;
        if (l->count==capacity) {
            if(capacity>SIZE_MAX/2) goto oom;
            size_t next=capacity ? capacity*2 : 64;
            if(next>SIZE_MAX/sizeof(size_t)) goto oom;
            void *offsets=realloc(l->offsets,next*sizeof(size_t));
            if(!offsets) goto oom;
            l->offsets=offsets;
            void *types=realloc(l->types,next);
            if(!types) goto oom;
            l->types=types;
            capacity=next;
        }
        if(n>SIZE_MAX-bytes) goto oom;
        if (bytes+n>cap_names) {
            size_t need=bytes+n;
            size_t next=need<=SIZE_MAX/2 ? need*2 : need;
            void *names=realloc(l->names,next);
            if(!names) goto oom;
            l->names=names; cap_names=next;
        }
        memcpy(l->names+bytes,e->d_name,n);
        l->offsets[l->count]=bytes;
#ifdef _WIN32
        /* MinGW's dirent has no d_type. */
        char child[1100]; HostStat entry;
        snprintf(child,sizeof(child),"%s/%s",path,e->d_name);
        l->types[l->count]=host_stat(child,&entry) ? 0 : S_ISDIR(entry.st_mode) ? 4 : S_ISREG(entry.st_mode) ? 8 : 0;
#else
        unsigned char type=e->d_type;
        if (type==DT_LNK || type==DT_UNKNOWN) {
            struct stat entry;
            if (!fstatat(dirfd(d),e->d_name,&entry,0))
                type=S_ISDIR(entry.st_mode) ? DT_DIR : S_ISREG(entry.st_mode) ? DT_REG : type;
        }
        l->types[l->count]=type==DT_DIR ? 4 : type==DT_REG ? 8 : type==DT_LNK ? 10 : 0;
#endif
        ++l->count; bytes+=n;
    }
    closedir(d);
    return l;
oom:
    closedir(d);
    free_listing(l);
    errno=ENOMEM;
    return NULL;
}
static void convert_stat(const HostStat *s,GuestStat *g) {
    memset(g,0,sizeof(*g));
    g->dev=(uint32_t)s->st_dev; g->ino=(uint32_t)s->st_ino;
    g->nlink=(uint16_t)s->st_nlink;
    g->size=s->st_size;
#ifdef _WIN32
    /* FreeBSD mode bits: directories rwxr-xr-x, files rw-r--r--. */
    g->mode=(uint16_t)(S_ISDIR(s->st_mode) ? 0040755 : 0100644);
    g->blocks=(s->st_size+511)/512; g->blksize=4096;
    g->atime=(GuestTimespec){s->st_atime,0};
    g->mtime=(GuestTimespec){s->st_mtime,0};
    g->ctime=(GuestTimespec){s->st_ctime,0};
#else
    g->mode=(uint16_t)s->st_mode;
    g->blocks=s->st_blocks; g->blksize=(uint32_t)s->st_blksize;
    g->atime=(GuestTimespec){s->st_atim.tv_sec,s->st_atim.tv_nsec};
    g->mtime=(GuestTimespec){s->st_mtim.tv_sec,s->st_mtim.tv_nsec};
    g->ctime=(GuestTimespec){s->st_ctim.tv_sec,s->st_ctim.tv_nsec};
#endif
    g->birthtime=g->ctime;
}
static File *get(int fd) {
    if (fd<3 || fd>=MAX_FILES || !files[fd].used) return NULL;
    return &files[fd];
}
/* SPARTAN_AUDIO_TRACE=1: sound file opens and failed reads (missing game sounds). */
static int audio_trace(void) { static int v=-1; if (v<0) { const char *e=getenv("SPARTAN_AUDIO_TRACE"); v=e && e[0]=='1'; } return v; }
/* Game mounts (including linked mod overlays) are read-only. Saves use other mounts. */
static int game_path(const char *p) {
    if (!p || !*p) return 0;
    if (*p!='/') return 1;
    return (!strncmp(p,"/app0",5) && (!p[5] || p[5]=='/')) ||
           (!strncmp(p,"/hostapp",8) && (!p[8] || p[8]=='/'));
}
/* All operations return >=0 or -(host errno); wrappers adapt the convention. */
static int64_t do_open_impl(const char *guest,int flags,int mode,int fd) {
    if((flags&3)==3) return -EINVAL;
    if (game_path(guest) && (flags & (3|0x8|0x200|0x400|0x800))) return -EROFS;
    char path[1024];
    int e=translate_access(guest,path,sizeof(path),(flags & (3|0x8|0x200|0x400|0x800))!=0);
    if (e) return -e;
#ifdef _WIN32
    /* Windows cannot open a directory as a CRT descriptor: directories are listings only. */
    (void)mode;
    HostStat s;
    Listing *dir=NULL;
    int host=-1;
    if (!host_stat(path,&s) && S_ISDIR(s.st_mode)) {
        if (flags&3) return -EISDIR;
        if (!(dir=list_directory(path))) return -(errno ? errno : EACCES);
    } else if (flags&0x20000) {
        e=errno==ENOENT ? ENOENT : ENOTDIR;
        if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
        return -e;
    } else {
        host=open(path,host_flags(flags)&~O_DIRECTORY,_S_IREAD|_S_IWRITE);
        if (host<0) {
            e=errno;
            if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
            return -e;
        }
        if (host_fstat(host,&s)) memset(&s,0,sizeof(s));
    }
#else
    int host=open(path,host_flags(flags),mode ? mode : 0644);
    if (host<0) {
        e=errno;
        if (e==ENOENT) { ++missing; printf("Runtime: open(%s) -> not found\n",guest); }
        return -e;
    }
    struct stat s;
    Listing *dir=NULL;
    if (!fstat(host,&s) && S_ISDIR(s.st_mode)) {
        dir=list_directory(path);
        if(!dir) { int err=errno ? errno : EACCES; close(host); return -err; }
    }
#endif
    pthread_mutex_lock(&lock);
    files[fd]=(File){.used=1,.host=host,.dir=dir,.writable=(flags&3)!=0};
    snprintf(files[fd].path,sizeof(files[fd].path),"%s",guest);
    ++opens;
    pthread_mutex_unlock(&lock);
    if (audio_trace() && strstr(guest,"sound/")) printf("Audio trace: open(%s) -> fd %d, %lld bytes\n",guest,fd,(long long)s.st_size);
    const char *mod_trace=getenv("SPARTAN_MOD_TRACE"), *mod_root=getenv("SPARTAN_MODS_DIR");
    if (mod_trace && mod_trace[0]=='1' && mod_root) {
        char actual[PATH_MAX],root[PATH_MAX];
        static unsigned traced;
        if (realpath(path,actual) && realpath(mod_root,root)) {
            size_t n=strlen(root);
            if (!strncmp(actual,root,n) && (actual[n]=='/' || actual[n]=='\\') &&
                __atomic_fetch_add(&traced,1,__ATOMIC_RELAXED)<32)
                printf("Mods: open %s -> %s\n",guest,actual);
        }
    }
    return fd;
}
static int64_t do_open(const char *guest,int flags,int mode) {
#ifdef GOW3_EMBEDDED_HOST
    /* The lease covers creation and truncation only. A writable descriptor on
     * a save mount is covered by that mount's dirty lease; one anywhere else
     * (logs, caches) may stay open for the whole session and must not keep
     * the player from exiting. Teardown flushes and closes it. */
    const int mutation=(flags & (3|0x8|0x200|0x400|0x800))!=0;
    if(mutation && !runtime_stop_begin_mutation()) return -ECANCELED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockShared(&mount_lifetime);
#endif
    /* Reserve before host I/O: EMFILE must never truncate/create a file.
     * Unpublished reservations are invisible to descriptor operations. */
    pthread_mutex_lock(&lock);
    int fd=-1;
    for(int i=3;i<MAX_FILES;++i) if(!files[i].used && !file_reserved[i]) {
        file_reserved[i]=1;
        fd=i;
        break;
    }
    pthread_mutex_unlock(&lock);
    int64_t r=fd<0 ? -EMFILE : do_open_impl(guest,flags,mode,fd);
    if(fd>=0) {
        pthread_mutex_lock(&lock);
        file_reserved[fd]=0;
        pthread_mutex_unlock(&lock);
    }
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockShared(&mount_lifetime);
#endif
#ifdef GOW3_EMBEDDED_HOST
    if(mutation) runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t fd_close_serialized(int fd) {
    if (fd>=0 && fd<3) return 0;
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    if (!f) { pthread_mutex_unlock(&lock); return -EBADF; }
#ifdef GOW3_EMBEDDED_HOST
    /* do_close holds fd_operation[fd]. Keep the slot occupied and path
     * visible to save unmount throughout fsync/close. Independent FDs
     * and path lookups must not wait on this descriptor's disk I/O. */
    file_closing[fd]=1;
    pthread_mutex_unlock(&lock);
#endif
    int error=0;
    if (f->host>=0) {
#ifdef GOW3_UWP
        if (f->writable && fsync(f->host)) error=errno ? errno : EIO;
#endif
        if (close(f->host) && !error) error=errno ? errno : EIO;
    }
    free_listing(f->dir);
#ifdef GOW3_EMBEDDED_HOST
    pthread_mutex_lock(&lock);
#endif
#ifdef GOW3_UWP
    /* Before clearing the slot: unmount must see either the descriptor or
     * its failure. */
    if(error) durable_failure_locked(f->path);
#endif
#ifdef GOW3_EMBEDDED_HOST
    file_closing[fd]=0;
#endif
    *f=(File){0};
    pthread_mutex_unlock(&lock);
    return error ? -error : 0;
}
#ifdef GOW3_UWP
/* After all guest and HLE file users have stopped. Do not close host stdio.
 * 0 only while an operation is in flight. A flush that fails here is logged:
 * nothing unpublished becomes a save, so it must not trap the player in a
 * teardown that can never complete. */
int runtime_file_shutdown_quiescent(void) {
#ifdef GOW3_EMBEDDED_HOST
    /* A pending generation publish or path operation is not quiescent.
     * Never wait behind it while holding the release coordinator. */
    if(!TryAcquireSRWLockExclusive(&mount_lifetime)) return 0;
#endif
    pthread_mutex_lock(&lock);
    for (int fd=3;fd<MAX_FILES;++fd) {
        if(file_reserved[fd]
#ifdef GOW3_EMBEDDED_HOST
           || file_closing[fd]
#endif
        ) {
            pthread_mutex_unlock(&lock);
#ifdef GOW3_EMBEDDED_HOST
            ReleaseSRWLockExclusive(&mount_lifetime);
#endif
            return 0;
        }
    }
    for (int fd=3;fd<MAX_FILES;++fd) {
        File *f=&files[fd];
        if (!f->used) continue;
        if (f->host>=0) {
            int failed=f->writable && fsync(f->host);
            if (close(f->host)) failed=1;
            if (failed) {
                ++durable_failures;
                fprintf(stderr,"Runtime: %s could not be flushed at exit\n",f->path);
            }
        }
        free_listing(f->dir);
        *f=(File){0};
    }
#ifdef GOW3_EMBEDDED_HOST
    for(size_t i=0;i<mount_count;++i)
        if(mounts[i].dirty_lease) runtime_stop_end_mutation();
#endif
    if (durable_failures) fprintf(stderr,"Runtime: %zu file flush or write failures in this session\n",durable_failures);
    durable_failures=0;
    memset(mounts,0,sizeof(mounts));
    mount_count=0;
    snprintf(user_root,sizeof(user_root),"user");
    pthread_mutex_unlock(&lock);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockExclusive(&mount_lifetime);
#endif
    return 1;
}
#endif
static int host_fd(int fd) {
    if (fd>=0 && fd<3) return fd;
    File *f=get(fd);
    return f ? f->host : -1;
}
#ifdef _WIN32
/* The CRT reads and writes at most INT_MAX bytes per call. */
static ssize_t host_read(int h,void *buffer,uint64_t size) { return read(h,buffer,(unsigned)(size>0x7ffff000 ? 0x7ffff000 : size)); }
static ssize_t host_write(int h,const void *buffer,uint64_t size) { return write(h,buffer,(unsigned)(size>0x7ffff000 ? 0x7ffff000 : size)); }
#else
#define host_read read
#define host_write write
#endif
static ssize_t measured_read(int handle,void *buffer,uint64_t size,int64_t offset,int positioned) {
    const uint64_t start=io_now();
    const ssize_t result=positioned ? pread(handle,buffer,size,offset) : host_read(handle,buffer,size);
    const int error=errno;
    if(start) {
        const uint64_t elapsed=io_now()-start;
        __atomic_add_fetch(&io_host_calls,1,__ATOMIC_RELAXED);
        if(size<=4096) __atomic_add_fetch(&io_host_small,1,__ATOMIC_RELAXED);
        __atomic_add_fetch(&io_host_ns,elapsed,__ATOMIC_RELAXED);
        io_max(&io_host_max_ns,elapsed);
    }
    errno=error;
    return result;
}
/* Pages of the destination may be write-protected for GPU tracking: the kernel's copy then
 * fails with EFAULT instead of faulting to our handler. A user-mode write to each page first
 * goes through the handler, which unprotects it (and records the upcoming write). */
static void touch_for_write(void *buffer,uint64_t size) {
    if (!size) return;
    uintptr_t p=(uintptr_t)buffer & ~(uintptr_t)4095, end=(uintptr_t)buffer+size;
    for (; p<end; p+=4096) {
        volatile unsigned char *b=(volatile unsigned char *)(p<(uintptr_t)buffer ? (uintptr_t)buffer : p);
        *b=*b;
    }
}
#ifdef GOW3_UWP
static int mapped_io_buffer(void *buffer,uint64_t size) {
    const uint64_t start=io_now();
    const int mapped=runtime_memory_is_mapped((uintptr_t)buffer,size);
    if(start) __atomic_add_fetch(&io_mapping_ns,io_now()-start,__ATOMIC_RELAXED);
    return mapped;
}
/* The kernel does not fault our pages back in. Copies through a bounded host
 * buffer do, and cannot race a pager unmapping a buffer during kernel I/O. */
static ssize_t paged_io(int handle,void *buffer,uint64_t size,int64_t offset,int positioned,int writing) {
    if(size>0x7ffff000) size=0x7ffff000;
    size_t capacity=(size_t)(size>(UINT64_C(1)<<20) ? (UINT64_C(1)<<20) : size);
    if(!capacity) return 0;
    unsigned char *bounce=malloc(capacity);
    if(!bounce) { errno=ENOMEM; return -1; }
    uint64_t total=0;
    int error=0;
    while(total<size) {
        size_t count=(size_t)(size-total<capacity ? size-total : capacity);
        if(writing) memcpy(bounce,(const unsigned char *)buffer+total,count);
        ssize_t n=writing ? (positioned ? pwrite(handle,bounce,count,offset+(int64_t)total) : host_write(handle,bounce,count))
                          : measured_read(handle,bounce,count,offset+(int64_t)total,positioned);
        if(n<0) { error=errno; break; }
        if(!n) break;
        if(!writing) {
            const uint64_t start=io_now();
            memcpy((unsigned char *)buffer+total,bounce,(size_t)n);
            if(start) __atomic_add_fetch(&io_copy_ns,io_now()-start,__ATOMIC_RELAXED);
        }
        total+=(uint64_t)n;
        if((size_t)n<count) break;
    }
    free(bounce);
    if(!total&&error) { errno=error; return -1; }
    return (ssize_t)total;
}
int runtime_file_paged_selftest(void *buffer,uint64_t size) {
    const char *root=getenv("SPARTAN_GPU_USER_DIR");
    if(!root) return 1;
    char path[4096];
    snprintf(path,sizeof(path),"%s/spartanport-pager-io-selftest.bin",root);
    FILE *file=fopen(path,"w+b");
    if(!file) return 2;
    int fd=fileno(file),result=0;
    if(paged_io(fd,buffer,size,0,1,1)!=(ssize_t)size) result=3;
    if(!result) {
        memset(buffer,0,(size_t)size);
        if(paged_io(fd,buffer,size,0,1,0)!=(ssize_t)size) result=4;
    }
    fclose(file); remove(path);
    return result;
}
#endif
/* SPARTAN_READ_FAULT_EVERY=N (developer test of the retries below): every Nth read fails, the one after it
 * returns half of what was asked. */
static unsigned read_fault_every(void) {
    static int v=-1;
    if (v<0) { const char *e=getenv("SPARTAN_READ_FAULT_EVERY"); v=e ? atoi(e) : 0; if (v<0) v=0; }
    return (unsigned)v;
}
static ssize_t read_once(int h,void *buffer,uint64_t size,int64_t offset,int positioned) {
    if (read_fault_every()) {
        static unsigned count;
        const unsigned n=__atomic_add_fetch(&count,1,__ATOMIC_RELAXED)%read_fault_every();
        if (n==0) { errno=EIO; return -1; }
        if (n==1 && size>1) size/=2;
    }
#ifdef GOW3_UWP
    if(mapped_io_buffer(buffer,size)) return paged_io(h,buffer,size,offset,positioned,0);
#endif
    touch_for_write(buffer,size);
    return measured_read(h,buffer,size,offset,positioned);
}
static void pause_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t={(time_t)(ms/1000),(long)(ms%1000)*1000000L};
    nanosleep(&t,NULL);
#endif
}
/* A read that fails, or returns less than asked before the end of the file, is tried again three times (10, 50 and
 * 100 ms later) and logged: a game waiting for data that never arrives looks hung. */
static ssize_t read_retrying(int fd,int h,void *buffer,uint64_t size,int64_t offset,int positioned) {
    ssize_t n=read_once(h,buffer,size,offset,positioned);
    if (n>=0 && (uint64_t)n==size) return n;
    static const unsigned waits[]={10,50,100};
    const int64_t start=positioned ? offset : (int64_t)host_lseek(h,0,SEEK_CUR)-(n>0 ? n : 0);
    const char *path=fd>=3 && fd<MAX_FILES ? files[fd].path : "?";
    uint64_t total=n>0 ? (uint64_t)n : 0;
    int error=n<0 ? errno : 0;
    for (int attempt=0;;++attempt) {
        if (!error) {
            HostStat s;
            if (host_fstat(h,&s) || start+(int64_t)total>=(int64_t)s.st_size) return (ssize_t)total; /* end of file */
        }
        char what[96];
        if (error) snprintf(what,sizeof(what),"error %d (%s)",error,strerror(error));
        else snprintf(what,sizeof(what),"%llu bytes short",(unsigned long long)(size-total));
        if (attempt==3) {
            printf("File read: %s, %llu bytes at %lld: %s after 3 more tries\n",path,(unsigned long long)size,(long long)start,what);
            break;
        }
        printf("File read: %s, %llu bytes at %lld: %s, trying again in %u ms\n",path,(unsigned long long)size,(long long)start,what,waits[attempt]);
        pause_ms(waits[attempt]);
        const ssize_t more=read_once(h,(unsigned char *)buffer+total,size-total,start+(int64_t)total,positioned);
        if (more<0) { error=errno; continue; }
        error=0;
        total+=(uint64_t)more;
        if (total==size) {
            printf("File read: %s, %llu bytes at %lld: complete on try %d\n",path,(unsigned long long)size,(long long)start,attempt+2);
            return (ssize_t)total;
        }
    }
    if (!total && error) { errno=error; return -1; }
    return (ssize_t)total;
}
static int64_t fd_read_serialized(int fd,void *buffer,uint64_t size) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    const uint64_t start=io_now();
    runtime_wait_begin("file read",fd>=3 && fd<MAX_FILES ? files[fd].path : NULL,NULL,NULL,0);
    ssize_t n=read_retrying(fd,h,buffer,size,0,0);
    runtime_wait_end();
    const int error=errno;
    io_finished(start,size,n);
    errno=error;
    if (n<0) { if (audio_trace()) printf("Audio trace: read(fd %d, %llu) failed, errno %d\n",fd,(unsigned long long)size,errno); return -errno; }
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
static int64_t fd_pread_serialized(int fd,void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    const uint64_t start=io_now();
    runtime_wait_begin("file read",fd>=3 && fd<MAX_FILES ? files[fd].path : NULL,NULL,NULL,0);
    ssize_t n=read_retrying(fd,h,buffer,size,offset,1);
    runtime_wait_end();
    const int error=errno;
    io_finished(start,size,n);
    errno=error;
    if (n<0) { if (audio_trace()) printf("Audio trace: pread(fd %d, %llu @%lld) failed, errno %d\n",fd,(unsigned long long)size,(long long)offset,errno); return -errno; }
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED); __atomic_add_fetch(&bytes_read,(uint64_t)n,__ATOMIC_RELAXED);
    return n;
}
static int64_t do_write_impl(int fd,const void *buffer,uint64_t size) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    ssize_t n;
#ifdef GOW3_UWP
    if(runtime_memory_is_mapped((uintptr_t)buffer,size)) n=paged_io(h,(void *)buffer,size,0,0,1);
    else
#endif
    n=host_write(h,buffer,size);
    if (n<0) return -errno;
    __atomic_add_fetch(&writes,1,__ATOMIC_RELAXED);
    return n;
}
static int64_t fd_write_serialized(int fd,const void *buffer,uint64_t size) {
#ifdef GOW3_EMBEDDED_HOST
    /* A concurrent close must not make an in-flight write invisible. */
    if(fd>=3 && !runtime_stop_begin_mutation()) return -ECANCELED;
#endif
    int64_t r=do_write_impl(fd,buffer,size);
#ifdef GOW3_UWP
    /* Also short writes (full disk): a save missing bytes is never published. */
    if(fd>=3 && (r<0 || (uint64_t)r<size)) durable_failure(files[fd].path);
#endif
#ifdef GOW3_EMBEDDED_HOST
    if(fd>=3) runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t do_pwrite_impl(int fd,const void *buffer,uint64_t size,int64_t offset) {
    int h=host_fd(fd);
    if (h<0) return -EBADF;
    ssize_t n;
#ifdef GOW3_UWP
    if(runtime_memory_is_mapped((uintptr_t)buffer,size)) n=paged_io(h,(void *)buffer,size,offset,1,1);
    else
#endif
    n=pwrite(h,buffer,size,offset);
    return n<0 ? -errno : n;
}
static int64_t fd_pwrite_serialized(int fd,const void *buffer,uint64_t size,int64_t offset) {
#ifdef GOW3_EMBEDDED_HOST
    /* A concurrent close must not make an in-flight write invisible. */
    if(fd>=3 && !runtime_stop_begin_mutation()) return -ECANCELED;
#endif
    int64_t r=do_pwrite_impl(fd,buffer,size,offset);
#ifdef GOW3_UWP
    if(fd>=3 && (r<0 || (uint64_t)r<size)) durable_failure(files[fd].path);
#endif
#ifdef GOW3_EMBEDDED_HOST
    if(fd>=3) runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t fd_lseek_serialized(int fd,int64_t offset,int whence) {
    File *f=get(fd);
    if (!f) return -EBADF;
    if (whence<0 || whence>2) return -EINVAL;
    if (f->dir) {
        /* Directory offsets are entry indices for getdirentries. */
        if (whence==0 && offset>=0) { f->position=(size_t)offset; return offset; }
        return -EINVAL;
    }
    int64_t r=host_lseek(f->host,offset,whence);
    return r<0 ? -errno : r;
}
static int64_t fd_fstat_serialized(int fd,GuestStat *out) {
    int h=host_fd(fd);
    HostStat s;
#ifdef _WIN32
    if (h<0) { /* directory: a listing only, stat the path it was opened with */
        File *f=get(fd); char path[1024];
        if (!f || !f->dir) return -EBADF;
        if (!out) return -EFAULT;
        if (translate(f->path,path,sizeof(path)) || host_stat(path,&s)) return -EBADF;
        convert_stat(&s,out); return 0;
    }
#else
    if (h<0) return -EBADF;
#endif
    if (!out) return -EFAULT;
    if (host_fstat(h,&s)) return -errno;
    convert_stat(&s,out); return 0;
}
static int64_t do_stat(const char *guest,GuestStat *out) {
    char path[1024]; HostStat s;
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
    if (!out) return -EFAULT;
    if (host_stat(path,&s)) return -errno;
    convert_stat(&s,out); return 0;
}
static int64_t fd_getdents_serialized(int fd,char *buffer,uint64_t size,int64_t *basep) {
    pthread_mutex_lock(&lock);
    File *f=get(fd);
    int64_t result=0;
    if (!f) result=-EBADF;
    else if (!f->dir) result=-EINVAL;
    else if (!buffer) result=-EFAULT;
    else if (size<512) result=-EINVAL;
    else {
        if (basep) *basep=(int64_t)f->position;
        uint64_t written=0;
        while (f->position<f->dir->count) {
            const char *name=f->dir->names+f->dir->offsets[f->position];
            size_t n=strlen(name); if (n>255) n=255;
            uint16_t reclen=(uint16_t)((8+n+1+7)&~(size_t)7);
            if (written+reclen>size) break;
            char *p=buffer+written;
            memset(p,0,reclen);
            uint32_t ino=(uint32_t)f->position+1;
            memcpy(p,&ino,4); memcpy(p+4,&reclen,2);
            p[6]=(char)f->dir->types[f->position]; p[7]=(char)n;
            memcpy(p+8,name,n);
            written+=reclen; ++f->position;
        }
        result=(int64_t)written;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static int64_t path_op_impl(const char *guest,int op,int mode) {
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int e=translate_access(guest,path,sizeof(path),1);
    if (e) return -e;
    int r= op==0 ? mkdir(path,mode ? mode : 0755) : op==1 ? rmdir(path) : unlink(path);
    return r ? -errno : 0;
}
static int64_t path_op(const char *guest,int op,int mode) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_stop_begin_mutation()) return -ECANCELED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockShared(&mount_lifetime);
#endif
    int64_t r=path_op_impl(guest,op,mode);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockShared(&mount_lifetime);
#endif
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t do_rename_impl(const char *from,const char *to) {
    if (game_path(from) || game_path(to)) return -EROFS;
    char a[1024],b[1024],source[64],target[64];
    /* As on PS4, a rename cannot leave its mount: moving a file out of one
     * save's private stage into another would split both transactions. */
    int e=translate_mount(from,a,sizeof(a),0,source);
    if (!e) e=translate_mount(to,b,sizeof(b),0,target);
    if (!e && strcmp(source,target)) e=EXDEV;
    if (!e) e=translate_mount(from,a,sizeof(a),1,NULL);
    if (e) return -e;
#ifdef _WIN32
    /* POSIX rename replaces an existing target; the CRT's fails. */
    return MoveFileExA(a,b,MOVEFILE_REPLACE_EXISTING) ? 0 : -compat_errno_from_win32(GetLastError());
#else
    return rename(a,b) ? -errno : 0;
#endif
}
static int64_t do_rename(const char *from,const char *to) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_stop_begin_mutation()) return -ECANCELED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockShared(&mount_lifetime);
#endif
    int64_t r=do_rename_impl(from,to);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockShared(&mount_lifetime);
#endif
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t do_ftruncate_impl(int fd,int64_t length) {
    if(length<0) return -EINVAL;
    int h=host_fd(fd);
    if (h<0) return -EBADF;
#ifdef _WIN32
    int e=_chsize_s(h,length);
    return e ? -e : 0;
#else
    return ftruncate(h,length) ? -errno : 0;
#endif
}
static int64_t fd_ftruncate_serialized(int fd,int64_t length) {
#ifdef GOW3_EMBEDDED_HOST
    /* A concurrent close must not make an in-flight write invisible. */
    if(fd>=3 && !runtime_stop_begin_mutation()) return -ECANCELED;
#endif
    int64_t r=do_ftruncate_impl(fd,length);
#ifdef GOW3_UWP
    if(fd>=3 && r<0 && r!=-EINVAL) durable_failure(files[fd].path);
#endif
#ifdef GOW3_EMBEDDED_HOST
    if(fd>=3) runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t do_truncate_impl(const char *guest,int64_t length) {
    if(length<0) return -EINVAL;
    if (game_path(guest)) return -EROFS;
    char path[1024];
    int access_error=translate_access(guest,path,sizeof(path),1);
    if (access_error) return -access_error;
#ifdef _WIN32
    int h=open(path,O_RDWR|O_BINARY);
    if (h<0) return -errno;
    int e=_chsize_s(h,length);
#ifdef GOW3_UWP
    /* This operation has no persistent descriptor to flush at teardown. */
    if(!e && fsync(h)) e=errno ? errno : EIO;
#endif
    if(close(h) && !e) e=errno ? errno : EIO;
#ifdef GOW3_UWP
    if(e) durable_failure(guest);
#endif
    return e ? -e : 0;
#else
    return truncate(path,length) ? -errno : 0;
#endif
}
static int64_t do_truncate(const char *guest,int64_t length) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_stop_begin_mutation()) return -ECANCELED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    AcquireSRWLockShared(&mount_lifetime);
#endif
    int64_t r=do_truncate_impl(guest,length);
#ifdef GOW3_EMBEDDED_HOST
    ReleaseSRWLockShared(&mount_lifetime);
#endif
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
static int64_t fd_fsync_serialized(int fd) {
    int h=host_fd(fd);
    if(h<0) return -EBADF;
    if(!fsync(h)) return 0;
    const int e=errno ? errno : EIO;
#ifdef GOW3_UWP
    if(fd>=3 && files[fd].writable) durable_failure(files[fd].path);
#endif
    return -e;
}
static int64_t do_access(const char *guest,int mode) {
    char path[1024];
    int e=translate(guest,path,sizeof(path));
    if (e) return -e;
#ifdef _WIN32
    return access(path,mode&6) ? -errno : 0; /* X_OK is invalid for the CRT */
#else
    return access(path,mode&7) ? -errno : 0;
#endif
}

#ifdef GOW3_EMBEDDED_HOST
static int fd_operation_enter(int fd) {
    if(fd<0 || fd>=MAX_FILES) return 0;
    if(fd<3) return 1;
    AcquireSRWLockExclusive(&fd_operation[fd]);
    /* Synchronize against do_open's publication. No global lock is held
     * during disk I/O or guest-buffer access. The per-FD lock prevents
     * close/reuse until this operation completes. */
    pthread_mutex_lock(&lock);
    int used=files[fd].used;
    pthread_mutex_unlock(&lock);
    if(!used) ReleaseSRWLockExclusive(&fd_operation[fd]);
    return used;
}
static void fd_operation_leave(int fd) {
    if(fd>=3) ReleaseSRWLockExclusive(&fd_operation[fd]);
}
#endif
static int64_t do_close(int fd) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_close_serialized(fd);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_read(int fd,void *buffer,uint64_t size) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_read_serialized(fd,buffer,size);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_pread(int fd,void *buffer,uint64_t size,int64_t offset) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_pread_serialized(fd,buffer,size,offset);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_write(int fd,const void *buffer,uint64_t size) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_write_serialized(fd,buffer,size);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_pwrite(int fd,const void *buffer,uint64_t size,int64_t offset) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_pwrite_serialized(fd,buffer,size,offset);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_lseek(int fd,int64_t offset,int whence) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_lseek_serialized(fd,offset,whence);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_fstat(int fd,GuestStat *out) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_fstat_serialized(fd,out);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_getdents(int fd,char *buffer,uint64_t size,int64_t *basep) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_getdents_serialized(fd,buffer,size,basep);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_ftruncate(int fd,int64_t length) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_ftruncate_serialized(fd,length);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
static int64_t do_fsync(int fd) {
#ifdef GOW3_EMBEDDED_HOST
    if(!fd_operation_enter(fd)) return -EBADF;
#endif
    int64_t r=fd_fsync_serialized(fd);
#ifdef GOW3_EMBEDDED_HOST
    fd_operation_leave(fd);
#endif
    return r;
}
/* Convention adapters: sceKernel* -> Orbis error codes, POSIX -> -1 + errno. */
static int64_t sce(int64_t r) { return r<0 ? ERR(runtime_guest_errno((int)-r)) : r; }
static int64_t posix(int64_t r) { if (r<0) { *runtime_errno()=runtime_guest_errno((int)-r); return -1; } return r; }
#define PAIR(name,params,args) \
    static ABI int64_t sce_##name params { return sce(do_##name args); } \
    static ABI int64_t posix_##name params { return posix(do_##name args); }
PAIR(open,(const char *p,int f,int m),(p,f,m))
PAIR(close,(int fd),(fd))
PAIR(read,(int fd,void *b,uint64_t n),(fd,b,n))
PAIR(pread,(int fd,void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(write,(int fd,const void *b,uint64_t n),(fd,b,n))
PAIR(pwrite,(int fd,const void *b,uint64_t n,int64_t o),(fd,b,n,o))
PAIR(lseek,(int fd,int64_t o,int w),(fd,o,w))
PAIR(fstat,(int fd,GuestStat *s),(fd,s))
PAIR(stat,(const char *p,GuestStat *s),(p,s))
PAIR(getdents,(int fd,char *b,uint64_t n,int64_t *base),(fd,b,n,base))
PAIR(rename,(const char *a,const char *b),(a,b))
PAIR(ftruncate,(int fd,int64_t l),(fd,l))
PAIR(truncate,(const char *p,int64_t l),(p,l))
PAIR(fsync,(int fd),(fd))
static ABI int64_t posix_access(const char *p,int m) { return posix(do_access(p,m)); }
static ABI int64_t sce_mkdir(const char *p,int m) { return sce(path_op(p,0,m)); }
static ABI int64_t posix_mkdir(const char *p,int m) { return posix(path_op(p,0,m)); }
static ABI int64_t sce_rmdir(const char *p) { return sce(path_op(p,1,0)); }
static ABI int64_t posix_rmdir(const char *p) { return posix(path_op(p,1,0)); }
static ABI int64_t sce_unlink(const char *p) { return sce(path_op(p,2,0)); }
static ABI int64_t posix_unlink(const char *p) { return posix(path_op(p,2,0)); }
static ABI int32_t sce_check_reachability(const char *p) {
    GuestStat s; return (int32_t)sce(do_stat(p,&s));
}

static const RuntimeExport exports[]={
    {"sceKernelOpen",sce_open}, {"open",posix_open}, {"_open",posix_open},
    {"sceKernelClose",sce_close}, {"close",posix_close}, {"_close",posix_close},
    {"sceKernelRead",sce_read}, {"read",posix_read}, {"_read",posix_read},
    {"sceKernelPread",sce_pread}, {"pread",posix_pread},
    {"sceKernelWrite",sce_write}, {"write",posix_write}, {"_write",posix_write},
    {"sceKernelPwrite",sce_pwrite}, {"pwrite",posix_pwrite},
    {"sceKernelLseek",sce_lseek}, {"lseek",posix_lseek},
    {"sceKernelFstat",sce_fstat}, {"fstat",posix_fstat},
    {"sceKernelStat",sce_stat}, {"stat",posix_stat},
    {"sceKernelGetdirentries",sce_getdents}, {"getdirentries",posix_getdents},
    {"sceKernelRename",sce_rename}, {"rename",posix_rename},
    {"sceKernelFtruncate",sce_ftruncate}, {"ftruncate",posix_ftruncate},
    {"sceKernelTruncate",sce_truncate}, {"truncate",posix_truncate},
    {"sceKernelFsync",sce_fsync}, {"fsync",posix_fsync},
    {"access",posix_access}, {"sceKernelCheckReachability",sce_check_reachability},
    {"sceKernelMkdir",sce_mkdir}, {"mkdir",posix_mkdir},
    {"sceKernelRmdir",sce_rmdir}, {"rmdir",posix_rmdir},
    {"sceKernelUnlink",sce_unlink}, {"unlink",posix_unlink},
};
uintptr_t runtime_file_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
/* Host-side helpers for other modules (e.g. SaveData, Fios). */
int64_t runtime_file_open(const char *p,int f,int m) { return do_open(p,f,m); }
int64_t runtime_file_close(int fd) { return do_close(fd); }
int64_t runtime_file_read(int fd,void *b,uint64_t n) { return do_read(fd,b,n); }
int64_t runtime_file_pread(int fd,void *b,uint64_t n,int64_t o) { return do_pread(fd,b,n,o); }
int64_t runtime_file_write(int fd,const void *b,uint64_t n) { return do_write(fd,b,n); }
int64_t runtime_file_lseek(int fd,int64_t o,int w) { return do_lseek(fd,o,w); }
int64_t runtime_file_stat(const char *p,void *s) { return do_stat(p,s); }
int64_t runtime_file_fstat(int fd,void *s) { return do_fstat(fd,s); }
int64_t runtime_file_getdents(int fd,char *b,uint64_t n,int64_t *base) { return do_getdents(fd,b,n,base); }
int runtime_file_translate(const char *guest,char *out,size_t size) { return translate(guest,out,size); }
void runtime_file_report(void) {
    printf("Runtime: files opened=%zu, reads=%zu (%llu bytes), writes=%zu, not found=%zu\n",
           opens,reads,(unsigned long long)bytes_read,writes,missing);
}

