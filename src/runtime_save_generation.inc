/* Immutable committed save generation + private writable staging.
 * The marker is the only authority; never infer a commit from directory
 * names, timestamps, or the presence of files in an abandoned stage.
 * Included from runtime_savedata.c after its checked file helpers. */
typedef struct {
    char data[700],meta[700],marker[700],generation[700],id[32];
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
static int save_generation_prepare(const char *base,const char *name,const SaveGeneration *old,int exists,SaveGeneration *stage) {
    static unsigned serial;
    memset(stage,0,sizeof(*stage));
    char parent[700];
    if(!save_generation_parent(base,name,parent) || make_dirs(parent) ||
       !save_join(stage->marker,sizeof(stage->marker),parent,"current")) return 0;
    int created=0;
    for(unsigned attempt=0;attempt<32;++attempt) {
        snprintf(stage->id,sizeof(stage->id),"g-%08lx-%08x",(unsigned long)GetCurrentProcessId(),++serial);
        if(!save_join(stage->generation,sizeof(stage->generation),parent,stage->id)) return 0;
        if(!mkdir(stage->generation,0755)) { created=1; break; }
        if(errno!=EEXIST) return 0;
    }
    if(!created) return 0;
    int ok=save_join(stage->data,sizeof(stage->data),stage->generation,"data") &&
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
    if(!ok) { remove_tree(stage->generation); stage->generation[0]=0; }
    return ok;
}
static int save_generation_publish(const SaveGeneration *stage) {
    return stage->generation[0] && save_generation_id(stage->id) &&
           replace_save_file(stage->marker,stage->id,strlen(stage->id));
}
