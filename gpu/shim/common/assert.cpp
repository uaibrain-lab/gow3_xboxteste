// spartanport: GPU-side assertion failures stop the port with exit code 23.
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include "common/assert.h"
#include "common/logging/log.h"
#ifdef GOW3_UWP
#include <windows.h>
#endif
#ifdef GOW3_EMBEDDED_HOST
extern "C" __attribute__((noreturn)) void runtime_host_terminal(int status);
#endif

void assert_fail_impl() {
    std::fflush(stdout);
    std::fputs("STOP: GPU library assertion failed (see GPU log above)\n", stderr);
#ifdef GOW3_EMBEDDED_HOST
    runtime_host_terminal(23); // The host starts the app again in its library, instead of it vanishing.
#endif
#ifdef GOW3_UWP
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(),23);
#endif
    std::_Exit(23);
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    throw std::runtime_error("Unreachable code");
}

void assert_fail_debug_msg(const char* msg) {
    LOG_CRITICAL(Debug, "Assertion Failed!\n{}", msg);
    assert_fail_impl();
}
