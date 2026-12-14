// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <queue>

#include "core/libraries/avplayer/avplayer.h"

#define AVPLAYER_IS_ERROR(x) ((x) < 0)

namespace Libraries::AvPlayer {
#ifdef GOW3_EMBEDDED_HOST
// A synchronous callback cannot destroy/join the native player on its stack.
struct AvGuestCallbackScope {
    inline static thread_local unsigned depth=0;
    inline static thread_local unsigned resource_depth=0;
    // File/allocator callbacks may run while native player locks are held.
    // Event callbacks are a separate case: their owner releases the locks
    // before dispatch and the game may legitimately query player state.
    explicit AvGuestCallbackScope(bool resource=false) : resource(resource) {
        ++depth;
        if(resource) ++resource_depth;
    }
    ~AvGuestCallbackScope() {
        if(resource) --resource_depth;
        --depth;
    }
    AvGuestCallbackScope(const AvGuestCallbackScope&)=delete;
    AvGuestCallbackScope& operator=(const AvGuestCallbackScope&)=delete;
    static bool Active() { return depth!=0; }
    static bool ResourceActive() { return resource_depth!=0; }
private:
    bool resource;
};
// Only the terminal coordinator may use this scope, after all native
// guest and callback workers are proven drained.
struct AvOrphanCleanupScope {
    inline static thread_local unsigned depth=0;
    AvOrphanCleanupScope() { ++depth; }
    ~AvOrphanCleanupScope() { --depth; }
    static bool Active() { return depth!=0; }
};
#endif

enum class AvState {
    Unknown,
    Initial,
    AddingSource,
    Ready,
    Play,
    Stop,
    EndOfFile,
    Pause,
    C0x08,
    Jump,
    TrickMode,
    C0x0B,
    Buffering,
    Starting,
    Error,
};

enum class AvEventType {
    ChangeFlowState = 21,
    WarningId = 22,
    RevertState = 30,
    AddSource = 40,
    Error = 255,
};

union AvPlayerEventData {
    u32 num_frames; // 20
    AvState state;  // AvEventType::ChangeFlowState
    s32 error;      // AvEventType::WarningId
    u32 attempt;    // AvEventType::AddSource
};

struct AvPlayerEvent {
    AvEventType event;
    AvPlayerEventData payload;
};

template <class T>
class AvPlayerQueue {
public:
    size_t Size() {
        std::lock_guard guard(m_mutex);
        return m_queue.size();
    }

    void Push(T&& value) {
        std::lock_guard guard(m_mutex);
        m_queue.emplace(std::forward<T>(value));
    }

    template<class F>
    auto InspectFront(F inspect) -> std::optional<decltype(inspect(std::declval<const T&>()))> {
        std::lock_guard guard(m_mutex);
        if (m_queue.empty()) return std::nullopt;
        return inspect(m_queue.front());
    }

    std::optional<T> Pop() {
        std::lock_guard guard(m_mutex);
        if (m_queue.empty()) return std::nullopt;
        auto result = std::move(m_queue.front());
        m_queue.pop();
        return result;
    }

    void Clear() {
        // Frame destruction may call a guest allocator: release the queue lock first.
        std::queue<T> retired;
        {
            std::lock_guard guard(m_mutex);
            retired.swap(m_queue);
        }
    }

private:
    std::mutex m_mutex{};
    std::queue<T> m_queue{};
};

AvPlayerSourceType GetSourceType(std::string_view path);

} // namespace Libraries::AvPlayer
