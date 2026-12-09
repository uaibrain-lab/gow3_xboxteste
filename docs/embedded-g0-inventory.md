# Embedding the engine in the Jadyx host ("Arara"): G0 inventory

Status 2026-12-09. **Static review only. Build NOT RUN. Hardware NOT RUN.**
Branch `claude/gow3-embedded-abi`, based on `xbox-on-upstream-2026-10-20-9749bd5` (`fe8c66e`).
Nothing here changes behaviour: only this note and the ABI design `xbox/embedded/gow3_embedded_abi.h`
(not referenced by CMake).

Host side (jadyxtest, branch `feature/universal-gow3`): the library already discovers GoW III dumps
and has a native graphics pane, but launch is disabled "pending embedded lifecycle".
`docs/xbox/xbox_gow3_pulse_roadmap.md` there calls the missing piece **G0**: native boot, pause,
cooperative stop and return, fresh second boot, with real Series S evidence.

## What the engine is today

A standalone UWP app: `xbox/platform/main.cpp` is a `CoreApplication` host whose `loader()` runs on a
worker thread, sets about 30 `SPARTAN_*` environment variables, prepares the game files from the dump
and then calls `gow3_probe_main` (`src/probe.c`). That call does not return in normal play.
There is no DLL, no exported ABI and no way for another process-level owner to hand it a CoreWindow
except the `gow3_uwp_core_window()` callback that `main.cpp` itself defines.

## Verified blockers (read in `src/probe.c`, `xbox/platform/main.cpp`, `src/runtime.h`)

1. **The guest never returns.** `gow3_probe_main` calls the guest entry on its own thread
   (`((Entry)(image + entry))(&params, guest_exit)`) and ends with `fail("entry unexpectedly
   returned")`, which calls `exit(1)`. There is no normal completion path.
2. **Every exit is a process kill.** `fail()` -> `exit(1)`; `unresolved()` -> `_exit(20)`;
   `menu_quit()` (the pause menu's "Exit to Desktop") -> `TerminateProcess`; `fatal_exception()` ->
   `TerminateProcess(3)`; UWP `runtime_restart()` -> `_exit(21)`; `main.cpp` `exit_now()` ->
   `TerminateProcess`. Its comment records that a normal exit hung for minutes with guest threads
   running. Inside the Jadyx process any of these would kill the host, not just the game.
3. **One-shot global state.** `image`, `modules[16]`, `module_count`, `names`, `import_count`,
   `isa_table`, `gpu_enabled`, `entered_game`, `cpu_missing_sets` and the engine-FPS globals are
   file-level statics that are never reset. The image comes from `allocate()` and is never freed;
   every `install_*` hook leaks a stub page.
4. **Process-wide handlers registered on every call.** `AddVectoredExceptionHandler(1,
   vectored_fault)` and `SetUnhandledExceptionFilter(unhandled_fault)` are installed and never
   removed. A second boot would stack a second copy, and the unhandled filter would take over the
   host's own crash handling.
5. **No teardown pair for the runtime and GPU layers in what I read.** `runtime_start`,
   `spartanportgpu_register_kernel` and `spartanportgpu_init` have no matching stop call in
   `probe.c` or `runtime.h`. `runtime_memory_start_paging()` (called from `main.cpp` for `boot`)
   starts a pager worker with no stop declared.
6. **TEB TLS slot.** `runtime_thread_tcb_offset()` takes one of the 64 TEB TLS slots "before DLLs
   take them"; guest TCB loads are patched to that displacement. Whether a second boot may reuse
   it is not established.
7. **Configuration is environment-driven.** Renderer and runtime read `SPARTAN_*` variables
   (`SPARTAN_DMEM_MB`, `SPARTAN_CONFIG`, `SPARTAN_PAD_FILE`, `SPARTAN_UWP_SWAP_FILE`, ...). Process
   environment shared with the host is not an acceptable ABI.
8. **Host callbacks live in `main.cpp`.** `gow3_uwp_core_window`, `gow3_uwp_app_memory_usage/limit`,
   `gow3_uwp_pager_thread_init`, the `gow3_uwp_*game_folder*` UI helpers and `gow3_uwp_dialog_key`
   are defined next to `wWinMain`. The embedded build needs them without that file. `prepare_game`,
   `ask`, `stop` and `close_app` are `static` there, use system dialogs and `close_app()` ends the
   process.
9. **Own launcher UI.** `SPARTAN_UWP_LAUNCHER=1` shows the engine's launcher (start / precompile
   shaders) before the game. In embedded mode Jadyx owns the library; the engine launcher and its
   shader precompile must be bypassable or driven through the ABI.

## Not read yet (do not assume)

`gpu/` (`spartanportgpu_*`, `vk_presenter.cpp`, Dozen presenter), `xbox/graphics/present_bridge.cpp`,
`runtime_thread.c`, `runtime_memory.c`/`guest_memory.inc`/`guest_swap.inc`, `runtime_pad.c`,
`runtime_audio.c`. Cooperative stop depends on how guest threads block (mutex/cond/sema/sleep
in `runtime_*.c`) and on whether the GPU and audio layers can shut down. These need to be read
before any stop design is trusted.

## Two ways forward

**A. Full in-process lifecycle** (what G0 asks for). Needs: a stop flag honoured at every blocking
HLE call, parked guest threads, GPU idle and device destruction, audio voice release, pager stop,
image and stub release, handler removal, TLS slot reuse, and a boot path with no globals left
behind. Large: touches most of `src/runtime_*.c` and the GPU layer, and only a build plus Series S
run can validate it.

**B. One-way embed first.** Boot inside the host with the shared CoreWindow, but `release()` returns
0 (as the ABI header specifies until `GOW3_CAP_COOPERATIVE_STOP` exists) and the host ends the
session by closing the app; the player relaunches Jadyx. Needs far less, still needs items 2, 7, 8
and 9 solved. Whether the app can restart itself on Xbox Dev Mode (e.g.
`CoreApplication.RequestRestartAsync`) is **not verified** and must be tested before B is promised
as "return to library".

## Suggested slices (each with evidence required)

| Slice | Deliverable | Evidence |
|---|---|---|
| E0 | Static library target next to `gow3_uwp`; `main.cpp` split so `gow3_uwp_*` callbacks and prepare logic are reusable without `wWinMain` | Both targets build on a Windows runner; desktop UWP boot unchanged |
| E1 | No process-kill in embedded mode: `fail`/`unresolved`/`menu_quit`/fatal path return an error to `tick()` | Injected failures return GOW3_STATE_EXITED or negative; host survives |
| E2 | Config passed through `create()`, not environment | Two settings combinations verified from logs |
| E3 | ABI v1 implemented with `release()==0` after boot (option B) | Boots from the Jadyx library on Series S, plays, closing the app is clean |
| E4 | Cooperative stop and second boot (option A) | Repeated return/launch cycles without app restart or memory growth (roadmap G0) |

Host counterpart (`native_gow3.h` modelled on `native_xenia.h`) belongs in jadyxtest after E3.
