/* Immutable committed save generation + private writable staging.
 * The marker is the only authority; never infer a commit from directory
 * names, timestamps, or the presence of files in an abandoned stage.
 * Included from runtime_savedata.c after its checked file helpers. */
typedef struct {
    char data[700],meta[700],marker[700],generation[700],id[32];
    HANDLE writer;
    int sealed; /* publish.intent was written */
} SaveGeneration;

static int save_join(char *out,size_t cap,const char *a,const char *b) {
    int n=snprintf(out,cap,"%s/%s",a,b);
    return n>=0 && (size_t)n<cap;
}
static int save_generation_id(const char *id) {
    if(strlen(id)!=19 || id[0]!='g' || id[1]!='-' || id[10]!='-') return 0;
    for(size_t i=2;i<19;++i)
        if(i!=10 && !strchr("0123456789abcdef",id[i])) return 0;
    return 1;
}
static int save_generation_parent(const char *base,const char *name,char out[700]) {
    char catalog[700];
    return save_join(catalog,sizeof(catalog),base,".arara-save") &&
           save_join(out,700,catalog,name);
}
/* 1 committed save, 0 absent/deleted, -1 corrupt or inaccessible.
 * Legacy saves remain untouched and are eligible only if no marker exists. */
static int save_generation_resolve(const char *base,const char *name,SaveGeneration *g) {
    memset(g,0,sizeof(*g));
    char parent[700];
    if(!save_generation_parent(base,name,parent) ||
       !save_join(g->marker,sizeof(g->marker),parent,"current") ||
       !save_join(g->data,sizeof(g->data),base,name)) return -1;
    int n=snprintf(g->meta,sizeof(g->meta),"%s/%s.sce_sys",base,name);
    if(n<0 || (size_t)n>=sizeof(g->meta)) return -1;
    DWORD a=GetFileAttributesA(g->marker);
    if(a==INVALID_FILE_ATTRIBUTES) {
        DWORD error=GetLastError();
        if(error!=ERROR_FILE_NOT_FOUND && error!=ERROR_PATH_NOT_FOUND) return -1;
        a=GetFileAttributesA(g->data);
        if(a==INVALID_FILE_ATTRIBUTES) {
            error=GetLastError();
            return error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND ? 0 : -1;
        }
        return (a&FILE_ATTRIBUTE_DIRECTORY) && !(a&FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : -1;
    }
    if(a&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return -1;
    FILE *f=fopen(g->marker,"rb");
    if(!f) return -1;
    size_t got=fread(g->id,1,sizeof(g->id),f);
    int ok=got>0 && got<sizeof(g->id) && feof(f) && !ferror(f);
    if(fclose(f)) ok=0;
    if(!ok || memchr(g->id,0,got)) return -1;
    if(got==7 && !memcmp(g->id,"deleted",7)) return 0;
    if(!save_generation_id(g->id) ||
       !save_join(g->generation,sizeof(g->generation),parent,g->id) ||
       !save_join(g->data,sizeof(g->data),g->generation,"data") ||
       !save_join(g->meta,sizeof(g->meta),g->generation,"meta")) return -1;
    a=GetFileAttributesA(g->data);
    DWORD b=GetFileAttributesA(g->meta);
    return a!=INVALID_FILE_ATTRIBUTES && b!=INVALID_FILE_ATTRIBUTES &&
           (a&FILE_ATTRIBUTE_DIRECTORY) && (b&FILE_ATTRIBUTE_DIRECTORY) &&
           !(a&FILE_ATTRIBUTE_REPARSE_POINT) && !(b&FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : -1;
}
/* All writer operations are serialized by the save service lock.
 * A failed CloseHandle is terminal for this session: do not reacquire
 * catalog ownership or retry a potentially recycled native value. */
static int save_writer_close_failed;
static HANDLE save_writer_uncertain;
static int save_writer_close(HANDLE h) {
    if(!h) return 1;
    if(save_writer_close_failed) return 0; /* see save_writer_lock */
    if(CloseHandle(h)) return 1;
    save_writer_uncertain=h;
    save_writer_close_failed=1;
    fprintf(stderr,"Save writer: native close failed (%lu)\n",(unsigned long)GetLastError());
    return 0;
}
/* Exclusive catalog ownership covers staging, publication and recovery.
 * A process crash closes the handle; no PID/time heuristics are needed. */
static HANDLE save_writer_lock(const char *parent) {
    if(save_writer_close_failed) return NULL;
    DWORD attr=GetFileAttributesA(parent);
    if(attr==INVALID_FILE_ATTRIBUTES || !(attr&FILE_ATTRIBUTE_DIRECTORY) ||
       (attr&FILE_ATTRIBUTE_REPARSE_POINT)) return NULL;
    char catalog[700];
    int n=snprintf(catalog,sizeof(catalog),"%s",parent);
    if(n<0 || (size_t)n>=sizeof(catalog)) return NULL;
    char *slash=strrchr(catalog,'/');
    if(!slash) return NULL;
    *slash=0;
    attr=GetFileAttributesA(catalog);
    if(attr==INVALID_FILE_ATTRIBUTES || !(attr&FILE_ATTRIBUTE_DIRECTORY) ||
       (attr&FILE_ATTRIBUTE_REPARSE_POINT)) return NULL;
    char path[700]; wchar_t wide[700];
    if(!save_join(path,sizeof(path),parent,"writer.lock") ||
       !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,path,-1,wide,700)) return NULL;
    CREATEFILE2_EXTENDED_PARAMETERS params={0};
    params.dwSize=sizeof(params);
    params.dwFileAttributes=FILE_ATTRIBUTE_NORMAL;
    params.dwFileFlags=FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h=CreateFile2FromAppW(wide,GENERIC_READ|GENERIC_WRITE,0,OPEN_ALWAYS,&params);
    if(h==INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    if(!GetFileInformationByHandle(h,&info) ||
       (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) {
        save_writer_close(h); return NULL;
    }
    return h;
}
static int save_writer_unlock(SaveGeneration *g) {
    if(!save_writer_close(g->writer)) return 0;
    g->writer=NULL;
    return 1;
}
/* Only stages explicitly marked pending and never prepared for
 * publication can be removed. Older versions without this protocol,
 * and every potentially committed generation, remain untouched. */
static void save_cleanup_pending(const char *parent,const char *current) {
    char pattern[700];
    if(!save_join(pattern,sizeof(pattern),parent,"g-*")) return;
    WIN32_FIND_DATAA entry;
    HANDLE find=FindFirstFileA(pattern,&entry);
    if(find==INVALID_HANDLE_VALUE) return;
    do {
        if(!save_generation_id(entry.cFileName) || !_stricmp(entry.cFileName,current) ||
           !(entry.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) ||
           (entry.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        char gen[700],pending[700],intent[700];
        if(!save_join(gen,sizeof(gen),parent,entry.cFileName) ||
           !save_join(pending,sizeof(pending),gen,"stage.pending") ||
           !save_join(intent,sizeof(intent),gen,"publish.intent")) continue;
        DWORD a=GetFileAttributesA(pending);
        if(a==INVALID_FILE_ATTRIBUTES || (a&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))) continue;
        if(GetFileAttributesA(intent)!=INVALID_FILE_ATTRIBUTES || GetLastError()!=ERROR_FILE_NOT_FOUND) continue;
        FILE *f=fopen(pending,"rb");
        if(!f) continue;
        char id[32]={0};
        size_t n=fread(id,1,sizeof(id),f);
        int valid=n==strlen(entry.cFileName) && !memcmp(id,entry.cFileName,n) && feof(f) && !ferror(f);
        if(fclose(f)) valid=0;
        if(valid && compat_remove_tree(gen))
            fprintf(stderr,"Save recovery: could not remove abandoned stage %s\n",entry.cFileName);
    } while(FindNextFileA(find,&entry));
    FindClose(find);
}
/* Bounded streaming copy. Refuse reparse points rather than following
 * directory links outside the save. All created files are exclusive. */
static int save_copy_tree(const char *source,const char *dest,unsigned depth) {
    if(depth>64) return 0;
    DWORD attr=GetFileAttributesA(source);
    if(attr==INVALID_FILE_ATTRIBUTES || (attr&FILE_ATTRIBUTE_REPARSE_POINT)) return 0;
    if(!(attr&FILE_ATTRIBUTE_DIRECTORY)) {
        FILE *in=fopen(source,"rb");
        if(!in) return 0;
        int fd=open(dest,O_WRONLY|O_CREAT|O_EXCL|O_BINARY,0600);
        FILE *out=fd<0 ? NULL : fdopen(fd,"wb");
        if(!out) { if(fd>=0) close(fd); fclose(in); return 0; }
        unsigned char *block=malloc(64u*1024u);
        int ok=block!=NULL;
        while(ok) {
            size_t n=fread(block,1,64u*1024u,in);
            if(n && fwrite(block,1,n,out)!=n) { ok=0; break; }
            if(n<64u*1024u) { ok=feof(in) && !ferror(in); break; }
        }
        free(block);
        if(fclose(in)) ok=0;
        return finish_write(out,ok);
    }
    if(mkdir(dest,0755)) return 0;
    char pattern[800];
    if(!save_join(pattern,sizeof(pattern),source,"*")) return 0;
    WIN32_FIND_DATAA entry;
    HANDLE find=FindFirstFileA(pattern,&entry);
    if(find==INVALID_HANDLE_VALUE) return GetLastError()==ERROR_FILE_NOT_FOUND;
    int ok=1;
    do {
        if(!strcmp(entry.cFileName,".") || !strcmp(entry.cFileName,"..")) continue;
        char a[800],b[800];
        if(!save_join(a,sizeof(a),source,entry.cFileName) ||
           !save_join(b,sizeof(b),dest,entry.cFileName) ||
           !save_copy_tree(a,b,depth+1)) { ok=0; break; }
    } while(FindNextFileA(find,&entry));
    if(ok && GetLastError()!=ERROR_NO_MORE_FILES) ok=0;
    FindClose(find);
    return ok;
}
/* Reads a generation id record; 0 when absent or malformed. */
static int save_read_id(const char *generation,const char *file,char id[32]) {
    char path[700];
    if(!save_join(path,sizeof(path),generation,file)) return 0;
    FILE *f=fopen(path,"rb");
    if(!f) return 0;
    memset(id,0,32);
    size_t n=fread(id,1,31,f);
    int ok=!ferror(f) && fgetc(f)==EOF;
    if(fclose(f)) ok=0;
    return ok && n==19 && !id[19] && save_generation_id(id);
}
/* Every save adds a full copy, so superseded generations must go or the app's
 * storage fills up. The caller holds the exclusive writer and has resolved and
 * verified `current` from the marker. Kept: current and the version it was
 * cloned from. Removed: generations that completed publication (intent record)
 * and are neither, plus nothing at all while current has no parent record. */
static void save_prune_superseded(const char *parent,const SaveGeneration *current) {
    char previous[32],pattern[700];
    if(!current->generation[0] || !save_read_id(current->generation,"parent.id",previous) ||
       !save_join(pattern,sizeof(pattern),parent,"g-*")) return;
    WIN32_FIND_DATAA entry;
    HANDLE find=FindFirstFileA(pattern,&entry);
    if(find==INVALID_HANDLE_VALUE) return;
    do {
        char gen[700],id[32];
        if(!save_generation_id(entry.cFileName) || !_stricmp(entry.cFileName,current->id) ||
           !_stricmp(entry.cFileName,previous) || !(entry.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) ||
           (entry.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
           !save_join(gen,sizeof(gen),parent,entry.cFileName) ||
           !save_read_id(gen,"publish.intent",id) || _stricmp(id,entry.cFileName)) continue;
        if(compat_remove_tree(gen)) fprintf(stderr,"Save retention: could not remove %s\n",entry.cFileName);
    } while(FindNextFileA(find,&entry));
    FindClose(find);
}
static int save_generation_prepare(const char *base,const char *name,const SaveGeneration *old,int exists,SaveGeneration *stage) {
    static unsigned serial;
    if(save_writer_close_failed) return 0;
    memset(stage,0,sizeof(*stage));
    char parent[700];
    if(!save_generation_parent(base,name,parent) || make_dirs(parent) ||
       !save_join(stage->marker,sizeof(stage->marker),parent,"current")) return 0;
    stage->writer=save_writer_lock(parent);
    if(!stage->writer) return 0;
    /* Re-resolve after ownership acquisition. Another process may have
     * published since the initial catalog lookup. Never clone stale data. */
    SaveGeneration latest;
    int status=save_generation_resolve(base,name,&latest);
    if(status!=exists || strcmp(latest.id,old->id) ||
       (exists && strcmp(latest.data,old->data))) goto rejected;
    save_cleanup_pending(parent,latest.id);
    if(status==1) save_prune_superseded(parent,&latest);
    int created=0;
    for(unsigned attempt=0;attempt<32;++attempt) {
        snprintf(stage->id,sizeof(stage->id),"g-%08lx-%08x",(unsigned long)GetCurrentProcessId(),++serial);
        if(!save_join(stage->generation,sizeof(stage->generation),parent,stage->id)) goto rejected;
        if(!mkdir(stage->generation,0755)) { created=1; break; }
        if(errno!=EEXIST) goto rejected;
    }
    if(!created) goto rejected;
    char pending[700],lineage[700];
    int ok=save_join(pending,sizeof(pending),stage->generation,"stage.pending") &&
           replace_save_file(pending,stage->id,strlen(stage->id)) &&
           (!latest.generation[0] || (save_join(lineage,sizeof(lineage),stage->generation,"parent.id") &&
                                      replace_save_file(lineage,latest.id,strlen(latest.id)))) &&
           save_join(stage->data,sizeof(stage->data),stage->generation,"data") &&
           save_join(stage->meta,sizeof(stage->meta),stage->generation,"meta");
    if(ok && exists) {
        ok=save_copy_tree(old->data,stage->data,0);
        DWORD a=GetFileAttributesA(old->meta);
        if(ok && a!=INVALID_FILE_ATTRIBUTES) ok=save_copy_tree(old->meta,stage->meta,0);
        else if(ok) {
            DWORD error=GetLastError();
            ok=(error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND) && !mkdir(stage->meta,0755);
        }
    } else if(ok) {
        Param empty={0};
        ok=!mkdir(stage->data,0755) && !mkdir(stage->meta,0755) && write_param(stage->meta,&empty);
    }
    if(ok) return 1;
    remove_tree(stage->generation);
rejected:
    if(save_writer_unlock(stage)) stage->generation[0]=0;
    return 0;
}
static int save_generation_publish(SaveGeneration *stage) {
    char intent[700];
    /* Seal before publishing. After this point even a crash with an
     * uncertain marker replacement must retain this generation. */
    return !save_writer_close_failed && stage->writer && stage->generation[0] && save_generation_id(stage->id) &&
           save_join(intent,sizeof(intent),stage->generation,"publish.intent") &&
           (stage->sealed=1) &&
           replace_save_file(intent,stage->id,strlen(stage->id)) &&
           replace_save_file(stage->marker,stage->id,strlen(stage->id));
}
