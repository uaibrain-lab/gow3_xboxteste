#ifndef GOW3_GUEST_BOUNDARY_H
#define GOW3_GUEST_BOUNDARY_H
/* Host-owned, typed callback boundaries. Never hold C++ RAII objects in
 * the frame containing the recovery point; the caller owns them and gets
 * an ordinary failure return. This is not an asynchronous thread cancel. */
#ifdef GOW3_EMBEDDED_HOST
#ifdef __cplusplus
extern "C" {
#endif
typedef struct Gow3GuestBoundary {
    unsigned long long jump[32];
    struct Gow3GuestBoundary *previous;
    int armed;
} Gow3GuestBoundary;
__attribute__((returns_twice)) int spartanport_setjmp(unsigned long long buffer[32]);
int runtime_guest_callback_push(Gow3GuestBoundary *boundary);
int runtime_guest_callback_arm(Gow3GuestBoundary *boundary);
void runtime_guest_callback_pop(Gow3GuestBoundary *boundary);
unsigned long long *runtime_guest_callback_target(void);
int runtime_guest_callback_active(void);
/* Explicit process/thread exit from a nested callback. Returns only if none. */
void runtime_guest_callback_exit(void);
int runtime_guest_stop_requested(void);
int runtime_guest_call_void0(void (__attribute__((sysv_abi)) *fn)(void));
int runtime_guest_call_void1(void (__attribute__((sysv_abi)) *fn)(void *),void *arg);
#ifdef __cplusplus
}
#include <type_traits>
namespace Gow3Guest {
template<class Result,class Fn,class... Args>
__attribute__((noinline)) bool Call(Result& result,Fn fn,Args... args) {
    static_assert(std::is_trivially_copyable_v<Result> &&
                  std::is_trivially_copyable_v<Fn> &&
                  (std::is_trivially_copyable_v<Args> && ...));
    if(!fn || runtime_guest_stop_requested()) return false;
    Gow3GuestBoundary boundary;
    if(!runtime_guest_callback_push(&boundary)) return false;
    if(spartanport_setjmp(boundary.jump)) {
        runtime_guest_callback_pop(&boundary);
        return false;
    }
    if(!runtime_guest_callback_arm(&boundary)) {
        runtime_guest_callback_pop(&boundary);
        return false;
    }
    result=fn(args...);
    runtime_guest_callback_pop(&boundary);
    return true;
}
template<class Fn,class... Args>
__attribute__((noinline)) bool CallVoid(Fn fn,Args... args) {
    static_assert(std::is_trivially_copyable_v<Fn> &&
                  (std::is_trivially_copyable_v<Args> && ...));
    if(!fn || runtime_guest_stop_requested()) return false;
    Gow3GuestBoundary boundary;
    if(!runtime_guest_callback_push(&boundary)) return false;
    if(spartanport_setjmp(boundary.jump)) {
        runtime_guest_callback_pop(&boundary);
        return false;
    }
    if(!runtime_guest_callback_arm(&boundary)) {
        runtime_guest_callback_pop(&boundary);
        return false;
    }
    fn(args...);
    runtime_guest_callback_pop(&boundary);
    return true;
}
}
#endif
#endif
#endif
