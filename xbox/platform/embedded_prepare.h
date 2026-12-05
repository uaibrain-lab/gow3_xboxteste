#pragma once
// Internal C ABI for an embedded host. The caller supplies UTF-8 native paths,
// initializes COM/WinRT MTA, and serializes preparation against guest execution.
// engine_root is the isolated LocalState/gow3 directory (its parent exists).
// Reuses the original Patches/CUSA01623.xml and produces Prepared/* and user/.
// Success means preparation only, not a running game or a validated renderer.
#ifdef __cplusplus
extern "C" {
#endif
enum Gow3PrepareStatus {
    GOW3_PREPARE_OK = 0,
    GOW3_PREPARE_INVALID_ARGUMENT = 1,
    GOW3_PREPARE_STORAGE_ERROR = 2,
    GOW3_PREPARE_FAILED = 3
};
int gow3_uwp_prepare_selected_dump(const char *dump,const char *engine_root);
#ifdef __cplusplus
}
#endif
