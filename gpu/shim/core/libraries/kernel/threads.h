// spartanport: host threads that may call guest code (AvPlayer allocator callbacks).
// Each thread gets a guest TCB (GS base, TLS) from the C runtime before running.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <stop_token>
#include <system_error>
#include <thread>
#include "common/types.h"

extern "C" void runtime_thread_attach_host(const char* name);
#ifdef GOW3_UWP
extern "C" void runtime_thread_keys_cleanup(void);
extern "C" int runtime_thread_detach_host_current(void);
#endif

namespace Libraries::Kernel {
class Thread {
public:
    Thread() = default;
    ~Thread() { Stop(); }
    void Run(std::function<void(std::stop_token)>&& func) {
        finished = std::make_shared<std::atomic<bool>>(false);
        thread = std::jthread([func = std::move(func), done = finished](std::stop_token stop) {
            runtime_thread_attach_host("spartanport:hle");
            func(stop);
#ifdef GOW3_UWP
            // AvPlayer and other HLE workers can invoke native guest allocators
            // and event callbacks. Release their guest TLS on the owning worker,
            // after the final callback but before publishing completion.
            runtime_thread_keys_cleanup();
            if (!runtime_thread_detach_host_current()) {
                std::fprintf(stderr,"HLE thread: guest TLS detach failed\n");
                // The runtime retains the attached record. The coordinator
                // must reject teardown/reuse instead of freeing live TLS.
            }
#endif
            done->store(true,std::memory_order_release);
        });
    }
    // A thread may stop its own Thread object (AvPlayer does); it detaches instead of joining.
    // spartanport: these are called from guest code, which a C++ exception cannot unwind: a failed
    // join is logged and the thread detached instead.
    void Join() {
        if (!thread.joinable()) return;
        try {
            if (thread.get_id() == std::this_thread::get_id()) thread.detach();
            else thread.join();
        } catch (const std::system_error& error) {
            // Windows (libc++ on Win32 threads): the join can fail although the thread is fine.
            // Wait for its function to return, so nothing it uses is freed under it, then let go.
            std::fprintf(stderr, "HLE thread: join failed (%s); waiting for it to finish\n", error.what());
            if (thread.get_id() != std::this_thread::get_id()) {
                for (int waited = 0; finished && !finished->load(std::memory_order_acquire) && waited < 5000; ++waited) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if (thread.joinable()) thread.detach();
        }
    }
    bool Joinable() const { return thread.joinable(); }
    void Stop() {
        if (thread.joinable()) {
            thread.request_stop();
            Join();
        }
    }

private:
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> finished;
};
} // namespace Libraries::Kernel
