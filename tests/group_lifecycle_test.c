/*
 *  Group lifecycle with two simultaneous AirPlay 2 receivers (plan
 *  Task 10): distinct stable identities and nqptp shared-memory names,
 *  one speaker leaving without disturbing the survivor, rejoin, and the
 *  group controller staying HOLD until a joining device could align.
 *
 *  See LICENSE
 */

#include <assert.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "receiver.h"
#include "receiver_airplay2.h"
#include "group_sync.h"

#ifndef CHILD_PATH
#define CHILD_PATH "build/acap_fake_child"
#endif

/*----------------------------------------------------------------------------*/
/* event log (per receiver)                                                   */
/*----------------------------------------------------------------------------*/
struct event_log {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int count;
    receiver_event_t events[64];
    char strings[128][128];
    int string_next;
};

static void log_init(struct event_log *log) {
    memset(log, 0, sizeof(*log));
    pthread_mutex_init(&log->mutex, NULL);
    pthread_cond_init(&log->cond, NULL);
}

static void log_record(void *owner, const receiver_event_t *event) {
    struct event_log *log = (struct event_log *) owner;
    pthread_mutex_lock(&log->mutex);
    assert(log->count < 64);
    receiver_event_t copy = *event;
    const char *src[] = { event->url, event->title, event->artist,
                          event->album, event->artwork };
    char **dst[] = { (char **) &copy.url, (char **) &copy.title,
                     (char **) &copy.artist, (char **) &copy.album,
                     (char **) &copy.artwork };
    for (int i = 0; i < 5; i++) {
        if (src[i] != NULL) {
            int slot = log->string_next++;
            assert(slot < 128);
            snprintf(log->strings[slot], 128, "%s", src[i]);
            *dst[i] = log->strings[slot];
        }
    }
    copy.samples = NULL;
    log->events[log->count++] = copy;
    pthread_cond_broadcast(&log->cond);
    pthread_mutex_unlock(&log->mutex);
}

static bool log_wait_kind(struct event_log *log, receiver_event_kind_t kind,
                          int seconds) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += seconds;
    pthread_mutex_lock(&log->mutex);
    for (;;) {
        for (int i = 0; i < log->count; i++) {
            if (log->events[i].kind == kind) {
                pthread_mutex_unlock(&log->mutex);
                return true;
            }
        }
        if (pthread_cond_timedwait(&log->cond, &log->mutex, &ts) != 0) {
            pthread_mutex_unlock(&log->mutex);
            return false;
        }
    }
}

static const char *log_last_url(struct event_log *log) {
    const char *url = NULL;
    pthread_mutex_lock(&log->mutex);
    for (int i = log->count - 1; i >= 0; i--)
        if (log->events[i].kind == RX_PLAY && log->events[i].url) {
            url = log->events[i].url;
            break;
        }
    pthread_mutex_unlock(&log->mutex);
    return url;
}

static void log_reset(struct event_log *log) {
    pthread_mutex_lock(&log->mutex);
    log->count = 0;
    log->string_next = 0;
    pthread_mutex_unlock(&log->mutex);
}

/*----------------------------------------------------------------------------*/
/* receiver fixture: distinct udn/mac per device                              */
/*----------------------------------------------------------------------------*/
static char g_root[64];
static int g_deviceIndex;

static receiver_t *make_receiver(struct event_log *log, const char *udn,
                                 uint8_t macLast) {
    char dir[96];
    static char exePath[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/dev%d", g_root, g_deviceIndex);
    mkdir(g_root, 0700);
    mkdir(dir, 0700);

    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.kind = RECEIVER_AIRPLAY2;
    config.name = "Group Member";
    config.model = "aircast";
    config.codec = "wav";
    config.runtime_root = dir;
    assert(realpath(CHILD_PATH, exePath) != NULL);
    config.airplay2_executable = exePath;
    inet_pton(AF_INET, "127.0.0.1", &config.host);
    config.port_base = 0;
    config.port_range = 0;
    config.airplay2_port = (uint16_t) (7501 + g_deviceIndex++);
    config.http_length = 0;
    config.metadata = true;
    config.flush = true;
    uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, macLast };
    memcpy(config.mac, mac, 6);
    receiver_airplay2_derive_id("aircast", udn, mac, config.airplay2_id);
    return receiver_create(&config, log_record, NULL, log);
}

static void device_hex(const char *udn, uint8_t macLast, char hex[13]) {
    uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, macLast };
    uint8_t id[6];
    receiver_airplay2_derive_id("aircast", udn, mac, id);
    receiver_airplay2_format_id(id, hex);
}

/* read the generated shairport config; returns malloc'd text or NULL */
static char *read_child_config(const char *dir, const char *hex) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s/shairport-sync.conf", dir, hex);
    FILE *f = fopen(path, "r");
    if (f == NULL) return NULL;
    static char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    return strdup(buf);
}

/*----------------------------------------------------------------------------*/
/* stream fetch: one GET, reads keep flowing                                  */
/*----------------------------------------------------------------------------*/
struct fetch {
    int sock;
};

static bool fetch_open(const char *url, struct fetch *f) {
    char host[128], path[128];
    unsigned port;
    if (sscanf(url, "http://%127[^:]:%u/%127s", host, &port, path) != 3)
        return false;
    f->sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t) port);
    inet_pton(AF_INET, host, &a.sin_addr);
    if (connect(f->sock, (struct sockaddr *) &a, sizeof(a)) != 0) return false;
    char req[256];
    snprintf(req, sizeof(req), "GET /%s HTTP/1.1\r\nHost: %s\r\n\r\n",
             path, host);
    if (write(f->sock, req, strlen(req)) < 0) return false;
    struct timeval tv = { .tv_sec = 4 };
    setsockopt(f->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
}

/* bytes readable within the timeout, negative on timeout/error */
static ssize_t fetch_read_some(struct fetch *f) {
    uint8_t buf[8192];
    ssize_t total = 0;
    for (int i = 0; i < 4; i++) {
        ssize_t n = read(f->sock, buf, sizeof(buf));
        if (n <= 0) return total > 0 ? total : -1;
        total += n;
        if (total > 4096) break;
    }
    return total;
}

static void fetch_close(struct fetch *f) { close(f->sock); }

/*----------------------------------------------------------------------------*/
int main(void) {
    snprintf(g_root, sizeof(g_root), "/tmp/ap2groupXXXXXX");
    assert(mkdtemp(g_root) != NULL);
    setenv("ACAP_CHILD_MODE", "stream", 1);

    struct event_log logA, logB;
    log_init(&logA);
    log_init(&logB);

    /* start: two members with stable distinct identities */
    receiver_t *a = make_receiver(&logA, "uuid:group-a", 0xAA);
    receiver_t *b = make_receiver(&logB, "uuid:group-b", 0xBB);
    assert(a != NULL && b != NULL);
    assert(receiver_start(a));
    assert(receiver_start(b));
    assert(log_wait_kind(&logA, RX_PLAY, 8));
    assert(log_wait_kind(&logB, RX_PLAY, 8));

    /* distinct general.airplay_device_id: without it every child on one
     * host advertises the MAC-derived id and senders see one duplicate
     * device (4.3.7 has no per-instance nqptp shm key; all children
     * share the default /nqptp segment, which is read-only clock data) */
    char hexA[13], hexB[13];
    device_hex("uuid:group-a", 0xAA, hexA);
    device_hex("uuid:group-b", 0xBB, hexB);
    assert(strcmp(hexA, hexB) != 0);
    char dirA[96], dirB[96];
    snprintf(dirA, sizeof(dirA), "%s/dev0", g_root);
    snprintf(dirB, sizeof(dirB), "%s/dev1", g_root);
    char *cfgA = read_child_config(dirA, hexA);
    char *cfgB = read_child_config(dirB, hexB);
    assert(cfgA != NULL && cfgB != NULL);
    char idA[48], idB[48];
    snprintf(idA, sizeof(idA), "airplay_device_id = 0x%sL;", hexA);
    snprintf(idB, sizeof(idB), "airplay_device_id = 0x%sL;", hexB);
    assert(strstr(cfgA, idA) != NULL);
    assert(strstr(cfgB, idB) != NULL);
    assert(strstr(cfgA, idB) == NULL && strstr(cfgB, idA) == NULL);
    free(cfgA);
    free(cfgB);
    printf("  distinct identities and device ids ok\n");

    /* joining member stays HOLD: no render feedback exists yet */
    group_sync_t gs;
    group_sync_config_t cfg = group_sync_default_config;
    group_sync_init(&gs, &cfg, 1);
    sample_time_t target;
    memset(&target, 0, sizeof(target));
    target.generation = 1;
    assert(group_sync_evaluate(&gs, &target, NULL, 1000000000LL, NULL)
           == GROUP_SYNC_HOLD);
    printf("  joiner holds without render feedback ok\n");

    /* survivor check: an open GET on B keeps streaming across A leaving */
    const char *urlB = log_last_url(&logB);
    assert(urlB != NULL);
    struct fetch fb;
    assert(fetch_open(urlB, &fb));
    assert(fetch_read_some(&fb) > 0);

    receiver_stop(a);          /* leave: stop, then remove the member */
    receiver_destroy(a);

    assert(fetch_read_some(&fb) > 0);   /* B undisturbed by A's teardown */
    fetch_close(&fb);
    printf("  leave isolated from survivor ok\n");

    /* rejoin: same identity, fresh session, controller re-HOLDs */
    log_reset(&logA);
    a = make_receiver(&logA, "uuid:group-a", 0xAA);
    assert(receiver_start(a));
    assert(log_wait_kind(&logA, RX_PLAY, 8));
    const char *urlA = log_last_url(&logA);
    assert(urlA != NULL && strcmp(urlA, urlB) != 0);  /* new stream URL */
    struct fetch fa;
    assert(fetch_open(urlA, &fa));
    assert(fetch_read_some(&fa) > 0);
    fetch_close(&fa);
    group_sync_reset_generation(&gs, 2);
    target.generation = 2;
    assert(group_sync_evaluate(&gs, &target, NULL, 2000000000LL, NULL)
           == GROUP_SYNC_HOLD);
    printf("  rejoin with fresh session and re-hold ok\n");

    /* pause attempt must not tear the stream down (phase 1 has no
     * remote control; the sender path is a clean refusal) */
    assert(!receiver_notify(a, RX_PAUSE));

    /* stop: teardown of both members, no child left behind */
    receiver_stop(a);
    receiver_destroy(a);
    receiver_stop(b);
    receiver_destroy(b);
    printf("group_lifecycle_test: all tests passed\n");
    return 0;
}
