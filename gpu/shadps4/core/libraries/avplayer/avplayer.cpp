// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/libraries/avplayer/avplayer.h"
#include "core/libraries/avplayer/avplayer_common.h"
#include "core/libraries/avplayer/avplayer_error.h"
#include "core/libraries/avplayer/avplayer_impl.h"
#include "core/libraries/libs.h"

#include <string_view>
#ifdef GOW3_EMBEDDED_HOST
#include <atomic>
#include <vector>
#include <mutex>
extern "C" int runtime_guest_stop_requested(void);
#endif

namespace Libraries::AvPlayer {
#ifdef GOW3_EMBEDDED_HOST
// An unclosed player may still own guest allocator callbacks, even if its
// decoders have ended. Never free its guest image on that basis alone.
static std::atomic<unsigned> live_players{0};
static std::mutex player_registry_mutex;
struct PlayerEntry {
    AvPlayer* player;
    size_t users=0;
};
static std::vector<PlayerEntry> players;
static bool register_player(AvPlayer* player) {
    try {
        std::lock_guard lock(player_registry_mutex);
        players.push_back({player,0});
        live_players.fetch_add(1,std::memory_order_release);
        return true;
    } catch (...) { return false; }
}
// Keep the player alive for every exported operation. The registry lock is
// never held across a player call, a guest callback or a worker join.
class PlayerCall {
public:
    explicit PlayerCall(AvPlayer* player) {
        // Resource callbacks can be invoked under source and file locks.
        // Reject synchronous reentry instead of waiting on our own locks.
        if(AvGuestCallbackScope::ResourceActive()) return;
        std::lock_guard lock(player_registry_mutex);
        for(auto& entry:players) {
            if(entry.player==player) {
                ++entry.users;
                held=player;
                break;
            }
        }
    }
    ~PlayerCall() {
        if(!held) return;
        std::lock_guard lock(player_registry_mutex);
        for(auto& entry:players) {
            if(entry.player==held) { --entry.users; break; }
        }
    }
    PlayerCall(const PlayerCall&)=delete;
    PlayerCall& operator=(const PlayerCall&)=delete;
    explicit operator bool() const { return held!=nullptr; }
private:
    AvPlayer* held=nullptr;
};
static s32 claim_player(AvPlayer* player) {
    std::lock_guard lock(player_registry_mutex);
    for (auto it=players.begin();it!=players.end();++it) {
        if (it->player==player) {
            // Never wait on a concurrent caller: it may itself be waiting
            // for an AV worker or synchronous callback. Caller may retry.
            if(it->users) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
            players.erase(it);
            return ORBIS_OK;
        }
    }
    return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
}
extern "C" int gow3_avplayer_quiescent(void) {
    return live_players.load(std::memory_order_acquire)==0;
}
// Called exclusively after terminal stop AND the native/HLE drain gate.
// No guest allocator or file callback may run on the coordinator; the
// guest heap and file descriptor registry remain alive until later stages.
extern "C" int gow3_avplayer_shutdown_orphans_quiescent(void) {
    if (!runtime_guest_stop_requested()) return 0;
    for (;;) {
        AvPlayer* player=nullptr;
        {
            std::lock_guard lock(player_registry_mutex);
            if (players.empty()) break;
            if(players.back().users) return 0;
            player=players.back().player;
            players.pop_back();
        }
        AvOrphanCleanupScope terminal;
        delete player; // joins already drained native worker handles
        live_players.fetch_sub(1,std::memory_order_release);
    }
    return gow3_avplayer_quiescent();
}
#endif

s32 PS4_SYSV_ABI sceAvPlayerAddSource(AvPlayerHandle handle, const char* filename) {
    LOG_TRACE(Lib_AvPlayer, "filename = {}", filename);
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->AddSource(filename);
}

s32 PS4_SYSV_ABI sceAvPlayerAddSourceEx(AvPlayerHandle handle, AvPlayerUriType uri_type,
                                        AvPlayerSourceDetails* source_details) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr || uri_type != AvPlayerUriType::Source || source_details == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
    const auto path = std::string_view(source_details->uri.name, source_details->uri.length);
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->AddSourceEx(path, source_details->source_type);
}

int PS4_SYSV_ABI sceAvPlayerChangeStream() {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerClose(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    // A guest callback cannot synchronously destroy the worker that is
    // invoking it. Return a real error; the external game owner may retry.
    if(Kernel::Thread::InWorker() || AvGuestCallbackScope::Active()) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
    const s32 claim=claim_player(handle);
    if(claim!=ORBIS_OK) return claim;
#endif
    delete handle;
#ifdef GOW3_EMBEDDED_HOST
    live_players.fetch_sub(1,std::memory_order_release);
#endif
    return ORBIS_OK;
}

u64 PS4_SYSV_ABI sceAvPlayerCurrentTime(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return 0;
#endif
    return handle->CurrentTime();
}

s32 PS4_SYSV_ABI sceAvPlayerDisableStream(AvPlayerHandle handle, u32 stream_id) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerEnableStream(AvPlayerHandle handle, u32 stream_id) {
    LOG_TRACE(Lib_AvPlayer, "stream_id = {}", stream_id);
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->EnableStream(stream_id);
}

bool PS4_SYSV_ABI sceAvPlayerGetAudioData(AvPlayerHandle handle, AvPlayerFrameInfo* p_info) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr || p_info == nullptr) {
        return false;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return false;
#endif
    return handle->GetAudioData(*p_info);
}

s32 PS4_SYSV_ABI sceAvPlayerGetStreamInfo(AvPlayerHandle handle, u32 stream_id,
                                          AvPlayerStreamInfo* p_info) {
    LOG_TRACE(Lib_AvPlayer, "stream_id = {}", stream_id);
    if (handle == nullptr || p_info == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->GetStreamInfo(stream_id, *p_info);
}

bool PS4_SYSV_ABI sceAvPlayerGetVideoData(AvPlayerHandle handle, AvPlayerFrameInfo* video_info) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr || video_info == nullptr) {
        return false;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return false;
#endif
    return handle->GetVideoData(*video_info);
}

bool PS4_SYSV_ABI sceAvPlayerGetVideoDataEx(AvPlayerHandle handle,
                                            AvPlayerFrameInfoEx* video_info) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr || video_info == nullptr) {
        return false;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return false;
#endif
    return handle->GetVideoData(*video_info);
}

AvPlayerHandle PS4_SYSV_ABI sceAvPlayerInit(AvPlayerInitData* data) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (data == nullptr) {
        return nullptr;
    }

    if (data->memory_replacement.allocate == nullptr ||
        data->memory_replacement.allocate_texture == nullptr ||
        data->memory_replacement.deallocate == nullptr ||
        data->memory_replacement.deallocate_texture == nullptr) {
        LOG_ERROR(Lib_AvPlayer, "All allocators are required for AvPlayer Initialisation.");
        return nullptr;
    }

#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested() || AvGuestCallbackScope::ResourceActive()) return nullptr;
    try {
        auto player=std::make_unique<AvPlayer>(*data);
        if (!register_player(player.get())) return nullptr;
        return player.release();
    } catch (...) { return nullptr; }
#else
    return new AvPlayer(*data);
#endif
}

s32 PS4_SYSV_ABI sceAvPlayerInitEx(const AvPlayerInitDataEx* p_data, AvPlayerHandle* p_player) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (p_data == nullptr || p_player == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }

    if (p_data->memory_replacement.allocate == nullptr ||
        p_data->memory_replacement.allocate_texture == nullptr ||
        p_data->memory_replacement.deallocate == nullptr ||
        p_data->memory_replacement.deallocate_texture == nullptr) {
        LOG_ERROR(Lib_AvPlayer, "All allocators are required for AvPlayer Initialisation.");
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }

    AvPlayerInitData data = {};
    data.memory_replacement = p_data->memory_replacement;
    data.file_replacement = p_data->file_replacement;
    data.event_replacement = p_data->event_replacement;
    data.default_language = p_data->default_language;
    data.num_output_video_framebuffers = p_data->num_output_video_framebuffers;
    data.auto_start = p_data->auto_start;

#ifdef GOW3_EMBEDDED_HOST
    if(runtime_guest_stop_requested() || AvGuestCallbackScope::ResourceActive()) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
    *p_player=nullptr;
    try {
        auto player=std::make_unique<AvPlayer>(data);
        if (!register_player(player.get())) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
        *p_player=player.release();
    } catch (...) { return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED; }
#else
    *p_player = new AvPlayer(data);
#endif
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceAvPlayerIsActive(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return false;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return false;
#endif
    return handle->IsActive();
}

s32 PS4_SYSV_ABI sceAvPlayerJumpToTime(AvPlayerHandle handle, uint64_t time) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called, time (msec) = {}", time);
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerPause(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->Pause();
}

s32 PS4_SYSV_ABI sceAvPlayerPostInit(AvPlayerHandle handle, AvPlayerPostInitData* data) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr || data == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->PostInit(*data);
}

s32 PS4_SYSV_ABI sceAvPlayerPrintf(const char* format, ...) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerResume(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->Resume();
}

s32 PS4_SYSV_ABI sceAvPlayerSetAvSyncMode(AvPlayerHandle handle, AvPlayerAvSyncMode sync_mode) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->SetAvSyncMode(sync_mode);
}

s32 PS4_SYSV_ABI sceAvPlayerSetLogCallback(AvPlayerLogCallback log_cb, void* user_data) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerSetLooping(AvPlayerHandle handle, bool loop_flag) {
    LOG_TRACE(Lib_AvPlayer, "called, looping = {}", loop_flag);
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    if (!handle->SetLooping(loop_flag)) {
        return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerSetTrickSpeed(AvPlayerHandle handle, s32 trick_speed) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called speed = {}", trick_speed);
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceAvPlayerStart(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    if (AvGuestCallbackScope::Active() || runtime_guest_stop_requested())
        return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->Start();
}

s32 PS4_SYSV_ABI sceAvPlayerStop(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    // Avoid a decoder or callback synchronously waiting for itself.
    if(Kernel::Thread::InWorker() || AvGuestCallbackScope::Active()) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    // spartanport: guest code calls this and cannot unwind a C++ exception.
    try {
        return handle->Stop();
    } catch (const std::exception& error) {
        LOG_ERROR(Lib_AvPlayer, "Stop failed: {}", error.what());
        return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
    }
}

s32 PS4_SYSV_ABI sceAvPlayerStreamCount(AvPlayerHandle handle) {
    LOG_TRACE(Lib_AvPlayer, "called");
    if (handle == nullptr) {
        return ORBIS_AVPLAYER_ERROR_INVALID_PARAMS;
    }
#ifdef GOW3_EMBEDDED_HOST
    PlayerCall call(handle);
    if(!call) return ORBIS_AVPLAYER_ERROR_OPERATION_FAILED;
#endif
    return handle->GetStreamCount();
}

s32 PS4_SYSV_ABI sceAvPlayerVprintf(const char* format, va_list args) {
    LOG_ERROR(Lib_AvPlayer, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("KMcEa+rHsIo", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerAddSource);
    LIB_FUNCTION("x8uvuFOPZhU", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerAddSourceEx);
    LIB_FUNCTION("buMCiJftcfw", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerChangeStream);
    LIB_FUNCTION("NkJwDzKmIlw", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerClose);
    LIB_FUNCTION("wwM99gjFf1Y", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerCurrentTime);
    LIB_FUNCTION("BOVKAzRmuTQ", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerDisableStream);
    LIB_FUNCTION("ODJK2sn9w4A", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerEnableStream);
    LIB_FUNCTION("Wnp1OVcrZgk", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerGetAudioData);
    LIB_FUNCTION("d8FcbzfAdQw", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerGetStreamInfo);
    LIB_FUNCTION("o3+RWnHViSg", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerGetVideoData);
    LIB_FUNCTION("JdksQu8pNdQ", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerGetVideoDataEx);
    LIB_FUNCTION("aS66RI0gGgo", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerInit);
    LIB_FUNCTION("o9eWRkSL+M4", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerInitEx);
    LIB_FUNCTION("UbQoYawOsfY", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerIsActive);
    LIB_FUNCTION("XC9wM+xULz8", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerJumpToTime);
    LIB_FUNCTION("9y5v+fGN4Wk", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerPause);
    LIB_FUNCTION("HD1YKVU26-M", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerPostInit);
    // LIB_FUNCTION("agig-iDRrTE", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerPrintf);
    LIB_FUNCTION("w5moABNwnRY", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerResume);
    LIB_FUNCTION("k-q+xOxdc3E", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerSetAvSyncMode);
    LIB_FUNCTION("eBTreZ84JFY", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerSetLogCallback);
    LIB_FUNCTION("OVths0xGfho", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerSetLooping);
    LIB_FUNCTION("av8Z++94rs0", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerSetTrickSpeed);
    LIB_FUNCTION("ET4Gr-Uu07s", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerStart);
    LIB_FUNCTION("ZC17w3vB5Lo", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerStop);
    LIB_FUNCTION("hdTyRzCXQeQ", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerStreamCount);
    LIB_FUNCTION("yN7Jhuv8g24", "libSceAvPlayer", 1, "libSceAvPlayer", sceAvPlayerVprintf);
};

} // namespace Libraries::AvPlayer
