/* Exercise the production UWP registry lifecycle without a game or renderer.
 * cc -std=gnu11 -DGOW3_UWP -Isrc -pthread src/runtime_sema.c \
 *    tests/test_sema_release_order.c -o /tmp/test_sema_release_order */
#include "runtime.h"
#include <stdio.h>

void runtime_wait_begin(const char *kind,const char *object,const void *address,
                        const void *holder,uintptr_t caller) {
    (void)kind; (void)object; (void)address; (void)holder; (void)caller;
}
void runtime_wait_end(void) {}

#define CHECK(expr) do { if(!(expr)) { fprintf(stderr,"sema release order: line %d\n",__LINE__); return 1; } } while(0)
int main(void) {
    CHECK(!runtime_sema_reset_quiescent());
    for(int cycle=0;cycle<3;++cycle) {
        /* A guest can exit with no remaining registered semaphores. The empty
         * registry is not proof that the release stage actually ran. */
        CHECK(runtime_sema_request_stop());
        CHECK(!runtime_sema_reset_quiescent());
        CHECK(runtime_sema_release_quiescent());
        CHECK(runtime_sema_request_stop()); /* duplicate stop is idempotent */
        CHECK(runtime_sema_reset_quiescent());
        CHECK(!runtime_sema_reset_quiescent());
    }
    return 0;
}
