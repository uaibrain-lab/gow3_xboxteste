// spartanport: shadPS4 settings used by the video core, read once from SPARTAN_* environment
// variables (defaults match shadPS4 except the pipeline cache, which is on).
#pragma once
#include <algorithm>
#include <cstdlib>
#include <string>
#include "common/types.h"

u32 SpartanDisplayRefreshHz(); // spartanportgpu.cpp: primary display refresh rate, 60 when unknown

enum GpuReadbacksMode : int { Disabled, Relaxed, Precise };

class EmulatorSettingsImpl {
#ifdef GOW3_EMBEDDED_HOST
    struct Session {
        s32 GetGpuId{};
        u32 GetInternalScreenWidth{};
        u32 GetInternalScreenHeight{};
        u32 GetReadbacksMode{};
        bool IsCopyGpuBuffers{};
        bool IsDirectMemoryAccessEnabled{};
        bool IsDumpShaders{};
        bool IsHdrAllowed{};
        bool IsNullGPU{};
        bool IsPipelineCacheEnabled{};
        bool IsReadbackLinearImagesEnabled{};
        bool IsVkGuestMarkersEnabled{};
        bool IsVkHostMarkersEnabled{};
        bool IsVkValidationEnabled{};
        bool IsVkValidationSyncEnabled{};
        u32 vblank{60}, frame_limit{0};
    } session;
#endif
public:
#ifdef GOW3_EMBEDDED_HOST
    // Exclusive boot worker before the GPU creates any consumers. The hot
    // getters retain cached values without process-lifetime environment state.
    void ReloadSession() {
        session.GetGpuId=s32(Number("SPARTAN_GPU_ID", -1));
        session.GetInternalScreenWidth=u32(Number("SPARTAN_INTERNAL_WIDTH", 1920));
        session.GetInternalScreenHeight=u32(Number("SPARTAN_INTERNAL_HEIGHT", 1080));
        session.GetReadbacksMode=u32(Number("SPARTAN_READBACKS", GpuReadbacksMode::Relaxed));
        session.IsCopyGpuBuffers=Flag("SPARTAN_COPY_GPU_BUFFERS", false);
        session.IsDirectMemoryAccessEnabled=Flag("SPARTAN_DIRECT_MEMORY_ACCESS", false);
        session.IsDumpShaders=Flag("SPARTAN_DUMP_SHADERS", false);
        session.IsHdrAllowed=Flag("SPARTAN_HDR", false);
        session.IsNullGPU=Flag("SPARTAN_NULL_GPU", false);
        session.IsPipelineCacheEnabled=Flag("SPARTAN_PIPELINE_CACHE", true);
        session.IsReadbackLinearImagesEnabled=Flag("SPARTAN_READBACK_LINEAR", false);
        session.IsVkGuestMarkersEnabled=Flag("SPARTAN_VK_MARKERS", false);
        session.IsVkHostMarkersEnabled=Flag("SPARTAN_VK_MARKERS", false);
        session.IsVkValidationEnabled=Flag("SPARTAN_VK_VALIDATION", false);
        session.IsVkValidationSyncEnabled=Flag("SPARTAN_VK_VALIDATION_SYNC", false);
        const long hz=Number("SPARTAN_VBLANK_HZ",60);
        session.vblank=hz>0 ? u32(hz) : 480u;
        const long limit=Number("SPARTAN_FPS_LIMIT",-1);
        session.frame_limit=limit>=0 ? u32(limit) : (hz>0 ? 0u : std::min<u32>(SpartanDisplayRefreshHz(),120));
    }
#endif
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name, bool fallback) {
        const char* v = std::getenv(name);
        return v ? (v[0] == '1' || v[0] == 'y' || v[0] == 't') : fallback;
    }
    static long Number(const char* name, long fallback) {
        const char* v = std::getenv(name);
        return v ? std::strtol(v, nullptr, 10) : fallback;
    }
    s32 GetGpuId() {
#ifdef GOW3_EMBEDDED_HOST
        return session.GetGpuId;
#else
        static const auto value = s32(Number("SPARTAN_GPU_ID", -1)); return value;
#endif
    }
    u32 GetInternalScreenWidth() {
#ifdef GOW3_EMBEDDED_HOST
        return session.GetInternalScreenWidth;
#else
        static const auto value = u32(Number("SPARTAN_INTERNAL_WIDTH", 1920)); return value;
#endif
    }
    u32 GetInternalScreenHeight() {
#ifdef GOW3_EMBEDDED_HOST
        return session.GetInternalScreenHeight;
#else
        static const auto value = u32(Number("SPARTAN_INTERNAL_HEIGHT", 1080)); return value;
#endif
    }
    std::string GetPresentMode() { const char* v = std::getenv("SPARTAN_PRESENT_MODE"); return v ? v : "Mailbox"; }
    // spartanport: Relaxed by default: without readbacks FaceGen reads stale GPU-written vertices
    // (vertex explosions); in the test scene it costs no measurable frame rate.
    u32 GetReadbacksMode() {
#ifdef GOW3_EMBEDDED_HOST
        return session.GetReadbacksMode;
#else
        static const auto value = u32(Number("SPARTAN_READBACKS", GpuReadbacksMode::Relaxed)); return value;
#endif
    }
    // spartanport: SPARTAN_VBLANK_HZ=0 (uncapped presets): vblank runs at 480 Hz so a finished frame is
    // shown within ~2 ms instead of waiting for the next display-rate vblank (below the display
    // rate frames alternated 10/20 ms at 100 Hz: judder), and GetFrameLimit() caps the rate at
    // the display refresh, at most 120 (above ~120 FPS movement timing breaks: running slows).
    // An explicit SPARTAN_VBLANK_HZ is used as given, without a limit (measurements).
    u32 GetVblankFrequency() {
#ifdef GOW3_EMBEDDED_HOST
        return session.vblank;
#else
        static const u32 value = [] {
            const long hz = Number("SPARTAN_VBLANK_HZ", 60);
            return hz > 0 ? u32(hz) : 480u;
        }();
        return value;
#endif
    }
    /// Frames per second the present thread lets through; 0 = no limit. SPARTAN_FPS_LIMIT overrides.
    u32 GetFrameLimit() {
#ifdef GOW3_EMBEDDED_HOST
        return session.frame_limit;
#else
        static const u32 value = [] {
            const long limit = Number("SPARTAN_FPS_LIMIT", -1);
            if (limit >= 0) return u32(limit);
            return Number("SPARTAN_VBLANK_HZ", 60) > 0 ? 0u : std::min<u32>(SpartanDisplayRefreshHz(), 120);
        }();
        return value;
#endif
    }
    bool IsCopyGpuBuffers() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsCopyGpuBuffers;
#else
        static const auto value = Flag("SPARTAN_COPY_GPU_BUFFERS", false); return value;
#endif
    }
    bool IsDirectMemoryAccessEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsDirectMemoryAccessEnabled;
#else
        static const auto value = Flag("SPARTAN_DIRECT_MEMORY_ACCESS", false); return value;
#endif
    }
    bool IsDumpShaders() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsDumpShaders;
#else
        static const auto value = Flag("SPARTAN_DUMP_SHADERS", false); return value;
#endif
    }
    bool IsHdrAllowed() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsHdrAllowed;
#else
        static const auto value = Flag("SPARTAN_HDR", false); return value;
#endif
    }
    bool IsNullGPU() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsNullGPU;
#else
        static const auto value = Flag("SPARTAN_NULL_GPU", false); return value;
#endif
    }
    bool IsPatchShaders() { return false; }
    bool IsPipelineCacheArchived() { return false; }
    bool IsPipelineCacheEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsPipelineCacheEnabled;
#else
        static const auto value = Flag("SPARTAN_PIPELINE_CACHE", true); return value;
#endif
    }
    bool IsReadbackLinearImagesEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsReadbackLinearImagesEnabled;
#else
        static const auto value = Flag("SPARTAN_READBACK_LINEAR", false); return value;
#endif
    }
    bool IsRenderdocEnabled() { return false; }
    bool IsShaderCollect() { return false; }
    bool IsUserfaultfdTracking() { return false; }
    bool IsVkCrashDiagnosticEnabled() { return false; }
    bool IsVkGuestMarkersEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsVkGuestMarkersEnabled;
#else
        static const auto value = Flag("SPARTAN_VK_MARKERS", false); return value;
#endif
    }
    bool IsVkHostMarkersEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsVkHostMarkersEnabled;
#else
        static const auto value = Flag("SPARTAN_VK_MARKERS", false); return value;
#endif
    }
    bool IsVkValidationCoreEnabled() { return true; }
    bool IsVkValidationEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsVkValidationEnabled;
#else
        static const auto value = Flag("SPARTAN_VK_VALIDATION", false); return value;
#endif
    }
    bool IsVkValidationGpuEnabled() { return false; }
    bool IsVkValidationSyncEnabled() {
#ifdef GOW3_EMBEDDED_HOST
        return session.IsVkValidationSyncEnabled;
#else
        static const auto value = Flag("SPARTAN_VK_VALIDATION_SYNC", false); return value;
#endif
    }
};
#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
