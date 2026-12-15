/* Modules the lifecycle test does not exercise: no reports, no imports. */
__thread sigjmp_buf *runtime_fault_recover;
#define NO_REPORT(m) void runtime_##m##_report(void) {}
#define NO_IMPORTS(m) uintptr_t runtime_##m##_resolve(const char *name) { (void)name; return 0; }
NO_REPORT(ajm) NO_REPORT(audio) NO_REPORT(content) NO_REPORT(file) NO_REPORT(memory) NO_REPORT(pad) NO_REPORT(savedata)
NO_IMPORTS(ajm) NO_IMPORTS(audio) NO_IMPORTS(content) NO_IMPORTS(file) NO_IMPORTS(memory) NO_IMPORTS(pad)
NO_IMPORTS(savedata) NO_IMPORTS(rtc) NO_IMPORTS(services) NO_IMPORTS(time) NO_IMPORTS(videodec)
uintptr_t spartanportgpu_resolve(const char *name) { (void)name; return 0; }
