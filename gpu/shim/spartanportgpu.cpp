#include "spartanport_write_log.h"
// spartanport: glue between the C loader and the vendored shadPS4 video core.
#include "spartanport_overlay.h"
#include "spartanport_png.h"
#include "spartanport_settings.h"
#include "spartanport_copy.h"
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "spartanport_toggles.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <boost/asio/io_context.hpp>
#include "common/polyfill_thread.h"
#include "video_core/renderdoc.h"
#include <cstring>
#include <mutex>
#include <string>
#include <stdexcept>
#include <chrono>
#include <thread>
#include <vector>
#include <SDL3/SDL.h>
#include "../spartanportgpu.h"
#include "common/elf_info.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "common/logging/log.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "core/memory.h"
#include "core/signals.h"
#ifdef GOW3_EMBEDDED_HOST
#include "core/platform.h"
#endif
#include "sdl_window.h"
#include "video_core/renderer_vulkan/movie_bars.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#ifdef GOW3_UWP
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;
extern std::unique_ptr<Vulkan::Presenter> presenter;
#endif

extern "C" {
// runtime_memory.c
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write);
typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);
// runtime_kernel.c: one clock for guest and GPU timestamps
uint64_t runtime_process_time_us(void);
uint64_t runtime_process_time_counter(void);
uint64_t runtime_tsc_frequency(void);
uint64_t runtime_read_tsc(void);
int32_t* runtime_errno(void);
#ifdef GOW3_EMBEDDED_HOST
int runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap, RuntimeGpuRange invalidate);
#else
void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap, RuntimeGpuRange invalidate);
#endif
// runtime.c: exit counters (and the ISA site report), as on the guest's own exit
void runtime_report(void);
#ifdef GOW3_EMBEDDED_HOST
int runtime_memory_clear_gpu_hooks_quiescent(void);
int runtime_request_guest_stop(void);
int runtime_guest_stop_requested(void);
int runtime_thread_all_drained(void);
#endif
}

Frontend::WindowSDL* g_window = nullptr;

namespace Libraries::GnmDriver {
void RegisterLib(Core::Loader::SymbolsResolver* sym);
#ifdef GOW3_EMBEDDED_HOST
void ClearSubmissionStateQuiescent();
#endif
}
namespace Libraries::AvPlayer { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::VideoOut {
void RegisterLib(Core::Loader::SymbolsResolver* sym);
#ifdef GOW3_UWP
void StopPresentationForHost();
void ReleaseVideoOutForHost();
#endif
}
namespace Libraries::Kernel { void RegisterEventQueue(Core::Loader::SymbolsResolver* sym); }

namespace {
struct Symbol {
    std::string nid, library, module;
    u64 address;
};
std::vector<Symbol> g_symbols;
u32 g_sdk_version;
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

// ElfInfo's fields are private to Core::Emulator; the port fills them here.
namespace Core {
class Emulator {
public:
    static void FillElfInfo(const SpartanGpuConfig& config) {
        auto& info = Common::ElfInfo::Instance();
        info.initialized = true;
        info.game_serial = config.serial ? config.serial : "UNKNOWN";
        info.title = config.title ? config.title : "";
        info.sdk_ver = config.sdk_version;
        info.psf_attributes.raw = config.psf_attributes;
    }
};

void MemoryManager::SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
    rasterizer = rasterizer_;
    // Existing guest mappings are replayed by the runtime when hooks are installed.
#ifdef GOW3_EMBEDDED_HOST
    const int registered=
#endif
    runtime_memory_set_gpu_hooks(
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            r->RegisterMemory(address, size);
            r->MapMemory(address, size);
        },
        [](uintptr_t address, uint64_t size) { Memory::Instance()->GetRasterizer()->UnmapMemory(address, size); },
        [](uintptr_t address, uint64_t size) {
            Memory::Instance()->GetRasterizer()->InvalidateMemory(address, size);
        });
#ifdef GOW3_EMBEDDED_HOST
    if(!registered) {
        rasterizer=nullptr;
        throw std::runtime_error("GPU memory hook registration failed");
    }
#endif
}
void MemoryManager::InvalidateMemory(VAddr address, u64 size) {
    if (rasterizer) rasterizer->InvalidateMemory(address, size);
}
u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    return runtime_memory_clamp(virtual_addr, size);
}
static void CopySparseSerial(VAddr source, u8* dest, u64 size) {
    while (size) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(source, &start, &end, &mapped)) {
            end = source + size;
        }
        const u64 n = std::min<u64>(size, end - source);
        if (mapped) std::memcpy(dest, reinterpret_cast<const void*>(source), n);
        else std::memset(dest, 0, n);
        source += n; dest += n; size -= n;
    }
}
void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    // spartanport: large uploads (streaming) are split across the copy threads.
    constexpr u64 Chunk = 512 * 1024;
    if (size < 4 * Chunk || !SpartanCopy::Enabled()) {
        return CopySparseSerial(source, dest, size);
    }
    SpartanCopy::ParallelFor((size + Chunk - 1) / Chunk, [&](std::size_t i) {
        const u64 offset = i * Chunk;
        CopySparseSerial(source + offset, dest + offset, std::min(Chunk, size - offset));
    });
}
bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    SpartanWriteLog::Note(reinterpret_cast<uintptr_t>(address), data, size, SpartanWriteLog::Backing);
    const bool written = runtime_memory_write_backing(reinterpret_cast<uintptr_t>(address), data, size) != 0;
    // The write skipped page tracking: textures over it must reload (#138).
    // ponytail: fence and label writes (<= 8 bytes) never hold texels, so they are left out;
    // every one would send all texture bindings through the locked path.
    if (written && rasterizer && size > 8) {
        rasterizer->GetTextureCache().NoteBackingWrite(reinterpret_cast<VAddr>(address), size);
    }
    return written;
}
void AddressSpace::Protect(VAddr virtual_addr, u64 size, MemoryPermission perms) {
    SpartanStats::Timer timer{SpartanStats::t_protect};
    const u64 pages = (size + 4095) / 4096;
    SpartanStats::protect_calls.fetch_add(1, std::memory_order_relaxed);
    SpartanStats::protect_pages.fetch_add(pages, std::memory_order_relaxed);
    if (!True(perms & MemoryPermission::Write)) {
        SpartanStats::protect_revoke_calls.fetch_add(1, std::memory_order_relaxed);
        SpartanStats::protect_revoke_pages.fetch_add(pages, std::memory_order_relaxed);
    }
    runtime_memory_gpu_protect(virtual_addr, size, True(perms & MemoryPermission::Read),
                               True(perms & MemoryPermission::Write));
}
boost::icl::interval_set<VAddr> AddressSpace::GetUsableRegions() {
    boost::icl::interval_set<VAddr> set;
    set += boost::icl::interval<VAddr>::right_open(0x10'0000'0000ULL, 0xfc'0000'0000ULL);
    return set;
}
} // namespace Core

// Kernel services the vendored libraries call directly.
namespace Libraries::Kernel {
u64 PS4_SYSV_ABI sceKernelGetTscFrequency() { return runtime_tsc_frequency(); }
u64 PS4_SYSV_ABI sceKernelReadTsc() { return runtime_read_tsc(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTime() { return runtime_process_time_us(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() { return runtime_process_time_counter(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() { return 1'000'000'000; }
s32 PS4_SYSV_ABI sceKernelIsNeoMode() { return 0; } // base PS4
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) return ORBIS_KERNEL_ERROR_EINVAL;
    *ver = s32(g_sdk_version);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return ORBIS_OK;
}
} // namespace Libraries::Kernel

namespace {
// SDL video must be driven from one thread: the window lives on its own host thread.
std::thread g_window_thread;
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready;
#ifdef GOW3_UWP
bool g_embedded_window;
bool g_graphics_workers_stopped;
#ifdef GOW3_EMBEDDED_HOST
bool g_renderer_released=false;
bool g_window_failed=false;
bool g_renderer_construction_uncertain=false;
#endif
std::atomic<bool> g_window_stop{false};
#endif
} // namespace

u32 SpartanDisplayRefreshHz() {
    static const u32 hz = [] {
        const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
        const u32 rate = mode && mode->refresh_rate > 0 ? u32(mode->refresh_rate + 0.5f) : 60;
        std::printf("GPU: vblank follows the display refresh rate, %u Hz\n", rate);
        return std::max<u32>(rate, 60);
    }();
    return hz;
}

#ifdef SPARTAN_PGO_GENERATE
extern "C" void __gcov_dump(void);
extern "C" void __gcov_reset(void);
// Instrumented build (SPARTAN_PGO=generate): the game often ends through _exit (watchdog, guest
// exit), which skips the profile write at exit. Write every 30 s and reset: the files sum the
// intervals.
static void StartProfileWriter() {
    std::thread([] {
        Common::SetCurrentThreadName("spartanport:pgo");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            __gcov_dump();
            __gcov_reset();
            std::printf("PGO: profile written\n");
        }
    }).detach();
}
#endif

extern "C" int spartanportgpu_init(const SpartanGpuConfig* config) {
#ifdef GOW3_EMBEDDED_HOST
    if(!config || !g_embedded_window) return 1;
    bool constructing_renderer=false;
    try {
#endif
    // UWP reads its private settings after CRT initialization. Refresh diagnostics before
    // creating renderer threads; the startup environment alone can miss those overrides.
    const char* frame_stats = std::getenv("SPARTAN_FRAME_STATS");
    SpartanStats::enabled = frame_stats && frame_stats[0] == '1';
    SpartanSettings::Load();
#if defined(SPARTAN_PGO_GENERATE) && !defined(GOW3_EMBEDDED_HOST)
    StartProfileWriter();
#endif
    g_sdk_version = config->sdk_version;
#ifdef _WIN32
    if (config->user_dir && !std::getenv("SPARTAN_GPU_USER_DIR")) _putenv_s("SPARTAN_GPU_USER_DIR", config->user_dir);
#else
    if (config->user_dir) setenv("SPARTAN_GPU_USER_DIR", config->user_dir, 0);
#endif
#ifdef GOW3_EMBEDDED_HOST
    Common::FS::RefreshUserPathsQuiescent();
    EmulatorSettings.ReloadSession();
#endif
    Core::Emulator::FillElfInfo(*config);
    // The window carries the project name; the dump's own title stays in ElfInfo (above).
    const std::string title = "SpartanPort";
    const s32 width = config->width, height = config->height;
#ifdef GOW3_UWP
    g_window_stop.store(false,std::memory_order_release);
    const bool embedded=g_embedded_window;
    g_window_thread = std::thread([title, width, height, embedded] {
#else
    g_window_thread = std::thread([title, width, height] {
#endif
#ifdef GOW3_EMBEDDED_HOST
        try {
#endif
        Common::SetCurrentThreadName("spartanport:window");
        auto* window = new Frontend::WindowSDL(width, height, title.c_str());
        {
            std::scoped_lock lock{g_window_mutex};
            g_window = window;
            g_window_ready = true;
        }
        g_window_cv.notify_all();
#ifdef GOW3_UWP
        while ((!embedded || !g_window_stop.load(std::memory_order_acquire)) && window->PollEvents()) {
#else
        while (window->PollEvents()) {
#endif
            SDL_Delay(2);
        }
#ifdef GOW3_UWP
        if (embedded) return; // Host owns CoreWindow and the session coordinator.
#endif
        LOG_INFO(Frontend, "Window closed by user");
        runtime_report();
        std::fflush(stdout);
        std::_Exit(0);
#ifdef GOW3_EMBEDDED_HOST
        } catch (...) {
            {
                std::scoped_lock lock{g_window_mutex};
                g_window_failed=true;
            }
            g_window_cv.notify_all();
            runtime_request_guest_stop();
            // Do not throw out of a native thread and terminate the host.
        }
#endif
    });
#ifdef GOW3_UWP
    if (!embedded) g_window_thread.detach();
#else
    g_window_thread.detach();
#endif
    {
        std::unique_lock lock{g_window_mutex};
#ifdef GOW3_EMBEDDED_HOST
        g_window_cv.wait(lock, [] { return g_window_ready || g_window_failed; });
        if(g_window_failed) return 1;
#else
        g_window_cv.wait(lock, [] { return g_window_ready; });
#endif
    }
    Core::Loader::SymbolsResolver resolver;
    // GnmDriver creates the presenter that the VideoOut present thread uses.
#ifdef GOW3_EMBEDDED_HOST
    constructing_renderer=true;
#endif
    Libraries::GnmDriver::RegisterLib(&resolver);
    Libraries::VideoOut::RegisterLib(&resolver);
#ifdef GOW3_EMBEDDED_HOST
    constructing_renderer=false;
#endif
    return 0;
#ifdef GOW3_EMBEDDED_HOST
    } catch (...) {
        // A partially constructed presenter can have published callbacks
        // not owned by the final presenter pointer. Fail closed rather than
        // allowing reuse of a potentially dangling GPU registry.
        if(constructing_renderer) g_renderer_construction_uncertain=true;
        runtime_request_guest_stop();
        return 1;
    }
#endif
}

#ifdef GOW3_UWP
// Coordinator only; set before initialization and never while a guest runs.
// The standalone path retains its original process/window lifecycle.
extern "C" int spartanportgpu_enable_embedded_window(void) {
    std::scoped_lock lock{g_window_mutex};
    if (g_window_ready || g_window_thread.joinable()) return 0;
    if (!SpartanOverlay::UseHostMenu()) return 0;
    g_embedded_window=true;
    g_graphics_workers_stopped=false;
#ifdef GOW3_EMBEDDED_HOST
    g_renderer_released=false;
    g_window_failed=false;
    g_renderer_construction_uncertain=false;
#endif
    return 1;
}
extern "C" int spartanportgpu_stop_window_pump(void) {
    if (!g_embedded_window) return 0;
    if (g_window_thread.joinable()) {
        if (g_window_thread.get_id()==std::this_thread::get_id()) return 0;
        g_window_stop.store(true,std::memory_order_release);
        g_window_thread.join();
    }
    return 1;
}
// Call only after guest/overlay callers, GPU and presenter no longer use
// g_window. WindowSDL's UWP destructor does not destroy the host CoreWindow.
// Only after guest/HLE command producers and deferred GPU/copy work have
// quiesced. Do not call this to force an active guest to stop.
extern "C" int spartanportgpu_stop_graphics_workers(void) {
    if (!g_embedded_window) return 0;
#ifdef GOW3_EMBEDDED_HOST
    // Only after the guest drain gate: GPU label waits may depend on a CPU
    // thread that no longer exists. Keep actual submitted GPU work, draw
    // retirement and deferred copies on their normal completion path.
    if(!runtime_guest_stop_requested() || !runtime_thread_all_drained()) return 0;
    if(liverpool) liverpool->CancelGuestPacketsForHost();
#endif
#ifdef GOW3_EMBEDDED_HOST
    if (liverpool && !liverpool->HostWorkRetired()) return 0;
#else
    if (liverpool && (!liverpool->IsGpuIdle() || liverpool->PendingCommands())) return 0;
#endif
    Libraries::VideoOut::StopPresentationForHost();
#ifdef GOW3_EMBEDDED_HOST
    if (liverpool && !liverpool->HostWorkRetired()) return 0;
#else
    if (liverpool && (!liverpool->IsGpuIdle() || liverpool->PendingCommands())) return 0;
#endif
#ifdef GOW3_EMBEDDED_HOST
    // Keep the GPU command processor alive while deferred guest copies
    // could still need its readback path. Never drop unfinished epochs.
    if(!SpartanCopy::IdleQuiescent()) return 0;
#endif
    if (liverpool) liverpool->StopCommandProcessor();
#ifdef GOW3_EMBEDDED_HOST
    if(presenter && !presenter->GetRasterizer().StopAuxiliaryWorkersForHost()) return 0;
    if(!SpartanCopy::StopQuiescent()) return 0;
#endif
    g_graphics_workers_stopped=true;
    return 1;
}
// Explicitly relinquish the native swapchain while keeping the renderer
// and guest backing alive for their remaining destruction steps.
extern "C" int spartanportgpu_release_host_surface(void) {
    if (!g_embedded_window || !g_graphics_workers_stopped || g_window_thread.joinable()) return 0;
    return !presenter || presenter->ReleaseHostSurface();
}
#ifdef GOW3_EMBEDDED_HOST
// Coordinator only after every external producer (including pager, HLE,
// diagnostic and native fault dispatch users) has stopped. Keep guest
// backing and the window alive until Vulkan objects have been destroyed.
extern "C" int spartanportgpu_release_renderer_quiescent(void) {
    if(g_renderer_released) return 1;
    if(g_renderer_construction_uncertain) return 0;
    if(!g_embedded_window || !g_graphics_workers_stopped || g_window_thread.joinable()) return 0;
    if(!spartanportgpu_release_host_surface()) return 0;
    if(!runtime_memory_clear_gpu_hooks_quiescent()) return 0;
    try {
        Platform::IrqC::Instance()->ReleaseQuiescent();
        Libraries::VideoOut::ReleaseVideoOutForHost();
        if(liverpool) liverpool->BindRasterizer(nullptr);
        // Keep Liverpool alive while the presenter's cache objects are
        // destroyed. Detach the runtime pointer without reinstalling hooks.
        Core::Memory::Instance()->ClearRasterizerQuiescent();
        presenter.reset();
        std::puts("Embedded: renderer release, presenter and device gone");
        liverpool.reset();
        Libraries::GnmDriver::ClearSubmissionStateQuiescent();
        g_renderer_released=true;
        return 1;
    } catch(...) { return 0; }
}
#endif
extern "C" int spartanportgpu_release_window_wrapper(void) {
    if (!g_embedded_window || g_window_thread.joinable() || presenter || liverpool) return 0;
    std::scoped_lock lock{g_window_mutex};
    delete g_window;
    g_window=nullptr;
    g_window_ready=false;
#ifdef GOW3_EMBEDDED_HOST
    g_window_failed=false;
#endif
    return 1;
}
#endif
namespace Libraries::Kernel { void StartKernelService(); }
extern "C" void spartanportgpu_register_kernel(void) {
    Libraries::Kernel::StartKernelService();
    Core::Loader::SymbolsResolver resolver;
    Libraries::Kernel::RegisterEventQueue(&resolver);
    Libraries::AvPlayer::RegisterLib(&resolver);
}
#ifdef GOW3_EMBEDDED_HOST
extern "C" int spartanportgpu_register_kernel_checked(void) {
    try {
        spartanportgpu_register_kernel();
        return 1;
    } catch (...) {
        runtime_request_guest_stop();
        return 0;
    }
}
#endif

extern "C" uintptr_t spartanportgpu_resolve(const char* scoped_nid) {
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? size_t(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length && !std::memcmp(symbol.nid.data(), scoped_nid, length)) {
            return uintptr_t(symbol.address);
        }
    }
    return 0;
}

extern "C" int spartanportgpu_handle_fault(void* ucontext, void* address) {
    return Core::Signals::Instance()->DispatchAccessViolation(ucontext, address) ? 1 : 0;
}

extern "C" unsigned spartanportgpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

extern "C" unsigned long long spartanportgpu_copy_yields(void) {
    return SpartanCopy::Yields();
}

// Kernel service thread: runs boost::asio timers for equeue timer events.
namespace Libraries::Kernel {
boost::asio::io_context io_context;
static std::mutex m_asio_req;
static std::condition_variable_any cv_asio_req;
static std::atomic<u32> asio_requests;
static std::jthread service_thread;

void KernelSignalRequest() {
    std::unique_lock lock{m_asio_req};
    ++asio_requests;
    cv_asio_req.notify_one();
}

static void KernelServiceThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("spartanport:kernel_service");
    while (!stoken.stop_requested()) {
        {
            std::unique_lock lock{m_asio_req};
            cv_asio_req.wait(lock, stoken, [] { return asio_requests != 0; });
        }
        if (stoken.stop_requested()) break;
        io_context.run();
        io_context.restart();
        asio_requests = 0;
    }
}

void StartKernelService() {
#ifdef GOW3_EMBEDDED_HOST
    // The prior session's queue release drained canceled handlers and stopped
    // the context. Restart before starting its sole new executor.
    if (service_thread.joinable()) return;
    io_context.restart();
#endif
    service_thread = std::jthread{KernelServiceThread};
}
#ifdef GOW3_UWP
// Stop after all event-queue/timer producers are quiescent. io_context.stop
// wakes run() even if a future timer is pending. Pending handler objects
// still need their own cancellation/release before context reuse.
int StopKernelService() {
    if (!service_thread.joinable()) return 1;
    if (service_thread.get_id()==std::this_thread::get_id()) return 0;
    service_thread.request_stop();
    io_context.stop();
    cv_asio_req.notify_all();
    service_thread.join();
    asio_requests=0;
    return 1;
}
#endif

int* PS4_SYSV_ABI __Error() {
    return runtime_errno();
}
} // namespace Libraries::Kernel
#ifdef GOW3_UWP
extern "C" int spartanportgpu_stop_kernel_service(void) { return Libraries::Kernel::StopKernelService(); }
#ifdef GOW3_EMBEDDED_HOST
namespace Libraries::Kernel { void ReleaseEqueuesQuiescent(); }
extern "C" int spartanportgpu_release_kernel_queues_quiescent(void) {
    if(!g_renderer_released) return 0;
    // Stop joins the only executor. Queue destruction cancels timers.
    if(!Libraries::Kernel::StopKernelService()) return 0;
    try {
        Libraries::Kernel::ReleaseEqueuesQuiescent();
        auto& context=Libraries::Kernel::io_context;
        context.restart();
        // Stop flag prevents all cancelled or already-ready timers from
        // dispatching a guest event or rearming themselves.
        context.poll();
        context.stop();
        if(!SpartanCopy::ResetQuiescent()) return 0;
        g_symbols.clear();
        g_sdk_version=0;
        return 1;
    } catch(...) { return 0; }
}
#endif
#endif

// RenderDoc capture hooks: not used by the port. Screenshots (F12) are taken by the presenter:
// the game's frame without the overlay.
namespace VideoCore {
namespace {
std::atomic<u32> screenshot_requests{0};
}
void LoadRenderDoc() {}
void StartCapture() {}
void EndCapture() {}
void TriggerCapture() {}
void SetOutputDir(const std::filesystem::path&, const std::string&) {}
bool IsRenderDocLoaded() { return false; }
void RequestScreenshot(ScreenshotRequest request) {
    if (request != ScreenshotRequest::None) {
        screenshot_requests.fetch_add(1, std::memory_order_relaxed);
    }
}
u32 ConsumeGameOnlyScreenshotRequests() {
    return screenshot_requests.exchange(0, std::memory_order_acq_rel);
}
u32 ConsumeWithOverlaysScreenshotRequests() { return 0; }
ScreenshotRequests ConsumeScreenshotRequests() {
    return {.game_only_count = ConsumeGameOnlyScreenshotRequests(), .with_overlays_count = 0};
}
} // namespace VideoCore

extern "C" int spartanportgpu_vibration_percent(void) {
    return SpartanSettings::Get().vibration.load(std::memory_order_relaxed);
}

extern "C" void spartanportgpu_movie_picture(void) {
    Vulkan::MovieBars::Cutscenes().NotePicture(Vulkan::MovieBars::NowMs());
}

extern "C" int spartanportgpu_mouse_prompt_distance(void) {
    return SpartanSettings::Get().mouse_prompt_distance.load(std::memory_order_relaxed);
}

extern "C" int spartanportgpu_mouse_aim_style(void) {
    return SpartanSettings::Get().mouse_aim_style.load(std::memory_order_relaxed);
}

extern "C" int spartanportgpu_mouse_aim_sensitivity(void) {
    return SpartanSettings::Get().mouse_aim_sensitivity.load(std::memory_order_relaxed);
}

// The menu's Automatic QTE switch, read by the game's code through the QTE stubs (src/qte_hook.h).
extern "C" uintptr_t spartanport_auto_qte_flag(void) {
    static_assert(sizeof(std::atomic<bool>) == 1, "the stubs compare one byte");
    return reinterpret_cast<uintptr_t>(&SpartanSettings::Get().auto_qte);
}

extern "C" void spartanport_qte_status(int supported) {
    SpartanSettings::Get().qte_supported = supported != 0;
}

extern "C" void spartanportgpu_mouse_pause_key(void) {
    Frontend::ToggleMousePause();
}

#ifdef GOW3_EMBEDDED_HOST
extern "C" int spartanportgpu_set_loading_art(const unsigned char* data, size_t size) { return SpartanOverlay::SetLoadingArt(data, size) ? 1 : 0; }
extern "C" int spartanportgpu_toggle_host_exit_menu(void) { return SpartanOverlay::ToggleHostExitMenu(); }
extern "C" int spartanportgpu_host_exit_menu_state(void) { return SpartanOverlay::HostExitMenuState(); }
extern "C" int spartanportgpu_host_exit_discard_requested(void) { return SpartanOverlay::HostExitDiscardRequested() ? 1 : 0; }
extern "C" void spartanportgpu_host_exit_attempt_finished(int terminal) { SpartanOverlay::HostExitAttemptFinished(terminal!=0); }
#endif
extern "C" int spartanportgpu_overlay_captures_input(void) {
    return SpartanOverlay::CapturesInput() ? 1 : 0;
}

extern "C" void spartanportgpu_engine_fps_cycle(void) {
    SpartanOverlay::CycleEngineFps();
}

// src/probe.c: the game's maximum frame rate globals (SpartanSettings::SyncEngineFps writes them).
extern "C" void spartanport_engine_fps_globals(uintptr_t fps, uintptr_t rounded) {
    auto& s = SpartanSettings::Get();
    s.engine_fps_int_global = reinterpret_cast<int32_t*>(rounded);
    s.engine_fps_global = reinterpret_cast<float*>(fps);
}

extern "C" int spartanportgpu_text_input_begin(const char* initial, const char* prompt) {
    if (!g_window) return 0;
    g_window->BeginTextInput(initial ? initial : "", prompt ? prompt : "Text");
    return 1;
}

extern "C" int spartanportgpu_choice_begin(const char* title, const char* const* items, const char* const* images,
                                    int count, int focus) {
    if (!g_window || count <= 0) return 0;
    // Pictures are decoded here, on the game's thread, before the list is shown.
    std::vector<SpartanPng::Image> pictures(count);
    for (int i = 0; images && i < count; ++i) {
        if (images[i] && !SpartanPng::LoadRgba(images[i], pictures[i])) {
            LOG_WARNING(Lib_SaveDataDialog, "save list: no picture from {}", images[i]);
        }
    }
    SpartanOverlay::BeginChoice(title ? title : "", std::vector<std::string>(items, items + count),
                             std::move(pictures), focus);
    return 1;
}

extern "C" int spartanportgpu_choice_poll(void) {
    return SpartanOverlay::PollChoice();
}

extern "C" int spartanportgpu_text_input_poll(char* out, uint64_t size) {
    if (!g_window) return 2;
    std::string text;
    const int state = g_window->PollTextInput(text);
    if (size) {
        const size_t n = std::min<size_t>(text.size(), size - 1);
        std::memcpy(out, text.data(), n);
        out[n] = 0;
    }
    return state;
}
