/* Kyty's Xbox pager (1303170): a cached temporary LocalState file, pressure
 * headroom, guest-code pinning, and protection-preserving eviction. Page-in fills
 * a bounded shared frame through an alias before publishing its guest views. */
#include <fileapifromapp.h>
#include <winioctl.h>

extern uint64_t gow3_uwp_app_memory_usage(void);
extern uint64_t gow3_uwp_app_memory_limit(void);
extern void gow3_uwp_pager_thread_init(void);
extern void gow3_uwp_pager_thread_uninit(void);
static HANDLE uwp_swap_file=INVALID_HANDLE_VALUE,uwp_swap_section;
static unsigned char *uwp_swap_alias,*uwp_swap_frames;
static uint64_t uwp_swap_frame_count;
static uint64_t uwp_swap_out,uwp_swap_in,uwp_swap_disk_pages,uwp_swap_views;
static uint64_t uwp_swap_hash_checks,uwp_swap_hash_errors,uwp_swap_view_evictions;
static uint64_t uwp_swap_view_limit=UINT64_C(64)*1024*1024/PAGE;
static size_t uwp_swap_cursor,uwp_swap_view_cursor;
static int uwp_swap_disabled,uwp_swap_started;
/* A failed eviction must retain resident authoritative data. Existing disk
 * pages are still readable; only background/new eviction is disabled. */
static int uwp_swap_eviction_failed;
static pthread_mutex_t uwp_pager_lock=PTHREAD_MUTEX_INITIALIZER;
#ifdef GOW3_EMBEDDED_HOST
static HANDLE uwp_pager_native;
/* A failed native close is ambiguous: never wait on or close that value
 * again. Keep the pager ownership gate closed until process teardown. */
static int uwp_pager_close_failed;
#else
static pthread_t uwp_pager_thread;
#endif
static int uwp_pager_stop,uwp_pager_closed;
static uint64_t uwp_swap_page_out_locked(uint64_t bytes,UwpPage *exclude,int include_views);

static uint64_t uwp_swap_hash(const void *data) {
    const uint64_t *words=data;
    uint64_t hash=UINT64_C(0xcbf29ce484222325);
    for(size_t i=0;i<PAGE/sizeof(*words);++i) hash=(hash^words[i])*UINT64_C(0x100000001b3);
    return hash;
}
static int uwp_swap_ready(void) {
    return uwp_swap_file!=INVALID_HANDLE_VALUE && uwp_swap_section &&
           uwp_swap_alias && uwp_swap_frames;
}
static int uwp_swap_open(void) {
    if(uwp_swap_ready()) return 1;
    if(uwp_swap_disabled) return 0;
    /* Do not overwrite an incompletely initialized resource set. */
    if(uwp_swap_file!=INVALID_HANDLE_VALUE || uwp_swap_section ||
       uwp_swap_alias || uwp_swap_frames) {
        uwp_swap_disabled=1;
        return 0;
    }
    const char *path=getenv("SPARTAN_UWP_SWAP_FILE");
    if(!path||!*path) return 0;
    wchar_t wide[32768];
    if(!MultiByteToWideChar(CP_UTF8,0,path,-1,wide,32768)) return 0;
    CREATEFILE2_EXTENDED_PARAMETERS params={0};
    params.dwSize=sizeof(params);
    params.dwFileAttributes=FILE_ATTRIBUTE_TEMPORARY;
    params.dwFileFlags=FILE_FLAG_DELETE_ON_CLOSE|FILE_FLAG_RANDOM_ACCESS;
    uwp_swap_file=CreateFile2FromAppW(wide,GENERIC_READ|GENERIC_WRITE,0,CREATE_ALWAYS,&params);
    DWORD done=0;
    if(uwp_swap_file==INVALID_HANDLE_VALUE ||
       !DeviceIoControl(uwp_swap_file,FSCTL_SET_SPARSE,NULL,0,NULL,0,&done,NULL)) goto failed;
    uwp_swap_section=CreateFileMappingFromApp(INVALID_HANDLE_VALUE,NULL,PAGE_READWRITE|SEC_RESERVE,uwp_swap_view_limit*PAGE,NULL);
    if(!uwp_swap_section) goto failed;
    uwp_swap_alias=MapViewOfFile3FromApp(uwp_swap_section,GetCurrentProcess(),NULL,0,
        uwp_swap_view_limit*PAGE,0,PAGE_READWRITE,NULL,0);
    if(!uwp_swap_alias) goto failed;
    uwp_swap_frames=calloc((size_t)uwp_swap_view_limit,1);
    if(!uwp_swap_frames) goto failed;
    printf("UWP swap: temporary sparse disk backing ready; %" PRIu64 " MiB mapped-window limit\n",uwp_swap_view_limit*PAGE>>20);
    return 1;
failed:
    printf("UWP swap: unavailable, error %lu\n",GetLastError());
    /* No swap page was published. Leave every acquired handle/view tracked
     * for the checked terminal release, instead of losing ownership when
     * an unchecked CloseHandle/UnmapViewOfFile fails during rollback. */
    uwp_swap_disabled=1;
    return 0;
}
static int uwp_swap_transfer(uint64_t physical,void *data,int write) {
    OVERLAPPED offset={0}; DWORD done=0;
    offset.Offset=(DWORD)physical; offset.OffsetHigh=(DWORD)(physical>>32);
    BOOL ok=write ? WriteFile(uwp_swap_file,data,(DWORD)PAGE,&done,&offset)
                  : ReadFile(uwp_swap_file,data,(DWORD)PAGE,&done,&offset);
    return ok && done==PAGE;
}
/* split: 0 = whole placeholder, 1 = all four isolated, 2 = partial.
 * Re-query each remaining reservation after a failed split. No mapped
 * view is installed until all four subpages are individually reserved. */
static int uwp_swap_split(UwpPage *page) {
    if(page->split==1) return 1;
    for(unsigned i=0;i<4;++i) {
        uintptr_t at=page->address+i*4096;
        MEMORY_BASIC_INFORMATION info;
        if(!VirtualQuery((void*)at,&info,sizeof(info)) ||
           info.State!=MEM_RESERVE || (uintptr_t)info.AllocationBase!=at ||
           (uintptr_t)info.BaseAddress!=at || info.RegionSize<4096 ||
           info.RegionSize>PAGE-i*4096) return 0;
        if(info.RegionSize>4096) {
            if(!VirtualFree((void*)at,4096,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER))
                return 0;
            page->split=2;
        }
    }
    page->split=1;
    return 1;
}
static int uwp_swap_coalesce(UwpPage *page) {
    if(!page->split) return 1;
    if(!VirtualFree((void*)page->address,PAGE,MEM_RELEASE|MEM_COALESCE_PLACEHOLDERS))
        return 0;
    page->split=0;
    return 1;
}
/* Caller holds the VM and commit locks. Preserve actual host protections,
 * including GPU restrictions, on any failure before a mapping is removed. */
static void uwp_swap_restore_protection(UwpPage *page,unsigned changed,const DWORD old[4]) {
    DWORD ignored;
    for(unsigned i=0;i<4;++i) if(changed&(1u<<i))
        if(!VirtualProtectFromApp((void *)(page->address+i*4096),4096,old[i],&ignored))
            uwp_fail("swap protection rollback",page->address+i*4096);
}
static int uwp_swap_try_freeze(UwpPage *page,unsigned mask,DWORD old[4],unsigned *changed) {
    *changed=0;
    for(unsigned i=0;i<4;++i) if(mask&(1u<<i)) {
        if(!VirtualProtectFromApp((void *)(page->address+i*4096),4096,PAGE_READONLY,&old[i])) {
            uwp_swap_restore_protection(page,*changed,old);
            return 0;
        }
        *changed|=1u<<i;
    }
    return 1;
}
static int uwp_swap_eviction_error(const char *what,UwpPage *page) {
    if(!uwp_swap_eviction_failed)
        fprintf(stderr,"UWP swap: %s at %p; resident bytes retained, eviction disabled for session\n",
                what,(void*)page->address);
    uwp_swap_eviction_failed=1;
    return 0;
}
static int uwp_swap_unmap_view(UwpPage *page) {
    UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
    DWORD old[4]; unsigned changed=0;
    if(physical->frame) {
        unsigned mask=0;
        for(unsigned i=0;i<4;++i) if((page->view_mask&(1u<<i)) && (page->protection[i]&PROT_WRITE))
            mask|=1u<<i;
        if(!uwp_swap_try_freeze(page,mask,old,&changed))
            return uwp_swap_eviction_error("frame freeze failed",page);
        unsigned char *data=uwp_swap_alias+(physical->frame-1)*PAGE;
        uint64_t hash=uwp_swap_hash(data);
        if(!uwp_swap_transfer(page->physical,data,1)) {
            /* A short write may damage disk backing. Keep the live frame
             * and its view mask; never claim that its disk copy is valid. */
            physical->hash_valid=0;
            uwp_swap_restore_protection(page,changed,old);
            return uwp_swap_eviction_error("frame write failed",page);
        }
        physical->hash=hash; physical->hash_valid=1;
    }
    for(unsigned i=0;i<4;++i) if(page->view_mask&(1u<<i)) {
        const unsigned bit=1u<<i;
        if(!UnmapViewOfFile2(GetCurrentProcess(),(void *)(page->address+i*4096),MEM_PRESERVE_PLACEHOLDER)) {
            /* Earlier successful removals are already recorded. Retain the
             * authoritative resident frame and restore surviving views.
             * A later access can recreate each missing view from that frame. */
            physical->hash_valid=0;
            uwp_swap_restore_protection(page,changed&page->view_mask,old);
            return uwp_swap_eviction_error("view release failed",page);
        }
        page->view_mask&=~bit;
        if(!page->view_mask) { --uwp_swap_views; page->kind=4; }
    }
    if(physical->frame) {
        uwp_swap_frames[physical->frame-1]=0;
        --uwp_swap_frame_count; physical->frame=0;
    }
    page->kind=4;
    return 1;
}
static int uwp_swap_view_room(UwpPage *exclude) {
    for(size_t n=0;uwp_swap_frame_count>=uwp_swap_view_limit && n<uwp_count;++n) {
        if(uwp_swap_view_cursor>=uwp_count) uwp_swap_view_cursor=0;
        UwpPage *page=&uwp_pages[uwp_swap_view_cursor++];
        if(page==exclude || !page->mapped || (page->kind!=3&&page->kind!=4)) continue;
        UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
        if(physical->pinned || !physical->frame) continue;
        if(uwp_swap_eviction_failed || !uwp_swap_unmap_view(page)) break;
        ++uwp_swap_view_evictions;
    }
    return uwp_swap_frame_count<uwp_swap_view_limit;
}
static unsigned char *uwp_swap_bytes(uint64_t offset) {
    if(!uwp_swap_ready()) return NULL;
    UwpPhysical *physical=&uwp_physical[offset/PAGE];
    if(!physical->frame) {
        UwpPage *page=uwp_page(physical->owner);
        if(!uwp_swap_view_room(page)) return NULL;
        uint64_t frame=0;
        while(frame<uwp_swap_view_limit && uwp_swap_frames[frame]) ++frame;
        if(frame==uwp_swap_view_limit) return NULL;
        unsigned char *data=uwp_swap_alias+frame*PAGE;
        if(!VirtualAllocFromApp(data,PAGE,MEM_COMMIT,PAGE_READWRITE)) return NULL;
        /* A failed read does not publish the frame or invalidate the old
         * disk hash. The unused committed frame can be filled on retry. */
        if(!uwp_swap_transfer(offset,data,0)) return NULL;
        if(physical->hash_valid) {
            ++uwp_swap_hash_checks;
            if(uwp_swap_hash(data)!=physical->hash) {
                ++uwp_swap_hash_errors;
                return NULL;
            }
            physical->hash_valid=0;
        }
        uwp_swap_frames[frame]=1; ++uwp_swap_frame_count;
        physical->frame=(unsigned)frame+1; uwp_swap_in+=PAGE;
    }
    return uwp_swap_alias+(physical->frame-1)*PAGE;
}
static int uwp_swap_write_backing(uint64_t offset,uint64_t within,const void *source,uint64_t size) {
    UwpPhysical *physical=&uwp_physical[offset/PAGE];
    /* Make a verified, owned resident frame authoritative before modifying
     * it. Never overwrite the only valid disk copy with a partial I/O.
     * The bounded frame pool writes it back only during checked eviction. */
    if(within>PAGE || size>PAGE-within) return 0;
    unsigned char *data=uwp_swap_bytes(offset);
    if(!data) return 0;
    memcpy(data+within,source,(size_t)size);
    physical->hash_valid=0;
    return 1;
}
static int uwp_swap_page_in(UwpPage *page) {
    UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
    /* Negative means a required page could not be restored, but all
     * published frame/view ownership remains accurate. */
    if(!uwp_swap_split(page) || !uwp_swap_bytes(page->physical)) return -1;
    unsigned before=page->view_mask;
    for(unsigned i=0;i<4;++i) {
        if((page->view_mask&(1u<<i)) || !page->protection[i]) continue;
        for(unsigned attempt=0;;++attempt) {
            if(MapViewOfFile3FromApp(uwp_swap_section,GetCurrentProcess(),(void *)(page->address+i*4096),
                (physical->frame-1)*PAGE+i*4096,4096,MEM_REPLACE_PLACEHOLDER,win_prot(page->protection[i]),NULL,0)) break;
            if(attempt==7 || !uwp_swap_page_out_locked(UINT64_C(16)*1024*1024,page,1))
                return -1;
        }
        /* Account for every successful view immediately: a later failure
         * must not hide the already installed mapping from teardown. */
        if(!page->view_mask) { page->kind=3; ++uwp_swap_views; }
        page->view_mask|=1u<<i;
    }
    return before!=page->view_mask;
}
static int uwp_swap_protect(UwpPage *page,unsigned index,int prot) {
    unsigned bit=1u<<index;
    uintptr_t address=page->address+index*4096;
    if(page->view_mask&bit) {
        DWORD old;
        if(!VirtualProtectFromApp((void *)address,4096,win_prot(prot),&old)) {
            // A read-only section view has a read-only maximum. Replace just that
            // subpage with the new permission; its frame bytes are already complete.
            if(!UnmapViewOfFile2(GetCurrentProcess(),(void *)address,MEM_PRESERVE_PLACEHOLDER)) return 0;
            page->view_mask&=~bit;
            if(!page->view_mask) { page->kind=4; --uwp_swap_views; }
            if(prot) {
                if(!MapViewOfFile3FromApp(uwp_swap_section,GetCurrentProcess(),(void *)address,
                    (uwp_physical[page->physical/PAGE].frame-1)*PAGE+index*4096,4096,MEM_REPLACE_PLACEHOLDER,win_prot(prot),NULL,0)) {
                    /* Keep the original logical protection and resident
                     * frame. A later access can remap the missing view. */
                    return 0;
                }
                if(!page->view_mask) { page->kind=3; ++uwp_swap_views; }
                page->view_mask|=bit;
            }
        }
    }
    page->protection[index]=prot;
    return 1;
}
static uint64_t uwp_swap_page_out_locked(uint64_t bytes,UwpPage *exclude,int include_views) {
    if(uwp_swap_eviction_failed || !uwp_swap_open()) return 0;
    uint64_t released=0;
    for(size_t scanned=0;scanned<uwp_count && released<bytes;++scanned) {
        if(uwp_swap_cursor>=uwp_count) uwp_swap_cursor=0;
        UwpPage *page=&uwp_pages[uwp_swap_cursor++];
        if(page==exclude || !page->mapped || !page->pageable || (page->kind!=1&&page->kind!=3)) continue;
        if((page->kind==1 && !page->committed) || (page->kind==3 && !include_views)) continue;
        UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
        if(physical->pinned || physical->references!=1 || physical->section) continue;
        if(page->kind==3) {
            if(!uwp_swap_unmap_view(page)) break;
            released+=PAGE; uwp_swap_out+=PAGE;
            continue;
        }
        int readable=1;
        for(unsigned i=0;i<4;++i)
            if(!(page->protection[i]&PROT_READ)||(page->protection[i]&PROT_EXEC)) readable=0;
        if(!readable) continue;
        DWORD old[4]; unsigned changed;
        if(!uwp_swap_try_freeze(page,15,old,&changed)) {
            uwp_swap_eviction_error("private freeze failed",page);
            break;
        }
        uint64_t hash=uwp_swap_hash((void *)page->address);
        if(!uwp_swap_transfer(page->physical,(void *)page->address,1)) {
            physical->hash_valid=0;
            uwp_swap_restore_protection(page,changed,old);
            uwp_swap_eviction_error("private write failed",page);
            break;
        }
        physical->hash=hash; physical->hash_valid=1;
        if(!VirtualFree((void *)page->address,PAGE,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) {
            /* The original mapping still owns its bytes. Do not publish a
             * swap-only page or discard the previous protection on failure. */
            physical->hash_valid=0;
            uwp_swap_restore_protection(page,changed,old);
            uwp_swap_eviction_error("private page release failed",page);
            break;
        }
        page->placed=0;
        page->kind=4;
        page->committed=0;
        /* Disk bytes become authoritative immediately after release.
         * Split lazily on page-in; no OS failure after freeing the only
         * resident mapping can prevent publication of disk ownership. */
        if(!physical->disk) { physical->disk=1; ++uwp_swap_disk_pages; }
        released+=PAGE; uwp_swap_out+=PAGE;
    }
    return released;
}
static uint64_t uwp_swap_reclaim(uint64_t bytes,int include_views) {
    read_lock();
    uwp_commit_acquire();
    uint64_t result=uwp_swap_page_out_locked(bytes,NULL,include_views);
    uwp_commit_release();
    read_unlock();
    return result;
}
uint64_t runtime_memory_page_out(uint64_t bytes) { return uwp_swap_reclaim(bytes,1); }
static void uwp_swap_report(void) {
    read_lock(); uwp_commit_acquire();
    uint64_t resident=0,pinned=0;
    for(size_t i=0;i<uwp_count;++i) {
        const UwpPage *page=&uwp_pages[i];
        if(!page->mapped || !page->pageable) continue;
        if(uwp_physical[page->physical/PAGE].pinned) pinned+=PAGE;
        else if(page->kind==1 && page->committed) resident+=PAGE;
    }
    uint64_t out=uwp_swap_out,in=uwp_swap_in,disk=uwp_swap_disk_pages,views=uwp_swap_views;
    uint64_t checks=uwp_swap_hash_checks,errors=uwp_swap_hash_errors,evictions=uwp_swap_view_evictions;
    uwp_commit_release(); read_unlock();
    const char *profile=getenv("SPARTAN_IO_STATS");
    if(!out&&!(profile&&*profile=='1')) return;
    printf("UWP swap: out=%" PRIu64 " in=%" PRIu64 " disk=%" PRIu64 " views=%" PRIu64
           " MiB; checks=%" PRIu64 " corrupt=%" PRIu64 " window evictions=%" PRIu64 "\n",
           out>>20,in>>20,disk*PAGE>>20,views*PAGE>>20,checks,errors,evictions);
    printf("UWP swap pools: unpinned private=%" PRIu64 " pinned=%" PRIu64 " MiB\n",resident>>20,pinned>>20);
}
static void *uwp_pager(void *unused) {
    (void)unused;
    gow3_uwp_pager_thread_init();
    uint64_t reported=0;
    int draining=0;
    while(!__atomic_load_n(&uwp_pager_stop,__ATOMIC_ACQUIRE)) {
        uint64_t limit=gow3_uwp_app_memory_limit(),used=gow3_uwp_app_memory_usage();
        uint64_t out=0;
        if(limit>(UINT64_C(1024)<<20)) {
            if(used>limit-(UINT64_C(384)<<20)) draining=1;
            if(used<=limit-(UINT64_C(512)<<20)) draining=0;
            // Shared-frame pages already have a bounded working set. Recycling those
            // repeatedly cannot free more private commit and turns pressure into churn.
            if(draining) out=uwp_swap_reclaim(UINT64_C(2)<<20,0);
        }
        uint64_t now=GetTickCount64();
        if(!__atomic_load_n(&uwp_pager_stop,__ATOMIC_ACQUIRE) && now-reported>=5000) {
            uwp_swap_report();
            reported=now;
        }
        Sleep(out ? 1 : 50);
    }
    gow3_uwp_pager_thread_uninit();
    return NULL;
}
#ifdef GOW3_EMBEDDED_HOST
static DWORD WINAPI uwp_pager_entry(void *unused) {
    uwp_pager(unused);
    return 0;
}
#endif
void runtime_memory_start_paging(void) {
    pthread_mutex_lock(&uwp_pager_lock);
    if(uwp_swap_started||uwp_pager_closed) { pthread_mutex_unlock(&uwp_pager_lock); return; }
    const char *enabled=getenv("SPARTAN_UWP_SWAP");
    if(enabled && *enabled=='0') { uwp_swap_disabled=1; puts("UWP swap: disabled by private setting"); pthread_mutex_unlock(&uwp_pager_lock); return; }
    if(pool()) { pthread_mutex_unlock(&uwp_pager_lock); return; }
    if(!uwp_swap_open()) { puts("UWP swap: pager could not start"); pthread_mutex_unlock(&uwp_pager_lock); return; }
    __atomic_store_n(&uwp_pager_stop,0,__ATOMIC_RELEASE);
#ifdef GOW3_EMBEDDED_HOST
    uwp_pager_native=CreateThread(NULL,0,uwp_pager_entry,NULL,0,NULL);
    if(!uwp_pager_native) {
#else
    if(pthread_create(&uwp_pager_thread,NULL,uwp_pager,NULL)) {
#endif
        puts("UWP swap: pager thread could not start");
        pthread_mutex_unlock(&uwp_pager_lock); return;
    }
    uwp_swap_started=1;
    pthread_mutex_unlock(&uwp_pager_lock);
    printf("UWP swap: pager active, app budget=%" PRIu64 " MiB, pressure headroom=384 MiB\n",gow3_uwp_app_memory_limit()>>20);
}

/* Stop admission and join before freeing any page table, view, or swap handle.
 * This deliberately does not free mappings or allow a new session yet. */
int runtime_memory_stop_paging(void) {
    pthread_mutex_lock(&uwp_pager_lock);
    uwp_pager_closed=1;
    __atomic_store_n(&uwp_pager_stop,1,__ATOMIC_RELEASE);
    int error=0;
    if(uwp_swap_started) {
#ifdef GOW3_EMBEDDED_HOST
        // Do not block the release coordinator inside an unbounded join.
        // The native handle stays owned until OS exit, including TLS cleanup.
        if(uwp_pager_close_failed) error=EIO;
        else {
            DWORD status=WaitForSingleObject(uwp_pager_native,0);
            if(status==WAIT_TIMEOUT) error=EBUSY;
            else if(status!=WAIT_OBJECT_0) error=EIO;
            else if(!CloseHandle(uwp_pager_native)) {
                uwp_pager_close_failed=1;
                error=EIO;
            } else { uwp_pager_native=NULL; uwp_swap_started=0; }
        }
#else
        error=pthread_join(uwp_pager_thread,NULL);
        if(!error) uwp_swap_started=0;
#endif
    }
    pthread_mutex_unlock(&uwp_pager_lock);
    return error;
}
