#!/bin/bash
# Cross-compiles the embedded-host module tests with clang + MinGW-w64 and runs
# them under Wine. The same sources run natively in .github/workflows/g0-dll-link.yml.
# Needs: clang, mingw-w64, wine64. Usage: tests/run_embedded_win.sh [output dir]
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(realpath -m "${1:-build/embedded-win-tests}"); mkdir -p "$out"
cc=(clang --target=x86_64-w64-mingw32 -std=gnu11 -O2 -Wall -Wno-unused-function -Wno-macro-redefined -static
    -DGOW3_EMBEDDED_HOST -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A00000C -Isrc)
full=(-DGOW3_UWP -D_MODE_T_ -Itests/win_compat -Ixbox/platform -Ixbox/platform/compat)
run() { # a minimal environment: Wine aborts on some inherited variables
    echo "== $1"; (cd "$out" && env -i HOME="$HOME" PATH=/usr/bin:/bin WINEDEBUG=-all timeout 300 wine "./$1.exe" | tr -d '\r')
}
"${cc[@]}" -DGOW3_STOP_STANDALONE_TEST -DTHREADS="${THREADS:-16}" -DSESSIONS="${SESSIONS:-20}" -Itests \
    src/runtime_stop.c src/compat_win.c tests/test_stop_evict_win.c -o "$out/stop-evict.exe"
run stop-evict
"${cc[@]}" "${full[@]}" tests/test_save_transactions_win.c src/runtime_file.c src/runtime_stop.c src/compat_win.c \
    xbox/platform/runtime_compat.c -o "$out/save-transactions.exe" -lbcrypt -lpthread
run save-transactions
"${cc[@]}" "${full[@]}" -masm=att -I. -Itests -Wno-deprecated-non-prototype -Wl,--disable-high-entropy-va -DSESSIONS="${SESSIONS:-20}" \
    tests/test_session_cycle_win.c src/runtime.c src/runtime_thread.c src/runtime_mutex.c src/runtime_rwlock.c src/runtime_sema.c \
    src/runtime_kernel.c src/runtime_stop.c src/runtime_terminal.c src/compat_win.c xbox/platform/runtime_compat.c -o "$out/session-cycle.exe" -lbcrypt -lpthread
run session-cycle
"${cc[@]}" "${full[@]}" -masm=att -I. -Itests -Wno-deprecated-non-prototype -Wl,--disable-high-entropy-va -DGOW3_TERMINAL_WAIT_MS=1500 \
    tests/test_terminal_win.c src/runtime.c src/runtime_thread.c src/runtime_mutex.c src/runtime_rwlock.c src/runtime_sema.c \
    src/runtime_kernel.c src/runtime_stop.c src/runtime_terminal.c src/compat_win.c xbox/platform/runtime_compat.c -o "$out/terminal.exe" -lbcrypt -lpthread
run terminal
"${cc[@]}" "${full[@]}" -DGOW3_SEMA_TEST_CLOSE_EVENT tests/test_sema_embedded_win.c src/runtime_sema.c src/compat_win.c \
    xbox/platform/runtime_compat.c -o "$out/sema.exe" -lbcrypt -lpthread
run sema
"${cc[@]}" "${full[@]}" -masm=att -I. -Itests -Wno-deprecated-non-prototype -Wl,--disable-high-entropy-va -DROUNDS="${ROUNDS:-5}" \
    -fno-stack-protector -fno-jump-tables tests/test_loader_boot_win.c \
    src/{runtime,runtime_thread,runtime_mutex,runtime_rwlock,runtime_sema,runtime_kernel,runtime_stop,runtime_terminal,runtime_memory,runtime_file}.c \
    src/{runtime_savedata,runtime_content,runtime_services,runtime_rtc,runtime_time,compat_win,cpu_check,isa_emulate,isa_rewrite,probe}.c \
    xbox/platform/runtime_compat.c -o "$out/loader-boot.exe" -lbcrypt -lpthread -lws2_32 -lpsapi
run loader-boot
"${cc[@]}" "${full[@]}" -I. tests/test_trophy_bridge.c src/compat_win.c xbox/platform/runtime_compat.c \
    -o "$out/trophy-bridge.exe" -lbcrypt -lpthread -lws2_32
run trophy-bridge
