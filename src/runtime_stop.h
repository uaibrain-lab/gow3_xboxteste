#ifndef GOW3_RUNTIME_STOP_H
#define GOW3_RUNTIME_STOP_H
#include <stddef.h>
#ifdef GOW3_EMBEDDED_HOST
#ifdef __cplusplus
extern "C" {
#endif
int runtime_stop_begin_mutation(void);
void runtime_stop_end_mutation(void);
int runtime_stop_register_exec(void *base,size_t size);
void runtime_stop_publish_code(void);
int runtime_stop_note_dynamic_exec(void);
int runtime_stop_exec_revoked(void);
/* Coordinator only; freeze the VMA/pager while publishing executable ranges. */
void runtime_memory_stop_lock(void);
void runtime_memory_stop_unlock(void);
int runtime_memory_collect_exec_locked(int (*append)(void*,size_t));
int runtime_stop_request_terminal(void);
int runtime_stop_handle_execute_fault(void *exception_info);
/* Caller proves native instruction provenance; validates and redirects only. */
int runtime_stop_prepare_boundary_redirect(void *exception_info);
int runtime_stop_reset_quiescent(void);
unsigned long long *gow3_probe_main_boundary(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
