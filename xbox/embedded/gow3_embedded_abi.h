/* God of War III embedded engine ABI, version 1 (DESIGN ONLY: no implementation exists yet).
 *
 * Purpose: let a host application (Jadyx / "Arara") own the UWP CoreWindow and run this engine
 * inside its own process, the way it already runs the embedded Xenia and XBSX2 engines
 * (uaibrain_xenia_embedded.dll: abi / create / boot / set_frame_limit / tick / release).
 *
 * STATUS: header only. It is not referenced by any CMake target and nothing implements it. See
 * docs/embedded-g0-inventory.md for why the engine cannot honour `stop`/second boot today.
 * Build: NOT RUN. Hardware: NOT RUN.
 *
 * Contract rules (same spirit as the Xenia host in jadyxtest/src/jadyx/app/native_xenia.h):
 *  - All calls come from the host's single UI thread, never concurrently.
 *  - The engine never terminates the process, never calls exit/_exit/TerminateProcess and never
 *    shows its own dialogs or launcher in embedded mode. It reports through return values.
 *  - The engine reads no environment variables set by the host; configuration is passed in create().
 *  - Nothing is loaded from writable storage; game files are read from the player's own dump.
 *  - An unsupported capability is refused explicitly, never faked.
 */
#pragma once
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

struct IUnknown;

#define GOW3_EMBEDDED_ABI_VERSION 1u

/* Capability bits returned by gow3_core_capabilities_v1(). A host must check these before it
 * offers the matching feature in its UI. */
#define GOW3_CAP_COOPERATIVE_STOP   (1u << 0) /* release() can succeed after the guest has started */
#define GOW3_CAP_SECOND_BOOT        (1u << 1) /* a fresh create()/boot() works in the same process after release() */
#define GOW3_CAP_PULSE_CHECKPOINT   (1u << 2) /* reserved for docs/xbox_gow3_pulse_roadmap.md gates G1-G5 */

/* tick() return values. */
#define GOW3_STATE_BOOTING 0   /* boot accepted; the guest has not reported running yet */
#define GOW3_STATE_RUNNING 1   /* guest executing and presenting (not a first-frame proof) */
#define GOW3_STATE_EXITED  2   /* the guest ended by itself (e.g. its pause menu); host may release */
/* Any negative value: failed; host should log it and release(). */

/* boot() return values. */
#define GOW3_BOOT_OK            1
#define GOW3_BOOT_BAD_DUMP     -1 /* eboot.bin / param.sfo / libc.prx / libSceFios2.prx missing or wrong title */
#define GOW3_BOOT_NOT_PREPARED -2 /* prepared game files absent and preparation not allowed or failed */
#define GOW3_BOOT_NO_MEMORY    -3
#define GOW3_BOOT_BUSY         -4 /* a guest was already entered in this process and cannot be replaced */
#define GOW3_BOOT_UNSUPPORTED  -5

uint32_t gow3_core_abi_v1(void);          /* must return GOW3_EMBEDDED_ABI_VERSION */
uint32_t gow3_core_capabilities_v1(void); /* GOW3_CAP_* bits */

/* Creates the engine object bound to the host's CoreWindow (a COM pointer, AddRef'd by the engine).
 * `local_root` is an absolute directory inside the host's LocalState owned by this engine
 * (prepared files, user/graphics.cfg, swap file, logs). Returns NULL on failure.
 * Must not start the guest and must not allocate the guest address space yet. */
void *gow3_core_create_v1(struct IUnknown *core_window, uint32_t width, uint32_t height,
                          const wchar_t *local_root);

/* Optional: 30 or 60. Returns 1 when applied, 0 when unsupported. */
int gow3_core_set_frame_limit_v1(void *handle, uint32_t hz);

/* Starts the game from an absolute dump folder (the one holding eboot.bin). Preparation of
 * boot-linked.bin/content.bin/patches from the dump happens here, with progress reported through
 * tick() as GOW3_STATE_BOOTING; it never asks the player anything. Returns GOW3_BOOT_*. */
int gow3_core_boot_v1(void *handle, const wchar_t *dump_path);

/* Pumps the engine once. `focused` is 0 when the host window is deactivated. Physical pixels. */
int gow3_core_tick_v1(void *handle, uint32_t width, uint32_t height, int focused);

/* Asks the guest to stop cooperatively (pause guest threads at HLE safe points, quiesce GPU,
 * audio and I/O). Returns 1 when stopped, 0 when the request is unsupported or not yet complete
 * (call again from the next tick), negative on failure. While GOW3_CAP_COOPERATIVE_STOP is not
 * reported this ALWAYS returns 0 and changes nothing. */
int gow3_core_stop_v1(void *handle);

/* Releases the engine and every host resource it owns (window bridge, swapchain, XAudio2 voices,
 * threads, guest memory). Returns 1 only when the process is provably clean enough for the host
 * to take the CoreWindow back. Returns 0 otherwise; the host MUST then not restore its own
 * presenter and must end the session by closing the app. Before GOW3_CAP_COOPERATIVE_STOP exists,
 * release() returns 0 for any engine whose boot() returned GOW3_BOOT_OK. */
int gow3_core_release_v1(void *handle);

#ifdef __cplusplus
}
#endif
