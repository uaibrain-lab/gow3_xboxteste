#ifndef GOW3_RUNTIME_STOP_H
#define GOW3_RUNTIME_STOP_H
#include <stddef.h>
#include <stdint.h>
#ifdef GOW3_EMBEDDED_HOST
#include "guest_boundary.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Save admission. A lease spans one host mutation, or a dirty save mount
 * from its first write until the guest's unmount commits or discards it. */
int runtime_stop_begin_mutation(void);
void runtime_stop_end_mutation(void);

/* Executable memory that holds guest code (image segments, import traps, ISA
 * and hook stubs). Every other address is host code. */
int runtime_stop_register_exec(void *base,size_t size);

/* Writes the guest's entry to one host import: jump to target, unless the stop
 * flag is set. Then the thread leaves through runtime_guest_stop_poll_safe
 * before any host frame exists; if it may not, the import runs as usual.
 * Without it a loop around a short import is nearly always seen in host code. */
void runtime_guest_stop_poll_safe(void);
enum { RUNTIME_STOP_GATE_SIZE=64 };
void runtime_stop_write_import_gate(unsigned char gate[RUNTIME_STOP_GATE_SIZE],const void *target,const int *stop_flag);

/* One record per native thread that can run guest code. Each field is written
 * by the owning thread only, except the last line. The coordinator reads them while it is
 * paused inside guest code, where they cannot change. */
typedef struct RuntimeStopThread {
    void *native;                        /* owned handle, closed by leave */
    uintptr_t stack_low,stack_high;
    Gow3GuestBoundary *volatile callback; /* innermost host->guest callback */
    unsigned long long *volatile entry;   /* armed native entry, or NULL */
    struct RuntimeStopThread *next;
    int registered;
    int priority,priority_known,head_start; /* set by the coordinator; the owner takes head_start back */
} RuntimeStopThread;
/* Both on the owning thread. Leave only outside every guest frame. */
int runtime_stop_thread_enter(RuntimeStopThread *record);
void runtime_stop_thread_leave(void);
/* Arms (or clears with NULL) the calling thread's native entry boundary. */
void runtime_stop_set_entry(unsigned long long *jump);
void runtime_stop_set_callback(Gow3GuestBoundary *boundary);

/* Terminal stop. Idempotent; the caller repeats it until it returns 1:
 * 0 = deferred by an unfinished save (nothing was published), or published
 * and some thread has not left guest execution yet
 * (runtime_guest_stop_requested() tells the two apart). */
int runtime_stop_request_terminal(void);
/* The player chose to leave an unfinished save behind. The last committed
 * generation stays authoritative; the private stage is never published. */
int runtime_stop_request_discard(void);
/* Makes every thread that is executing guest code return through its own
 * nearest boundary. 1 when no thread is inside a guest entry or callback. */
int runtime_stop_evict_guest(unsigned budget_ms);
/* Synchronous guest fault: redirects the faulting thread (exception handler). */
int runtime_stop_prepare_boundary_redirect(void *exception_info);
int runtime_stop_reset_quiescent(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
