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
#ifdef GOW3_EMBEDDED_HOST
/* The original game's callbacks can skip Win32 stack probes. A native
 * worker gets a fully committed stack and its owner keeps the OS handle
 * until actual thread exit, including CRT/TLS cleanup. */
class Thread {
    struct Completion {
        std::atomic<bool> finished{false};
        std::atomic<int> startup{0};
        std::atomic<bool> admitted{false};
        std::stop_source stop;
    };
    struct Context {
        std::shared_ptr<Completion> done;
        std::function<void(std::stop_token)> func;
    };
    static DWORD WINAPI Entry(void* raw) noexcept {
        std::unique_ptr<Context> ctx(static_cast<Context*>(raw));
        auto done=ctx->done;
        in_worker=true;
        if(!runtime_thread_attach_host_checked("spartanport:hle")) {
            done->startup.store(-1,std::memory_order_release);
        } else {
            done->startup.store(1,std::memory_order_release);
            // Creator owns the native handle before any callback starts.
            while(!done->admitted.load(std::memory_order_acquire)) ::Sleep(1);
            try { if(!done->stop.stop_requested()) ctx->func(done->stop.get_token()); }
            catch (...) {
                std::fprintf(stderr,"HLE thread: worker failed\n");
                runtime_request_guest_stop();
            }
            runtime_thread_keys_cleanup();
            if(!runtime_thread_detach_host_current())
                std::fprintf(stderr,"HLE thread: guest TLS detach failed\n");
        }
        // Release captures before publishing completion; no callback can
        // run on this worker after it has detached guest TLS.
        ctx.reset();
        in_worker=false;
        done->finished.store(true,std::memory_order_release);
        return 0;
    }
public:
    Thread()=default;
    Thread(const Thread&)=delete;
    Thread& operator=(const Thread&)=delete;
    ~Thread() { Stop(); }
    static bool InWorker() { return in_worker; }
    bool Running() const { return completion && !completion->finished.load(std::memory_order_acquire); }
    bool Joinable() const { return native!=nullptr; }
    void RequestStop() { if(native && completion) completion->stop.request_stop(); }
    bool Run(std::function<void(std::stop_token)>&& func) {
        if(native) return false;
        Context* ctx=nullptr;
        try {
            completion=std::make_shared<Completion>();
            ctx=new Context{completion,std::move(func)};
        } catch (...) { completion.reset(); return false; }
        // No STACK_SIZE_PARAM_IS_A_RESERVATION: dwStackSize is commit size.
        native=CreateThread(nullptr,8u*1024u*1024u,&Entry,ctx,0,&native_id);
        if(!native) {
            delete ctx;
            completion.reset();
            return false;
        }
        while(!completion->startup.load(std::memory_order_acquire)) {
            if(WaitForSingleObject(native,1)==WAIT_OBJECT_0) { Join(); return false; }
        }
        if(completion->startup.load(std::memory_order_acquire)<0) { Join(); return false; }
        completion->admitted.store(true,std::memory_order_release);
        return true;
    }
    void Join() {
        if(!native) return;
        // Callback-side Stop/Close is rejected at the AV API boundary.
        if(native_id==GetCurrentThreadId()) return;
        // Join is also used at normal EOF, so do not request cancellation
        // here. Stop() and RequestStop() own that separate operation.
        while(WaitForSingleObject(native,50)!=WAIT_OBJECT_0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CloseHandle(native);
        native=nullptr;
        native_id=0;
    }
    void Stop() { if(native) { RequestStop(); Join(); } }
private:
    inline static thread_local bool in_worker=false;
    HANDLE native=nullptr;
    DWORD native_id=0;
    std::shared_ptr<Completion> completion;
};
#else
class Thread {
public:
    Thread() = default;
    ~Thread() { Stop(); }
    bool Run(std::function<void(std::stop_token)>&& func) {
        finished = std::make_shared<std::atomic<bool>>(false);
        thread = std::jthread([func = std::move(func), done = finished](std::stop_token stop) {
            runtime_thread_attach_host("spartanport:hle");
            func(stop);
#ifdef GOW3_UWP
            runtime_thread_keys_cleanup();
            if (!runtime_thread_detach_host_current())
                std::fprintf(stderr,"HLE thread: guest TLS detach failed\n");
#endif
            done->store(true,std::memory_order_release);
        });
        return true;
    }
    void Join() {
        if (!thread.joinable()) return;
        try {
            if (thread.get_id() == std::this_thread::get_id()) thread.detach();
            else thread.join();
        } catch (const std::system_error& error) {
            std::fprintf(stderr, "HLE thread: join failed (%s); waiting for it to finish\n", error.what());
            if (thread.get_id() != std::this_thread::get_id()) {
                for (int waited = 0; finished && !finished->load(std::memory_order_acquire) && waited < 5000; ++waited)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (thread.joinable()) thread.detach();
        }
    }
    bool Joinable() const { return thread.joinable(); }
    void Stop() { if (thread.joinable()) { thread.request_stop(); Join(); } }
private:
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> finished;
};
#endif
} // namespace Libraries::Kernel
