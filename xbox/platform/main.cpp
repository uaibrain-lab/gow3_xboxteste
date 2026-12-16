#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.AccessCache.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.UI.Popups.h>
#include <windows.h>
#include <psapi.h>
#include <unknwn.h>
#include <gamingdeviceinformation.h>
#include <fileapifromapp.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <io.h>
#include <fstream>
#include <map>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>
#include <vector>
#include <utility>
#include <optional>
#include "prepare_game.h"
#include "embedded_prepare.h"

extern "C" int gow3_probe_main(int argc,char **argv);
extern "C" FILE *gow3_uwp_fopen(const char *path,const char *mode);
extern "C" HANDLE gow3_uwp_find(const char *pattern,WIN32_FIND_DATAA *out);
extern "C" BOOL gow3_uwp_find_next(HANDLE handle,WIN32_FIND_DATAA *out);
static std::atomic<bool> finished{false};
static std::atomic<bool> game_mode{false};
static uint64_t memory_limit_override=0;
extern "C" void runtime_memory_start_paging();
extern "C" void runtime_wait_report(void);
extern "C" void runtime_sample_threads(void);
extern "C" void runtime_memory_breakdown(uint64_t out[6]);
#ifdef GOW3_LINK_RENDERER
extern "C" void gow3_gpu_state(char *out,size_t size);
extern "C" void gow3_gpu_history(char *out,size_t size);
extern "C" void gow3_gpu_memory(char *out,size_t size);
#endif
// LocalState\memory.txt asks for this report in loader.log: what the app's memory (the Xbox counts it against
// the app limit) is made of.
static void memory_report() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb=sizeof counters;
    GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),sizeof counters);
    uint64_t image=0,mapped=0,private_bytes=0;
    // Committed memory per allocation (its regions are adjacent), for the largest ones below.
    struct Allocation { uintptr_t base; uint64_t committed; DWORD type,protect; };
    std::vector<Allocation> allocations;
    MEMORY_BASIC_INFORMATION info;
    for(uintptr_t at=0;VirtualQuery(reinterpret_cast<void *>(at),&info,sizeof info);) {
        const uintptr_t next=reinterpret_cast<uintptr_t>(info.BaseAddress)+info.RegionSize;
        if(info.State==MEM_COMMIT) {
            (info.Type==MEM_IMAGE ? image : info.Type==MEM_MAPPED ? mapped : private_bytes)+=info.RegionSize;
            const uintptr_t base=reinterpret_cast<uintptr_t>(info.AllocationBase);
            if(info.Type!=MEM_IMAGE) {
                if(!allocations.empty() && allocations.back().base==base) allocations.back().committed+=info.RegionSize;
                else allocations.push_back({base,info.RegionSize,info.Type,info.Protect});
            }
        }
        if(next<=at) break;
        at=next;
    }
    std::sort(allocations.begin(),allocations.end(),[](const Allocation& a,const Allocation& b) { return a.committed>b.committed; });
    allocations.resize(std::min<size_t>(allocations.size(),12));
    uint64_t game[6]{};
    runtime_memory_breakdown(game);
    const uint64_t other=private_bytes>game[0] ? private_bytes-game[0] : 0;
    std::printf("Memory report: app %llu of %llu MiB; private commit %llu MiB, working set %llu MiB\n",
        winrt::Windows::System::MemoryManager::AppMemoryUsage()>>20,
        winrt::Windows::System::MemoryManager::AppMemoryUsageLimit()>>20,
        static_cast<unsigned long long>(counters.PrivateUsage>>20),static_cast<unsigned long long>(counters.WorkingSetSize>>20));
    std::printf("Memory: committed address space: exe and DLLs %llu MiB, mapped sections %llu MiB, private %llu MiB\n",
        image>>20,mapped>>20,private_bytes>>20);
    std::printf("Memory: game pages %llu MiB committed (%llu MiB pinned), %llu MiB shared, %llu MiB swap views, %llu MiB swapped out, %llu MiB reserved\n",
        game[0]>>20,game[1]>>20,game[2]>>20,game[3]>>20,game[4]>>20,game[5]>>20);
    std::printf("Memory: private memory outside the game pages (heaps, graphics driver) %llu MiB\n",other>>20);
    // Touched pages, sampled every 64 KiB: committed but untouched memory still counts on the Xbox.
    for(const Allocation& allocation:allocations) {
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> samples(static_cast<size_t>((allocation.committed+65535)>>16));
        for(size_t i=0;i<samples.size();++i) samples[i].VirtualAddress=reinterpret_cast<void *>(allocation.base+(i<<16));
        uint64_t resident=0;
        if(QueryWorkingSetEx(GetCurrentProcess(),samples.data(),static_cast<DWORD>(samples.size()*sizeof(samples[0]))))
            for(const auto& sample:samples) if(sample.VirtualAttributes.Valid) resident+=65536;
        std::printf("Memory: allocation at %p: %llu MiB committed, ~%llu MiB touched, %s, protection %#lx\n",
            reinterpret_cast<void *>(allocation.base),allocation.committed>>20,resident>>20,
            allocation.type==MEM_MAPPED ? "mapped" : "private",allocation.protect);
    }
#ifdef GOW3_LINK_RENDERER
    char gpu[1024]{};
    gow3_gpu_memory(gpu,sizeof gpu);
    std::printf("GPU memory: %s\n",gpu);
#endif
    std::fflush(stdout);
}
extern "C" void gow3_uwp_pager_thread_init() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
}
extern "C" void gow3_uwp_pager_thread_uninit() {
    winrt::uninit_apartment();
}
extern "C" uint64_t gow3_uwp_app_memory_usage() {
    return winrt::Windows::System::MemoryManager::AppMemoryUsage();
}
extern "C" uint64_t gow3_uwp_app_memory_limit() {
    auto actual=winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
    return memory_limit_override ? std::min(memory_limit_override,actual) : actual;
}
static winrt::agile_ref<winrt::Windows::UI::Core::CoreWindow> core_window;
static std::mutex core_window_mutex;
static bool core_window_bound=false;
static bool host_window_bound=false;
static std::atomic<bool> window_closed{false};
#ifdef GOW3_EMBEDDED_HOST
namespace {
std::mutex embedded_run_mutex;
enum class EmbeddedRunState { Idle, Starting, Running, Returned, Failed, ReleasePending, ReleasedTerminal, RearmPending };
std::mutex embedded_release_mutex;
unsigned embedded_release_stage=GOW3_RELEASE_GUEST_DRAIN;
unsigned embedded_rearm_stage=GOW3_REARM_LOADER;
EmbeddedRunState embedded_run_state=EmbeddedRunState::Idle;
}
#endif
#ifdef GOW3_BUILD_GRAPHICS
#include "../graphics/present_bridge.h"
#include "input.h"
#ifdef GOW3_LINK_RENDERER
#include "../../gpu/spartanportgpu.h"
#endif
extern "C" IUnknown* gow3_uwp_core_window() {
    std::lock_guard<std::mutex> guard(core_window_mutex);
    if(!core_window_bound) return nullptr;
    auto window=core_window.get();
    void* result=nullptr;
    winrt::copy_to_abi(window,result);
    return reinterpret_cast<IUnknown*>(result);
}
#endif

// The host binds its existing CoreWindow on the UI thread. This does not
// activate another view, register navigation events or run the guest.
extern "C" int gow3_uwp_bind_host_window(void* unknown) {
#if defined(GOW3_BUILD_GRAPHICS) && defined(GOW3_LINK_RENDERER)
    if(!unknown) return 0;
    try {
        winrt::com_ptr<IUnknown> source;
        source.copy_from(static_cast<IUnknown*>(unknown));
        auto window=source.as<winrt::Windows::UI::Core::CoreWindow>();
        if(!window.Dispatcher().HasThreadAccess()) return 0;
        auto reference=winrt::agile_ref(window);
#ifdef GOW3_EMBEDDED_HOST
        std::lock_guard<std::mutex> run_guard(embedded_run_mutex);
        if(embedded_run_state!=EmbeddedRunState::Idle) return 0;
#endif
        std::lock_guard<std::mutex> guard(core_window_mutex);
        if(core_window_bound||!spartanportgpu_enable_embedded_window()) return 0;
        core_window=std::move(reference);
        core_window_bound=host_window_bound=true;
        return 1;
    } catch(...) { return 0; }
#else
    (void)unknown;
    return 0;
#endif
}

// Only the session coordinator may call this, after all renderer, guest
// and UI callback producers have stopped and the native surface is released.
extern "C" int gow3_uwp_unbind_host_window_quiescent() {
#if defined(GOW3_BUILD_GRAPHICS) && defined(GOW3_LINK_RENDERER)
    std::lock_guard<std::mutex> guard(core_window_mutex);
    if(!host_window_bound||!spartanportgpu_release_window_wrapper()) return 0;
    core_window={};
    core_window_bound=host_window_bound=false;
    return 1;
#else
    return 0;
#endif
}

// The normal program exit would run static destructors and DLL teardown while the game's threads
// still run, and during gameplay that hung for minutes with the last frame on screen.
[[noreturn]] static void exit_now(const char* reason) {
    if(!finished.load()) std::printf("UWP lifecycle: exiting (%s)\n",reason);
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(),0);
    for(;;) Sleep(INFINITE);
}
// Closes the app the way closing its window does; ends the process if the window is still open after 3 s.
[[noreturn]] static void close_app(const char* reason) {
    core_window.get().Dispatcher().RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::High,[] {
        winrt::Windows::ApplicationModel::Core::CoreApplication::Exit();
    });
    for(int wait=0;wait<12&&!window_closed;++wait) Sleep(250);
    exit_now(window_closed ? "window closed" : reason);
}

// A system dialog for the player, which the controller operates: the index of the chosen button, -1 when it
// could not be shown. The last button is the one B (Escape) chooses.
static int ask(std::string const& text,std::vector<std::string> const& buttons) {
    std::printf("Player dialog: %s\n",text.c_str());
    auto choice=std::make_shared<std::promise<int>>();
    auto answer=choice->get_future();
    core_window.get().Dispatcher().RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,[text,buttons,choice] {
        try {
            winrt::Windows::UI::Popups::MessageDialog dialog(winrt::to_hstring(text),L"God of War III");
            for(size_t i=0;i<buttons.size();++i)
                dialog.Commands().Append(winrt::Windows::UI::Popups::UICommand(winrt::to_hstring(buttons[i]),nullptr,winrt::box_value(int(i))));
            dialog.DefaultCommandIndex(0);
            dialog.CancelCommandIndex(uint32_t(buttons.size()-1));
            dialog.ShowAsync().Completed([choice](auto const& operation,winrt::Windows::Foundation::AsyncStatus status) {
                int index=-1;
                try {
                    if(status==winrt::Windows::Foundation::AsyncStatus::Completed)
                        if(auto command=operation.GetResults()) index=winrt::unbox_value<int>(command.Id());
                } catch(winrt::hresult_error const&) {}
                choice->set_value(index);
            });
        } catch(winrt::hresult_error const& error) {
            std::printf("Player dialog failed: 0x%08x\n",static_cast<unsigned>(error.code()));
            choice->set_value(-1);
        }
    });
    int index=answer.get();
    std::printf("Player choice: %d\n",index);
    return index;
}
// Players see the message and the app closes; developers (run.txt) find it in loader.log.
static void stop(std::string const& message,bool player) {
    std::printf("STOP: %s\n",message.c_str());
    if(!player) return;
    ask(message,{"OK"});
    close_app("closed after a message");
}

// A dump folder is usable when the game's file functions (the FromApp ones) can open its eboot.bin.
static bool dump_readable(std::string const& dump) {
    FILE *probe=gow3_uwp_fopen((dump+"\\eboot.bin").c_str(),"rb");
    if(probe) std::fclose(probe);
    return probe!=nullptr;
}

// Where a game folder is, in the player's words.
static std::string describe_place(std::string const& dump) {
    return _strnicmp(dump.c_str(),"D:\\DevelopmentFiles",19)==0 ? "internal storage" : "USB drive";
}

// The chosen game folder (from the launcher's list or the picker) is kept in LocalState\game-folder.txt.
static std::wstring game_folder_file() {
    return std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path())+L"\\game-folder.txt";
}
static void remember_dump(std::string const& dump) {
    std::ofstream file(game_folder_file(),std::ios::trunc);
    file<<dump<<"\n";
}

// The folder the player chose, kept across starts: game-folder.txt, else a folder of the picker in the app's access list
// (which follows renames); empty when there is none or it cannot be read any more.
static std::string chosen_dump() {
    {
        std::ifstream file(game_folder_file());
        std::string dump;
        if(std::getline(file,dump)&&!dump.empty()) {
            if(dump.back()=='\r') dump.pop_back();
            const bool readable=dump_readable(dump);
            std::printf("Chosen game folder %s: %s\n",dump.c_str(),readable ? "found" : "not readable");
            if(readable) return dump;
        }
    }
    using namespace winrt::Windows::Storage::AccessCache;
    try {
        auto list=StorageApplicationPermissions::FutureAccessList();
        if(!list.ContainsItem(L"dump")) return {};
        auto dump=winrt::to_string(list.GetFolderAsync(L"dump").get().Path());
        const bool readable=!dump.empty()&&dump_readable(dump);
        std::printf("Chosen game folder %s: %s\n",dump.c_str(),readable ? "found" : "not readable");
        return readable ? dump : std::string{};
    } catch(winrt::hresult_error const& error) {
        std::printf("Chosen game folder: 0x%08x\n",static_cast<unsigned>(error.code()));
        return {};
    }
}

// Opens the system's folder picker on the window's thread: the chosen folder, or null.
static winrt::Windows::Storage::StorageFolder pick_folder() {
    using winrt::Windows::Storage::StorageFolder;
    auto choice=std::make_shared<std::promise<StorageFolder>>();
    auto answer=choice->get_future();
    core_window.get().Dispatcher().RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,[choice] {
        try {
            winrt::Windows::Storage::Pickers::FolderPicker picker;
            picker.SuggestedStartLocation(winrt::Windows::Storage::Pickers::PickerLocationId::ComputerFolder);
            picker.FileTypeFilter().Append(L"*");
            picker.PickSingleFolderAsync().Completed([choice](auto const& operation,winrt::Windows::Foundation::AsyncStatus status) {
                StorageFolder folder{nullptr};
                try { if(status==winrt::Windows::Foundation::AsyncStatus::Completed) folder=operation.GetResults(); }
                catch(winrt::hresult_error const&) {}
                choice->set_value(folder);
            });
        } catch(winrt::hresult_error const& error) {
            std::printf("Folder picker failed: 0x%08x\n",static_cast<unsigned>(error.code()));
            choice->set_value(StorageFolder{nullptr});
        }
    });
    return answer.get();
}

// A folder from the picker: its path when the game can read it (then it is remembered for later starts), else empty
// with the reason for the player in `problem`. The picker's own access is checked too, so the log tells a folder
// without the game from one the game's file functions cannot read.
static std::string use_picked(winrt::Windows::Storage::StorageFolder const& folder,std::string& problem) {
    auto dump=winrt::to_string(folder.Path());
    bool listed=false;
    unsigned listed_error=0;
    try { folder.GetFileAsync(L"eboot.bin").get(); listed=true; }
    catch(winrt::hresult_error const& error) { listed_error=static_cast<unsigned>(error.code()); }
    const bool readable=!dump.empty()&&dump_readable(dump);
    const DWORD read_error=readable ? 0 : GetLastError();
    std::printf("Folder picker: '%s'; eboot.bin through the picker's access: %s (0x%08x), through the game's file "
                "functions: %s (error %lu)\n",dump.c_str(),listed ? "found" : "not found",listed_error,
                readable ? "readable" : "not readable",read_error);
    if(readable) {
        winrt::Windows::Storage::AccessCache::StorageApplicationPermissions::FutureAccessList().AddOrReplace(L"dump",folder);
        remember_dump(dump);
        return dump;
    }
    problem=listed ? "The game cannot read its files from "+dump+".\n\nCopy the dump to a USB drive and choose it there."
                   : "There is no eboot.bin in "+(dump.empty() ? std::string("this folder") : dump)+".\n\nChoose the folder of "
                     "the dump: the one with eboot.bin, sce_module, sce_sys and dvdroot_ps4.";
    return {};
}

// Asks for the dump folder until the game can read one; empty when the player closes the app instead.
static std::string choose_dump(std::string text) {
    for(;;) {
        if(ask(text,{"Choose folder","Close"})!=0) return {};
        auto folder=pick_folder();
        if(!folder) { std::puts("Folder picker: nothing chosen"); continue; }
        if(auto dump=use_picked(folder,text);!dump.empty()) return dump;
    }
}

// A folder chosen in the launcher (vk_presenter.cpp) is remembered. The running game keeps the folder it started with,
// so a different one closes the app after asking the player to start it again; the same one returns what the menu shows.
static std::string switch_game_folder(std::string const& dump) {
    remember_dump(dump);
    const char* current=std::getenv("SPARTAN_PRECOMPILE_DUMP");
    if(current&&_stricmp(dump.c_str(),current)==0) return "This is already the game folder.";
    std::printf("Game folder chosen: %s\n",dump.c_str());
    ask("Game folder: "+dump+" ("+describe_place(dump)+")\n\nStart the app again to play from this folder.",{"OK"});
    close_app("game folder changed");
}

// The launcher's "Browse USB drive...": the picker; `message` gets what the menu shows (empty when it was cancelled).
extern "C" void gow3_uwp_choose_game_folder(char *message,size_t size) {
    auto folder=pick_folder();
    std::string text;
    if(!folder) std::puts("Folder picker: nothing chosen");
    else if(auto dump=use_picked(folder,text);!dump.empty()) text=switch_game_folder(dump);
    std::snprintf(message,size,"%s",text.c_str());
}

// The launcher's choice of a folder from its list.
extern "C" void gow3_uwp_use_game_folder(const char *dump,char *message,size_t size) {
    std::snprintf(message,size,"%s",switch_game_folder(dump).c_str());
}

// The launcher's line about the folder the game runs from.
extern "C" void gow3_uwp_game_folder_line(char *out,size_t size) {
    const char* current=std::getenv("SPARTAN_PRECOMPILE_DUMP");
    if(!current||!*current) { std::snprintf(out,size,"%s",""); return; }
    std::snprintf(out,size,"Game folder: %s (%s)",current,describe_place(current).c_str());
}

// Every \dumps\GodOfWar3 on a USB drive.
static std::vector<std::string> usb_dumps() {
    std::vector<std::string> roots;
    try {
        for(auto const& drive:winrt::Windows::Storage::KnownFolders::RemovableDevices().GetFoldersAsync().get()) {
            auto root=winrt::to_string(drive.Path());
            if(!root.empty()) roots.push_back(root);
        }
    } catch(winrt::hresult_error const& error) {
        std::printf("USB drive list failed: 0x%08x\n",static_cast<unsigned>(error.code()));
    }
    // The console names its first USB drive E:; it is tried when the list does not include it.
    if(std::none_of(roots.begin(),roots.end(),[](std::string const& root) { return _strnicmp(root.c_str(),"E:",2)==0; }))
        roots.push_back("E:\\");
    std::vector<std::string> found;
    for(auto root:roots) {
        if(root.back()!='\\') root+='\\';
        std::string dump=root+"dumps\\GodOfWar3";
        const bool readable=dump_readable(dump);
        std::printf("Game dump %s: %s\n",dump.c_str(),readable ? "found" : "not found");
        if(readable) found.push_back(dump);
    }
    return found;
}

// The player's dump: the folder \dumps\GodOfWar3 on a USB drive.
static std::string find_dump() {
    auto found=usb_dumps();
    return found.empty() ? std::string{} : found.front();
}

static bool read_file(std::string const& path,Gow3Prepare::Bytes& data);

// A dump of this game: an eboot.bin and a param.sfo that names God of War III Remastered (other PS4 dumps may sit
// next to it).
static bool is_game_dump(std::string const& folder) {
    Gow3Prepare::Bytes sfo;
    return dump_readable(folder)&&read_file(folder+"\\sce_sys\\param.sfo",sfo)&&Gow3Prepare::CheckTitle(sfo).empty();
}

// The internal storage a Dev Mode app may read without the picker: the dumps of this game under `root`
// (D:\DevelopmentFiles on the Xbox), at most three folders deep, nearest first, at most `limit` of them.
static std::vector<std::string> find_internal_dumps(std::string const& root="D:\\DevelopmentFiles",size_t limit=8) {
    const auto started=std::chrono::steady_clock::now();
    std::vector<std::pair<std::string,int>> folders={{root,0}};
    std::vector<std::string> found;
    size_t index=0;
    for(;index<folders.size()&&index<500&&found.size()<limit;++index) {
        auto [folder,depth]=folders[index];
        if(is_game_dump(folder)) { found.push_back(folder); continue; }
        if(depth==3) continue;
        WIN32_FIND_DATAA entry{};
        HANDLE search=gow3_uwp_find((folder+"\\*").c_str(),&entry);
        if(search==INVALID_HANDLE_VALUE) continue;
        do {
            const std::string name=entry.cFileName;
            // WindowsApps holds the installed Dev Mode apps.
            if(!(entry.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||name=="."||name==".."||name=="WindowsApps") continue;
            folders.emplace_back(folder+(folder.back()=='\\' ? "" : "\\")+name,depth+1);
        } while(gow3_uwp_find_next(search,&entry));
        FindClose(search);
    }
    std::string names;
    for(auto const& dump:found) names+=(names.empty() ? "" : ", ")+dump;
    std::printf("Game search in %s: %s (%zu folders, %lld ms)\n",root.c_str(),found.empty() ? "not found" : names.c_str(),
        std::min(index,folders.size()),static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now()-started).count()));
    return found;
}
static std::string find_internal_dump() {
    auto found=find_internal_dumps();
    return found.empty() ? std::string{} : found.front();
}

// The launcher's list for "Choose game folder" (vk_presenter.cpp): every dump of this game the app finds by itself (the
// current and chosen folders, D:\DevelopmentFiles, \dumps\GodOfWar3 on USB drives), one "path<TAB>place" per line.
extern "C" void gow3_uwp_find_game_folders(char *out,size_t size) {
    std::vector<std::string> found;
    const auto add=[&](std::string const& dump) {
        if(dump.empty()||std::any_of(found.begin(),found.end(),[&](std::string const& known) {
            return _stricmp(known.c_str(),dump.c_str())==0; })) return;
        found.push_back(dump);
    };
    if(const char* current=std::getenv("SPARTAN_PRECOMPILE_DUMP")) add(current);
    add(chosen_dump());
    for(auto const& dump:find_internal_dumps()) add(dump);
    for(auto const& dump:usb_dumps()) add(dump);
    std::string text;
    for(auto const& dump:found) text+=dump+"\t"+describe_place(dump)+"\n";
    std::snprintf(out,size,"%s",text.c_str());
}

static bool read_file(std::string const& path,Gow3Prepare::Bytes& data) {
    FILE *file=gow3_uwp_fopen(path.c_str(),"rb");
    if(!file) return false;
    data.clear();
    std::vector<uint8_t> chunk(1<<20);
    for(size_t count;(count=std::fread(chunk.data(),1,chunk.size(),file))>0;) data.insert(data.end(),chunk.begin(),chunk.begin()+count);
    const bool ok=!std::ferror(file);
    std::fclose(file);
    return ok;
}
static bool write_file(std::string const& path,Gow3Prepare::Bytes const& data) {
    FILE *file=gow3_uwp_fopen(path.c_str(),"wb");
    if(!file) return false;
    const bool ok=std::fwrite(data.data(),1,data.size(),file)==data.size();
    return std::fclose(file)==0&&ok;
}

// The game files the launcher runs are made from the player's own dump and are never packaged: on the first
// start into LocalState\Prepared, and again when the dump, the patch file or their format changes. Players are
// asked first; developers (run.txt) get them without asking, and the prepare mode always makes them anew.
static bool prepare_game(std::string const& dump,std::string const& prepared,bool player,bool always) {
    Gow3Prepare::Dump files;
    const std::pair<const char*,Gow3Prepare::Bytes*> inputs[]={{"eboot.bin",&files.eboot},
        {"sce_module\\libc.prx",&files.libc},{"sce_module\\libSceFios2.prx",&files.fios},{"sce_sys\\param.sfo",&files.sfo}};
    for(auto [name,data]:inputs) {
        if(!read_file(dump+"\\"+name,*data)||data->empty()) {
            stop("The game dump in "+dump+" is incomplete: "+name+" is missing or empty.\n\nCopy the whole dump again.",player);
            return false;
        }
    }
    Gow3Prepare::Bytes patch_file;
    const std::string patch_path=winrt::to_string(winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path())+
        "\\Patches\\CUSA01623.xml";
    if(!read_file(patch_path,patch_file)) { stop("This app is incomplete: its patch file is missing. Install the app again.",player); return false; }
    const std::string patches(patch_file.begin(),patch_file.end());
    if(auto problem=Gow3Prepare::CheckTitle(files.sfo);!problem.empty()) { stop("The game dump in "+dump+" "+problem,player); return false; }
    char marker[96];
    std::snprintf(marker,sizeof marker,"gow3-uwp-prepared " GOW3_PREPARED_FORMAT "\nsource %016llx\n",
                  static_cast<unsigned long long>(Gow3Prepare::Fingerprint(files,patches)));
    std::vector<std::string> outputs={"boot-linked.bin","content.bin","resolutions.txt"};
    for(auto name:Gow3Prepare::Resolutions) outputs.push_back(std::string("patches-")+name+".bin");
    if(!always) {
        Gow3Prepare::Bytes current;
        bool ready=read_file(prepared+"\\format.txt",current)&&std::string(current.begin(),current.end())==marker;
        for(auto const& name:outputs) {
            FILE *probe=ready ? gow3_uwp_fopen((prepared+"\\"+name).c_str(),"rb") : nullptr;
            ready=probe!=nullptr;
            if(probe) std::fclose(probe);
        }
        if(ready) { std::printf("Prepared game files: %s\n",prepared.c_str()); return true; }
    }
    if(player&&ask("Game found: "+dump+"\n\nPrepare the game files? This is needed once and takes a few seconds.",{"Prepare","Cancel"})!=0)
        close_app("game preparation declined");
    std::printf("Preparing game files from %s\n",dump.c_str());
    const auto started=std::chrono::steady_clock::now();
    Gow3Prepare::Files result;
    try { result=Gow3Prepare::Prepare(files,patches); }
    catch(std::exception const& error) { stop(std::string("Preparing the game files failed: ")+error.what(),player); return false; }
    DeleteFileFromAppW(winrt::to_hstring(prepared+"\\format.txt").c_str());
    // resolutions.txt: one "<resolution> <direct memory MiB>" line per patches-<resolution>.bin.
    std::string memory;
    std::vector<std::pair<std::string,Gow3Prepare::Bytes>> written;
    written.emplace_back("boot-linked.bin",std::move(result.boot));
    written.emplace_back("content.bin",std::move(result.content));
    for(auto& resolution:result.resolutions) {
        memory+=resolution.name+" "+std::to_string(resolution.dmem_mb)+"\n";
        written.emplace_back("patches-"+resolution.name+".bin",std::move(resolution.patches));
    }
    written.emplace_back("resolutions.txt",Gow3Prepare::Bytes(memory.begin(),memory.end()));
    for(auto const& [name,data]:written) {
        if(!write_file(prepared+"\\"+name,data)) { stop("Writing the prepared game file "+name+" failed.",player); return false; }
    }
    if(!write_file(prepared+"\\format.txt",Gow3Prepare::Bytes(marker,marker+std::strlen(marker)))) {
        stop("Writing the prepared game files failed.",player); return false;
    }
    std::printf("Prepared game files in %lld ms: %s\n",static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now()-started).count()),prepared.c_str());
    return true;
}

// Called from an MTA worker of a host that owns its UI. Reuse the same
// preparation code and cache format as the standalone loader; never launch
// the guest, choose another folder, or mutate the process environment here.
extern "C" int gow3_uwp_prepare_selected_dump(const char *dump,const char *engine_root) {
    if(!dump||!*dump||!engine_root||!*engine_root) return GOW3_PREPARE_INVALID_ARGUMENT;
    static std::mutex prepare_mutex;
    std::lock_guard<std::mutex> guard(prepare_mutex);
    try {
        const std::string root(engine_root),prepared=root+"\\Prepared",user=root+"\\user";
        const auto ensure_directory=[](const std::string& path) {
            auto wide=winrt::to_hstring(path);
            if(CreateDirectoryW(wide.c_str(),nullptr)) return true;
            if(GetLastError()!=ERROR_ALREADY_EXISTS) return false;
            const DWORD attr=GetFileAttributesW(wide.c_str());
            return attr!=INVALID_FILE_ATTRIBUTES&&(attr&FILE_ATTRIBUTE_DIRECTORY)!=0;
        };
        if(!ensure_directory(root)||!ensure_directory(prepared)||!ensure_directory(user))
            return GOW3_PREPARE_STORAGE_ERROR;
        return prepare_game(dump,prepared,false,false) ? GOW3_PREPARE_OK : GOW3_PREPARE_FAILED;
    } catch(...) { return GOW3_PREPARE_FAILED; }
}

// Both entry points use exactly the same prepared files and loader flags.
struct Gow3BootPlan {
    std::vector<std::string> arguments;
    std::string resolution;
    std::string direct_memory;
    std::string dump,engine_root,user;
    std::string hud="0 0"; // SPARTAN_HOST_HUD
    std::string language="en",log; // SPARTAN_HOST_LANG and this session's log
};

static bool known_resolution(const std::string& name) {
    for(const char* candidate:Gow3Prepare::Resolutions)
        if(name==candidate) return true;
    return false;
}

static std::unique_ptr<Gow3BootPlan> make_boot_plan(const std::string& dump,
    const std::string& prepared,const std::string& user,std::string resolution,
    const std::string& mode,bool allow_fallback) {
    std::map<std::string,std::string> direct_memory;
    std::ifstream file(winrt::to_hstring(prepared+"\\resolutions.txt").c_str());
    for(std::string name,megabytes;file>>name>>megabytes;) {
        if(!known_resolution(name)||megabytes.empty()||
           !std::all_of(megabytes.begin(),megabytes.end(),[](char c){return c>='0'&&c<='9';})) continue;
        try {
            if(std::stoul(megabytes)>0) direct_memory[name]=megabytes;
        } catch(...) {}
    }
    if(!known_resolution(resolution)||!direct_memory.count(resolution)) {
        if(!allow_fallback||!direct_memory.count("720p")) return {};
        std::printf("UWP graphics: no patches prepared for %s, 720p instead\n",resolution.c_str());
        resolution="720p";
    }
    auto plan=std::make_unique<Gow3BootPlan>();
    plan->resolution=resolution;
    plan->direct_memory=direct_memory.at(resolution);
    plan->arguments={"gow3-uwp",prepared+"\\boot-linked.bin"};
#ifdef GOW3_LINK_RENDERER
    if(mode!="boot") plan->arguments.push_back("--cpu-only");
#else
    plan->arguments.push_back("--cpu-only");
#endif
    plan->arguments.insert(plan->arguments.end(),{"--app0",dump,"--user",user,
        "--content-profile",prepared+"\\content.bin","--patches",prepared+"\\patches-"+resolution+".bin"});
    if(mode=="imports") plan->arguments.push_back("--check-imports");
    return plan;
}

extern "C" int gow3_uwp_prepare_boot_plan(const char* dump,const char* engine_root,
    const char* resolution,Gow3BootPlan** out) {
    if(!out) return GOW3_PREPARE_INVALID_ARGUMENT;
    *out=nullptr;
    if(!dump||!*dump||!engine_root||!*engine_root||!resolution||!*resolution)
        return GOW3_PREPARE_INVALID_ARGUMENT;
#ifndef GOW3_LINK_RENDERER
    return GOW3_PREPARE_RENDERER_UNAVAILABLE;
#else
    try {
        if(!known_resolution(resolution)) return GOW3_PREPARE_INVALID_ARGUMENT;
        const int result=gow3_uwp_prepare_selected_dump(dump,engine_root);
        if(result!=GOW3_PREPARE_OK) return result;
        const std::string root(engine_root);
        auto plan=make_boot_plan(dump,root+"\\Prepared",root+"\\user",resolution,"boot",false);
        if(!plan) return GOW3_PREPARE_FAILED;
        plan->dump=dump;
        plan->engine_root=root;
        plan->user=root+"\\user";
        *out=plan.release();
        return GOW3_PREPARE_OK;
    } catch(...) { return GOW3_PREPARE_FAILED; }
#endif
}
extern "C" unsigned gow3_uwp_boot_plan_argc(const Gow3BootPlan* plan) {
    return plan?static_cast<unsigned>(plan->arguments.size()):0;
}
extern "C" const char* gow3_uwp_boot_plan_argument(const Gow3BootPlan* plan,unsigned index) {
    return plan&&index<plan->arguments.size()?plan->arguments[index].c_str():nullptr;
}
extern "C" const char* gow3_uwp_boot_plan_direct_memory(const Gow3BootPlan* plan) {
    return plan?plan->direct_memory.c_str():nullptr;
}
// The host's performance preference, before the plan runs. `items` uses the bits
// of SpartanPerfStats::Item (gpu/shim/spartanport_perf_stats.h).
extern "C" int gow3_uwp_boot_plan_set_hud_defaults(Gow3BootPlan* plan,int shown,unsigned items) {
    if(!plan||items>=(1u<<7)) return 0;
    try { plan->hud=std::string(shown ? "1 " : "0 ")+std::to_string(items); return 1; }
    catch(...) { return 0; }
}
extern "C" int gow3_uwp_boot_plan_set_session_v1(Gow3BootPlan* plan,const char* language,const char* log) {
    if(!plan||!language) return 0;
    try { plan->language=language; plan->log=log ? log : ""; return 1; }
    catch(...) { return 0; }
}
extern "C" void gow3_uwp_destroy_boot_plan(Gow3BootPlan* plan) { delete plan; }

// The original engine consumes process environment variables. A host must
// serialize all GoW3 sessions and must not mutate these variables concurrently.
// Preserve both CRT and native values; do not redirect host logs or cwd.
namespace {
struct EnvironmentEntry {
    std::string key;
    std::wstring wide_key;
    std::optional<std::string> crt_previous;
    std::optional<std::wstring> native_previous;
    bool changed=false;
};
std::mutex environment_mutex;
std::vector<EnvironmentEntry> environment_entries;
bool environment_active=false;

bool read_native_environment(const std::wstring& key,std::optional<std::wstring>& result) {
    SetLastError(ERROR_SUCCESS);
    DWORD length=GetEnvironmentVariableW(key.c_str(),nullptr,0);
    if(!length) {
        const DWORD error=GetLastError();
        if(error==ERROR_ENVVAR_NOT_FOUND) { result.reset(); return true; }
        if(error==ERROR_SUCCESS) { result=std::wstring(); return true; }
        return false;
    }
    std::wstring value(length,L'\0');
    SetLastError(ERROR_SUCCESS);
    const DWORD written=GetEnvironmentVariableW(key.c_str(),value.data(),length);
    if(written>=length) return false;
    if(!written&&GetLastError()!=ERROR_SUCCESS) return false;
    value.resize(written);
    result=std::move(value);
    return true;
}

bool restore_environment_locked() {
    bool ok=true;
    for(auto i=environment_entries.rbegin();i!=environment_entries.rend();++i) {
        if(!i->changed) continue;
        const bool crt_ok=_putenv_s(i->key.c_str(),i->crt_previous ? i->crt_previous->c_str() : "")==0;
        bool native_ok=SetEnvironmentVariableW(i->wide_key.c_str(),
            i->native_previous ? i->native_previous->c_str() : nullptr)!=FALSE;
        if(!native_ok&&!i->native_previous&&GetLastError()==ERROR_ENVVAR_NOT_FOUND) native_ok=true;
        if(crt_ok&&native_ok) i->changed=false;
        else ok=false;
    }
    if(ok) { environment_entries.clear(); environment_active=false; }
    return ok;
}

bool apply_environment_locked(const std::map<std::string,std::string>& values) {
    environment_entries.reserve(values.size());
    // Snapshot everything before the first mutation.
    for(auto const& [key,value]:values) {
        EnvironmentEntry entry;
        entry.key=key;
        entry.wide_key=winrt::to_hstring(key).c_str();
        if(const char* old=std::getenv(key.c_str())) entry.crt_previous=old;
        if(!read_native_environment(entry.wide_key,entry.native_previous)) return false;
        environment_entries.push_back(std::move(entry));
    }
    for(auto& entry:environment_entries) {
        const auto& value=values.at(entry.key);
        const auto wide_value=winrt::to_hstring(value);
        entry.changed=true; // even a partial update must be rolled back
        if(_putenv_s(entry.key.c_str(),value.c_str())!=0 ||
           !SetEnvironmentVariableW(entry.wide_key.c_str(),wide_value.c_str())) return false;
    }
    return true;
}

std::map<std::string,std::string> embedded_environment(const Gow3BootPlan& plan) {
    std::map<std::string,std::string> values={
        {"SPARTAN_UWP_LAUNCHER","0"},
        {"SPARTAN_PRECOMPILE_DUMP",plan.dump},
        {"SPARTAN_GPU_USER_DIR",plan.user},
        {"SPARTAN_UWP_SWAP_FILE",plan.engine_root+"\\gow3-swap.bin"},
        {"SPARTAN_CONFIG",plan.user+"\\graphics.cfg"},
        {"SPARTAN_PAD_FILE",plan.engine_root+"\\controls.txt"},
        {"SPARTAN_CAPTURE_TRIGGER",plan.engine_root+"\\capture.txt"},
        {"SPARTAN_TOGGLE_FILE",plan.engine_root+"\\toggles.txt"},
        {"SPARTAN_HOST_HUD",plan.hud},
        {"SPARTAN_HOST_LANG",plan.language},{"SPARTAN_HOST_PRELOAD","1"},
        {"SPARTAN_UPSCALER","off"},{"SPARTAN_READBACK_LINEAR","1"},
        {"SPARTAN_NO_MSAA","1"},{"SPARTAN_DRAW_PIPE","1"},
        {"SPARTAN_VK_RECORD_THREAD","1"},{"SPARTAN_COPY_THREADS","2"},
        {"SPARTAN_PREP_WORKERS","0"},{"SPARTAN_PIPELINE_CACHE","1"},
        {"SPARTAN_BACKGROUND_WARMUP","0"},{"SPARTAN_PARALLEL_WARMUP","1"},
        {"SPARTAN_PIPELINE_BINARIES","1"},{"SPARTAN_STREAM_MEMORY","cached"},
        {"SPARTAN_ASYNC_SHADERS","1"},{"SPARTAN_DEFERRED_READBACK","1"},
        {"SPARTAN_STALE_READBACK","1"},{"SPARTAN_GLYPHS","xbox"},
        {"SPARTAN_UWP_RENDER_RES",plan.resolution},{"SPARTAN_DMEM_MB",plan.direct_memory},
        {"SPARTAN_ENGINE_FPS","60"},{"SPARTAN_VBLANK_HZ","60"}
    };
    // Exactly the four booleans written by Arara's GoW3 graphics page.
    // Resolution is already validated by the boot plan; no debug override.
    std::ifstream config(winrt::to_hstring(plan.user+"\\graphics.cfg").c_str());
    for(std::string line;std::getline(config,line);) {
        if(!line.empty()&&line.back()=='\r') line.pop_back();
        const auto split=line.find('=');
        if(split==std::string::npos) continue;
        const auto key=line.substr(0,split),value=line.substr(split+1);
        if(value!="0"&&value!="1") continue;
        if(key=="async_shaders") values["SPARTAN_ASYNC_SHADERS"]=value;
        else if(key=="deferred_readback") values["SPARTAN_DEFERRED_READBACK"]=value;
        else if(key=="stale_readback") values["SPARTAN_STALE_READBACK"]=value;
        else if(key=="preload_shaders") values["SPARTAN_HOST_PRELOAD"]=value;
    }
    return values;
}
}

extern "C" int gow3_uwp_apply_boot_environment(const Gow3BootPlan* plan) {
    if(!plan||plan->engine_root.empty()||plan->dump.empty()) return 0;
    std::lock_guard<std::mutex> guard(environment_mutex);
    if(environment_active||!environment_entries.empty()) return 0;
    try {
        const auto values=embedded_environment(*plan);
        if(apply_environment_locked(values)) { environment_active=true; return 1; }
    } catch(...) {}
    // A failed rollback retains its snapshot for explicit retry. Never
    // allow a second session to overwrite the original host values.
    restore_environment_locked();
    return 0;
}
extern "C" int gow3_uwp_restore_boot_environment_quiescent() {
    std::lock_guard<std::mutex> guard(environment_mutex);
    return restore_environment_locked() ? 1 : 0;
}
#ifdef GOW3_EMBEDDED_HOST
extern "C" int runtime_request_guest_stop(void);
extern "C" int runtime_stop_request_terminal(void);
extern "C" int runtime_stop_request_discard(void);
extern "C" int spartanportgpu_host_exit_discard_requested(void);
extern "C" int runtime_guest_stop_requested(void);
extern "C" int runtime_guest_exit_status(int* status);
extern "C" void runtime_guest_stop_clear_quiescent(void);
extern "C" int gow3_probe_reset_loader_quiescent(void);
extern "C" int runtime_memory_reset_guest_windows_quiescent(void);
extern "C" int runtime_memory_reset_toggle_watcher(void);
extern "C" int runtime_sema_reset_quiescent(void);
extern "C" int runtime_thread_reset_quiescent(void);
extern "C" int runtime_thread_reopen_quiescent(void);
extern "C" int runtime_thread_all_drained(void);
extern "C" int gow3_avplayer_quiescent(void);
extern "C" int gow3_avplayer_shutdown_orphans_quiescent(void);
extern "C" int runtime_memory_stop_toggle_watcher(void);
extern "C" int runtime_memory_stop_paging(void);
extern "C" int runtime_audio_shutdown_quiescent(void);
extern "C" int runtime_ajm_shutdown_quiescent(void);
extern "C" int runtime_pad_shutdown_quiescent(void);
extern "C" void runtime_services_clear_quiescent(void);
extern "C" void runtime_content_clear_quiescent(void);
extern "C" int runtime_file_shutdown_quiescent(void);
extern "C" int runtime_savedata_shutdown_quiescent(void);
extern "C" int runtime_mutex_release_quiescent(void);
extern "C" int runtime_rwlock_release_quiescent(void);
extern "C" int runtime_sema_release_quiescent(void);
extern "C" int gow3_probe_release_loader_quiescent(void);
extern "C" int runtime_memory_release_guest_windows_quiescent(void);
extern "C" int runtime_memory_reset_low_cursor_quiescent(void);

extern "C" unsigned gow3_uwp_embedded_abi_version(void) { return 1; }
static std::mutex handoff_mutex;
static void (*handoff_sink)(void*)=nullptr;
static void* handoff_context=nullptr;
extern "C" void gow3_uwp_bind_window_handoff_v1(void (*sink)(void*),void* context) {
    std::lock_guard<std::mutex> guard(handoff_mutex);
    handoff_sink=sink; handoff_context=context;
}
void gow3_uwp_take_window() {
    std::lock_guard<std::mutex> guard(handoff_mutex);
    if(handoff_sink) handoff_sink(handoff_context);
}
// What the engine says goes to a file of the session. Nothing else of the process writes to its standard
// output; without this, a failure in here leaves no trace.
static void close_session_log() {
    _wfreopen(L"NUL",L"w",stdout); _wfreopen(L"NUL",L"w",stderr);
}
static void open_session_log(const std::string& log) {
    if(log.empty()) return;
    close_session_log(); // An earlier session of this process still has it open.
    const auto path=std::wstring(winrt::to_hstring(log).c_str());
    const auto previous=path+L".old";
    DeleteFileFromAppW(previous.c_str());
    MoveFileFromAppW(path.c_str(),previous.c_str());
    // Both append, so neither writes over the other.
    if(!_wfreopen(path.c_str(),L"a",stdout)) return;
    _wfreopen(path.c_str(),L"a",stderr);
    setvbuf(stdout,nullptr,_IONBF,0); setvbuf(stderr,nullptr,_IONBF,0);
    SYSTEMTIME now{}; GetLocalTime(&now);
    std::printf("God of War III session %04u-%02u-%02u %02u:%02u:%02u, app memory %llu of %llu MiB\n",now.wYear,now.wMonth,now.wDay,
        now.wHour,now.wMinute,now.wSecond,winrt::Windows::System::MemoryManager::AppMemoryUsage()>>20,
        winrt::Windows::System::MemoryManager::AppMemoryUsageLimit()>>20);
}
extern "C" int spartanportgpu_toggle_host_exit_menu(void);
extern "C" int spartanportgpu_host_exit_menu_state(void);
extern "C" void spartanportgpu_host_exit_attempt_finished(int terminal);
extern "C" int gow3_uwp_toggle_host_exit_menu(void) {
    // UI dispatch must never wait behind a stop request that may be
    // blocked by pager/GPU work. Keep lifecycle exclusion; reject the
    // chord for this poll rather than racing stop against the overlay.
    std::unique_lock<std::mutex> guard(embedded_run_mutex,std::try_to_lock);
    if(!guard.owns_lock()) return 0;
    return embedded_run_state==EmbeddedRunState::Running ? spartanportgpu_toggle_host_exit_menu() : 0;
}
extern "C" int gow3_uwp_host_exit_menu_state(void) {
    /* A guest worker can fail while the main entry is still spinning.
     * Reuse the coordinator's existing stop-request polling path; no
     * terminal operations on the faulting thread or the presenter. */
    if(runtime_guest_stop_requested()) return 2;
    return spartanportgpu_host_exit_menu_state();
}

// Dedicated MTA worker only. The coordinator owns the plan and window.
// A returned worker is NOT permission to restore the library.
extern "C" int gow3_uwp_run_prepared_plan(Gow3BootPlan* plan,int* loader_status) {
    if(!plan||!loader_status||plan->arguments.empty()) return 0;
    {
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        if(embedded_run_state!=EmbeddedRunState::Idle || runtime_guest_stop_requested()) return 0;
        std::lock_guard<std::mutex> window_guard(core_window_mutex);
        if(!host_window_bound) return 0;
        embedded_run_state=EmbeddedRunState::Starting;
    }
    if(!gow3_uwp_apply_boot_environment(plan)) {
        runtime_request_guest_stop();
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        embedded_run_state=EmbeddedRunState::Failed;
        return 0;
    }
    open_session_log(plan->log);
    try {
        std::vector<char*> args;
        for(auto& argument:plan->arguments) args.push_back(argument.data());
        args.push_back(nullptr);
        {
            std::lock_guard<std::mutex> guard(embedded_run_mutex);
            if(runtime_guest_stop_requested()) {
                embedded_run_state=EmbeddedRunState::Returned;
                *loader_status=0; // cancellation before guest entry
                return 1;
            }
            embedded_run_state=EmbeddedRunState::Running;
        }
        runtime_memory_start_paging();
        *loader_status=gow3_probe_main(static_cast<int>(plan->arguments.size()),args.data());
        runtime_request_guest_stop();
        int explicit_status=0;
        if (runtime_guest_exit_status(&explicit_status)) *loader_status=explicit_status;
        std::printf("Embedded: loader returned %d\n",*loader_status);
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        embedded_run_state=EmbeddedRunState::Returned;
        return 1;
    } catch(...) {
        runtime_request_guest_stop();
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        embedded_run_state=EmbeddedRunState::Failed;
        return 0;
    }
}
extern "C" int gow3_uwp_request_guest_stop() {
    // Excludes release and rearm, but not the loader thread: it needs the run
    // mutex to report its return while this call is still evicting others.
    std::unique_lock<std::mutex> lifecycle(embedded_release_mutex,std::try_to_lock);
    if(!lifecycle.owns_lock()) return 0;
    {
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        if(embedded_run_state==EmbeddedRunState::Idle ||
           embedded_run_state==EmbeddedRunState::ReleasePending ||
           embedded_run_state==EmbeddedRunState::ReleasedTerminal ||
           embedded_run_state==EmbeddedRunState::RearmPending) return 0;
    }
    const bool first=!runtime_guest_stop_requested();
    const int accepted=spartanportgpu_host_exit_discard_requested() ? runtime_stop_request_discard()
                                                                   : runtime_stop_request_terminal();
    const bool terminal=accepted || runtime_guest_stop_requested();
    // Only a deferral that published nothing may restore gameplay input.
    spartanportgpu_host_exit_attempt_finished(terminal);
    // The host repeats this call until every thread has left the game. Name
    // what each remaining one waits for, once, if that takes unusually long.
    static std::chrono::steady_clock::time_point since;
    static bool reported=false;
    const auto now=std::chrono::steady_clock::now();
    if(terminal && first) { since=now; reported=false; }
    if(!accepted && terminal && !reported && now-since>std::chrono::seconds(3)) {
        reported=true;
        std::puts("GoW3 stop: threads still inside the game after 3 s");
        runtime_wait_report();
    }
    return accepted;
}

// Internal one-shot coordinator. Caller has joined the main loader thread
// and excluded all external callbacks, host diagnostics and submissions.
// A blocked stage retains resources and may be retried, never fakes success.
extern "C" int gow3_uwp_release_session_quiescent(unsigned* pending_stage) {
    std::unique_lock<std::mutex> release_guard(embedded_release_mutex,std::try_to_lock);
    if(!release_guard.owns_lock()) return 0;
    {
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        if(embedded_run_state==EmbeddedRunState::ReleasedTerminal) {
            if(pending_stage) *pending_stage=GOW3_RELEASE_COMPLETE;
            return 1;
        }
        if(embedded_run_state!=EmbeddedRunState::Returned &&
           embedded_run_state!=EmbeddedRunState::Failed &&
           embedded_run_state!=EmbeddedRunState::ReleasePending) return 0;
        embedded_run_state=EmbeddedRunState::ReleasePending;
    }
    try {
        while(embedded_release_stage<GOW3_RELEASE_COMPLETE) {
            if(pending_stage) *pending_stage=embedded_release_stage;
            bool ok=false;
            switch(embedded_release_stage) {
            case GOW3_RELEASE_GUEST_DRAIN:
                if (!runtime_thread_all_drained()) runtime_stop_request_terminal();
                ok=runtime_request_guest_stop() &&
                   runtime_thread_all_drained() && gow3_avplayer_shutdown_orphans_quiescent() &&
                   gow3_avplayer_quiescent() && runtime_thread_all_drained();
                break;
            case GOW3_RELEASE_WINDOW_PUMP:
                ok=spartanportgpu_stop_window_pump()!=0; break;
            case GOW3_RELEASE_GRAPHICS_WORKERS:
                ok=spartanportgpu_stop_graphics_workers()!=0; break;
            case GOW3_RELEASE_KERNEL_SERVICE:
                ok=spartanportgpu_stop_kernel_service()!=0; break;
            case GOW3_RELEASE_SURFACE:
                ok=spartanportgpu_release_host_surface()!=0; break;
            case GOW3_RELEASE_DIAGNOSTICS:
                ok=runtime_memory_stop_toggle_watcher()==0; break;
            case GOW3_RELEASE_PAGER:
                ok=runtime_memory_stop_paging()==0; break;
            case GOW3_RELEASE_RENDERER:
                ok=spartanportgpu_release_renderer_quiescent()!=0; break;
            case GOW3_RELEASE_EVENT_QUEUES:
                ok=spartanportgpu_release_kernel_queues_quiescent()!=0; break;
            case GOW3_RELEASE_AUDIO:
                ok=runtime_audio_shutdown_quiescent()!=0; break;
            case GOW3_RELEASE_HLE_STATE:
                ok=runtime_ajm_shutdown_quiescent() && runtime_pad_shutdown_quiescent();
                if(ok) {
                    runtime_services_clear_quiescent();
                    runtime_content_clear_quiescent();
                }
                break;
            case GOW3_RELEASE_FILES:
                ok=runtime_file_shutdown_quiescent()!=0; break;
            case GOW3_RELEASE_SAVEDATA:
                ok=runtime_savedata_shutdown_quiescent()!=0; break;
            case GOW3_RELEASE_SYNC:
                ok=runtime_mutex_release_quiescent() &&
                   runtime_rwlock_release_quiescent() &&
                   runtime_sema_release_quiescent();
                break;
            case GOW3_RELEASE_LOADER:
                ok=gow3_probe_release_loader_quiescent()!=0; break;
            case GOW3_RELEASE_GUEST_MEMORY:
                ok=runtime_memory_release_guest_windows_quiescent() &&
                   runtime_memory_reset_low_cursor_quiescent();
                break;
            case GOW3_RELEASE_WINDOW:
                ok=gow3_uwp_unbind_host_window_quiescent()!=0; break;
            case GOW3_RELEASE_ENVIRONMENT:
                ok=gow3_uwp_restore_boot_environment_quiescent()!=0; break;
            default: return 0;
            }
            if(!ok) return 0;
            std::printf("Embedded: release stage %u done\n",embedded_release_stage);
            ++embedded_release_stage;
        }
        std::lock_guard<std::mutex> guard(embedded_run_mutex);
        embedded_run_state=EmbeddedRunState::ReleasedTerminal;
        if(pending_stage) *pending_stage=GOW3_RELEASE_COMPLETE;
        return 1; // Release is complete. A separate rearm is required.
    } catch(...) { return 0; }
}

// Internal rearm of released components. A stage is advanced only once;
// a failure leaves the host in RearmPending with no new window or guest
// dispatch possible. This is not a substitute for end-to-end Xbox testing.
extern "C" int gow3_uwp_rearm_session_quiescent(unsigned* pending_stage) {
    std::unique_lock<std::mutex> lifecycle(embedded_release_mutex,std::try_to_lock);
    if(!lifecycle.owns_lock()) return 0;
    std::lock_guard<std::mutex> guard(embedded_run_mutex);
    if(embedded_run_state!=EmbeddedRunState::ReleasedTerminal &&
       embedded_run_state!=EmbeddedRunState::RearmPending) return 0;
    if(embedded_release_stage!=GOW3_RELEASE_COMPLETE || !runtime_guest_stop_requested()) return 0;
    {
        std::lock_guard<std::mutex> window_guard(core_window_mutex);
        if(core_window_bound || host_window_bound) return 0;
    }
    {
        std::lock_guard<std::mutex> env_guard(environment_mutex);
        if(environment_active || !environment_entries.empty()) return 0;
    }
    embedded_run_state=EmbeddedRunState::RearmPending;
    try {
        while(embedded_rearm_stage<GOW3_REARM_COMPLETE) {
            if(pending_stage) *pending_stage=embedded_rearm_stage;
            bool ok=false;
            switch(embedded_rearm_stage) {
            case GOW3_REARM_LOADER: ok=gow3_probe_reset_loader_quiescent()!=0; break;
            case GOW3_REARM_MEMORY: ok=runtime_memory_reset_guest_windows_quiescent()!=0; break;
            case GOW3_REARM_DIAGNOSTICS: ok=runtime_memory_reset_toggle_watcher()==0; break;
            case GOW3_REARM_THREADS: ok=runtime_thread_reset_quiescent()!=0; break;
            case GOW3_REARM_SEMAPHORES: ok=runtime_sema_reset_quiescent()!=0; break;
            case GOW3_REARM_ADMISSION: ok=runtime_thread_reopen_quiescent()!=0; break;
            default: return 0;
            }
            if(!ok) return 0;
            std::printf("Embedded: rearm stage %u done\n",embedded_rearm_stage);
            ++embedded_rearm_stage;
        }
        runtime_guest_stop_clear_quiescent();
        embedded_release_stage=GOW3_RELEASE_GUEST_DRAIN;
        embedded_rearm_stage=GOW3_REARM_LOADER;
        embedded_run_state=EmbeddedRunState::Idle;
        std::puts("Embedded: session over, ready for another");
        close_session_log();
        if(pending_stage) *pending_stage=GOW3_REARM_COMPLETE;
        return 1;
    } catch(...) { return 0; }
}
#endif


static void loader() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    auto local=winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
    {
        std::ifstream limit_file(std::wstring(local)+L"\\memory_limit_mb.txt");
        uint64_t mb=0;
        if(limit_file>>mb && mb>=2048 && mb<=65536) memory_limit_override=mb<<20;
    }
    auto log=std::wstring(local)+L"\\loader.log";
    _wfreopen(log.c_str(),L"w",stdout);
    auto error_log=std::wstring(local)+L"\\errors.log";
    _wfreopen(error_log.c_str(),L"w",stderr);
    auto driver_log=std::wstring(local)+L"\\dozen.log";
    HANDLE driver_stream=CreateFile2FromAppW(driver_log.c_str(),GENERIC_WRITE,
        FILE_SHARE_READ|FILE_SHARE_WRITE,CREATE_ALWAYS,nullptr);
    if(driver_stream!=INVALID_HANDLE_VALUE) SetStdHandle(STD_ERROR_HANDLE,driver_stream);
    setvbuf(stdout,nullptr,_IONBF,0); setvbuf(stderr,nullptr,_IONBF,0);
    std::printf("GOW3 UWP loader milestone 1\n");
    if(memory_limit_override) std::printf("UWP memory: debug budget %llu MiB (OS limit unchanged)\n",gow3_uwp_app_memory_limit()>>20);
    GAMING_DEVICE_MODEL_INFORMATION model{};
    GetGamingDeviceModelInformation(&model);
    std::printf("Device model: 0x%08x; app budget: %llu MiB; controllers: %u\n",model.deviceId,
                static_cast<unsigned long long>(winrt::Windows::System::MemoryManager::AppMemoryUsageLimit()>>20),
                winrt::Windows::Gaming::Input::Gamepad::Gamepads().Size());
    void *code=VirtualAllocFromApp(nullptr,4096,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    DWORD old{};
    if(!code) { std::printf("STOP: executable smoke allocation failed (%lu)\n",GetLastError()); finished=true; return; }
    const unsigned char instructions[]={0xb8,0x2a,0,0,0,0xc3};
    std::memcpy(code,instructions,sizeof(instructions));
    if(!VirtualProtectFromApp(code,4096,PAGE_EXECUTE_READ,&old)) {
        std::printf("STOP: executable smoke protection failed (%lu)\n",GetLastError()); VirtualFree(code,0,MEM_RELEASE); finished=true; return;
    }
    FlushInstructionCache(GetCurrentProcess(),code,4096);
    using NativeFunction=int (__attribute__((sysv_abi)) *)();
    int smoke=reinterpret_cast<NativeFunction>(code)();
    VirtualFree(code,0,MEM_RELEASE);
    std::printf("Executable System V ABI smoke: %s (%d)\n",smoke==42 ? "PASS" : "FAIL",smoke);
    if(smoke!=42) { finished=true; return; }
    // Players have no run.txt: the game runs from their dump on the USB drive. Developers pick a test mode
    // (line 1) and the dump folder (line 2) in it.
    std::ifstream settings(std::wstring(local)+L"\\run.txt");
    const bool player=!settings.is_open();
    std::string mode=player ? "boot" : "",dump;
    if(!player) { std::getline(settings,mode); std::getline(settings,dump); }
    if(!mode.empty()&&mode.back()=='\r') mode.pop_back();
    if(!dump.empty()&&dump.back()=='\r') dump.pop_back();
    std::ifstream debug_settings(std::wstring(local)+L"\\graphics-debug.txt");
    for(std::string line;std::getline(debug_settings,line);) {
        if(!line.empty()&&line.back()=='\r') line.pop_back();
        auto separator=line.find('=');
        if(separator==std::string::npos) continue;
        auto key=line.substr(0,separator),value=line.substr(separator+1);
        // Settings files from before the SpartanPort rename name the same settings GOW3_*.
        if(key.rfind("GOW3_",0)==0) key="SPARTAN_"+key.substr(5);
        if(key=="DZN_DEBUG"||key=="DZN_MAX_SHADER_MODEL"||key=="DZN_MAX_D3D12_OPTIONS"||
           key=="SPARTAN_DUMP_SHADERS"||key=="SPARTAN_UWP_CAPTURE"||key=="SPARTAN_NO_MSAA"||
           key=="SPARTAN_UWP_TEXTURE_DUMP"||key=="SPARTAN_UWP_RENDER_RES"||key=="SPARTAN_DRAW_PIPE"||
           key=="SPARTAN_UWP_TEXTURE_ADDRESSES"||key=="SPARTAN_DEFERRED_READBACK"||
           key=="SPARTAN_STALE_READBACK"||key=="SPARTAN_ASYNC_SHADERS"||key=="SPARTAN_PIPELINE_CACHE"||
           key=="SPARTAN_UWP_METRICS"||key=="SPARTAN_VK_RECORD_THREAD"||key=="SPARTAN_GC_BUDGET_MB"||key=="SPARTAN_UWP_SWAP"||
           key=="SPARTAN_PRECOMPILE_AUTORUN"||key=="SPARTAN_FRAME_STATS"||key=="SPARTAN_IO_STATS"||
           key=="SPARTAN_BACKGROUND_WARMUP"||key=="SPARTAN_PARALLEL_WARMUP"||key=="SPARTAN_WARMUP_THREADS"||
           key=="SPARTAN_PIPELINE_BINARIES"||key=="SPARTAN_FRAMES_AHEAD"||key=="SPARTAN_STREAM_MEMORY"||
           key=="SPARTAN_RECORDER_TIMINGS"||key=="SPARTAN_BAKED_PIPELINES"||
           key=="SPARTAN_PERF_DIAG"||key=="SPARTAN_PREP_WORKERS"||key=="SPARTAN_COPY_THREADS"||key=="SPARTAN_CHOOSE_DUMP"||
           key=="SPARTAN_READ_FAULT_EVERY"||key=="SPARTAN_IMAGE_LIMIT_MB") {
            _putenv_s(key.c_str(),value.c_str());
            SetEnvironmentVariableW(winrt::to_hstring(key).c_str(),winrt::to_hstring(value).c_str());
        }
    }
    game_mode=(mode=="boot");
    _putenv_s("SPARTAN_UWP_LAUNCHER",mode=="boot" ? "1" : "0");
    // Players: the folder they chose before, else \dumps\GodOfWar3 on a USB drive, else a dump under
    // D:\DevelopmentFiles on the internal storage, else the folder picker.
    // SPARTAN_CHOOSE_DUMP=1 (graphics-debug.txt) opens the picker even when a dump is found.
    if(player) {
        const char* force=std::getenv("SPARTAN_CHOOSE_DUMP");
        const bool choose=force&&*force=='1';
        if(!choose) dump=chosen_dump();
        if(!choose&&dump.empty()) dump=find_dump();
        if(!choose&&dump.empty()) dump=find_internal_dump();
        if(dump.empty()) dump=choose_dump(choose ? "Choose the game folder." :
            "No game found.\n\nChoose the folder of your God of War III Remastered dump (the folder with eboot.bin) on "
            "a USB drive, or copy the dump to the console's internal storage anywhere under D:\\DevelopmentFiles.");
        if(dump.empty()) close_app("no game folder chosen");
        std::printf("Game folder: %s (%s)\n",dump.c_str(),describe_place(dump).c_str());
    }
    _putenv_s("SPARTAN_PRECOMPILE_DUMP",dump.c_str());
    std::string user=winrt::to_string(local)+"\\user";
    CreateDirectoryW((std::wstring(local)+L"\\user").c_str(),nullptr);
    CreateDirectoryW((std::wstring(local)+L"\\Prepared").c_str(),nullptr);
    _putenv_s("SPARTAN_GPU_USER_DIR",user.c_str());
    _putenv_s("SPARTAN_UWP_SWAP_FILE",(winrt::to_string(local)+"\\gow3-swap.bin").c_str());
#ifdef GOW3_BUILD_GRAPHICS
    if(mode=="graphics") { int result=Gow3Uwp::GraphicsProbe(); std::printf("Graphics probe returned %d\n",result); finished=true; return; }
#ifdef GOW3_LINK_RENDERER
    if(mode=="texture") { int result=Gow3Uwp::TextureProbe(); std::printf("Texture probe returned %d\n",result); finished=true; return; }
#endif
#endif
    if(mode=="memory") {
        char *args[]={const_cast<char *>("gow3-uwp"),const_cast<char *>("--memory-selftest")};
        int result=gow3_probe_main(2,args);
        std::printf("Memory contract self-test returned %d\n",result); finished=true; return;
    }
    // Developer check of what the app may read: every drive root through the game's file functions (folder names only).
    if(mode=="drives") {
        for(char letter='A';letter<='Z';++letter) {
            const std::string root=std::string(1,letter)+":\\";
            WIN32_FIND_DATAA entry{};
            HANDLE search=gow3_uwp_find((root+"*").c_str(),&entry);
            if(search==INVALID_HANDLE_VALUE) {
                const DWORD error=GetLastError();
                if(error!=ERROR_PATH_NOT_FOUND&&error!=ERROR_INVALID_DRIVE&&error!=ERROR_NOT_READY) std::printf("Drive %s: error %lu\n",root.c_str(),error);
                continue;
            }
            std::string names;
            unsigned count=0;
            unsigned folders=0;
            do {
                if(!(entry.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)) continue;
                if(folders++<10) names+=std::string(folders>1 ? ", " : "")+entry.cFileName;
            } while(++count<200&&gow3_uwp_find_next(search,&entry));
            FindClose(search);
            std::printf("Drive %s: %u entries, folders: %s\n",root.c_str(),count,names.c_str());
        }
        finished=true; return;
    }
    // Developer check of the internal search: the folder on line 2 of run.txt, else D:\DevelopmentFiles.
    if(mode=="search") { find_internal_dumps(dump.empty() ? "D:\\DevelopmentFiles" : dump); finished=true; return; }
    if(mode!="boot"&&mode!="imports"&&mode!="storage"&&mode!="prepare") {
        std::puts("READY: upload run.txt (boot, imports, storage or prepare on line 1, dump folder on line 2), then relaunch."); finished=true; return;
    }
    if(dump.empty()) { std::puts("STOP: dump folder missing from run.txt"); finished=true; return; }
    if(mode=="storage") {
        std::string paths[]={dump.substr(0,3),dump.substr(0,dump.find_last_of("\\/")),dump};
        for(auto const& path:paths) {
            WIN32_FIND_DATAA entry{};
            HANDLE search=gow3_uwp_find((path+"\\*").c_str(),&entry);
            if(search==INVALID_HANDLE_VALUE) { std::printf("List %s: error %lu\n",path.c_str(),GetLastError()); continue; }
            std::printf("List %s:\n",path.c_str());
            unsigned count=0;
            do { std::printf("  %s%s\n",entry.cFileName,entry.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY ? "/" : ""); }
            while(++count<24&&gow3_uwp_find_next(search,&entry));
            FindClose(search);
        }
    }
    std::string dump_eboot=dump+"\\eboot.bin";
    try {
        auto file=winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(winrt::to_hstring(dump_eboot)).get();
        std::printf("Game file broker lookup: PASS (%s)\n",winrt::to_string(file.Name()).c_str());
    } catch(winrt::hresult_error const& error) {
        std::printf("Game file broker lookup: 0x%08x\n",static_cast<unsigned>(error.code()));
    }
    FILE *dump_file=gow3_uwp_fopen(dump_eboot.c_str(),"rb");
    DWORD dump_error=dump_file ? 0 : GetLastError();
    std::printf("External dump eboot.bin readable: %s\n",dump_file ? "yes" : "no (only packaged-code initialization can be tested)");
    if(!dump_file) std::printf("External dump open error: %lu\n",dump_error);
    if(dump_file) std::fclose(dump_file);
    if(mode=="storage") {
        auto name=winrt::to_hstring(dump_eboot);
        HANDLE strict=CreateFile2FromAppW(name.c_str(),GENERIC_READ,FILE_SHARE_READ,OPEN_EXISTING,nullptr);
        DWORD strict_error=strict==INVALID_HANDLE_VALUE ? GetLastError() : 0;
        std::printf("Native read-only open, default parameters: %s (error %lu)\n",strict==INVALID_HANDLE_VALUE ? "failed" : "PASS",strict_error);
        if(strict!=INVALID_HANDLE_VALUE) CloseHandle(strict);
        try {
            auto file=winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(name).get();
            std::printf("WinRT file lookup: PASS (%s)\n",winrt::to_string(file.Name()).c_str());
        } catch(winrt::hresult_error const& error) {
            std::printf("WinRT file lookup: 0x%08x %s\n",static_cast<unsigned>(error.code()),winrt::to_string(error.message()).c_str());
        }
        finished=true; return;
    }
    std::string prepared=winrt::to_string(local)+"\\Prepared";
    if(!prepare_game(dump,prepared,player,mode=="prepare")||mode=="prepare") { finished=true; return; }
    _putenv_s("SPARTAN_CONFIG",(user+"\\graphics.cfg").c_str());
    _putenv_s("SPARTAN_PAD_FILE",(winrt::to_string(local)+"\\controls.txt").c_str());
    _putenv_s("SPARTAN_CAPTURE_TRIGGER",(winrt::to_string(local)+"\\capture.txt").c_str());
    _putenv_s("SPARTAN_TOGGLE_FILE",(winrt::to_string(local)+"\\toggles.txt").c_str());
    _putenv_s("SPARTAN_UPSCALER","off");
    _putenv_s("SPARTAN_READBACK_LINEAR","1");
    if(!std::getenv("SPARTAN_NO_MSAA")) _putenv_s("SPARTAN_NO_MSAA","1");
    if(!std::getenv("SPARTAN_DRAW_PIPE")) _putenv_s("SPARTAN_DRAW_PIPE","1");
    if(!std::getenv("SPARTAN_VK_RECORD_THREAD")) _putenv_s("SPARTAN_VK_RECORD_THREAD","1");
    // Guest memory copies on two threads: the Vulkan recording thread is the busiest one with Dozen.
    if(!std::getenv("SPARTAN_COPY_THREADS")) _putenv_s("SPARTAN_COPY_THREADS","2");
    if(!std::getenv("SPARTAN_PREP_WORKERS")) _putenv_s("SPARTAN_PREP_WORKERS","0");
    // Finish saved-pipeline loading before play; reserve background compilation for new effects.
    // Compiler concurrency and retained IR pools are bounded separately in the UWP renderer.
    const std::pair<const char*,const char*> performance_defaults[]={
        {"SPARTAN_PIPELINE_CACHE","1"},{"SPARTAN_BACKGROUND_WARMUP","0"},{"SPARTAN_PARALLEL_WARMUP","1"},
        {"SPARTAN_PIPELINE_BINARIES","1"},{"SPARTAN_STREAM_MEMORY","cached"}
    };
    for(auto [key,value]:performance_defaults) if(!std::getenv(key)) _putenv_s(key,value);
    // The in-game menu's settings, as upstream's launcher reads them before a start: the render resolution chooses
    // the patches, and the settings the renderer reads as variables are passed on (graphics-debug.txt still wins).
    std::map<std::string,std::string> menu;
    {
        std::ifstream file(winrt::to_hstring(user+"\\graphics.cfg").c_str());
        for(std::string line;std::getline(file,line);) {
            if(!line.empty()&&line.back()=='\r') line.pop_back();
            const auto separator=line.find('=');
            if(separator!=std::string::npos&&line[0]!='#') menu[line.substr(0,separator)]=line.substr(separator+1);
        }
    }
    const auto setting=[&](const char* key,const char* fallback) {
        const auto found=menu.find(key);
        return found==menu.end() ? std::string(fallback) : found->second;
    };
    struct Passed {const char* variable; const char* key; const char* fallback;};
    const Passed passed[]={{"SPARTAN_ASYNC_SHADERS","async_shaders","1"},
        {"SPARTAN_DEFERRED_READBACK","deferred_readback","1"},{"SPARTAN_STALE_READBACK","stale_readback","1"}};
    for(auto const& entry:passed) if(!std::getenv(entry.variable)) _putenv_s(entry.variable,setting(entry.key,entry.fallback).c_str());
    _putenv_s("SPARTAN_GLYPHS","xbox");  // the menu names the Xbox controller's buttons
    std::string resolution=setting("render_resolution","720p");
    if(const char* forced=std::getenv("SPARTAN_UWP_RENDER_RES")) resolution=forced;
    auto plan=make_boot_plan(dump,prepared,user,resolution,mode,true);
    if(!plan) { stop("Prepared graphics configuration is missing or invalid.",player); finished=true; return; }
    resolution=plan->resolution;
    _putenv_s("SPARTAN_DMEM_MB",plan->direct_memory.c_str());
    if(mode=="boot") runtime_memory_start_paging();
    _putenv_s("SPARTAN_ENGINE_FPS","60");
    _putenv_s("SPARTAN_VBLANK_HZ","60");
    std::printf("UWP graphics patches: %s, %s MiB virtual direct pool, 60 Hz engine\n",resolution.c_str(),
        plan->direct_memory.c_str());
    std::printf("UWP renderer: draw pipe %s, record thread %s, async shaders %s, pipeline cache %s\n",
        std::getenv("SPARTAN_DRAW_PIPE"),std::getenv("SPARTAN_VK_RECORD_THREAD"),
        std::getenv("SPARTAN_ASYNC_SHADERS"),std::getenv("SPARTAN_PIPELINE_CACHE"));
    std::printf("UWP performance: background warm-up %s, parallel warm-up %s, pipeline binaries %s, stream memory %s, "
        "readbacks deferred %s stale %s\n",
        std::getenv("SPARTAN_BACKGROUND_WARMUP"),std::getenv("SPARTAN_PARALLEL_WARMUP"),
        std::getenv("SPARTAN_PIPELINE_BINARIES"),std::getenv("SPARTAN_STREAM_MEMORY"),
        std::getenv("SPARTAN_DEFERRED_READBACK"),std::getenv("SPARTAN_STALE_READBACK"));
    std::puts("Running the existing loader and runtime with native UWP audio output.");
    std::vector<char*> args;
    for(auto& argument:plan->arguments) args.push_back(argument.data());
    args.push_back(nullptr);
    int result=gow3_probe_main(static_cast<int>(plan->arguments.size()),args.data());
    std::printf("Loader returned %d\n",result); finished=true;
}

#ifndef GOW3_EMBEDDED_HOST
struct View : winrt::implements<View,winrt::Windows::ApplicationModel::Core::IFrameworkView> {
    winrt::Windows::UI::Core::CoreWindow window{nullptr};
    void Initialize(winrt::Windows::ApplicationModel::Core::CoreApplicationView const& app) {
        app.Activated([this](auto const&,auto const&) { window.Activate(); });
        winrt::Windows::ApplicationModel::Core::CoreApplication::Suspending([](auto const&,auto const&) {
            std::printf("UWP lifecycle: suspending; memory=%llu MiB, limit=%llu MiB\n",
                winrt::Windows::System::MemoryManager::AppMemoryUsage()>>20,
                winrt::Windows::System::MemoryManager::AppMemoryUsageLimit()>>20);
            std::fflush(stdout);
        });
        winrt::Windows::ApplicationModel::Core::CoreApplication::Resuming([](auto const&,auto const&) {
            std::puts("UWP lifecycle: resuming"); std::fflush(stdout);
        });
    }
    void SetWindow(winrt::Windows::UI::Core::CoreWindow const& value) {
        window=value; window.Closed([](auto const&,auto const&) {
            if(!finished.load()) { std::puts("UWP lifecycle: window closed"); std::fflush(stdout); }
            window_closed=true;
        });
        winrt::Windows::UI::Core::SystemNavigationManager::GetForCurrentView().BackRequested(
            [](auto const&,winrt::Windows::UI::Core::BackRequestedEventArgs const& event) {
                event.Handled(true);
            });
        window.VisibilityChanged([](auto const&,auto const& event) {
            std::printf("UWP lifecycle: visible=%u\n",unsigned(event.Visible())); std::fflush(stdout);
        });
#ifdef GOW3_LINK_RENDERER
        window.KeyDown([](auto const&,auto const& event) {
            if(gow3_uwp_dialog_key(uint32_t(event.VirtualKey()),1,event.KeyStatus().WasKeyDown)) event.Handled(true);
        });
        window.KeyUp([](auto const&,auto const& event) {
            if(gow3_uwp_dialog_key(uint32_t(event.VirtualKey()),0,0)) event.Handled(true);
        });
#endif
        std::lock_guard<std::mutex> guard(core_window_mutex);
        core_window=winrt::agile_ref(value);
        core_window_bound=true;
    }
    void Load(winrt::hstring const&) {}
    void Run() {
        std::thread([] {
            try { loader(); }
            catch(winrt::hresult_error const& error) { std::printf("STOP: WinRT error 0x%08x\n",static_cast<unsigned>(error.code())); finished=true; }
            catch(std::exception const& error) { std::printf("STOP: host error: %s\n",error.what()); finished=true; }
            std::fflush(nullptr);
            std::fclose(stdout); std::fclose(stderr);
        }).detach();
        std::thread([] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            for(unsigned sample=0;sample<24&&!finished.load();++sample) {
                Sleep(5000);
                std::printf("UWP startup memory: %llu/%llu MiB, level=%u\n",
                    winrt::Windows::System::MemoryManager::AppMemoryUsage()>>20,
                    winrt::Windows::System::MemoryManager::AppMemoryUsageLimit()>>20,
                    unsigned(winrt::Windows::System::MemoryManager::AppMemoryUsageLevel()));
                std::fflush(stdout);
                if(sample==5&&!finished.load()&&!game_mode.load()) {
                    std::fputs("STOP: 30 second milestone watchdog\n",stderr); std::fflush(nullptr); ExitProcess(124);
                }
            }
        }).detach();
        // LocalState\threads.txt asks for the thread report in loader.log: what every game thread waits for (a hang).
        // LocalState\memory.txt asks for the memory report (memory_report).
        std::thread([request=std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path())+L"\\threads.txt",
                     memory=std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path())+L"\\memory.txt"] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            WIN32_FILE_ATTRIBUTE_DATA attributes{};
            DeleteFileFromAppW(request.c_str());
            DeleteFileFromAppW(memory.c_str());
            for(;;) {
                if(GetFileAttributesExFromAppW(memory.c_str(),GetFileExInfoStandard,&attributes)) {
                    DeleteFileFromAppW(memory.c_str());
                    memory_report();
                }
                if(GetFileAttributesExFromAppW(request.c_str(),GetFileExInfoStandard,&attributes)) {
                    DeleteFileFromAppW(request.c_str());
                    runtime_wait_report();
#ifdef GOW3_LINK_RENDERER
                    char gpu[256]{};
                    gow3_gpu_state(gpu,sizeof gpu);
                    std::printf("GPU state: %s\n",gpu);
                    char history[1400]{};
                    gow3_gpu_history(history,sizeof history);
                    std::printf("GPU last packets (opcode@address): %s\n",history);
                    std::fflush(stdout);
#endif
                    runtime_sample_threads();
                }
                Sleep(500);
            }
        }).detach();
        // Scripts request a normal close through LocalState\quit.txt, the same path as closing the window,
        // instead of terminating the process (which leaves the window or the last frame on screen).
        std::thread([quit=std::wstring(winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path())+L"\\quit.txt"] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            WIN32_FILE_ATTRIBUTE_DATA attributes{};
            DeleteFileFromAppW(quit.c_str());
            while(!GetFileAttributesExFromAppW(quit.c_str(),GetFileExInfoStandard,&attributes)) Sleep(250);
            DeleteFileFromAppW(quit.c_str());
            if(!finished.load()) { std::puts("UWP lifecycle: quit requested"); std::fflush(stdout); }
            close_app("quit requested, window still open");
        }).detach();
        while(!window_closed) window.Dispatcher().ProcessEvents(winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessOneAndAllPending);
        exit_now("window closed");
    }
    void Uninitialize() {}
};
struct ViewSource : winrt::implements<ViewSource,winrt::Windows::ApplicationModel::Core::IFrameworkViewSource> {
    winrt::Windows::ApplicationModel::Core::IFrameworkView CreateView() { return winrt::make<View>(); }
};
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) {
    winrt::init_apartment();
    winrt::Windows::ApplicationModel::Core::CoreApplication::Run(winrt::make<ViewSource>());
    return 0;
}
#endif // GOW3_EMBEDDED_HOST
