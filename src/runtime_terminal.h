#ifndef GOW3_RUNTIME_TERMINAL_H
#define GOW3_RUNTIME_TERMINAL_H
/* A failure after which this process must not go on playing: a corrupted guest
 * stack, host memory that could not be restored, a broken invariant. Nothing
 * can prove which locks, frames or pages are still sound, so nothing is
 * unwound, released or resumed, and no thread is terminated. The thread that
 * found it tells the host and stays where it is; the host, on a thread of its
 * own, starts the whole process again. */
#ifdef GOW3_EMBEDDED_HOST
#ifdef __cplusplus
extern "C" {
#endif
/* Called at most once, on the failing thread, which may hold any engine lock:
 * it must only signal (no allocation, no engine call, no wait) and return. */
typedef void (*Gow3TerminalSink)(void *context,int status);
/* Optional ABI v1 extension. Bind before boot, with no engine thread running;
 * a NULL sink unbinds. Returns 0 once a failure was already reported. */
int gow3_uwp_bind_terminal_v1(Gow3TerminalSink sink,void *context);
/* Without a sink, or when the host has not ended the process in time, the
 * process ends with `status` as it did before. */
__attribute__((noreturn)) void runtime_host_terminal(int status);
#ifdef __cplusplus
}
#endif
#endif
#endif
