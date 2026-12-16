/* The host trophy bridge, through the functions the game itself calls. */
#include "../src/runtime_services.c"
#undef NDEBUG
#include <assert.h>

/* Reached by other services only. */
int spartanportgpu_choice_begin(const char *t,const char *const *i,const char *const *p,int c,int f) { (void)t; (void)i; (void)p; (void)c; (void)f; return 0; }
int spartanportgpu_choice_poll(void) { return -1; }
int spartanportgpu_text_input_begin(const char *i,const char *p) { (void)i; (void)p; return 0; }
int spartanportgpu_text_input_poll(char *o,uint64_t s) { (void)o; (void)s; return -1; }
uintptr_t runtime_lookup(const RuntimeExport *t,size_t c,const char *n) { (void)t; (void)c; (void)n; return 0; }
int64_t runtime_file_open(const char *p,int f,int m) { (void)p; (void)f; (void)m; return -1; }
int64_t runtime_file_close(int fd) { (void)fd; return -1; }
int64_t runtime_file_read(int fd,void *b,uint64_t s) { (void)fd; (void)b; (void)s; return -1; }
int runtime_savedata_param(int32_t u,const char *d,void *p) { (void)u; (void)d; (void)p; return 0; }
int runtime_savedata_icon(int32_t u,const char *d,char *o,size_t s) { (void)u; (void)d; (void)o; (void)s; return 0; }

static int calls, refuse, last_id, last_platinum;
static int sink(void *ctx, int32_t id, int32_t platinum) {
    assert(ctx == &calls);
    ++calls;
    last_id = id;
    last_platinum = platinum;
    return refuse ? 0 : 1;
}

int main(void) {
    const uint32_t none[4] = {0}, valid[4] = {0xF}, earned[4] = {2}, required[4] = {0xE};
    const uint32_t stray[4] = {0x10};
    int32_t ctx = 0, handle = 0, platinum = 5;
    uint32_t flags[4], count;

    /* Without a host the old behaviour stays: accepted, nothing reported as earned. */
    assert(trophy_context(&ctx, USER_ID, 0, 0) == 0 && trophy_handle(&handle) == 0);
    assert(trophy_unlock(ctx, handle, 3, &platinum) == 0 && platinum == -1);
    assert(trophy_unlock_state(ctx, handle, flags, &count) == 0 && count == 0 && flags[0] == 0);

    /* Sets that contradict themselves are refused whole. */
    assert(!gow3_uwp_bind_trophies_v1(none, none, none, -1, sink, &calls));
    assert(!gow3_uwp_bind_trophies_v1(valid, stray, none, -1, sink, &calls));
    assert(!gow3_uwp_bind_trophies_v1(valid, none, required, -1, sink, &calls));
    assert(!gow3_uwp_bind_trophies_v1(valid, none, valid, 0, sink, &calls));
    assert(!gow3_uwp_bind_trophies_v1(valid, none, required, 0, NULL, &calls));

    assert(gow3_uwp_bind_trophies_v1(valid, earned, required, 0, sink, &calls));
    assert(!gow3_uwp_bind_trophies_v1(valid, earned, required, 0, sink, &calls));
    /* A context made before the host bound its set is not this set's. */
    assert(trophy_unlock(ctx, handle, 2, &platinum) == TROPHY_INVALID && calls == 0);
    assert(trophy_context(&ctx, USER_ID, 0, 0) == 0);
    assert(trophy_unlock_state(ctx, handle, flags, &count) == 0 && count == 4 && flags[0] == 2);
    assert(trophy_unlock(ctx, handle, 1, &platinum) != 0 && calls == 0);  /* already earned */
    assert(trophy_unlock(ctx, handle, 9, &platinum) == TROPHY_INVALID && calls == 0);
    assert(trophy_unlock(ctx, handle, 0, &platinum) == TROPHY_INVALID && calls == 0);

    /* A host that cannot take it leaves the trophy to be earned again. */
    refuse = 1;
    assert(trophy_unlock(ctx, handle, 2, &platinum) != 0 && calls == 1);
    assert(trophy_unlock_state(ctx, handle, flags, &count) == 0 && flags[0] == 2);
    refuse = 0;
    assert(trophy_unlock(ctx, handle, 2, &platinum) == 0 && platinum == -1);
    assert(last_id == 2 && last_platinum == -1);
    /* The last one brings the platinum with it, in the same acknowledgement. */
    assert(trophy_unlock(ctx, handle, 3, &platinum) == 0 && platinum == 0);
    assert(last_id == 3 && last_platinum == 0 && calls == 3);
    assert(trophy_unlock_state(ctx, handle, flags, &count) == 0 && flags[0] == 0xF);

    /* The end of the session lets go of the host; the next one may bind another profile. */
    runtime_services_clear_quiescent();
    assert(trophy_unlock(ctx, handle, 2, &platinum) == 0 && calls == 3);
    assert(gow3_uwp_bind_trophies_v1(valid, none, none, -1, sink, &calls));
    assert(trophy_context(&ctx, USER_ID, 0, 0) == 0);
    for (int32_t id = 0; id < 4; ++id) assert(trophy_unlock(ctx, handle, id, &platinum) == 0 && platinum == -1);
    puts("PASS trophy bridge");
    return 0;
}
