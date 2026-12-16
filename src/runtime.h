#ifndef SPARTAN_RUNTIME_H
#define SPARTAN_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in spartanport_longjmp
 * (gpu/shim/spartanport_toggles.h uses the same buffer type). */
typedef spartanport_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) spartanport_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* Restarts the game (in-game settings menu, render resolution change). */
void runtime_restart(void);
#define ABI __attribute__((sysv_abi))
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
int runtime_start_checked(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
/* Called at the end of runtime_report (the loader adds its own counters). */
void runtime_set_report_hook(void (*hook)(void));
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
/* Host lifecycle: stop/join the diagnostic worker after GPU hook producers
 * quiesce; reset only before a new fully released runtime session. */
int runtime_memory_stop_toggle_watcher(void);
int runtime_memory_reset_toggle_watcher(void);
#ifdef GOW3_UWP
int runtime_memory_handle_commit_fault(uintptr_t address,int access);
/* 1 repaired, 0 not a pager fault, -1 required page failed with tracked ownership. */
int runtime_memory_handle_commit_fault_at(uintptr_t address,int access,int guest_code);
int runtime_memory_pager_fault_unsafe(void);
void runtime_memory_start_paging(void);
/* Zero on successful pager join. Does not release swap/mappings. */
int runtime_memory_stop_paging(void);
/* Coordinator only after every guest, renderer and callback producer stops.
 * Returns 1 on success. Failure in guest-window release is terminal for
 * this runtime instance. Does not release loader image or TLS. */
int runtime_memory_clear_gpu_hooks_quiescent(void);
int runtime_memory_release_guest_windows_quiescent(void);
#ifdef GOW3_EMBEDDED_HOST
/* Reset only the successfully released guest windows/pager subsystem. */
int runtime_memory_reset_guest_windows_quiescent(void);
/* Release a loader reservation, including tracked low-address allocations. */
int runtime_memory_release_loader_map(void *address);
/* After loader release, while admission remains closed. */
int runtime_memory_reset_low_cursor_quiescent(void);
#endif
uint64_t runtime_memory_page_out(uint64_t bytes);
int runtime_memory_selftest(void);
#endif
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
int runtime_set_module_tls_checked(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
#ifdef GOW3_UWP
typedef struct {
    int admission_closed;
    size_t pending_creates, native_exited, native_not_exited, unknown_native_exit, host_records, host_attached;
} RuntimeThreadDrainStatus;
void runtime_thread_close_guest_admission(void);
#ifdef GOW3_EMBEDDED_HOST
/* Cooperative stop, not thread termination. Cleanup/unlock remain legal. */
int runtime_request_guest_stop(void);
/* Atomic flag only: usable from an exception handler. */
void runtime_guest_stop_publish(void);
void runtime_guest_fault_publish(int status);
int runtime_memory_fault_boundary_safe(void);
int runtime_guest_stop_requested(void);
/* A guest import met a state the runtime does not implement. The embedded
 * game ends with this status; the host application keeps running. */
#define RUNTIME_GUEST_FATAL(status) runtime_guest_process_exit(status)
/* Only direct guest leaf imports, after all native wait/lock scopes end.
 * Returns if stop is not terminal or this thread has no proven boundary. */
void runtime_guest_stop_poll_safe(void);
const int *runtime_guest_stop_flag(void);
/* Explicit nonreturning guest exit only. Never called by the host's asynchronous stop request. */
__attribute__((noreturn)) void runtime_guest_process_exit(int status);
/* Dedicated loader-owned native entry boundary. Returns only when not armed on this thread. */
void gow3_probe_exit_main(int status);
/* Explicit exit of a guest-created thread; returns only outside its armed entry boundary. */
void runtime_thread_exit_guest_current(void *value);
/* First explicit guest process exit status, recorded until successful rearm. */
int runtime_guest_exit_status(int *status);
void runtime_guest_stop_clear_quiescent(void);
/* Reset the guest process epoch on its exclusive boot worker, before native calls. */
int runtime_kernel_begin_session(void);
int runtime_thread_all_drained(void);
/* Only after complete release; no external callbacks or new starts. */
int runtime_thread_reset_quiescent(void);
/* Reset retains closed admission. The coordinator opens it as the last
 * registry operation, then clears the shared stop flag. */
int runtime_thread_reopen_quiescent(void);
int gow3_probe_reset_loader_quiescent(void);
/* Caller must prove every runtime/HLE caller quiescent first. */
int runtime_mutex_release_quiescent(void);
int runtime_mutex_has_held_current(void);
int runtime_rwlock_has_held_current(void);
int runtime_mutex_release_held_current(void);
int runtime_rwlock_release_held_current(void);
int runtime_rwlock_release_quiescent(void);
/* Session HLE cleanup only after producers and guest calls have drained. */
int runtime_ajm_shutdown_quiescent(void);
int runtime_pad_shutdown_quiescent(void);
void runtime_services_clear_quiescent(void);
void runtime_content_clear_quiescent(void);
#endif
void runtime_thread_drain_status(RuntimeThreadDrainStatus *out);
/* Terminal operation on tracking handles, not a full session reset. */
int runtime_thread_release_exit_tracking(void);
/* On the owning callback thread, after its last guest call. No destructors. */
int runtime_thread_detach_host_current(void);
int runtime_thread_try_tcb_offset(uint32_t *offset);
int runtime_thread_attach_main_checked(void);
/* After all guest/HLE/diagnostic users are quiescent, closes native handles,
 * joins unreaped joinable threads, frees TCBs/attrs and releases the TLS slot.
 * Do not call release_exit_tracking first. Terminal until full reset exists. */
int runtime_thread_reap_quiescent(void);
void runtime_thread_release_module_tls_current(void);
void runtime_thread_clear_key_values_current(void);
/* Coordinator only after all guest, HLE, renderer and diagnostic users stop. */
void runtime_clear_guest_bindings_quiescent(void);
void runtime_kernel_clear_guest_callbacks_quiescent(void);
/* Terminal loader image/VEH/allocation release; includes thread reaping.
 * Not a stop request or proof that external callbacks are quiescent. */
int gow3_probe_release_loader_quiescent(void);
/* Only after all audio callers and callback producers have quiesced. */
int runtime_audio_shutdown_quiescent(void);
/* File users must be quiescent. Close and flush guest descriptors first,
 * then clear save mounts. Zero means teardown is not clean. */
int runtime_file_shutdown_quiescent(void);
int runtime_savedata_shutdown_quiescent(void);
#endif
/* A failure of the runtime itself. Embedded, the host outlives nothing it
 * cannot vouch for but must not just vanish: see runtime_terminal.h. */
#ifdef GOW3_EMBEDDED_HOST
#include "runtime_terminal.h"
#define RUNTIME_HOST_FATAL(status) runtime_host_terminal(status)
#else
#define RUNTIME_HOST_FATAL(status) exit(status)
#endif
#ifndef RUNTIME_GUEST_FATAL
#define RUNTIME_GUEST_FATAL(status) exit(status)
#endif
/* Counts a guest sched_yield (zero_sleep 0) or a zero-length sleep (1) for the report (#209). */
void runtime_thread_count_yield(int zero_sleep);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
uintptr_t runtime_sema_resolve(const char *name);
void runtime_sema_report(void);
#ifdef GOW3_UWP
/* Cancel pending/new waits using guest ECANCELED; does not stop threads. */
int runtime_sema_request_stop(void);
/* Only after all guest/HLE users have exited; reset after full teardown. */
int runtime_sema_release_quiescent(void);
int runtime_sema_reset_quiescent(void);
#endif
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
uintptr_t runtime_services_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
int runtime_file_mount_access(const char *guest,const char *host,int read_only);
#ifdef GOW3_EMBEDDED_HOST
int runtime_file_mount_save(const char *guest,const char *host,int read_only,int created);
int runtime_file_mark_save_dirty(const char *guest);
int runtime_file_unmount_save(const char *guest,int (*publish)(void *),void *context);
#endif
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
/* AjmDecMp3ParseFrame (guest layout). */
typedef struct {
    uint64_t frame_size;
    uint32_t num_channels, samples_per_channel, bitrate, sample_rate, encoder_delay, num_frames, total_samples, ofl_type;
} Mp3Frame;
typedef struct Mp3Decoder Mp3Decoder;
int runtime_mp3_parse(const unsigned char *data, uint32_t size, int parse_ofl, int layer3_only, Mp3Frame *frame);
Mp3Decoder *runtime_mp3_open(void);
void runtime_mp3_close(Mp3Decoder *decoder);
void runtime_mp3_reset(Mp3Decoder *decoder);
int runtime_mp3_decode(Mp3Decoder *decoder, const unsigned char *data, int size, float *pcm, int max_samples, int *channels);
uintptr_t runtime_videodec_resolve(const char *name);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
/* probe --gamepad: prints one "Gamepad:" line for the first pad found (returns 1) or none (0). */
int runtime_pad_describe(void);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
/* OrbisSaveDataParam (1328 bytes) of a save directory of the current title. */
#define RUNTIME_SAVE_PARAM_SIZE 1328
int runtime_savedata_param(int32_t user, const char *dir, void *param);
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size);
void runtime_thread_attach_host(const char *name);
/* Waits of guest threads (runtime_thread.c), listed by runtime_wait_report. */
void *runtime_thread_self(void);
void runtime_wait_begin(const char *kind,const char *object,const void *address,const void *holder,uintptr_t caller);
void runtime_wait_end(void);
void runtime_wait_report(void);
void runtime_sample_threads(void); /* probe.c, UWP: stacks of the GPU threads for the report */
#endif
