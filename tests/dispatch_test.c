/*
 *  receiver_create backend-dispatch regression test.
 *
 *  The applications compile receiver.c with RECEIVER_CLASSIC_ENABLED and
 *  RECEIVER_AIRPLAY2_ENABLED; a missing define silently disabled classic
 *  mode in production while every unit test injected its backend directly
 *  and stayed green. This target compiles receiver.c the same way the app
 *  Makefiles do and asserts receiver_create actually reaches each backend.
 *
 *  See LICENSE
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "receiver.h"

static void noop_cb(void *owner, const receiver_event_t *event) {
    (void) owner; (void) event;
}

static int http_calls;
static void http_cb(void *owner, struct key_data_s *headers, struct key_data_s *response) {
    assert(owner == &http_calls);
    http_calls++;
}

int main(void) {
    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.name = "dispatch";
    config.model = "dispatch";
    config.codec = "wav";
    config.latency = "";
    config.port_base = 0;
    config.port_range = 0;
    config.http_length = -1;
    mkdir("/tmp/ap2dispatch", 0700);
    config.runtime_root = "/tmp/airconnect-test/aircast";
    mkdir("/tmp/airconnect-test", 0700);
    mkdir("/tmp/airconnect-test/aircast", 0700);

    /* classic must dispatch into the libraop-backed implementation
     * (raopsr_create is stubbed; reaching it is the point) */
    config.kind = RECEIVER_CLASSIC;
    receiver_t *classic = receiver_create(&config, noop_cb, http_cb, &http_calls);
    assert(classic != NULL && receiver_start(classic));
    assert(http_calls == 1);

    /* airplay2 dispatch must reach the adapter's create (no child spawn:
     * create never advertises or launches) */
    config.kind = RECEIVER_AIRPLAY2;
    config.airplay2_executable = "/nonexistent/shairport-sync";
    receiver_t *ap2 = receiver_create(&config, noop_cb, NULL, NULL);
    assert(ap2 != NULL);
    /* start must fail cleanly on the missing executable, not crash */
    assert(!receiver_start(ap2));

    receiver_destroy(classic);
    receiver_destroy(ap2);

    /* the API mirrors raopsr_* NULL tolerance */
    receiver_stop(NULL);
    receiver_destroy(NULL);
    assert(!receiver_start(NULL));
    assert(!receiver_notify(NULL, RX_PLAY));
    assert(!receiver_set_volume(NULL, 0.5));
    receiver_update_name(NULL, "x");

    printf("dispatch_test: all tests passed\n");
    return 0;
}
