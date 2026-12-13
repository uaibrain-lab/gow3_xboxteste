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
#ifdef GOW3_EMBEDDED_HOST
#include <windows.h>
#endif

extern "C" void runtime_thread_attach_host(const char* name);
#ifdef GOW3_EMBEDDED_HOST
extern "C" int runtime_thread_attach_host_checked(const char* name);
extern "C" int runtime_request_guest_stop(void);
#endif
#ifdef GOW3_UWP
extern "C" void runtime_thread_keys_cleanup(void);
extern "C" int runtime_thread_detach_host_current(void);
#endif

namespace Libraries::Kernel {
class Thread {
public:
    Thread() = default;
    ~Thread() { Stop(); }
#ifdef GOW3_EMBEDDED_HOST
    // Guest callbacks on these workers must not delete their own owner.
    static bool InWorker() { return in_worker; }
    bool Running() const {
        return completion && !completion->finished.load(std::memory_order_acquire);
    }
    void RequestStop() { if(thread.joinable()) thread.request_stop(); }
#endif
    bool Run(std::function<void(std::stop_token)>&& func) {
#ifdef GOW3_EMBEDDED_HOST
        if(thread.joinable()) return false;
        try {
        completion=std::make_shared<Completion>();
        thread=std::jthread([func=std::move(func),done=completion](std::stop_token stop) {
            in_worker=true;
            HANDLE native=nullptr;
            if(!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),
                                &native,SYNCHRONIZE,FALSE,0)) native=nullptr;
            done->native.store(native,std::memory_order_release);
#else
        finished = std::make_shared<std::atomic<bool>>(false);
        thread = std::jthread([func = std::move(func), done = finished](std::stop_token stop) {
#endif
#ifdef GOW3_EMBEDDED_HOST
            if(!native || !runtime_thread_attach_host_checked("spartanport:hle")) {
                done->startup.store(-1,std::memory_order_release);
                in_worker=false;
                done->finished.store(true,std::memory_order_release);
                return;
            }
            done->startup.store(1,std::memory_order_release);
            try { func(stop); }
            catch (...) {
                std::fprintf(stderr,"HLE thread: worker failed\\n");
                runtime_request_guest_stop();
            }
#else
            runtime_thread_attach_host("spartanport:hle");
            func(stop);
#endif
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
#ifdef GOW3_EMBEDDED_HOST
            in_worker=false;
            done->finished.store(true,std::memory_order_release);
#else
            done->store(true,std::memory_order_release);
#endif
        });
#ifdef GOW3_EMBEDDED_HOST
        } catch (...) { return false; }
        while(!completion->startup.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if(completion->startup.load(std::memory_order_acquire)<0) {
            Join(); return false;
        }
#endif
        return true;
    }
    // A thread may stop its own Thread object (AvPlayer does); it detaches instead of joining.
    // spartanport: these are called from guest code, which a C++ exception cannot unwind: a failed
    // join is logged and the thread detached instead.
    void Join() {
        if (!thread.joinable()) return;
#ifdef GOW3_EMBEDDED_HOST
        // Never detach a running worker. All AvPlayer worker-side self joins
        // are removed; the external owner is responsible for reaping.
        if(thread.get_id()==std::this_thread::get_id()) return;
        for (;;) {
            try { thread.join(); return; }
            catch (const std::system_error& error) {
                std::fprintf(stderr,"HLE thread: join failed (%s); retaining ownership\n",error.what());
                // A published completion flag alone is not native thread exit.
                // Fall back only after the duplicated OS thread handle signals.
                HANDLE native=completion ? completion->native.load(std::memory_order_acquire) : nullptr;
                if(native && WaitForSingleObject(native,20)==WAIT_OBJECT_0) {
                    try { thread.detach(); return; }
                    catch(const std::system_error&) {}
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
#else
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
#endif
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
#ifdef GOW3_EMBEDDED_HOST
    struct Completion {
        std::atomic<bool> finished{false};
        std::atomic<int> startup{0};
        std::atomic<HANDLE> native{nullptr};
        ~Completion() {
            if(HANDLE h=native.load(std::memory_order_acquire)) CloseHandle(h);
        }
    };
    inline static thread_local bool in_worker=false;
    std::shared_ptr<Completion> completion;
#else
    std::shared_ptr<std::atomic<bool>> finished;
#endif
};
} // namespace Libraries::Kernel
