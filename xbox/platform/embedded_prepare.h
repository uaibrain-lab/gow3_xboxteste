#pragma once
#include <stdint.h>
// Internal C ABI for an embedded host. The caller supplies UTF-8 native paths,
// initializes COM/WinRT MTA, and serializes preparation against guest execution.
// engine_root is the isolated LocalState/gow3 directory (its parent exists).
// Reuses the original Patches/CUSA01623.xml and produces Prepared/* and user/.
// Success means preparation only, not a running game or a validated renderer.
#ifdef __cplusplus
extern "C" {
#endif
/* ABI is versioned independently of the standalone program. The DLL is
 * retained for the host process lifetime; never unload live engine code. */
unsigned gow3_uwp_embedded_abi_version(void);
/* Optional local trophy bridge. Exclusive coordinator, quiescent before boot.
 * Four u32 words each: bit id%32 in word id/32. Required excludes platinum
 * and DLC unless the verified set explicitly requires it. platinum=-1 disables
 * automatic platinum. Callback receives ordinary ID and optional platinum ID
 * (-1 otherwise); 1 means accepted as a batch. Context survives until release.
 * Callback must not reenter the engine. No PSN communication. */
typedef int (*Gow3TrophySink)(void *context,int32_t id,int32_t platinum);
int gow3_uwp_bind_trophies_v1(const uint32_t *valid,const uint32_t *earned,
    const uint32_t *required,int32_t platinum,Gow3TrophySink sink,void *context);
/* Optional: the host hears of a failure the process cannot play on from. The
 * sink runs once on the failing thread and must only signal; that thread then
 * stays stopped and the host restarts the process. See runtime_terminal.h. */
typedef void (*Gow3TerminalSink)(void *context,int status);
int gow3_uwp_bind_terminal_v1(Gow3TerminalSink sink,void *context);
/* Optional: called on a renderer thread just before it creates its swapchain on
 * the bound window. The host may draw there until then and must have let the
 * window go when the sink returns. It is called once per swapchain. */
typedef void (*Gow3HandoffSink)(void *context);
void gow3_uwp_bind_window_handoff_v1(Gow3HandoffSink sink,void *context);
/* UI thread: toggle confirmation; poll 0 closed, 1 open, 2 confirmed. */
int gow3_uwp_toggle_host_exit_menu(void);
int gow3_uwp_host_exit_menu_state(void);
enum Gow3PrepareStatus {
    GOW3_PREPARE_OK = 0,
    GOW3_PREPARE_INVALID_ARGUMENT = 1,
    GOW3_PREPARE_STORAGE_ERROR = 2,
    GOW3_PREPARE_FAILED = 3,
    GOW3_PREPARE_RENDERER_UNAVAILABLE = 4
};
int gow3_uwp_prepare_selected_dump(const char *dump,const char *engine_root);
// Host window ownership stays with Arara. Pass IUnknown* on its UI thread,
// after its own swapchain is relinquished and before starting the renderer.
int gow3_uwp_bind_host_window(void *unknown);
// Caller must prove all guest, renderer and callback users are quiescent.
int gow3_uwp_unbind_host_window_quiescent(void);
// Validated boot arguments from the same builder as the standalone loader.
// No environment changes or execution. Caller serializes against preparation
// and owns the plan until all arguments are consumed by the future coordinator.
typedef struct Gow3BootPlan Gow3BootPlan;
int gow3_uwp_prepare_boot_plan(const char *dump,const char *engine_root,
    const char *resolution,Gow3BootPlan **out);
unsigned gow3_uwp_boot_plan_argc(const Gow3BootPlan *plan);
const char *gow3_uwp_boot_plan_argument(const Gow3BootPlan *plan,unsigned index);
const char *gow3_uwp_boot_plan_direct_memory(const Gow3BootPlan *plan);
void gow3_uwp_destroy_boot_plan(Gow3BootPlan *plan);
/* Optional ABI v1 extension: performance readout of this session. */
int gow3_uwp_boot_plan_set_hud_defaults(Gow3BootPlan *plan,int shown,unsigned items);
/* Optional ABI v1 extension, before the plan runs. language: "pt", "es" or
 * "en", for the texts the engine shows. log: UTF-8 path of this session's log
 * (the engine's standard output; the one before is kept beside it), or NULL. */
int gow3_uwp_boot_plan_set_session_v1(Gow3BootPlan *plan,const char *language,const char *log);
// Apply original loader environment for one exclusive motor session.
// Does not start the guest, pager or renderer. Must precede those components.
// Host must serialize access to SPARTAN_* process variables; restore only
// after all engine workers and callbacks have stopped (or before any started).
// On failure retry restore before allowing another engine session.
int gow3_uwp_apply_boot_environment(const Gow3BootPlan *plan);
int gow3_uwp_restore_boot_environment_quiescent(void);
/* Real loader worker. Run only on dedicated MTA with bound host window;
 * return means worker returned, not that guest threads or GPU are released.
 * Do not dispatch from the library before complete teardown/reset is available. */
int gow3_uwp_run_prepared_plan(Gow3BootPlan *plan,int *loader_status);
/* Requests a terminal stop and moves guest threads out of guest code. Call it
 * repeatedly, off the UI thread, until it returns 1 (every thread has left the
 * game) or the loader worker has returned. 0 also means an unfinished save
 * still defers the exit; then nothing was published and play continues. */
int gow3_uwp_request_guest_stop(void);
/* The release coordinator reports the first unfinished real resource stage.
 * Requires main worker joined, no external HLE/host callbacks or diagnostic
 * submissions, and every external copy producer flushed. Run off UI thread.
 * Success means all release stages completed; rearm is separate. Host dispatch
 * must remain disabled until the full execution/stop contract is validated. */
enum Gow3ReleaseStage {
    GOW3_RELEASE_GUEST_DRAIN=0,
    GOW3_RELEASE_WINDOW_PUMP,
    GOW3_RELEASE_GRAPHICS_WORKERS,
    GOW3_RELEASE_KERNEL_SERVICE,
    GOW3_RELEASE_SURFACE,
    GOW3_RELEASE_DIAGNOSTICS,
    GOW3_RELEASE_PAGER,
    GOW3_RELEASE_RENDERER,
    GOW3_RELEASE_EVENT_QUEUES,
    GOW3_RELEASE_AUDIO,
    GOW3_RELEASE_HLE_STATE,
    GOW3_RELEASE_FILES,
    GOW3_RELEASE_SAVEDATA,
    GOW3_RELEASE_SYNC,
    GOW3_RELEASE_LOADER,
    GOW3_RELEASE_GUEST_MEMORY,
    GOW3_RELEASE_WINDOW,
    GOW3_RELEASE_ENVIRONMENT,
    GOW3_RELEASE_COMPLETE
};
int gow3_uwp_release_session_quiescent(unsigned *pending_stage);
/* Exclusive coordinator only after successful release. No external calls,
 * new window binding or boot preparation during a partially completed rearm.
 * Success resets the implemented subsystems; it is not hardware validation. */
enum Gow3RearmStage {
    GOW3_REARM_LOADER=0,
    GOW3_REARM_MEMORY,
    GOW3_REARM_DIAGNOSTICS,
    GOW3_REARM_THREADS,
    GOW3_REARM_SEMAPHORES,
    GOW3_REARM_ADMISSION,
    GOW3_REARM_COMPLETE
};
int gow3_uwp_rearm_session_quiescent(unsigned *pending_stage);
#ifdef __cplusplus
}
#endif
