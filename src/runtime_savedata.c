/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_stop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#ifdef _WIN32
#include <windows.h>
#ifdef GOW3_EMBEDDED_HOST
#include <fileapifromapp.h>
#endif
#endif
#ifndef _WIN32
#include <ftw.h>
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_NOT_MOUNTED ((int32_t)0x809F0004)
#define ERR_EXISTS ((int32_t)0x809F0007)
#define ERR_NOT_FOUND ((int32_t)0x809F0008)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MOUNT_FULL ((int32_t)0x809F000C)
#define ERR_BAD_MOUNTED ((int32_t)0x809F000D)
#define ERR_INVALID_USER ((int32_t)0x809F0011)
#define ERR_MEMORY_NOT_READY ((int32_t)0x809F0012)
#define MODE_RDONLY 1
#define MODE_CREATE 4
#define MODE_COPY_ICON 16
#define MODE_CREATE2 32
#define SLOTS 16

typedef struct { char data[10]; char pad[6]; } TitleId;
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param; int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; const void *fingerprint;
                 uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } Mount1;
typedef struct { int32_t user; int32_t pad; const DirName *dir; uint64_t blocks; uint32_t mode;
                 uint8_t reserved[32]; int32_t pad2; } Mount2;
typedef struct { MountPoint point; uint64_t required_blocks; uint32_t unused, status; uint8_t reserved[28]; int32_t pad; } MountResult;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t unused;
                 uint8_t reserved[32]; int32_t pad2; } Delete;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t key, order;
                 uint8_t reserved[32]; } SearchCond;
typedef struct { uint64_t blocks, free_blocks; uint8_t reserved[32]; } SearchInfo;
typedef struct { uint32_t hits; int32_t pad; DirName *names; uint32_t names_capacity, set_count;
                 Param *params; SearchInfo *infos; uint8_t reserved[12]; int32_t pad2; } SearchResult;
typedef struct { const void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1)==80 && sizeof(Mount2)==64,"OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult)==64,"OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond)==64 && sizeof(SearchResult)==56,"dir name search layouts");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static char title_id[16]="UNKNOWN";
static struct { int used, read_only; char host[700], meta[700], logical[700]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
static size_t mounts_done, memory_writes;
#ifdef GOW3_UWP
static int save_io_failed; /* sticky until a new, fully released session */
#endif

/* Metadata and SaveDataMemory use CRT streams rather than guest descriptors.
 * Their buffered writes must also reach the host file before success. */
static int finish_write(FILE *f,int ok) {
    if (!f) ok=0;
    else {
        if (fflush(f)) ok=0;
#ifdef GOW3_UWP
        if (fsync(fileno(f))) ok=0;
#endif
        if (fclose(f)) ok=0;
    }
#ifdef GOW3_UWP
    if (!ok) __atomic_store_n(&save_io_failed,1,__ATOMIC_RELEASE);
#endif
    return ok;
}

#ifdef GOW3_EMBEDDED_HOST
/* Same-directory exclusive staging keeps replacement on the same volume.
 * Never adopt or overwrite a leftover temporary file from another session. */
static FILE *open_save_stage(const char *path,char temp[800]) {
    static unsigned serial;
    int fd=-1;
    for(unsigned attempt=0;attempt<32;++attempt) {
        unsigned id=__atomic_add_fetch(&serial,1,__ATOMIC_RELAXED);
        int n=snprintf(temp,800,"%s.arara-tmp-%lu-%u",path,
                       (unsigned long)GetCurrentProcessId(),id);
        if(n<0 || n>=800) return NULL;
        fd=open(temp,O_WRONLY|O_CREAT|O_EXCL|O_BINARY,0600);
        if(fd>=0) break;
        if(errno!=EEXIST) return NULL;
    }
    if(fd<0) return NULL;
    FILE *f=fdopen(fd,"wb");
    if(!f) { close(fd); remove(temp); }
    return f;
}
static int commit_save_stage(FILE *f,const char *temp,const char *path,int ok) {
    if(!finish_write(f,ok)) { remove(temp); return 0; }
    if(!MoveFileExA(temp,path,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        remove(temp);
        return 0;
    }
    return 1;
}
/* Preserve the entire previous blob, including bytes outside the configured
 * logical length. Copy in bounded blocks, patch only the requested range,
 * then flush and publish. No partial in-place update on I/O failure. */
static int replace_memory_range(const char *path,const void *data,uint64_t size,uint64_t offset) {
    if(!size) return 1;
    FILE *source=fopen(path,"rb");
    if(!source) return 0;
    char temp[800];
    FILE *stage=open_save_stage(path,temp);
    if(!stage) { fclose(source); return 0; }
    unsigned char *block=malloc(64u*1024u);
    uint64_t position=0;
    int ok=block!=NULL;
    while(ok) {
        size_t n=fread(block,1,64u*1024u,source);
        if(n>UINT64_MAX-position) { ok=0; break; }
        uint64_t end=position+n;
        uint64_t first=position>offset ? position : offset;
        uint64_t last=end<offset+size ? end : offset+size;
        if(first<last) memcpy(block+(size_t)(first-position),
                              (const unsigned char*)data+(size_t)(first-offset),
                              (size_t)(last-first));
        if(n && fwrite(block,1,n,stage)!=n) { ok=0; break; }
        position=end;
        if(n<64u*1024u) { ok=!ferror(source) && feof(source); break; }
    }
    free(block);
    if(fclose(source)) ok=0;
    if(position<offset+size || position<memory_size) ok=0;
    return commit_save_stage(stage,temp,path,ok);
}
#endif
/* A metadata update is a whole-file replacement. The caller owns
 * the save service lock and transaction admission. */
static int replace_save_file(const char *path,const void *data,size_t size) {
#ifdef GOW3_EMBEDDED_HOST
    char temp[800];
    FILE *f=open_save_stage(path,temp);
    if(!f) return 0;
    return commit_save_stage(f,temp,path,fwrite(data,1,size,f)==size);
#else
    FILE *f=fopen(path,"wb");
    return finish_write(f,f&&fwrite(data,1,size,f)==size);
#endif
}

void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
}

static int make_dirs(const char *path) {
    char buffer[700];
    snprintf(buffer,sizeof(buffer),"%s",path);
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    return mkdir(buffer,0755) && errno!=EEXIST ? -1 : 0;
}
static void root(int32_t user, const char *title, char *out, size_t size) {
    snprintf(out,size,"%s/savedata/%d/%s",runtime_file_user_dir(),user,title && *title ? title : title_id);
}
static int valid_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (!n || n==max) return 0;
#ifdef GOW3_EMBEDDED_HOST
    if(name[n-1]=='.' || name[n-1]==' ' || (n>=8 && !_stricmp(name+n-8,".sce_sys"))) return 0;
    for(size_t i=0;i<n;++i)
        if((unsigned char)name[i]<32 || strchr(":*?\"<>|",name[i])) return 0;
    char stem[32];
    size_t len=strcspn(name,".");
    if(len>=sizeof(stem)) return 0;
    memcpy(stem,name,len); stem[len]=0;
    if(!_stricmp(stem,"CON") || !_stricmp(stem,"PRN") || !_stricmp(stem,"AUX") || !_stricmp(stem,"NUL") ||
       (len==4 && (!_strnicmp(stem,"COM",3) || !_strnicmp(stem,"LPT",3)) && stem[3]>='1' && stem[3]<='9')) return 0;
#endif
    for (size_t i=0;i<n;++i) if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
    return 1;
}
static int write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    Param copy=*p; copy.mtime=time(NULL);
    return replace_save_file(path,&copy,sizeof(copy));
}
static int read_param(const char *meta, Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    memset(p,0,sizeof(*p));
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    size_t n=fread(p,sizeof(*p),1,f); fclose(f);
    struct stat st;
    if (!stat(path,&st)) p->mtime=st.st_mtime;
    return n==1 ? 0 : -1;
}
#ifdef _WIN32
static void remove_tree(const char *path) { compat_remove_tree(path); }
#else
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw; return remove(path);
}
static void remove_tree(const char *path) { nftw(path,remove_entry,16,FTW_DEPTH|FTW_PHYS); }
#endif

#ifdef GOW3_EMBEDDED_HOST
#include "runtime_save_generation.inc"
static SaveGeneration stages[SLOTS];
static int stage_published[SLOTS];
static int publish_slot(void *context) {
    int slot=*(int*)context;
    /* A failed CRT metadata write may have left incomplete staged data.
     * Do not publish it as the last valid save. */
#ifdef GOW3_UWP
    if(__atomic_load_n(&save_io_failed,__ATOMIC_ACQUIRE)) return 0;
#endif
    if(!save_generation_publish(&stages[slot])) return 0;
    stage_published[slot]=1;
    return 1;
}
#endif
/* A save's param (title, subtitle, date) for the save dialog; 0 when it exists. */
int runtime_savedata_param(int32_t user, const char *dir, void *param) {
    if (!valid_name(dir,32)) return -1;
    char base[600], meta[680];
    root(user,NULL,base,sizeof(base));
#ifdef GOW3_EMBEDDED_HOST
    pthread_mutex_lock(&lock);
    SaveGeneration g;
    int r=save_generation_resolve(base,dir,&g)==1 ? read_param(g.meta,(Param*)param) : -1;
    pthread_mutex_unlock(&lock);
    return r;
#else
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir);
    return read_param(meta,(Param *)param);
#endif
}
/* Host path of a save's icon0.png (the location picture in the save dialog); 0 when named. */
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size) {
    if (!valid_name(dir,32)) return -1;
    char base[600];
    root(user,NULL,base,sizeof(base));
#ifdef GOW3_EMBEDDED_HOST
    pthread_mutex_lock(&lock);
    SaveGeneration g;
    int r=save_generation_resolve(base,dir,&g)==1 && save_join(out,size,g.meta,"icon0.png") ? 0 : -1;
    pthread_mutex_unlock(&lock);
    return r;
#else
    snprintf(out,size,"%s/%s.sce_sys/icon0.png",base,dir);
    return 0;
#endif
}
static ABI int32_t save_initialize(const void *param) { (void)param; initialized=1; return 0; }
static ABI int32_t save_terminate(void) {
    pthread_mutex_lock(&lock);
    if (!initialized) { pthread_mutex_unlock(&lock); return ERR_NOT_INITIALIZED; }
#ifdef GOW3_EMBEDDED_HOST
    /* Terminate is not a substitute for an explicit durable unmount. */
    for(int i=0;i<SLOTS;++i) if(slots[i].used) {
        pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED;
    }
#endif
    initialized=0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int32_t mount_impl(int32_t user, const char *title, const DirName *dir, uint32_t mode, MountResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !result || !valid_name(dir->data,sizeof(dir->data))) return ERR_PARAMETER;
    if(title && !valid_name(title,10)) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(user,title,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir->data);
    pthread_mutex_lock(&lock);
#ifdef GOW3_EMBEDDED_HOST
    if(save_writer_close_failed) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    SaveGeneration old;
    int exists=save_generation_resolve(base,dir->data,&old);
    if(exists<0) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if(!exists && (mode&MODE_RDONLY)) { pthread_mutex_unlock(&lock); return ERR_NOT_FOUND; }
#else
    struct stat st;
    int exists=!stat(host,&st) && S_ISDIR(st.st_mode);
#endif
    if ((mode & MODE_CREATE) && exists) { pthread_mutex_unlock(&lock); return ERR_EXISTS; }
    if (!(mode & (MODE_CREATE|MODE_CREATE2)) && !exists) { pthread_mutex_unlock(&lock); return ERR_NOT_FOUND; }
    int slot=-1;
    for (int i=0;i<SLOTS;++i) {
#ifdef GOW3_EMBEDDED_HOST
        if(slots[i].used && !_stricmp(slots[i].logical,host)) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
#else
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
#endif
        if (!slots[i].used && slot<0) slot=i;
    }
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
#ifdef GOW3_EMBEDDED_HOST
    memset(&stages[slot],0,sizeof(stages[slot]));
    stage_published[slot]=0;
    slots[slot].read_only=(mode&MODE_RDONLY)!=0;
    snprintf(slots[slot].logical,sizeof(slots[slot].logical),"%s",host);
    const SaveGeneration *active=&old;
    if(!slots[slot].read_only) {
        if(!save_generation_prepare(base,dir->data,&old,exists,&stages[slot])) {
            pthread_mutex_unlock(&lock); return ERR_INTERNAL;
        }
        active=&stages[slot];
    }
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",active->data);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",active->meta);
#else
    if (!exists && (make_dirs(host) || make_dirs(meta))) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if (!exists) {
        Param empty={0};
        if (!write_param(meta,&empty)) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    }
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
#endif
    slots[slot].used=1;
    memset(result,0,sizeof(*result));
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_file_mount_save(result->point.data,slots[slot].host,slots[slot].read_only,!exists)) {
#else
    if (runtime_file_mount(result->point.data,host)) {
#endif
#ifdef GOW3_EMBEDDED_HOST
        if(stages[slot].generation[0]) remove_tree(stages[slot].generation);
        if(save_writer_unlock(&stages[slot])) memset(&stages[slot],0,sizeof(stages[slot]));
#endif
        slots[slot].used=0;
        memset(result,0,sizeof(*result));
        pthread_mutex_unlock(&lock);
        return ERR_INTERNAL;
    }
    ++mounts_done;
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
           exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    return 0;
}
static int32_t mount(int32_t user, const char *title, const DirName *dir, uint32_t mode, MountResult *result) {
#ifdef GOW3_EMBEDDED_HOST
    /* The mount call is protected while it executes. A clean existing
     * save mount is not a transaction until a mutating operation begins.
     * Creation and the first write-intent retain a separate mount lease
     * in the file table until explicit unmount. */
    if(!runtime_stop_begin_mutation()) return ERR_INTERNAL;
#endif
    int32_t r=mount_impl(user,title,dir,mode,result);
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
static ABI int32_t save_mount(const Mount1 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,m->title ? m->title->data : NULL,m->dir,m->mode,result);
}
static ABI int32_t save_mount2(const Mount2 *m, MountResult *result) {
    if (!m) return ERR_PARAMETER;
    return mount(m->user,NULL,m->dir,m->mode,result);
}
static int slot_of(const MountPoint *point) {
    if (!point || strncmp(point->data,"/savedata",9)) return -1;
    /* Exact canonical mount name only, without atoi aliases or an
     * unbounded read beyond the fixed PS4 mount-point field. */
    for(int slot=0;slot<SLOTS;++slot) {
        char name[sizeof(point->data)];
        int len=snprintf(name,sizeof(name),"/savedata%d",slot);
        if(len>0 && (size_t)len<sizeof(name) &&
           !memcmp(point->data,name,(size_t)len+1))
            return slots[slot].used ? slot : -1;
    }
    return -1;
}
static ABI int32_t save_umount(const MountPoint *point) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t result=ERR_NOT_FOUND;
    if (slot>=0) {
#ifdef GOW3_EMBEDDED_HOST
        int error=runtime_file_unmount_save(point->data,publish_slot,&slot);
        if(error) result=error==EBUSY ? ERR_BAD_MOUNTED : ERR_INTERNAL;
        else {
            /* Only a stage that never published can be discarded here. */
            if(stages[slot].generation[0] && !stage_published[slot])
                remove_tree(stages[slot].generation);
            /* Publication already completed, or the clean stage was
             * discarded. Do not expose this now-unmounted slot again.
             * A failed writer close retains the stage record and fails
             * session teardown, without undoing a committed generation. */
            slots[slot].used=0;
            if(save_writer_unlock(&stages[slot])) {
                memset(&stages[slot],0,sizeof(stages[slot]));
                stage_published[slot]=0;
                result=0;
            } else result=ERR_INTERNAL;
        }
#else
        runtime_file_unmount(point->data);
        slots[slot].used=0;
        result=0;
#endif
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_NOT_MOUNTED; }
#ifdef GOW3_EMBEDDED_HOST
    if(slots[slot].read_only) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
#endif
    Param p; read_param(slots[slot].meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)size,(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)size,(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)size,(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_file_mark_save_dirty(point->data)) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
#endif
    int ok=write_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    return ok ? 0 : ERR_INTERNAL;
bad:
    pthread_mutex_unlock(&lock);
    return ERR_PARAMETER;
}
static ABI int32_t save_icon(const MountPoint *point, const Icon *icon) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!icon || !icon->buffer || icon->data_size>icon->buffer_size || icon->data_size>SIZE_MAX) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t r=ERR_NOT_MOUNTED;
#ifdef GOW3_EMBEDDED_HOST
    if(slot>=0 && slots[slot].read_only) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
#endif
    if (slot>=0) {
#ifdef GOW3_EMBEDDED_HOST
        if(runtime_file_mark_save_dirty(point->data)) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
#endif
        char path[700]; snprintf(path,sizeof(path),"%s/icon0.png",slots[slot].meta);
        r=replace_save_file(path,icon->buffer,(size_t)icon->data_size) ? 0 : ERR_INTERNAL;
    }
    pthread_mutex_unlock(&lock);
    return r;
}
static int32_t save_delete_impl(const Delete *d) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!d || !d->dir || !valid_name(d->dir->data,sizeof(d->dir->data))) return ERR_PARAMETER;
    if(d->user<0) return ERR_INVALID_USER;
    if(d->title && !valid_name(d->title->data,sizeof(d->title->data))) return ERR_PARAMETER;
    char base[600], host[640], meta[680];
    root(d->user,d->title ? d->title->data : NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,d->dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,d->dir->data);
    struct stat st;
    pthread_mutex_lock(&lock);
    for(int i=0;i<SLOTS;++i) if(slots[i].used &&
#ifdef GOW3_EMBEDDED_HOST
        !_stricmp(slots[i].logical,host)
#else
        !strcmp(slots[i].host,host)
#endif
        ) {
        pthread_mutex_unlock(&lock);
        return ERR_BAD_MOUNTED;
    }
#ifdef GOW3_EMBEDDED_HOST
    if(save_writer_close_failed) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    SaveGeneration g;
    int exists=save_generation_resolve(base,d->dir->data,&g);
    if(exists<=0) { pthread_mutex_unlock(&lock); return exists<0 ? ERR_INTERNAL : ERR_NOT_FOUND; }
    char parent[700];
    if(!save_generation_parent(base,d->dir->data,parent) || make_dirs(parent)) {
        pthread_mutex_unlock(&lock); return ERR_INTERNAL;
    }
    HANDLE writer=save_writer_lock(parent);
    if(!writer) { pthread_mutex_unlock(&lock); return ERR_BAD_MOUNTED; }
    exists=save_generation_resolve(base,d->dir->data,&g);
    int ok=exists==1 && replace_save_file(g.marker,"deleted",7);
    if(!save_writer_close(writer)) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if(!ok) { pthread_mutex_unlock(&lock); return exists==0 ? ERR_NOT_FOUND : ERR_INTERNAL; }
#else
    if (stat(host,&st)) { pthread_mutex_unlock(&lock); return ERR_NOT_FOUND; }
    remove_tree(host);
    remove_tree(meta);
#endif
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return 0;
}
static ABI int32_t save_delete(const Delete *d) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_stop_begin_mutation()) return ERR_INTERNAL;
#endif
    int32_t r=save_delete_impl(d);
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
/* SQL-LIKE pattern: % any run, _ one character. */
static int like(const char *s, const char *p) {
    if (!*p) return !*s;
    if (*p=='%') { for (;;++s) { if (like(s,p+1)) return 1; if (!*s) return 0; } }
    return *s && (*p=='_' || *p==*s) && like(s+1,p+1);
}
typedef struct { char name[32]; Param param; } Entry;
static uint32_t sort_key, sort_order;
static int compare(const void *a, const void *b) {
    const Entry *x=a, *y=b;
    int c = sort_key==1 ? (x->param.user_param>y->param.user_param)-(x->param.user_param<y->param.user_param)
          : sort_key==3 ? (x->param.mtime>y->param.mtime)-(x->param.mtime<y->param.mtime)
          : strcmp(x->name,y->name);
    return sort_order ? -c : c;
}
static ABI int32_t save_search(const SearchCond *cond, SearchResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!cond || !result) return ERR_PARAMETER;
    if(cond->user<0) return ERR_INVALID_USER;
    if(cond->title && !valid_name(cond->title->data,sizeof(cond->title->data))) return ERR_PARAMETER;
    if(cond->dir && strnlen(cond->dir->data,sizeof(cond->dir->data))==sizeof(cond->dir->data)) return ERR_PARAMETER;
    char base[600];
    root(cond->user,cond->title ? cond->title->data : NULL,base,sizeof(base));
    Entry *entries=NULL; size_t count=0, capacity=0;
    pthread_mutex_lock(&lock);
    int failed=0;
#ifdef GOW3_EMBEDDED_HOST
    char catalog[700];
    if(!save_join(catalog,sizeof(catalog),base,".arara-save")) failed=1;
    const char *roots[]={base,catalog};
#else
    const char *roots[]={base};
#endif
    for(size_t pass=0;!failed && pass<sizeof(roots)/sizeof(*roots);++pass) {
        DIR *d=opendir(roots[pass]);
        if(!d) { if(errno!=ENOENT) failed=1; continue; }
        for(struct dirent *e;(e=readdir(d));) {
            if(!valid_name(e->d_name,32)) continue;
            if(cond->dir && cond->dir->data[0] && !like(e->d_name,cond->dir->data)) continue;
            char meta[700];
#ifdef GOW3_EMBEDDED_HOST
            /* Both legacy and managed catalog entries resolve through
             * the marker. Unpublished stages and tombstones stay hidden. */
            SaveGeneration g;
            int exists=save_generation_resolve(base,e->d_name,&g);
            if(exists<=0) { if(exists<0) failed=1; if(failed) break; continue; }
            int duplicate=0;
            for(size_t i=0;i<count;++i) if(!_stricmp(entries[i].name,e->d_name)) { duplicate=1; break; }
            if(duplicate) continue;
            snprintf(meta,sizeof(meta),"%s",g.meta);
#else
            size_t n=strlen(e->d_name);
            if(n>=8 && !strcmp(e->d_name+n-8,".sce_sys")) continue;
            char host[700]; struct stat st;
            snprintf(host,sizeof(host),"%s/%s",base,e->d_name);
            if(stat(host,&st) || !S_ISDIR(st.st_mode)) continue;
            snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,e->d_name);
#endif
            if(count==capacity) {
                if(capacity>SIZE_MAX/2/sizeof(*entries)) { failed=1; break; }
                size_t next=capacity ? capacity*2 : 16;
                Entry *p=realloc(entries,next*sizeof(*entries));
                if(!p) { failed=1; break; }
                entries=p; capacity=next;
            }
            memset(&entries[count],0,sizeof(entries[count]));
            snprintf(entries[count].name,32,"%s",e->d_name);
            read_param(meta,&entries[count].param);
            ++count;
        }
        closedir(d);
    }
    if(failed || count>UINT32_MAX) { free(entries); pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    sort_key=cond->key; sort_order=cond->order;
    if (count) qsort(entries,count,sizeof(*entries),compare);
    result->hits=(uint32_t)count;
    uint32_t set=count<result->names_capacity ? (uint32_t)count : result->names_capacity;
    for (uint32_t i=0;i<set;++i) {
        if (result->names) memcpy(result->names[i].data,entries[i].name,32);
        if (result->params) result->params[i]=entries[i].param;
        if (result->infos) { memset(&result->infos[i],0,sizeof(SearchInfo)); result->infos[i].blocks=32768; result->infos[i].free_blocks=16384; }
    }
    result->set_count=set;
    free(entries);
    pthread_mutex_unlock(&lock);
    return 0;
}
/* SaveDataMemory: one fixed-size blob per user/title. */
static int32_t memory_setup_impl(int32_t user, uint64_t size, const Param *param) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!size || size>INT64_MAX || user<0) return ERR_PARAMETER;
    char base[600], dir[640];
    root(user,NULL,base,sizeof(base));
    snprintf(dir,sizeof(dir),"%s.memory",base);
    if (make_dirs(dir)) return ERR_INTERNAL;
    pthread_mutex_lock(&lock);
    snprintf(memory_path,sizeof(memory_path),"%s/memory.dat",dir);
    FILE *f=fopen(memory_path,"r+b");
#ifdef GOW3_EMBEDDED_HOST
    /* Do not truncate an existing file on a sharing/permission failure.
     * Exclusive creation is legal only if the file does not exist. */
    if(!f && errno==ENOENT) {
        int fd=open(memory_path,O_RDWR|O_CREAT|O_EXCL|O_BINARY,0600);
        if(fd>=0) { f=fdopen(fd,"r+b"); if(!f) close(fd); }
    }
#else
    if (!f) f=fopen(memory_path,"w+b");
#endif
    int32_t r=ERR_INTERNAL;
    if (f) {
#ifdef _WIN32
        if(_fseeki64(f,0,SEEK_END)) goto done;
        int64_t length=_ftelli64(f);
        if(length<0 || ((uint64_t)length<size && _chsize_s(fileno(f),size))) goto done;
#else
        if(fseeko(f,0,SEEK_END)) goto done;
        off_t length=ftello(f);
        if(length<0 || ((uint64_t)length<size && ftruncate(fileno(f),(off_t)size))) goto done;
#endif
        r=0;
    done:
        if (!finish_write(f,!r)) r=ERR_INTERNAL;
    }
    if (!r && param && !write_param(dir,param)) r=ERR_INTERNAL;
    if (!r) memory_size=size;
    else {
        memory_size=0;
#ifdef GOW3_UWP
        __atomic_store_n(&save_io_failed,1,__ATOMIC_RELEASE);
#endif
    }
    pthread_mutex_unlock(&lock);
    if (!r) printf("Runtime: save data memory ready (%llu bytes)\n",(unsigned long long)size);
    return r;
}
static ABI int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
#ifdef GOW3_EMBEDDED_HOST
    if(!runtime_stop_begin_mutation()) return ERR_INTERNAL;
#endif
    int32_t r=memory_setup_impl(user,size,param);
#ifdef GOW3_EMBEDDED_HOST
    runtime_stop_end_mutation();
#endif
    return r;
}
static int32_t memory_io_impl(void *buffer, uint64_t size, int64_t offset, int write) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || offset<0) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!memory_size) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }
    if ((uint64_t)offset>memory_size || size>memory_size-(uint64_t)offset) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
#ifdef GOW3_EMBEDDED_HOST
    if(write) {
        int ok=replace_memory_range(memory_path,buffer,size,(uint64_t)offset);
        if(ok) ++memory_writes;
        pthread_mutex_unlock(&lock);
        return ok ? 0 : ERR_INTERNAL;
    }
#endif
    FILE *f=fopen(memory_path,write ? "r+b" : "rb");
    int32_t r=ERR_INTERNAL;
#ifdef _WIN32
    if (f && !_fseeki64(f,offset,SEEK_SET) &&
#else
    if (f && !fseeko(f,(off_t)offset,SEEK_SET) &&
#endif
        (write ? fwrite(buffer,1,size,f) : fread(buffer,1,size,f))==size) r=0;
    if (write) { if (!finish_write(f,!r)) r=ERR_INTERNAL; }
    else if (f && fclose(f)) r=ERR_INTERNAL;
    if (!r && write) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return r;
}
static int32_t memory_io(void *buffer, uint64_t size, int64_t offset, int write) {
#ifdef GOW3_EMBEDDED_HOST
    if(write && !runtime_stop_begin_mutation()) return ERR_INTERNAL;
#endif
    int32_t r=memory_io_impl(buffer,size,offset,write);
#ifdef GOW3_EMBEDDED_HOST
    if(write) runtime_stop_end_mutation();
#endif
    return r;
}
static ABI int32_t memory_get(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,0); }
static ABI int32_t memory_set(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,1); }

#ifdef GOW3_UWP
/* Run after guest/HLE save writers stop and runtime_file_shutdown_quiescent
 * succeeds. No save directory is removed, truncated, or recreated here. */
int runtime_savedata_shutdown_quiescent(void) {
    pthread_mutex_lock(&lock);
    if (__atomic_load_n(&save_io_failed,__ATOMIC_ACQUIRE)
#ifdef GOW3_EMBEDDED_HOST
        || save_writer_close_failed || save_writer_uncertain
#endif
    ) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
#ifdef GOW3_EMBEDDED_HOST
    /* Close every catalog owner before clearing any session records.
     * Retain the failed stage and never retry the ambiguous handle. */
    for(int i=0;i<SLOTS;++i) if(!save_writer_unlock(&stages[i])) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
#endif
    for (int i=0;i<SLOTS;++i) if (slots[i].used) {
        char point[32];
        snprintf(point,sizeof(point),"/savedata%d",i);
        runtime_file_unmount(point);
    }
    memset(slots,0,sizeof(slots));
#ifdef GOW3_EMBEDDED_HOST
    /* Terminal shutdown never publishes an unfinished transaction.
     * Its explicit pending record permits safe recovery on next mount. */
    memset(stages,0,sizeof(stages));
    memset(stage_published,0,sizeof(stage_published));
#endif
    memset(memory_path,0,sizeof(memory_path));
    memory_size=0;
    initialized=0;
    snprintf(title_id,sizeof(title_id),"UNKNOWN");
    pthread_mutex_unlock(&lock);
    return 1;
}
#endif

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize",save_initialize}, {"sceSaveDataInitialize2",save_initialize},
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataMount",save_mount}, {"sceSaveDataMount2",save_mount2}, {"sceSaveDataUmount",save_umount},
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }

