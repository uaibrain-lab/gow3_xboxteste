/* Renderer, audio, pad and game-hook modules, absent here: --cpu-only never
 * enables them, so none of these may be reached with an effect. */
#define NO_REPORT(m) void runtime_##m##_report(void) {}
#define NO_IMPORTS(m) uintptr_t runtime_##m##_resolve(const char *name) { (void)name; return 0; }
NO_REPORT(ajm) NO_REPORT(audio) NO_REPORT(pad)
NO_IMPORTS(ajm) NO_IMPORTS(audio) NO_IMPORTS(pad) NO_IMPORTS(videodec)
int runtime_pad_describe(void) { return 0; }
int vulkan_smoke(void) { return 1; }
uintptr_t spartanport_actor_slots_address(void) { return 0; }
void spartanport_actor_status(int s) { (void)s; }
uintptr_t spartanport_auto_qte_flag(void) { return 0; }
uintptr_t spartanport_cheat_flag(unsigned i) { (void)i; return 0; }
void spartanport_cheat_status(unsigned i) { (void)i; }
uintptr_t spartanport_damage_multiplier(int t) { (void)t; return 0; }
void spartanport_engine_fps_globals(uintptr_t a,uintptr_t b) { (void)a; (void)b; }
uintptr_t spartanport_orb_pickup_multiplier(unsigned k) { (void)k; return 0; }
ABI float spartanport_orbs_gain(void *p,float r) { (void)p; return r; }
void spartanport_orbs_status(int s) { (void)s; }
uintptr_t spartanport_qte_state_address(void) { return 0; }
void spartanport_qte_status(int s) { (void)s; }
void spartanport_stat_multipliers_status(int d,int o) { (void)d; (void)o; }
int spartanportgpu_choice_begin(const char *t,const char *const *i,const char *const *p,int c,int f) { (void)t; (void)i; (void)p; (void)c; (void)f; return -1; }
int spartanportgpu_choice_poll(void) { return -1; }
unsigned long long spartanportgpu_copy_yields(void) { return 0; }
int spartanportgpu_handle_fault(void *u,void *a) { (void)u; (void)a; return 0; }
void spartanportgpu_dump_guest_writes(void *u) { (void)u; }
int spartanportgpu_init(const SpartanGpuConfig *c) { (void)c; return 1; }
int spartanportgpu_register_kernel_checked(void) { return 1; }
uintptr_t spartanportgpu_resolve(const char *n) { (void)n; return 0; }
unsigned spartanportgpu_symbol_count(void) { return 0; }
int spartanportgpu_text_input_begin(const char *i,const char *p) { (void)i; (void)p; return -1; }
int spartanportgpu_text_input_poll(char *o,uint64_t s) { (void)o; (void)s; return -1; }
/* xbox/platform/main.cpp */
static volatile int memory_pressure; /* the pager then evicts without pause */
uint64_t gow3_uwp_app_memory_usage(void) { return UINT64_C(1)<<(memory_pressure ? 34 : 30); }
uint64_t gow3_uwp_app_memory_limit(void) { return UINT64_C(16)<<30; }
void gow3_uwp_pager_thread_init(void) {}
void gow3_uwp_pager_thread_uninit(void) {}
#ifdef __MINGW32__
/* MinGW declares these but ships no import library for them. The plain
 * functions, from kernelbase, take the same arguments. */
#define KERNELBASE(name) ((void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"),#name))
static PVOID WINAPI fwd_alloc(PVOID a,SIZE_T s,ULONG t,ULONG p) {
    static PVOID (WINAPI *f)(PVOID,SIZE_T,ULONG,ULONG);
    if(!f) f=KERNELBASE(VirtualAlloc); /* by name: runtime_compat.h renames the plain call */
    return f(a,s,t,p);
}
static WINBOOL WINAPI fwd_protect(PVOID a,SIZE_T s,ULONG p,PULONG o) {
    static WINBOOL (WINAPI *f)(PVOID,SIZE_T,ULONG,PULONG);
    if(!f) f=KERNELBASE(VirtualProtect);
    return f(a,s,p,o);
}
static PVOID WINAPI fwd_alloc2(HANDLE h,PVOID a,SIZE_T s,ULONG t,ULONG p,void *x,ULONG n) {
    static PVOID (WINAPI *f)(HANDLE,PVOID,SIZE_T,ULONG,ULONG,void *,ULONG);
    if(!f) f=KERNELBASE(VirtualAlloc2);
    return f(h,a,s,t,p,x,n);
}
static PVOID WINAPI fwd_map3(HANDLE m,HANDLE h,PVOID a,ULONG64 o,SIZE_T s,ULONG t,ULONG p,void *x,ULONG n) {
    static PVOID (WINAPI *f)(HANDLE,HANDLE,PVOID,ULONG64,SIZE_T,ULONG,ULONG,void *,ULONG);
    if(!f) f=KERNELBASE(MapViewOfFile3);
    return f(m,h,a,o,s,t,p,x,n);
}
static WINBOOL WINAPI fwd_unmap2(HANDLE h,PVOID a,ULONG f2) {
    static WINBOOL (WINAPI *f)(HANDLE,PVOID,ULONG);
    if(!f) f=KERNELBASE(UnmapViewOfFile2);
    return f(h,a,f2);
}
void *__imp_VirtualAllocFromApp=(void *)fwd_alloc,*__imp_VirtualProtectFromApp=(void *)fwd_protect;
void *__imp_VirtualAlloc2FromApp=(void *)fwd_alloc2,*__imp_MapViewOfFile3FromApp=(void *)fwd_map3,*__imp_UnmapViewOfFile2=(void *)fwd_unmap2;
#endif
