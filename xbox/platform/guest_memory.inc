/* UWP host mappings. Physical pages are backed only when touched. Single mappings
 * use private memory; a live physical alias promotes that page to a small section.
 * Unmapped direct-page contents survive in a bounded-to-touched-pages snapshot. */
typedef struct { uintptr_t owner; unsigned char *saved; HANDLE section; unsigned references,frame; uint64_t hash; unsigned char pinned,disk,hash_valid; } UwpPhysical;
typedef struct { uintptr_t address; uint64_t physical; int mapped, kind, pageable, split, committed, isolated, placed; unsigned view_mask; int protection[4]; } UwpPage;
static UwpPhysical *uwp_physical;
static UwpPage *uwp_pages;
static size_t uwp_count,uwp_capacity;
static SRWLOCK uwp_commit_lock=SRWLOCK_INIT;
/* Faults in a host-side pager operation must not recursively acquire
 * this non-recursive SRW lock or abandon its owner via a guest jump. */
static _Thread_local int uwp_commit_owned;
static void uwp_commit_acquire(void) {
    AcquireSRWLockExclusive(&uwp_commit_lock);
    uwp_commit_owned=1;
}
static void uwp_commit_release(void) {
    uwp_commit_owned=0;
    ReleaseSRWLockExclusive(&uwp_commit_lock);
}
int runtime_memory_pager_fault_unsafe(void) { return uwp_commit_owned; }
static uint64_t uwp_faults,uwp_aliases,uwp_snapshots,uwp_moves;
static void uwp_fail(const char *what,uintptr_t address);
static UwpPage *uwp_page(uintptr_t address);
static int uwp_promote(UwpPhysical *physical,uint64_t offset);
static DWORD win_prot(int prot) {
#ifdef GOW3_EMBEDDED_HOST
    if(runtime_stop_exec_revoked()) prot &= ~PROT_EXEC;
#endif
    if(prot&PROT_EXEC) return PAGE_EXECUTE_READ;
    if(prot&PROT_WRITE) return PAGE_READWRITE;
    return (prot&PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS;
}
static int uwp_try_apply_protection(UwpPage *page) {
    for(unsigned i=0;i<4;++i) {
        DWORD old;
        if(!VirtualProtectFromApp((void *)(page->address+i*4096),4096,
                                 win_prot(page->protection[i]),&old)) return 0;
    }
    return 1;
}
static void uwp_apply_protection(UwpPage *page) {
    if(!uwp_try_apply_protection(page)) uwp_fail("page protection",page->address);
}
static void uwp_fail(const char *what,uintptr_t address) {
    fprintf(stderr,"STOP: UWP %s at %p, error %lu\n",what,(void *)address,GetLastError());
    fflush(stderr); TerminateProcess(GetCurrentProcess(),21); abort();
}
#include "guest_swap.inc"
static size_t uwp_index(uintptr_t address) {
    size_t lo=0,hi=uwp_count;
    while(lo<hi) { size_t mid=(lo+hi)/2; if(uwp_pages[mid].address<address) lo=mid+1; else hi=mid; }
    return lo;
}
static UwpPage *uwp_page(uintptr_t address) {
    size_t i=uwp_index(address&~(uintptr_t)(PAGE-1));
    return i<uwp_count && uwp_pages[i].address==(address&~(uintptr_t)(PAGE-1)) ? &uwp_pages[i] : NULL;
}
static int pool(void) {
    if(uwp_physical) return 0;
    uwp_physical=calloc((POOL_SIZE+FLEX_SPAN)/PAGE,sizeof(*uwp_physical));
    if(!uwp_physical) {
        fputs("UWP memory: physical page bookkeeping allocation failed\n",stderr);
        return -1;
    }
    puts("UWP memory: reserving guest windows on demand; 16 KiB commit-on-touch pages");
    return 0;
}
void runtime_memory_reserve(void) { (void)pool(); }
static uintptr_t uwp_available(uintptr_t address,uint64_t size) {
    for(uintptr_t at=address;at<address+size;) {
        UwpPage *own=uwp_page(at);
        if(own) { at=own->address+PAGE; continue; }
        MEMORY_BASIC_INFORMATION info;
        if(!VirtualQuery((void *)at,&info,sizeof(info))) return 0;
        uintptr_t end=(uintptr_t)info.BaseAddress+info.RegionSize;
        if(info.State!=MEM_FREE) return end;
        at=end;
    }
    return address;
}
// Unused guest windows stay one placeholder per reserved run; a 16 KiB page gets its own region
// only when it is first used. Every host region costs time when the process is torn down: with a
// region per reserved page, closing the game kept its window or last frame on screen for minutes.
static int uwp_reserve(uintptr_t address,uint64_t size) {
    if(address<USER_MIN || address>=USER_MAX || !size || size>USER_MAX-address) return -1;
    uintptr_t end=align_up(address+size,65536);
    for(uintptr_t at=address&~(uintptr_t)65535;at<end;) {
        if(uwp_page(at)) { at+=65536; continue; }
        uintptr_t run=at;
        while(run<end && !uwp_page(run)) run+=65536;
        size_t count=(run-at)/PAGE;
        if(count>SIZE_MAX-uwp_count) return -1;
        const size_t need=uwp_count+count;
        if(need>SIZE_MAX/sizeof(*uwp_pages)) return -1;
        if(need>uwp_capacity) {
            size_t capacity=uwp_capacity ? uwp_capacity : 256;
            while(capacity<need) {
                if(capacity>SIZE_MAX/sizeof(*uwp_pages)/2) { capacity=need; break; }
                capacity*=2;
            }
            UwpPage *next=realloc(uwp_pages,capacity*sizeof(*next));
            if(!next) return -1;
            uwp_pages=next; uwp_capacity=capacity;
        }
        /* Never create an untracked reservation if metadata allocation
         * fails. Earlier successful runs remain tracked and reusable. */
        if(!VirtualAlloc2FromApp(NULL,(void *)at,run-at,MEM_RESERVE|MEM_RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0)) return -1;
        size_t i=uwp_index(at);
        memmove(uwp_pages+i+count,uwp_pages+i,(uwp_count-i)*sizeof(*uwp_pages));
        for(size_t n=0;n<count;++n) uwp_pages[i+n]=(UwpPage){.address=at+n*PAGE};
        uwp_count+=count;
        at=run;
    }
    return 0;
}
// Splits this page out of a larger unused placeholder, so it can be replaced on its own.
static int uwp_isolate(UwpPage *page) {
    if(page->isolated) return 1;
    MEMORY_BASIC_INFORMATION info;
    if(!VirtualQuery((void*)page->address,&info,sizeof(info)) || info.State!=MEM_RESERVE)
        return 0;
    uintptr_t base=(uintptr_t)info.AllocationBase;
    if(base>page->address || info.RegionSize>UINTPTR_MAX-page->address ||
       info.RegionSize<PAGE) return 0;
    if(base<page->address &&
       !VirtualFree((void*)base,page->address-base,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER))
        return 0;
    /* After a successful leading split, query again. If the trailing split
     * fails, both reservations are still tracked by the same page table;
     * a retry discovers the actual remaining placeholder rather than
     * attempting to split an already separated range. */
    if(!VirtualQuery((void*)page->address,&info,sizeof(info)) ||
       info.State!=MEM_RESERVE || (uintptr_t)info.AllocationBase!=page->address ||
       info.RegionSize<PAGE) return 0;
    if(info.RegionSize>PAGE &&
       !VirtualFree((void*)page->address,PAGE,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER))
        return 0;
    page->isolated=1;
    return 1;
}
static int uwp_commit(UwpPage *page) {
    if(page->kind==4||page->kind==3) return uwp_swap_page_in(page);
    if(page->kind!=1) return 0;
    if(page->committed) return 0;
    if(!page->placed) {
        if(!uwp_isolate(page)) return -1;
        if(!VirtualAlloc2FromApp(NULL,(void *)page->address,PAGE,MEM_RESERVE|MEM_REPLACE_PLACEHOLDER,PAGE_NOACCESS,NULL,0)) return -1;
        page->placed=1;
    }
    for(unsigned attempt=0;!VirtualAllocFromApp((void *)page->address,PAGE,MEM_COMMIT,PAGE_READWRITE);++attempt)
        if(attempt==7 || !uwp_swap_page_out_locked(UINT64_C(16)<<20,page,1)) return -1;
    page->committed=1;
    UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
    if(physical->saved) { memcpy((void *)page->address,physical->saved,PAGE); free(physical->saved); physical->saved=NULL; ++uwp_moves; }
    uwp_apply_protection(page);
    ++uwp_faults;
    return 1;
}
int runtime_memory_handle_commit_fault_at(uintptr_t address,int access,int guest_code) {
    if(uwp_commit_owned) return -1;
    read_lock();
#ifdef GOW3_EMBEDDED_HOST
    if(access==8 && runtime_stop_exec_revoked()) { read_unlock(); return 0; }
#endif
    uwp_commit_acquire();
    UwpPage *page=uwp_page(address);
    int handled=0;
    if(page && page->mapped && (page->kind==1||page->kind==3||page->kind==4)) {
        if(guest_code) uwp_physical[page->physical/PAGE].pinned=1;
        unsigned index=(unsigned)((address-page->address)/4096);
        int wanted=page->protection[index];
        int permitted=access==1 ? (wanted&PROT_WRITE) : access==8 ? (wanted&PROT_EXEC) : (wanted&(PROT_READ|PROT_WRITE|PROT_EXEC));
        if(permitted) {
            if(guest_code && (page->kind==3||page->kind==4)) {
                handled=uwp_promote(&uwp_physical[page->physical/PAGE],page->physical) ? -1 : 1;
            } else handled=uwp_commit(page);
            if(!handled && (wanted&(PROT_EXEC|PROT_WRITE))==(PROT_EXEC|PROT_WRITE)) {
                MEMORY_BASIC_INFORMATION info; DWORD old;
                uintptr_t subpage=address&~(uintptr_t)4095;
                if(VirtualQuery((void *)subpage,&info,sizeof(info)) &&
                   ((access==1 && info.Protect==PAGE_EXECUTE_READ)||(access==8 && info.Protect==PAGE_READWRITE))) {
                    handled=VirtualProtectFromApp((void *)subpage,4096,access==8 ? PAGE_EXECUTE_READ : PAGE_READWRITE,&old);
                    if(handled && access==8) FlushInstructionCache(GetCurrentProcess(),(void *)subpage,4096);
                }
            } else if(!handled) {
                MEMORY_BASIC_INFORMATION info; DWORD old;
                uintptr_t subpage=address&~(uintptr_t)4095;
                if(VirtualQuery((void *)subpage,&info,sizeof(info))&&info.State==MEM_COMMIT&&info.Protect!=win_prot(wanted))
                    handled=VirtualProtectFromApp((void *)subpage,4096,win_prot(wanted),&old);
            }
        }
    }
    uwp_commit_release();
    read_unlock();
    return handled;
}
int runtime_memory_handle_commit_fault(uintptr_t address,int access) {
    return runtime_memory_handle_commit_fault_at(address,access,0)>0;
}
static int uwp_detach(UwpPage *page,int preserve) {
    if(!page->mapped) return 0;
    UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
    if(page->kind==1) {
        unsigned char *saved=NULL;
        DWORD old[4]; unsigned changed=0;
        int disk_snapshot=0;
        uint64_t hash=0;
        /* preserve>=2 retains flexible backing until VMA commit.
         * Mode 3 spills unpinned private bytes to the existing temporary
         * swap file, avoiding large additional RAM snapshots. */
        if(preserve && (preserve>=2 || page->physical<POOL_SIZE) && page->committed) {
            disk_snapshot=preserve==3 && !physical->pinned && !physical->frame;
            if(!disk_snapshot) {
                saved=malloc(PAGE);
                if(!saved) return -1;
            }
            if(!uwp_swap_try_freeze(page,15,old,&changed)) { free(saved); return -1; }
            if(disk_snapshot) {
                hash=uwp_swap_hash((void*)page->address);
                if(!uwp_swap_transfer(page->physical,(void*)page->address,1)) {
                    physical->hash_valid=0;
                    uwp_swap_restore_protection(page,changed,old);
                    return -1;
                }
            } else memcpy(saved,(void*)page->address,PAGE);
        }
        if(page->placed && !VirtualFree((void*)page->address,PAGE,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) {
            /* The private view is still authoritative. A staged disk
             * write must not be published as its committed backing. */
            if(disk_snapshot) physical->hash_valid=0;
            uwp_swap_restore_protection(page,changed,old);
            free(saved);
            return -1;
        }
        if(saved || disk_snapshot) {
            free(physical->saved); physical->saved=saved; ++uwp_snapshots;
            if(disk_snapshot) {
                if(!physical->disk) { physical->disk=1; ++uwp_swap_disk_pages; }
                physical->hash=hash; physical->hash_valid=1;
            }
        }
        page->placed=0;
    } else if(page->kind==3||page->kind==4) {
        physical->hash_valid=0;
        if(!uwp_swap_unmap_view(page)) return -1;
    } else if(page->kind==2) {
        if(!UnmapViewOfFile2(GetCurrentProcess(),(void *)page->address,MEM_PRESERVE_PLACEHOLDER)) return -1;
    }
    if(physical->owner==page->address) {
        physical->owner=0;
        // With only this mapping left there cannot be a replacement owner.
        // Searching every virtual page for every released page makes large
        // unmaps quadratic and blocks file reads behind the region-table lock.
        if(physical->references>1)
            for(size_t i=0;i<uwp_count;++i) if(uwp_pages[i].mapped && &uwp_pages[i]!=page && uwp_pages[i].physical==page->physical) { physical->owner=uwp_pages[i].address; break; }
    }
    if(physical->references) --physical->references;
    page->mapped=page->kind=page->committed=0;
    memset(page->protection,0,sizeof(page->protection));
    return 0;
}
static int uwp_promote(UwpPhysical *physical,uint64_t offset) {
    if(physical->section) return 0;
    HANDLE section=CreateFileMappingFromApp(INVALID_HANDLE_VALUE,NULL,PAGE_READWRITE|SEC_COMMIT,PAGE,NULL);
    if(!section) { fprintf(stderr,"UWP memory: physical alias section failed, error %lu\n",GetLastError()); return -1; }
    void *alias=MapViewOfFile3FromApp(section,GetCurrentProcess(),NULL,0,PAGE,0,PAGE_READWRITE,NULL,0);
    if(!alias) { CloseHandle(section); return -1; }
    UwpPage *owner=uwp_page(physical->owner);
    unsigned char *snapshot=NULL;
    if(owner) {
        /* Reserve rollback storage before destroying any live mapping.
         * A failed replacement can then be represented as an ordinary
         * lazy private page, with all original bytes still owned. */
        snapshot=malloc(PAGE);
        if(!snapshot) goto failed;
        if(owner->kind==3||owner->kind==4) {
            if(!uwp_swap_unmap_view(owner) ||
               !uwp_swap_transfer(owner->physical,alias,0)) goto failed;
            if(physical->hash_valid) {
                ++uwp_swap_hash_checks;
                if(uwp_swap_hash(alias)!=physical->hash) {
                    ++uwp_swap_hash_errors;
                    goto failed;
                }
            }
            memcpy(snapshot,alias,PAGE);
            if(!uwp_swap_coalesce(owner)) goto failed;
        } else {
            if(uwp_commit(owner)<0) goto failed;
            DWORD old[4]; unsigned changed=0;
            if(!uwp_swap_try_freeze(owner,15,old,&changed)) goto failed;
            memcpy(snapshot,(void*)owner->address,PAGE);
            memcpy(alias,snapshot,PAGE);
            if(!VirtualFree((void*)owner->address,PAGE,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) {
                uwp_swap_restore_protection(owner,changed,old);
                goto failed;
            }
            owner->placed=0;
        }
        if(!MapViewOfFile3FromApp(section,GetCurrentProcess(),(void*)owner->address,0,PAGE,
                                 MEM_REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0)) {
            /* The isolated placeholder remains. Publish the saved bytes
             * as lazy-private backing, not a section that never mapped.
             * Subsequent commit or terminal teardown can handle it. */
            free(physical->saved);
            physical->saved=snapshot; snapshot=NULL;
            owner->kind=1; owner->committed=0; owner->placed=0;
            owner->view_mask=0; owner->isolated=1;
            if(physical->disk) { physical->disk=0; --uwp_swap_disk_pages; }
            physical->hash_valid=0;
            goto failed;
        }
        uwp_apply_protection(owner);
        owner->kind=2;
        owner->committed=0;
    } else if(physical->saved) {
        memcpy(alias,physical->saved,PAGE);
    }
    free(snapshot);
    free(physical->saved); physical->saved=NULL;
    UnmapViewOfFile(alias);
    physical->section=section;
    if(physical->disk) { physical->disk=0; --uwp_swap_disk_pages; }
    physical->hash_valid=0;
    (void)offset; ++uwp_aliases;
    return 0;
failed:
    free(snapshot);
    UnmapViewOfFile(alias);
    CloseHandle(section);
    return -1;
}
/* Attach a logical mapping to a free, tracked destination. Section views
 * are eager; private and swap backing remain lazy. On failure, any view
 * already installed is recorded in the page table for the caller to undo. */
static int uwp_attach(UwpPage *page,uint64_t offset,int pageable,const int prot[4]) {
    UwpPhysical *physical=&uwp_physical[offset/PAGE];
    if(page->mapped) return -1;
    if(physical->references && uwp_promote(physical,offset)) return -1;
    if((physical->section || !physical->disk) && !uwp_swap_coalesce(page)) return -1;
    if((physical->section || physical->disk) && !uwp_isolate(page)) return -1;
    if(physical->section) {
        if(!MapViewOfFile3FromApp(physical->section,GetCurrentProcess(),(void*)page->address,
                                 0,PAGE,MEM_REPLACE_PLACEHOLDER,PAGE_READWRITE,NULL,0)) return -1;
        page->kind=2;
    } else page->kind=physical->disk ? 4 : 1;
    page->mapped=1; page->physical=offset; page->pageable=pageable;
    page->committed=0; page->view_mask=0;
    memcpy(page->protection,prot,sizeof(page->protection));
    if(!physical->owner) physical->owner=page->address;
    ++physical->references;
    if(page->kind==2 && !uwp_try_apply_protection(page)) return -1;
    return 0;
}
static int uwp_replace_range(uintptr_t address,uint64_t size,int prot,int reserved,uint64_t offset,int unmap_only) {
    if(!size || address%PAGE || size%PAGE || address<USER_MIN || address>=USER_MAX || size>USER_MAX-address)
        return -1;
    if(!reserved && (offset%PAGE || offset>=POOL_SIZE+FLEX_SPAN || size>POOL_SIZE+FLEX_SPAN-offset || pool())) return -1;
    if(!unmap_only && uwp_reserve(address,size)) return -1;
    if(!reserved) for(uint64_t n=0;n<size;n+=PAGE) {
        UwpPhysical *p=&uwp_physical[(offset+n)/PAGE];
        if(p->references && !p->section &&
           (p->references>1 || p->owner!=address+n) &&
           uwp_promote(p,offset+n)) return -1;
    }
    /* Only occupied replacements need a journal. Capture logical page
     * identity after promotion, before any destination is removed.
     * Backing remains owned by the physical table until VMA commit. */
    typedef struct { size_t index; uint64_t physical; int protection[4],pageable; } Undo;
    Undo *journal=NULL;
    const size_t first=uwp_index(address),count=uwp_index(address+size)-first;
    if(!unmap_only && count!=size/PAGE) return -1;
    size_t occupied=0,private_pages=0;
    for(size_t i=0;i<count;++i) {
        UwpPage *p=&uwp_pages[first+i];
        if(!p->mapped) continue;
        ++occupied;
        if(p->kind==1 && p->committed && !uwp_physical[p->physical/PAGE].pinned)
            ++private_pages;
    }
    if(occupied) {
        if(occupied>SIZE_MAX/sizeof(*journal)) return -1;
        journal=malloc(occupied*sizeof(*journal));
        if(!journal) return -1;
        size_t j=0;
        for(size_t i=0;i<count;++i) {
            UwpPage *p=&uwp_pages[first+i];
            if(!p->mapped) continue;
            journal[j]=(Undo){.index=i,.physical=p->physical,.pageable=p->pageable};
            memcpy(journal[j++].protection,p->protection,sizeof(p->protection));
        }
    }
    /* Prefer the existing disk backing for large committed ranges. If
     * swap is unavailable retain the ordinary RAM path rather than
     * impose an arbitrary limit on valid game allocations. */
    const int preserve=private_pages>(UINT64_C(16)<<20)/PAGE &&
                       !uwp_swap_eviction_failed && uwp_swap_open() ? 3 : 2;
    int pageable=0;
    if(size>=(UINT64_C(256)<<20) && offset<POOL_SIZE && !(prot&PROT_EXEC))
        for(unsigned i=0;i<LIMIT;++i)
            if(blocks[i].used && blocks[i].type==3 && blocks[i].start<=offset && offset-blocks[i].start<blocks[i].size) { pageable=1; break; }
    const int permissions[4]={prot,prot,prot,prot};
    size_t processed=0;
    for(size_t i=0;i<count;++i) {
        UwpPage *page=&uwp_pages[first+i];
        if(page->mapped && uwp_detach(page,preserve)) goto rollback;
        /* This destination has been detached (or was empty). Include it
         * even when attachment fails after publishing a partial view. */
        processed=i+1;
        if(!reserved && uwp_attach(page,offset+i*PAGE,pageable,permissions)) goto rollback;
    }
    free(journal);
    return 0;
rollback:
    /* Remove the entire newly installed prefix before restoring old
     * aliases. Never discard backing during rollback, including flex. */
    for(size_t i=processed;i>0;--i) {
        UwpPage *page=&uwp_pages[first+i-1];
        if(page->mapped && uwp_detach(page,2)) uwp_fail("replacement rollback detach",page->address);
    }
    for(size_t i=0;i<occupied && journal[i].index<processed;++i) {
        UwpPage *page=&uwp_pages[first+journal[i].index];
        if(uwp_attach(page,journal[i].physical,journal[i].pageable,journal[i].protection))
            uwp_fail("replacement rollback restore",page->address);
    }
    free(journal);
    return -1;
}
static int host_map(uintptr_t address,uint64_t size,int prot,int reserved,uint64_t offset) {
    return uwp_replace_range(address,size,prot,reserved,offset,0);
}
static int host_unmap(uintptr_t address,uint64_t size) {
    /* Existing tracked pages only: never reserve previously empty holes
     * merely because an unmap spans them. */
    return uwp_replace_range(address,size,0,1,0,1);
}
/* Physical release may affect aliases in disjoint virtual ranges.
 * Journal all of them before touching any mapping. The caller owns the
 * VM write lock and has preflighted VMA/block metadata. */
static int uwp_unmap_physical(uint64_t start,uint64_t size) {
    typedef struct { size_t index; uint64_t physical; int protection[4],pageable; } Undo;
    const uint64_t end=start+size;
    size_t count=0,private_pages=0;
    for(size_t i=0;i<uwp_count;++i) {
        UwpPage *p=&uwp_pages[i];
        if(!p->mapped || p->physical<start || p->physical>=end) continue;
        ++count;
        if(p->kind==1 && p->committed && !uwp_physical[p->physical/PAGE].pinned)
            ++private_pages;
    }
    if(!count) return 0;
    if(count>SIZE_MAX/sizeof(Undo)) return -1;
    Undo *journal=malloc(count*sizeof(*journal));
    if(!journal) return -1;
    size_t j=0;
    for(size_t i=0;i<uwp_count;++i) {
        UwpPage *p=&uwp_pages[i];
        if(!p->mapped || p->physical<start || p->physical>=end) continue;
        journal[j]=(Undo){.index=i,.physical=p->physical,.pageable=p->pageable};
        memcpy(journal[j++].protection,p->protection,sizeof(p->protection));
    }
    const int preserve=private_pages>(UINT64_C(16)<<20)/PAGE &&
                       !uwp_swap_eviction_failed && uwp_swap_open() ? 3 : 2;
    size_t done=0;
    for(;done<count;++done)
        if(uwp_detach(&uwp_pages[journal[done].index],preserve)) break;
    if(done!=count) {
        /* No allocation block or VMA has been removed. Reattach all
         * previously detached aliases, using the retained backing. */
        for(size_t i=0;i<done;++i) {
            UwpPage *p=&uwp_pages[journal[i].index];
            if(uwp_attach(p,journal[i].physical,journal[i].pageable,journal[i].protection))
                uwp_fail("physical release rollback restore",p->address);
        }
        free(journal);
        return -1;
    }
    free(journal);
    return 0;
}
extern uint64_t runtime_disabled_optimizations;
// The 4 KiB pages of one 16 KiB page are one host region (committed or mapped as a whole), so they
// take one query and one protection change: the GPU's page tracking unprotects 256 KiB windows here
// under the commit lock, and page by page the Series X kept guest threads waiting on that lock for
// hundreds of milliseconds per stall (toggle bit 62: page by page, as before).
static int host_protect(uintptr_t address,uint64_t size,int prot) {
    uwp_commit_acquire();
    int result=0;
    const int page_by_page=(int)((__atomic_load_n(&runtime_disabled_optimizations,__ATOMIC_RELAXED)>>62)&1);
    const uintptr_t last=(address+size+4095)&~(uintptr_t)4095;
    for(uintptr_t at=address&~(uintptr_t)4095;at<last;) {
        UwpPage *page=uwp_page(at); if(!page||!page->mapped) { at+=4096; continue; }
        if(page->kind==3||page->kind==4) {
            if(!uwp_swap_protect(page,(unsigned)((at-page->address)/4096),prot)) { result=-1; break; }
            at+=4096; continue;
        }
        uintptr_t end=page->address+PAGE<last ? page->address+PAGE : last;
        if(page_by_page) end=at+4096;
        MEMORY_BASIC_INFORMATION info; DWORD old;
        if(!VirtualQuery((void *)at,&info,sizeof(info))) { result=-1;break; }
        if(info.State==MEM_COMMIT && !VirtualProtectFromApp((void *)at,end-at,win_prot(prot),&old)) { result=-1;break; }
        for(uintptr_t sub=at;sub<end;sub+=4096) page->protection[(sub-page->address)/4096]=prot;
        at=end;
    }
    uwp_commit_release();
    return result;
}
/* Guest mprotect is a transaction, unlike the GPU's fast temporary
 * protection path. VM write lock is held by the caller. Keep both the
 * logical permission and actual OS permission (which may differ due to
 * GPU tracking). Journal allocation must precede all changes. */
typedef struct { DWORD actual; int logical; unsigned char mapped; } UwpProtectUndo;
static int uwp_guest_protect(uintptr_t address,uint64_t size,int prot) {
    if(!size || address%4096 || size%4096 || size/4096>SIZE_MAX/sizeof(UwpProtectUndo)) return -1;
    size_t count=(size_t)(size/4096), done=0;
    UwpProtectUndo local[32];
    UwpProtectUndo *undo=count<=32 ? local : malloc(count*sizeof(*undo));
    if(!undo) return -1;
    int result=0;
    uwp_commit_acquire();
    for(;done<count;++done) {
        uintptr_t at=address+done*4096;
        UwpPage *p=uwp_page(at);
        if(!p || !p->mapped) { result=-1; break; }
        unsigned i=(unsigned)((at-p->address)/4096), bit=1u<<i;
        int swap=p->kind==3 || p->kind==4;
        MEMORY_BASIC_INFORMATION info;
        if(!VirtualQuery((void*)at,&info,sizeof(info))) { result=-1; break; }
        if(info.State!=MEM_COMMIT && info.State!=MEM_RESERVE) { result=-1; break; }
        int resident=info.State==MEM_COMMIT;
        if(swap && resident!=!!(p->view_mask&bit)) { result=-1; break; }
        undo[done]=(UwpProtectUndo){.actual=info.Protect,.logical=p->protection[i],.mapped=(unsigned char)resident};
        if(resident && info.Protect!=win_prot(prot)) {
            DWORD old;
            if(!VirtualProtectFromApp((void*)at,4096,win_prot(prot),&old)) {
                /* A view may not permit expanding its maximum access.
                 * Remove only that view; retain its authoritative frame.
                 * A later fault installs the view with the new permission. */
                if(!swap || !UnmapViewOfFile2(GetCurrentProcess(),(void*)at,MEM_PRESERVE_PLACEHOLDER)) {
                    result=-1; break;
                }
                p->view_mask&=~bit;
                if(!p->view_mask) { p->kind=4; --uwp_swap_views; }
            }
        }
        p->protection[i]=prot;
    }
    if(result) while(done) {
        --done;
        uintptr_t at=address+done*4096;
        UwpPage *p=uwp_page(at);
        unsigned i=(unsigned)((at-p->address)/4096), bit=1u<<i;
        int swap=p->kind==3 || p->kind==4;
        UwpProtectUndo old=undo[done];
        if(old.mapped && (!swap || (p->view_mask&bit))) {
            DWORD ignored;
            if(!VirtualProtectFromApp((void*)at,4096,old.actual,&ignored)) {
                if(!swap || !UnmapViewOfFile2(GetCurrentProcess(),(void*)at,MEM_PRESERVE_PLACEHOLDER))
                    uwp_fail("guest protection rollback",at);
                p->view_mask&=~bit;
                if(!p->view_mask) { p->kind=4; --uwp_swap_views; }
            }
        }
        p->protection[i]=old.logical;
    }
    uwp_commit_release();
    if(undo!=local) free(undo);
    return result;
}
static void host_discard(uint64_t offset,uint64_t size) {
    if(!uwp_physical) return;
    for(uint64_t at=offset;at<offset+size;at+=PAGE) {
        UwpPhysical *physical=&uwp_physical[at/PAGE];
        free(physical->saved); physical->saved=NULL;
        if(physical->section) { CloseHandle(physical->section); physical->section=NULL; }
        /* An unmapped backing write can leave a resident frame without
         * views. Discard must return that frame to the bounded pool. */
        if(physical->frame) {
            uwp_swap_frames[physical->frame-1]=0;
            --uwp_swap_frame_count;
            physical->frame=0;
        }
        physical->owner=0; physical->references=0;
        if(physical->disk) { physical->disk=0; --uwp_swap_disk_pages; }
        physical->pinned=physical->hash_valid=0;
    }
}
static int uwp_backing_write(uintptr_t address,const void *source,uint64_t size) {
    uwp_commit_acquire();
    int result=1;
    while(size) {
        UwpPage *page=uwp_page(address);
        if(!page||!page->mapped) { result=0; break; }
        uint64_t offset=address-page->address,n=PAGE-offset; if(n>size) n=size;
        UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
        if(physical->disk && !physical->section) {
            if(!uwp_swap_write_backing(page->physical,offset,source,n)) { result=0; break; }
        } else if(physical->section) {
            void *view=MapViewOfFile3FromApp(physical->section,GetCurrentProcess(),NULL,0,PAGE,0,PAGE_READWRITE,NULL,0);
            if(!view) { result=0; break; }
            memcpy((unsigned char *)view+offset,source,n); UnmapViewOfFile(view);
        } else {
            if(uwp_commit(page)<0) { result=0; break; }
            // Fence writes are usually eight bytes. Touch only their 4 KiB host
            // pages; changing all 16 KiB also stalls unrelated guest writers.
            for(uint64_t copied=0;copied<n;) {
                uintptr_t at=address+copied,subpage=at&~(uintptr_t)4095;
                uint64_t bytes=4096-(at-subpage); if(bytes>n-copied) bytes=n-copied;
                MEMORY_BASIC_INFORMATION info; DWORD old;
                if(!VirtualQuery((void *)subpage,&info,sizeof(info))) uwp_fail("host copy protection query",subpage);
                int change=info.Protect!=PAGE_READWRITE && info.Protect!=PAGE_EXECUTE_READWRITE;
                if(change && !VirtualProtectFromApp((void *)subpage,4096,PAGE_READWRITE,&old)) { result=0; break; }
                memcpy((void *)at,(const unsigned char *)source+copied,bytes);
                if(change && !VirtualProtectFromApp((void *)subpage,4096,info.Protect,&old)) uwp_fail("host copy protection restore",subpage);
                copied+=bytes;
            }
            if(!result) break;
        }
        address+=n; source=(const unsigned char *)source+n; size-=n;
    }
    uwp_commit_release();
    return result;
}
/* The memory report (LocalState\memory.txt, main.cpp): game pages in bytes, out[0] committed private
 * (out[1] of those pinned by game code), out[2] shared through a section, out[3] swap views, out[4]
 * swapped out, out[5] reserved. */
void runtime_memory_breakdown(uint64_t out[6]) {
    read_lock(); uwp_commit_acquire();
    memset(out,0,6*sizeof(*out));
    for(size_t i=0;i<uwp_count;++i) {
        const UwpPage *page=&uwp_pages[i];
        out[5]+=PAGE;
        if(!page->mapped) continue;
        const UwpPhysical *physical=&uwp_physical[page->physical/PAGE];
        if(page->kind==1 && page->committed) { out[0]+=PAGE; if(physical->pinned) out[1]+=PAGE; }
        else if(page->kind==2) out[2]+=PAGE;
        else if(page->kind==3) out[3]+=PAGE;
        else if(page->kind==4) out[4]+=PAGE;
    }
    uwp_commit_release(); read_unlock();
}
static void uwp_memory_report(void) {
    uwp_swap_report();
    printf("UWP memory: commit faults=%" PRIu64 ", promoted alias pages=%" PRIu64 ", snapshots=%" PRIu64 ", restored=%" PRIu64 ", virtual pages=%zu\n",uwp_faults,uwp_aliases,uwp_snapshots,uwp_moves,uwp_count);
}

/* Terminal cleanup of the UWP guest windows, after the guest, renderer,
 * callback producers and pager have all stopped. Unlike host_unmap, this
 * discards snapshots and swap contents; these are not persistent saves.
 * On error retain bookkeeping. Retry only tracked, unfinished releases;
 * the host must not re-enter a partially dismantled runtime. */
static enum { UWP_WINDOWS_ACTIVE, UWP_WINDOWS_RELEASING, UWP_WINDOWS_RELEASED } uwp_windows_state;
/* Monotonic terminal progress. In particular never query a successfully
 * released address again: a host allocation may now occupy that address. */
static size_t uwp_release_page_cursor,uwp_release_reservation_cursor;
static unsigned uwp_release_subpage_cursor;
static uintptr_t uwp_release_until;
/* Unlike a tracked successful release, an ambiguous native failure cannot
 * authorize another close on a potentially recycled handle or view. */
static int uwp_release_native_failed;
static int uwp_release_windows(void) {
    if(uwp_release_native_failed) return 0;
    if(uwp_windows_state==UWP_WINDOWS_RELEASED) return 1;
    if(uwp_windows_state==UWP_WINDOWS_ACTIVE) {
        uwp_release_page_cursor=uwp_release_reservation_cursor=0;
        uwp_release_subpage_cursor=0;
        uwp_release_until=0;
        uwp_windows_state=UWP_WINDOWS_RELEASING;
    }
    if(uwp_windows_state!=UWP_WINDOWS_RELEASING) return 0;
    /* Convert mapped/private replacements back into their own placeholders.
     * In particular, do not call uwp_detach: it can write swap and terminate
     * the process on failure. */
    for(;uwp_release_page_cursor<uwp_count;++uwp_release_page_cursor) {
        UwpPage *page=&uwp_pages[uwp_release_page_cursor];
        if(page->kind==2) {
            if(!UnmapViewOfFile2(GetCurrentProcess(),(void *)page->address,MEM_PRESERVE_PLACEHOLDER)) return 0;
        } else if(page->kind==3||page->kind==4) {
            for(unsigned sub=0;sub<4;++sub) if(page->view_mask&(1u<<sub)) {
                if(!UnmapViewOfFile2(GetCurrentProcess(),(void *)(page->address+sub*4096),MEM_PRESERVE_PLACEHOLDER)) return 0;
                page->view_mask&=~(1u<<sub);
            }
        } else if(page->placed) {
            if(!VirtualFree((void *)page->address,PAGE,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) return 0;
            page->placed=0;
        }
        page->mapped=page->kind=page->committed=0;
    }
    /* Reservations include both large untouched runs and individually split
     * 4 KiB placeholders. Release each actual allocation exactly once.
     * Refuse to touch a region outside the recorded guest page table. */
    for(;uwp_release_reservation_cursor<uwp_count;++uwp_release_reservation_cursor) {
        size_t i=uwp_release_reservation_cursor;
        for(;uwp_release_subpage_cursor<4;++uwp_release_subpage_cursor) {
            uintptr_t at=uwp_pages[i].address+uwp_release_subpage_cursor*4096;
            if(at<uwp_release_until) continue;
            MEMORY_BASIC_INFORMATION info;
            if(!VirtualQuery((void *)at,&info,sizeof(info)) ||
               info.State!=MEM_RESERVE || (uintptr_t)info.BaseAddress!=at ||
               (uintptr_t)info.AllocationBase!=at || !info.RegionSize ||
               info.RegionSize>USER_MAX-at || info.RegionSize%4096) return 0;
            uintptr_t end=at+info.RegionSize;
            /* Require every covered 16 KiB page to be recorded and contiguous. */
            size_t j=i;
            for(uintptr_t check=at&~(uintptr_t)(PAGE-1);check<end;check+=PAGE,++j)
                if(j>=uwp_count||uwp_pages[j].address!=check) return 0;
            if(!VirtualFree((void *)at,0,MEM_RELEASE)) return 0;
            uwp_release_until=end;
        }
        uwp_release_subpage_cursor=0;
    }
    if(uwp_physical) for(uint64_t i=0;i<(POOL_SIZE+FLEX_SPAN)/PAGE;++i) {
        UwpPhysical *physical=&uwp_physical[i];
        free(physical->saved);
        physical->saved=NULL;
        if(physical->section) {
            if(!CloseHandle(physical->section)) { uwp_release_native_failed=1; return 0; }
            physical->section=NULL;
        }
    }
    if(uwp_swap_alias) {
        if(!UnmapViewOfFile(uwp_swap_alias)) { uwp_release_native_failed=1; return 0; }
        uwp_swap_alias=NULL;
    }
    if(uwp_swap_section) {
        if(!CloseHandle(uwp_swap_section)) { uwp_release_native_failed=1; return 0; }
        uwp_swap_section=NULL;
    }
    if(uwp_swap_file!=INVALID_HANDLE_VALUE) {
        if(!CloseHandle(uwp_swap_file)) { uwp_release_native_failed=1; return 0; }
        uwp_swap_file=INVALID_HANDLE_VALUE;
    }
    free(uwp_swap_frames); uwp_swap_frames=NULL;
    free(uwp_physical); uwp_physical=NULL;
    free(uwp_pages); uwp_pages=NULL;
    uwp_count=uwp_capacity=0;
    uwp_swap_frame_count=uwp_swap_disk_pages=uwp_swap_views=0;
    uwp_release_page_cursor=uwp_release_reservation_cursor=0;
    uwp_release_subpage_cursor=0;
    uwp_release_until=0;
    uwp_windows_state=UWP_WINDOWS_RELEASED;
    return 1;
}
