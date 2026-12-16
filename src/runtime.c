/* Narrow, explicit PS4 libc contracts. No automatic success stubs. */
#define _CRT_RAND_S
#include "runtime.h"
#include "guest_boundary.h"
#include "runtime_stop.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef GOW3_EMBEDDED_HOST
static int guest_stop_requested;
static _Thread_local Gow3GuestBoundary *callback_boundary;
int runtime_guest_callback_push(Gow3GuestBoundary *boundary) {
    /* A host callback must run with its guest thread record/TLS installed.
     * Do not lazily attach after stop or expose an uninitialized jump buffer. */
    if(!boundary || !runtime_thread_self() || runtime_guest_stop_requested()) return 0;
    boundary->previous=callback_boundary;
    boundary->armed=0;
    callback_boundary=boundary;
    runtime_stop_set_callback(boundary);
    return 1;
}
int runtime_guest_callback_arm(Gow3GuestBoundary *boundary) {
    if(callback_boundary!=boundary || runtime_guest_stop_requested()) return 0;
    boundary->armed=1;
    return 1;
}
void runtime_guest_callback_pop(Gow3GuestBoundary *boundary) {
    if (callback_boundary!=boundary) RUNTIME_HOST_FATAL(21);
    boundary->armed=0;
    runtime_stop_set_callback(boundary->previous);
    callback_boundary=boundary->previous;
}
int runtime_guest_callback_active(void) { return callback_boundary!=NULL; }
unsigned long long *runtime_guest_callback_target(void) {
    return callback_boundary && callback_boundary->armed ? callback_boundary->jump : NULL;
}
void runtime_guest_callback_exit(void) {
    unsigned long long *target=runtime_guest_callback_target();
    if(target) spartanport_longjmp(target,1);
}
int runtime_guest_call_void0(GuestCallback fn) {
    if (!fn || runtime_guest_stop_requested()) return 0;
    Gow3GuestBoundary b;
    if(!runtime_guest_callback_push(&b)) return 0;
    if (spartanport_setjmp(b.jump)) { runtime_guest_callback_pop(&b); return 0; }
    if(!runtime_guest_callback_arm(&b)) { runtime_guest_callback_pop(&b); return 0; }
    fn();
    runtime_guest_callback_pop(&b);
    return 1;
}
int runtime_guest_call_void1(void (ABI *fn)(void *),void *arg) {
    if (!fn || runtime_guest_stop_requested()) return 0;
    Gow3GuestBoundary b;
    if(!runtime_guest_callback_push(&b)) return 0;
    if (spartanport_setjmp(b.jump)) { runtime_guest_callback_pop(&b); return 0; }
    if(!runtime_guest_callback_arm(&b)) { runtime_guest_callback_pop(&b); return 0; }
    fn(arg);
    runtime_guest_callback_pop(&b);
    return 1;
}
static int guest_exit_status_set, guest_exit_status_value;
/* 0 empty, 1 publishing, 2 published. The first process exit wins. */
static void remember_guest_exit(int status) {
    /* Canceled waits hand the guest errors it never sees in play, and it may
     * abort or fault on them. That is the requested exit, not a failure. */
    if (runtime_guest_stop_requested()) return;
    int expected=0;
    if (__atomic_compare_exchange_n(&guest_exit_status_set,&expected,1,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        guest_exit_status_value=status;
        __atomic_store_n(&guest_exit_status_set,2,__ATOMIC_RELEASE);
    }
}
/* VEH-safe: first explicit failure/status plus cancellation flag only. */
void runtime_guest_fault_publish(int status) {
    remember_guest_exit(status);
    runtime_guest_stop_publish();
}
int runtime_guest_exit_status(int *status) {
    if (__atomic_load_n(&guest_exit_status_set,__ATOMIC_ACQUIRE)!=2) return 0;
    if (status) *status=guest_exit_status_value;
    return 1;
}
const int *runtime_guest_stop_flag(void) { return &guest_stop_requested; }
int runtime_guest_stop_requested(void) {
    return __atomic_load_n(&guest_stop_requested,__ATOMIC_ACQUIRE);
}
void runtime_guest_stop_publish(void) {
    __atomic_store_n(&guest_stop_requested,1,__ATOMIC_RELEASE);
}
int runtime_request_guest_stop(void) {
    runtime_guest_stop_publish();
    runtime_thread_close_guest_admission();
    return runtime_sema_request_stop();
}
/* Cooperative terminal safe point. Only call from a direct guest leaf
 * import after releasing its host resources. Never jump through an HLE
 * owner's frame: nested callbacks return through their own boundary first.
 * Do not record a successful process exit here: a concurrent real guest
 * fault must retain its independent status. */
void runtime_guest_stop_poll_safe(void) {
    if(!runtime_guest_stop_requested() || !runtime_thread_self() ||
       runtime_fault_recover || !runtime_memory_fault_boundary_safe()) return;
    if(callback_boundary) {
        if(callback_boundary->armed) runtime_guest_callback_exit();
        return;
    }
    gow3_probe_exit_main(0);
    runtime_thread_exit_guest_current(NULL);
    /* No proven guest boundary: return the import's normal cancellation
     * result instead of aborting the shared host process. */
}
/* The coordinator serializes all callers and publishes Idle only after
 * every rearm stage and guest-admission operation succeeded. */
void runtime_guest_stop_clear_quiescent(void) {
    guest_exit_status_value=0;
    __atomic_store_n(&guest_exit_status_set,0,__ATOMIC_RELEASE);
    __atomic_store_n(&guest_stop_requested,0,__ATOMIC_RELEASE);
}
/* The normal PS4 exit ABI is nonreturning. Redirect only explicit guest exit
 * on a dedicated guest execution thread; never jump out of arbitrary HLE
 * worker callbacks. An unknown context remains a fatal unsupported path. */
__attribute__((noreturn)) void runtime_guest_process_exit(int status) {
    remember_guest_exit(status);
    runtime_request_guest_stop();
    runtime_guest_callback_exit();
    gow3_probe_exit_main(status);
    runtime_thread_exit_guest_current((void*)(intptr_t)status);
    fputs("STOP: guest process exit outside a supported native entry boundary\n",stderr);
    RUNTIME_HOST_FATAL(status ? status : 21);
}
#endif
#include "gpu/spartanportgpu.h"
#include <string.h>
#include <stdatomic.h>
#include <sched.h>
#include <pthread.h>

typedef struct {
    union { GuestCallback plain; void (ABI *with_arg)(void *); } callback;
    void *argument, *dso;
    int with_arg, active;
} ExitHandler;
static ExitHandler *handlers;
static size_t handler_count, handler_capacity, calls_init, calls_atexit, calls_cxa;
static uint64_t capabilities;
static _Atomic size_t guards_acquired, guards_released;
static uint64_t stack_canary;
static _Atomic size_t memory_calls;
/* Dynamic TLS of linked modules: module IDs 2..7 (1 is the eboot's static TLS). */
#define TLS_MODULES 8
static struct { const void *data; uint64_t filesz, memsz; } tls_modules[TLS_MODULES];
static _Thread_local unsigned char *tls_blocks[TLS_MODULES];
static _Thread_local uint32_t guard_owner;
#ifdef GOW3_UWP
void runtime_thread_release_module_tls_current(void) {
    for (unsigned i=0;i<TLS_MODULES;++i) {
        free(tls_blocks[i]);
        tls_blocks[i]=NULL;
    }
    guard_owner=0;
}
#endif
static void *process_param;
void runtime_set_procparam(void *param) { process_param=param; }
static ABI void *guest_procparam(void) { return process_param; }
static void **application_heap_api;
static ABI void guest_set_heap_api(void **api) {
    application_heap_api=api;
    puts("Runtime: application heap API registered");
}
void **runtime_application_heap_api(void) { return application_heap_api; }
int runtime_set_module_tls_checked(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz) {
    if (module<2 || module>=TLS_MODULES || filesz>memsz || memsz>SIZE_MAX ||
        (!data && filesz)) {
        fputs("STOP: invalid TLS module layout\n",stderr); return 0;
    }
    tls_modules[module].data=data; tls_modules[module].filesz=filesz; tls_modules[module].memsz=memsz;
    return 1;
}
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz) {
    if(!runtime_set_module_tls_checked(module,data,filesz,memsz)) RUNTIME_HOST_FATAL(21);
}
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz) { runtime_set_module_tls(2,data,filesz,memsz); }
static ABI void *guest_tls_get_addr(const uint64_t *index) {
    if (!index || index[0]<2 || index[0]>=TLS_MODULES || !tls_modules[index[0]].data || index[1]>=tls_modules[index[0]].memsz) {
        fputs("STOP: unsupported TLS module/offset\n",stderr);
#ifdef GOW3_EMBEDDED_HOST
        /* Direct guest import, no host lock or live native allocation. */
        runtime_guest_process_exit(21);
#else
        exit(21);
#endif
    }
    unsigned char **block=&tls_blocks[index[0]];
    if (!*block) {
        *block=calloc(1,tls_modules[index[0]].memsz);
        if (!*block) {
            fputs("Cannot allocate module TLS\n",stderr);
#ifdef GOW3_EMBEDDED_HOST
            runtime_guest_process_exit(21);
#else
            exit(1);
#endif
        }
        memcpy(*block,tls_modules[index[0]].data,tls_modules[index[0]].filesz);
    }
    return *block+index[1];
}

int runtime_start_checked(uint64_t flags) {
#ifdef GOW3_EMBEDDED_HOST
    if (runtime_guest_stop_requested() || !runtime_kernel_begin_session()) return 0;
#endif
    capabilities = flags;
    if (!(flags & 1)) return 1;
#ifdef _WIN32
    unsigned int halves[2];
    if (rand_s(&halves[0]) || rand_s(&halves[1])) { fputs("Cannot initialize stack canary\n", stderr); return 0; }
    memcpy(&stack_canary, halves, sizeof(stack_canary));
#else
    FILE *random = fopen("/dev/urandom", "rb");
    if (!random || fread(&stack_canary, sizeof(stack_canary), 1, random) != 1) {
        if (random) fclose(random);
        fputs("Cannot initialize stack canary\n", stderr); return 0;
    }
    fclose(random);
#endif
    stack_canary &= ~UINT64_C(255);
    return 1;
}
void runtime_start(uint64_t flags) {
    if (!runtime_start_checked(flags)) RUNTIME_HOST_FATAL(1);
}
static void (*report_hook)(void); /* loader extras (ISA site counts) */
void runtime_report(void) {
    printf("Runtime: _init_env=%zu, atexit=%zu, __cxa_atexit=%zu, registered handlers=%zu\n",
           calls_init, calls_atexit, calls_cxa, handler_count);
    printf("Runtime: static guards acquired=%zu, released=%zu\n", (size_t)guards_acquired, (size_t)guards_released);
    runtime_thread_report();
    runtime_mutex_report();
    runtime_rwlock_report();
    runtime_sema_report();
    runtime_content_report();
    runtime_memory_report();
    runtime_ajm_report();
    runtime_audio_report();
    runtime_pad_report();
    runtime_savedata_report();
    runtime_file_report();
    printf("Runtime: memory operations=%zu\n", (size_t)memory_calls);
    if (report_hook) report_hook();
}
void runtime_set_report_hook(void (*hook)(void)) { report_hook = hook; }
static ABI void init_env(void) {
    /* prepare.py verified the supplied libc export consists of exactly C3. */
    ++calls_init;
    puts("Runtime: _init_env returned (verified libc implementation: RET)");
}
static pthread_mutex_t handler_lock = PTHREAD_MUTEX_INITIALIZER;
static int register_handler(ExitHandler value) {
    pthread_mutex_lock(&handler_lock);
    if (handler_count == handler_capacity) {
        size_t capacity = handler_capacity ? handler_capacity * 2 : 64;
        ExitHandler *next = capacity > 1024 * 1024 ? NULL : realloc(handlers, capacity * sizeof(*handlers));
        if (!next) { pthread_mutex_unlock(&handler_lock); return -1; }
        handlers = next; handler_capacity = capacity;
    }
    value.active = 1; handlers[handler_count++] = value;
    pthread_mutex_unlock(&handler_lock);
    return 0;
}
static ABI int guest_atexit(GuestCallback callback) {
    if (!callback) return -1;
    ++calls_atexit;
    return register_handler((ExitHandler){.callback.plain=callback});
}
static ABI int guest_cxa_atexit(void (ABI *callback)(void *), void *argument, void *dso) {
    if (!callback) return -1;
    ++calls_cxa;
    return register_handler((ExitHandler){.callback.with_arg=callback, .argument=argument, .dso=dso, .with_arg=1});
}
void runtime_finalize(void *dso) {
    /* Mark before invoking: repeated or recursive finalization cannot run twice.
       Restart at the end to include handlers registered by a destructor. */
    for (;;) {
        pthread_mutex_lock(&handler_lock);
#ifdef GOW3_EMBEDDED_HOST
        /* No new finalizer after observing terminal stop. An already
         * executing callback must still drain through its owning thread. */
        if (runtime_guest_stop_requested()) { pthread_mutex_unlock(&handler_lock); return; }
#endif
        size_t i = handler_count;
        while (i && (!handlers[i-1].active || (dso && handlers[i-1].dso != dso))) --i;
        if (!i) { pthread_mutex_unlock(&handler_lock); return; }
        ExitHandler handler = handlers[i-1]; handlers[i-1].active = 0;
        pthread_mutex_unlock(&handler_lock);
#ifdef GOW3_EMBEDDED_HOST
        if (runtime_guest_stop_requested()) return;
#endif
#ifdef GOW3_EMBEDDED_HOST
        if (handler.with_arg) {
            if (!runtime_guest_call_void1(handler.callback.with_arg,handler.argument)) return;
        } else if (!runtime_guest_call_void0(handler.callback.plain)) return;
#else
        if (handler.with_arg) handler.callback.with_arg(handler.argument);
        else handler.callback.plain();
#endif
    }
}
#ifdef GOW3_UWP
/* The caller has already completed guest finalization where possible, and
 * proven every callback user is stopped. Drop stale guest addresses; never
 * execute arbitrary guest destructors on the coordinator thread. */
void runtime_clear_guest_bindings_quiescent(void) {
    pthread_mutex_lock(&handler_lock);
    size_t active=0;
    for (size_t i=0;i<handler_count;++i) active+=handlers[i].active!=0;
    if (active) fprintf(stderr,"Runtime: discarding %zu uncalled exit handlers after quiescence\n",active);
    free(handlers); handlers=NULL;
    handler_count=handler_capacity=0;
    pthread_mutex_unlock(&handler_lock);
    memset(tls_modules,0,sizeof(tls_modules));
    process_param=NULL;
    application_heap_api=NULL;
    report_hook=NULL;
#ifdef GOW3_EMBEDDED_HOST
    capabilities=0;
    stack_canary=0;
    calls_init=calls_atexit=calls_cxa=0;
    atomic_store_explicit(&guards_acquired,0,memory_order_relaxed);
    atomic_store_explicit(&guards_released,0,memory_order_relaxed);
    atomic_store_explicit(&memory_calls,0,memory_order_relaxed);
    /* Keep next_guard_owner monotonic across sessions. Owning threads
     * clear their own TLS during detach, not from this coordinator. */
#endif
}
#endif
static ABI void guest_finalize(void *dso) { runtime_finalize(dso); }
static _Atomic uint32_t next_guard_owner=1;
static ABI int guard_acquire(uint64_t *guard) {
    _Atomic uint64_t *state = (_Atomic uint64_t *)guard;
    /* Dump libc uses the low byte for completion and the dword at +4 as lock.
       The lock word holds a per-thread owner tag so recursion is detectable. */
    if (!guard_owner) guard_owner = atomic_fetch_add(&next_guard_owner, 1);
    for (;;) {
#ifdef GOW3_EMBEDDED_HOST
        /* This is a direct guest import, not an arbitrary host callback.
         * No host lock is held here. A guard owner may already have left
         * the game, so waiting for its initializer is no longer meaningful.
         * The ABI has no cancellation result (0 means initialized and 1
         * means ownership). Leave by the nearest initialized guest
         * boundary instead of fabricating either successful result. */
        if (runtime_guest_stop_requested()) {
            runtime_guest_callback_exit();
            gow3_probe_exit_main(0);
            runtime_thread_exit_guest_current(NULL);
            fputs("STOP: static initialization cancellation outside guest boundary\n",stderr);
            RUNTIME_HOST_FATAL(21);
        }
#endif
        uint64_t expected = 0;
        if (atomic_load_explicit(state, memory_order_acquire) & 1) return 0;
        if (atomic_compare_exchange_strong_explicit(state, &expected, (uint64_t)guard_owner << 32,
                                                    memory_order_acq_rel, memory_order_acquire)) break;
        if (expected & 1) return 0;
        if ((uint32_t)(expected >> 32) == guard_owner) {
            fputs("STOP: recursive static initialization is not supported yet\n", stderr);
#ifdef GOW3_EMBEDDED_HOST
            runtime_guest_process_exit(21);
#else
            exit(21);
#endif
        }
        sched_yield(); /* another thread is running the initializer */
    }
    atomic_fetch_add(&guards_acquired, 1);
    return 1;
}
static ABI void guard_release(uint64_t *guard) {
    atomic_store_explicit((_Atomic uint64_t *)guard, 1, memory_order_release);
    atomic_fetch_add(&guards_released, 1);
}
static ABI void guard_abort(uint64_t *guard) {
    atomic_fetch_and_explicit((_Atomic uint64_t *)guard, UINT64_C(0xffffffff), memory_order_release);
}
static ABI __attribute__((noreturn)) void stack_fail(void) {
    /* The frames above are not trustworthy: never leave through them. */
#ifdef GOW3_EMBEDDED_HOST
    runtime_host_terminal(22);
#else
    fputs("STOP: guest stack protector detected corruption\n", stderr);
    exit(22);
#endif
}
static ABI void *guest_memset(void *dst, int value, size_t size) {
    atomic_fetch_add_explicit(&memory_calls,1,memory_order_relaxed); return memset(dst, value, size);
}
static ABI void *guest_memcpy(void *dst, const void *src, size_t size) {
    atomic_fetch_add_explicit(&memory_calls,1,memory_order_relaxed); return memcpy(dst, src, size);
}
static ABI void *guest_memmove(void *dst, const void *src, size_t size) {
    atomic_fetch_add_explicit(&memory_calls,1,memory_order_relaxed); return memmove(dst, src, size);
}
static ABI int guest_memcmp(const void *a, const void *b, size_t size) {
    atomic_fetch_add_explicit(&memory_calls,1,memory_order_relaxed); return memcmp(a, b, size);
}
static ABI size_t guest_strlen(const char *text) { return strlen(text); }
static ABI __attribute__((noreturn)) void guest_libc_exit(int status) {
    printf("Runtime: guest requested exit(%d)\n", status);
#ifdef GOW3_EMBEDDED_HOST
    /* Do not execute process-wide guest destructors while other guest
     * threads are live. The ordered session coordinator owns teardown. */
    runtime_guest_process_exit(status);
#else
    runtime_finalize(NULL);
    runtime_report();
    exit(status);
#endif
}
/* Imports are spelled NID#library by link_modules.py, the same for every game. libScePosix
 * exports libkernel's symbols with the same contracts, so both share the libkernel key. */
static const char *canonical_name(const char *name, char out[128]) {
    const char *posix=strstr(name,"#libScePosix");
    if (!posix || posix[12] || posix-name>100) return name;
    snprintf(out,128,"%.*s#libkernel",(int)(posix-name),name);
    return out;
}
uintptr_t runtime_resolve(const char *name, int is_data) {
    if (!(capabilities & 1)) return 0;
    char canonical[128];
    name=canonical_name(name,canonical);
    if (is_data) {
        static int32_t need_libc_internal = 1; /* SDK marker variable referenced by Fios2 */
        if (!strcmp(name, "f7uOxY9mM1U#libkernel")) return (uintptr_t)&stack_canary;
        if (!strcmp(name, "ZT4ODD2Ts9o#libSceLibcInternal")) return (uintptr_t)&need_libc_internal;
        static const char *progname = "eboot.bin";
        if (!strcmp(name, "djxxOmW6-aw#libkernel")) return (uintptr_t)&progname;
        return 0;
    }
    /* Exact imports; the suffix is the exporting library. */
    if (!strcmp(name, "bzQExy189ZI#libc")) return (uintptr_t)init_env;
    if (!strcmp(name, "8G2LB+A3rzg#libc")) return (uintptr_t)guest_atexit;
    if (!strcmp(name, "tsvEmnenz48#libc")) return (uintptr_t)guest_cxa_atexit;
    if (!strcmp(name, "uMei1W9uyNo#libc")) return (uintptr_t)guest_libc_exit;
    /* Not imported by the current eboot, exposed for ABI tests/future use. */
    if (!strcmp(name, "H2e8t5ScQGc#libc")) return (uintptr_t)guest_finalize;
    if (!strcmp(name, "3GPpjQdAMTw#libc")) return (uintptr_t)guard_acquire;
    if (!strcmp(name, "9rAeANT2tyE#libc")) return (uintptr_t)guard_release;
    if (!strcmp(name, "2emaaluWzUw#libc")) return (uintptr_t)guard_abort;
    if (!strcmp(name, "Ou3iL1abvng#libkernel")) return (uintptr_t)stack_fail;
    if (!strcmp(name, "8zTFvBIAIN8#libc")) return (uintptr_t)guest_memset;
    if (!strcmp(name, "Q3VBxCXhUHs#libc")) return (uintptr_t)guest_memcpy;
    if (!strcmp(name, "+P6FRGH4LfA#libc")) return (uintptr_t)guest_memmove;
    if (!strcmp(name, "DfivPArhucg#libc")) return (uintptr_t)guest_memcmp;
    if (!strcmp(name, "j4ViWNHEgww#libc")) return (uintptr_t)guest_strlen;
    if (!strcmp(name, "vNe1w4diLCs#libkernel")) return (uintptr_t)guest_tls_get_addr;
    if (!strcmp(name, "959qrazPIrg#libkernel")) return (uintptr_t)guest_procparam;
    if (!strcmp(name, "p5EcQeEeJAE#libkernel")) return (uintptr_t)guest_set_heap_api;
    uintptr_t mutex = runtime_mutex_resolve(name);
    if (mutex) return mutex;
    uintptr_t thread = runtime_thread_resolve(name);
    if (thread) return thread;
    uintptr_t content=runtime_content_resolve(name);
    if (content) return content;
    uintptr_t timer = runtime_time_resolve(name);
    if (timer) return timer;
    uintptr_t sema = runtime_sema_resolve(name);
    if (sema) return sema;
    uintptr_t rwlock = runtime_rwlock_resolve(name);
    if (rwlock) return rwlock;
    uintptr_t memory = runtime_memory_resolve(name);
    if (memory) return memory;
    uintptr_t kernel = runtime_kernel_resolve(name);
    if (kernel) return kernel;
    uintptr_t services = runtime_services_resolve(name);
    if (services) return services;
    uintptr_t ajm = runtime_ajm_resolve(name);
    if (ajm) return ajm;
    uintptr_t videodec = runtime_videodec_resolve(name);
    if (videodec) return videodec;
    uintptr_t audio = runtime_audio_resolve(name);
    if (audio) return audio;
    uintptr_t pad = runtime_pad_resolve(name);
    if (pad) return pad;
    uintptr_t rtc = runtime_rtc_resolve(name);
    if (rtc) return rtc;
    uintptr_t save = runtime_savedata_resolve(name);
    if (save) return save;
    uintptr_t file = runtime_file_resolve(name);
    if (file) return file;
    return spartanportgpu_resolve(name);
}
static const struct { const char *nid, *symbol; } import_names[]={
#include "import_names.inc"
};
/* Symbol name for a scoped NID, or NULL when this eboot/libc never imports it. */
const char *runtime_symbol(const char *nid) {
    for (size_t i=0;i<sizeof(import_names)/sizeof(*import_names);++i)
        if (!strcmp(nid,import_names[i].nid)) return import_names[i].symbol;
    return NULL;
}
/* Same symbol name means same contract whether imported from libkernel or
 * libScePosix, so newer modules resolve by name through runtime_symbol. */
uintptr_t runtime_lookup(const RuntimeExport *table,size_t count,const char *nid) {
    const char *symbol=runtime_symbol(nid);
    if (!symbol) return 0;
    for (size_t i=0;i<count;++i) if (!strcmp(symbol,table[i].name)) return (uintptr_t)table[i].function;
    return 0;
}
const char *runtime_import_name(const char *name) {
    char canonical[128];
    const char *symbol=runtime_symbol(canonical_name(name,canonical));
    return symbol ? symbol : "name not resolved; see analysis.json import_name_hints";
}
