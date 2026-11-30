/*
 *  Receiver contract tests — drives the production event pipeline in
 *  common/receiver.c through a fake backend. Asserts event order and count,
 *  not implementation internals.
 *
 *  See LICENSE
 */

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "receiver.h"
#include "receiver_int.h"

#define MAX_EVENTS   64
#define STR_POOL_LEN 64
#define MAX_STRINGS  (4 * MAX_EVENTS)

/*----------------------------------------------------------------------------*/
/* event log fixture                                                          */
/*----------------------------------------------------------------------------*/
struct event_log {
    pthread_mutex_t mutex;
    int count;
    receiver_event_t events[MAX_EVENTS];
    char strings[MAX_STRINGS][STR_POOL_LEN];
    int string_next;
    /* optional gate: when gated_kind >= 0, the callback for that kind
     * signals entered and waits for permit before returning */
    int gated_kind;
    bool gate_entered;
    bool gate_permit;
    uint64_t callback_done_stamp;
    pthread_cond_t cond;
};

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

static char *log_strdup(struct event_log *log, const char *s) {
    if (s == NULL) return NULL;
    int slot = log->string_next++;
    assert(slot < MAX_STRINGS);
    snprintf(log->strings[slot], STR_POOL_LEN, "%s", s);
    return log->strings[slot];
}

static void log_reset(struct event_log *log) {
    pthread_mutex_lock(&log->mutex);
    log->count = 0;
    log->string_next = 0;
    log->gated_kind = -1;
    log->gate_entered = false;
    log->gate_permit = false;
    log->callback_done_stamp = 0;
    pthread_mutex_unlock(&log->mutex);
}

static void log_init(struct event_log *log) {
    memset(log, 0, sizeof(*log));
    pthread_mutex_init(&log->mutex, NULL);
    pthread_cond_init(&log->cond, NULL);
    log->gated_kind = -1;
}

static void record_event(void *owner, const receiver_event_t *event) {
    struct event_log *log = (struct event_log *) owner;

    pthread_mutex_lock(&log->mutex);
    assert(log->count < MAX_EVENTS);
    receiver_event_t copy = *event;
    copy.url = log_strdup(log, event->url);
    copy.title = log_strdup(log, event->title);
    copy.artist = log_strdup(log, event->artist);
    copy.album = log_strdup(log, event->album);
    copy.artwork = log_strdup(log, event->artwork);
    copy.samples = NULL; /* buffer is only valid during the callback */
    log->events[log->count++] = copy;

    if ((int) event->kind == log->gated_kind) {
        while (!log->gate_permit) {
            log->gate_entered = true;
            pthread_cond_broadcast(&log->cond);
            pthread_cond_wait(&log->cond, &log->mutex);
        }
    }
    log->callback_done_stamp = now_ns();
    pthread_cond_broadcast(&log->cond);
    pthread_mutex_unlock(&log->mutex);
}

static void log_wait_gate_entered(struct event_log *log, int kind) {
    pthread_mutex_lock(&log->mutex);
    log->gated_kind = kind;
    while (!log->gate_entered) pthread_cond_wait(&log->cond, &log->mutex);
    pthread_mutex_unlock(&log->mutex);
}

static void log_release_gate(struct event_log *log) {
    pthread_mutex_lock(&log->mutex);
    log->gate_permit = true;
    pthread_cond_broadcast(&log->cond);
    pthread_mutex_unlock(&log->mutex);
}

/*----------------------------------------------------------------------------*/
/* fake backend fixture                                                       */
/*----------------------------------------------------------------------------*/
struct fake_state {
    bool start_ok;
    int start_calls;
    int stop_calls;
    int destroy_calls;
    int set_name_calls;
    char last_name[STR_POOL_LEN];
    int set_volume_calls;
    double last_volume;
    int notify_calls;
    receiver_event_kind_t last_notify;
    bool support_volume;
    bool support_notify;
    /* gate so a test can observe destroy ordering against backend stop */
    bool stop_gated;
    bool stop_entered;
    bool stop_permit;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
};

static struct fake_state *fake_of(receiver_t *receiver) {
    return (struct fake_state *) receiver_backend_state(receiver);
}

static bool fake_create(receiver_t *receiver, const receiver_config_t *config) {
    receiver_set_backend_state(receiver, config->backendOwner);
    struct fake_state *fs = (struct fake_state *) config->backendOwner;
    fs->start_ok = true;
    fs->support_volume = true;
    fs->support_notify = true;
    fs->start_calls = fs->stop_calls = fs->destroy_calls = 0;
    fs->set_name_calls = 0;
    fs->set_volume_calls = 0;
    fs->notify_calls = 0;
    fs->stop_gated = false;
    fs->stop_entered = fs->stop_permit = false;
    pthread_mutex_init(&fs->mutex, NULL);
    pthread_cond_init(&fs->cond, NULL);
    return true;
}

static bool fake_start(receiver_t *receiver) {
    struct fake_state *fs = fake_of(receiver);
    fs->start_calls++;
    return fs->start_ok;
}

static void fake_stop(receiver_t *receiver) {
    struct fake_state *fs = fake_of(receiver);
    pthread_mutex_lock(&fs->mutex);
    fs->stop_calls++;
    if (fs->stop_gated) {
        while (!fs->stop_permit) {
            fs->stop_entered = true;
            pthread_cond_broadcast(&fs->cond);
            pthread_cond_wait(&fs->cond, &fs->mutex);
        }
    }
    pthread_mutex_unlock(&fs->mutex);
}

static void fake_set_name(receiver_t *receiver, const char *name) {
    struct fake_state *fs = fake_of(receiver);
    pthread_mutex_lock(&fs->mutex);
    fs->set_name_calls++;
    snprintf(fs->last_name, sizeof(fs->last_name), "%s", name);
    pthread_mutex_unlock(&fs->mutex);
}

static bool fake_set_volume(receiver_t *receiver, double volume) {
    struct fake_state *fs = fake_of(receiver);
    if (!fs->support_volume) return false;
    fs->set_volume_calls++;
    fs->last_volume = volume;
    return true;
}

static bool fake_notify(receiver_t *receiver, receiver_event_kind_t kind) {
    struct fake_state *fs = fake_of(receiver);
    if (!fs->support_notify) return false;
    fs->notify_calls++;
    fs->last_notify = kind;
    return true;
}

static void fake_destroy(receiver_t *receiver) {
    struct fake_state *fs = fake_of(receiver);
    fs->destroy_calls++;
}

static const receiver_backend_ops_t fake_ops = {
    .create = fake_create,
    .start = fake_start,
    .stop = fake_stop,
    .set_name = fake_set_name,
    .set_volume = fake_set_volume,
    .notify = fake_notify,
    .destroy = fake_destroy,
};

/*----------------------------------------------------------------------------*/
/* fixture helpers                                                            */
/*----------------------------------------------------------------------------*/
static receiver_t *make_fake_receiver(struct event_log *log,
                                      struct fake_state *fs) {
    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.kind = RECEIVER_CLASSIC;
    config.name = "Kitchen+";
    config.model = "A1";
    config.codec = "wav";
    config.backendOwner = fs;
    config.port_base = 51000;
    config.port_range = 10;
    return receiver_create_with_backend(&config, record_event, NULL, log,
                                        &fake_ops);
}

static void fake_receiver_emit(receiver_t *receiver,
                               receiver_event_kind_t kind) {
    receiver_event_t event;
    memset(&event, 0, sizeof(event));
    event.kind = kind;
    assert(receiver_emit(receiver, &event));
}

static void fake_receiver_emit_url(receiver_t *receiver,
                                   receiver_event_kind_t kind,
                                   const char *url) {
    receiver_event_t event;
    memset(&event, 0, sizeof(event));
    event.kind = kind;
    event.url = url;
    assert(receiver_emit(receiver, &event));
}

static bool fake_receiver_emit_try(receiver_t *receiver,
                                   receiver_event_kind_t kind) {
    receiver_event_t event;
    memset(&event, 0, sizeof(event));
    event.kind = kind;
    return receiver_emit(receiver, &event);
}

static bool fake_receiver_emit_stale(receiver_t *receiver,
                                     receiver_event_kind_t kind,
                                     uint64_t generation) {
    receiver_event_t event;
    memset(&event, 0, sizeof(event));
    event.kind = kind;
    event.generation = generation;
    return receiver_emit(receiver, &event);
}

/*----------------------------------------------------------------------------*/
/* tests                                                                      */
/*----------------------------------------------------------------------------*/
static struct event_log g_log;
static struct fake_state g_fake;
static struct fake_state g_fake2;
static struct event_log g_log2;

static void test_play_after_start(void) {
    struct receiver *rx = make_fake_receiver(&g_log, &g_fake);
    assert(rx != NULL);
    assert(receiver_start(rx));

    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit_url(rx, RX_PLAY, "http://127.0.0.1:51000/stream-0.wav");

    assert(g_log.count == 2);
    assert(g_log.events[0].kind == RX_STREAM_START);
    assert(g_log.events[1].kind == RX_PLAY);
    assert(g_log.events[1].generation == g_log.events[0].generation);
    assert(g_log.events[1].generation > 0);
    assert(strcmp(g_log.events[1].url,
                  "http://127.0.0.1:51000/stream-0.wav") == 0);
    receiver_destroy(rx);
    assert(g_fake.destroy_calls == 1);
    printf("  play_after_start ok\n");
}

static void test_plan_example_sequence(void) {
    /* the documented assertion pattern from the implementation plan */
    struct event_log log = {0};
    struct fake_state fs;
    log_init(&log);
    memset(&fs, 0, sizeof(fs));
    receiver_t *receiver = make_fake_receiver(&log, &fs);
    assert(receiver_start(receiver));
    fake_receiver_emit(receiver, RX_STREAM_START);
    fake_receiver_emit(receiver, RX_PLAY);
    fake_receiver_emit(receiver, RX_FLUSH);
    fake_receiver_emit(receiver, RX_STOP);
    assert(log.count == 4);
    assert(log.events[0].kind == RX_STREAM_START);
    assert(log.events[1].kind == RX_PLAY);
    assert(log.events[2].generation > log.events[1].generation);
    assert(log.events[3].kind == RX_STOP);
    receiver_destroy(receiver);
    printf("  plan_example_sequence ok\n");
}

static void test_duplicate_stop_harmless(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit(rx, RX_PLAY);
    fake_receiver_emit(rx, RX_STOP);
    assert(!fake_receiver_emit_try(rx, RX_STOP)); /* duplicate terminal */

    assert(g_log.count == 3);
    assert(g_log.events[2].kind == RX_STOP);
    receiver_destroy(rx);
    printf("  duplicate_stop_harmless ok\n");
}

static void test_stop_while_idle_suppressed(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    assert(!fake_receiver_emit_try(rx, RX_STOP));
    assert(g_log.count == 0);

    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit(rx, RX_STOP);
    assert(g_log.count == 2);
    receiver_destroy(rx);
    printf("  stop_while_idle_suppressed ok\n");
}

static void test_duplicate_stream_start_ignored(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    assert(!fake_receiver_emit_try(rx, RX_STREAM_START));
    assert(g_log.count == 1);
    receiver_destroy(rx);
    printf("  duplicate_stream_start_ignored ok\n");
}

static void test_duplicate_play_ignored(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit_url(rx, RX_PLAY, "http://h/s1.wav");
    assert(!fake_receiver_emit_try(rx, RX_PLAY)); /* already playing */
    assert(g_log.count == 2);

    fake_receiver_emit(rx, RX_PAUSE);
    fake_receiver_emit_url(rx, RX_PLAY, "http://h/s1.wav"); /* resume */
    assert(g_log.count == 4);
    assert(g_log.events[2].kind == RX_PAUSE);
    assert(g_log.events[3].kind == RX_PLAY);
    assert(g_log.events[3].generation == g_log.events[1].generation);
    receiver_destroy(rx);
    printf("  duplicate_play_ignored ok\n");
}

static void test_flush_makes_prior_audio_stale(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit(rx, RX_PLAY);

    receiver_event_t audio;
    static int16_t samples[8];
    memset(&audio, 0, sizeof(audio));
    audio.kind = RX_AUDIO;
    audio.samples = samples;
    audio.frames = 4;
    audio.sample_rate = 44100;
    audio.channels = 2;
    assert(receiver_emit(rx, &audio));
    uint64_t gen1 = g_log.events[2].generation;

    fake_receiver_emit(rx, RX_FLUSH);
    uint64_t gen2 = g_log.events[3].generation;
    assert(gen2 > gen1);

    /* PCM tagged with the previous generation must be discarded */
    assert(!fake_receiver_emit_stale(rx, RX_AUDIO, gen1));
    audio.generation = gen1;
    assert(!receiver_emit(rx, &audio));
    assert(g_log.count == 4);
    receiver_destroy(rx);
    printf("  flush_makes_prior_audio_stale ok\n");
}

static void test_events_dropped_when_stopped(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    receiver_stop(rx);
    assert(!fake_receiver_emit_try(rx, RX_PLAY));
    assert(g_log.count == 1);

    /* restart allowed */
    assert(receiver_start(rx));
    fake_receiver_emit(rx, RX_STREAM_START);
    assert(g_log.count == 2);
    assert(g_log.events[1].generation > g_log.events[0].generation);
    receiver_destroy(rx);
    printf("  events_dropped_when_stopped ok\n");
}

static void test_rename_while_idle(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    receiver_update_name(rx, "Kitchen 2+");
    assert(g_fake.set_name_calls == 1);
    assert(strcmp(g_fake.last_name, "Kitchen 2+") == 0);
    assert(g_log.count == 0);
    receiver_destroy(rx);
    printf("  rename_while_idle ok\n");
}

static void test_volume_notify_no_loop(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    assert(receiver_set_volume(rx, 0.5));
    assert(g_fake.set_volume_calls == 1);
    assert(g_fake.last_volume == 0.5);
    assert(g_log.count == 0); /* must not re-emit RX_VOLUME */

    assert(receiver_notify(rx, RX_PLAY));
    assert(receiver_notify(rx, RX_PAUSE));
    assert(receiver_notify(rx, RX_STOP));
    assert(g_fake.notify_calls == 3);
    assert(g_log.count == 0); /* must not re-emit downstream events */

    assert(!receiver_notify(rx, RX_VOLUME)); /* not a downstream control */
    assert(!receiver_notify(rx, RX_AUDIO));
    receiver_destroy(rx);
    printf("  volume_notify_no_loop ok\n");
}

static void test_unsupported_operations(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    g_fake.support_volume = false;
    g_fake.support_notify = false;
    assert(!receiver_set_volume(rx, 0.5));
    assert(!receiver_notify(rx, RX_PLAY));
    receiver_destroy(rx);
    printf("  unsupported_operations ok\n");
}

static void test_start_failure_releases(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    g_fake.start_ok = false;
    assert(!receiver_start(rx));
    assert(!fake_receiver_emit_try(rx, RX_PLAY));
    receiver_stop(rx);   /* safe when not started */
    receiver_destroy(rx);
    printf("  start_failure_releases ok\n");
}

static struct receiver *g_remove_rx;
static uint64_t g_destroy_done_stamp;

static void *emitter_thread(void *arg) {
    receiver_t *rx = (receiver_t *) arg;
    fake_receiver_emit(rx, RX_STREAM_START);
    fake_receiver_emit(rx, RX_PLAY);
    fake_receiver_emit(rx, RX_AUDIO);
    return NULL;
}

static void *destroy_thread(void *arg) {
    receiver_t *rx = (receiver_t *) arg;
    receiver_destroy(rx);
    pthread_mutex_lock(&g_log.mutex);
    g_destroy_done_stamp = now_ns();
    pthread_cond_broadcast(&g_log.cond);
    pthread_mutex_unlock(&g_log.mutex);
    return NULL;
}

static void test_remove_while_audio_queued(void) {
    receiver_t *rx = make_fake_receiver(&g_log, &g_fake);
    assert(receiver_start(rx));
    g_remove_rx = rx;

    /* the application callback for AUDIO blocks; removal begins; the
     * callback is released; destroy must only complete afterwards */
    pthread_t emitter, destroyer;
    pthread_create(&emitter, NULL, emitter_thread, rx);
    log_wait_gate_entered(&g_log, RX_AUDIO);

    pthread_mutex_lock(&g_fake.mutex);
    g_fake.stop_gated = true;
    pthread_mutex_unlock(&g_fake.mutex);

    pthread_create(&destroyer, NULL, destroy_thread, rx);

    /* destroy reached backend stop while the callback was still running */
    pthread_mutex_lock(&g_fake.mutex);
    while (!g_fake.stop_entered) pthread_cond_wait(&g_fake.cond, &g_fake.mutex);
    pthread_mutex_unlock(&g_fake.mutex);

    log_release_gate(&g_log);       /* callback finishes */
    pthread_mutex_lock(&g_fake.mutex);
    g_fake.stop_permit = true;      /* backend stop completes */
    pthread_cond_broadcast(&g_fake.cond);
    pthread_mutex_unlock(&g_fake.mutex);

    pthread_join(emitter, NULL);
    pthread_join(destroyer, NULL);

    assert(g_log.count == 3);
    assert(g_log.events[2].kind == RX_AUDIO);
    assert(g_fake.destroy_calls == 1);
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.callback_done_stamp != 0);
    assert(g_destroy_done_stamp >= g_log.callback_done_stamp);
    pthread_mutex_unlock(&g_log.mutex);
    printf("  remove_while_audio_queued ok\n");
}

static void test_two_instances_isolated(void) {
    log_init(&g_log2);
    receiver_t *a = make_fake_receiver(&g_log, &g_fake);
    receiver_t *b = make_fake_receiver(&g_log2, &g_fake2);
    assert(receiver_start(a));
    assert(receiver_start(b));

    fake_receiver_emit(a, RX_STREAM_START);
    fake_receiver_emit(a, RX_PLAY);
    fake_receiver_emit(a, RX_FLUSH);
    fake_receiver_emit(b, RX_STREAM_START);
    fake_receiver_emit(b, RX_PLAY);

    assert(g_log.count == 3);
    assert(g_log2.count == 2);
    assert(g_log.events[2].generation == 2);  /* a advanced past flush */
    assert(g_log2.events[1].generation == 1); /* b unaffected */

    receiver_destroy(a);
    /* b still usable after a is gone */
    fake_receiver_emit(b, RX_STOP);
    assert(g_log2.count == 3);
    receiver_destroy(b);
    printf("  two_instances_isolated ok\n");
}

/*----------------------------------------------------------------------------*/
int main(void) {
    log_init(&g_log);
    log_init(&g_log2);
    memset(&g_fake, 0, sizeof(g_fake));
    memset(&g_fake2, 0, sizeof(g_fake2));

    test_play_after_start();      log_reset(&g_log);
    test_plan_example_sequence(); log_reset(&g_log);
    test_duplicate_stop_harmless(); log_reset(&g_log);
    test_stop_while_idle_suppressed(); log_reset(&g_log);
    test_duplicate_stream_start_ignored(); log_reset(&g_log);
    test_duplicate_play_ignored(); log_reset(&g_log);
    test_flush_makes_prior_audio_stale(); log_reset(&g_log);
    test_events_dropped_when_stopped(); log_reset(&g_log);
    test_rename_while_idle();     log_reset(&g_log);
    test_volume_notify_no_loop(); log_reset(&g_log);
    test_unsupported_operations(); log_reset(&g_log);
    test_start_failure_releases(); log_reset(&g_log);
    test_remove_while_audio_queued(); log_reset(&g_log);
    test_two_instances_isolated();

    printf("receiver_test: all tests passed\n");
    return 0;
}
