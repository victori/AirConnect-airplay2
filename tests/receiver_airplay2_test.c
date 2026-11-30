/*
 *  AirPlay 2 adapter tests — production parser/state machine/supervisor
 *  driven through a real fake child process and the ACAP socket boundary.
 *
 *  See LICENSE
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#include "receiver.h"
#include "receiver_airplay2.h"

#define CHILD_PATH "build/acap_fake_child"

/*----------------------------------------------------------------------------*/
/* event log                                                                  */
/*----------------------------------------------------------------------------*/
struct event_log {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int count;
    receiver_event_t events[64];
    char strings[256][128];
    int string_next;
};

static struct event_log g_log;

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
            assert(slot < 256);
            snprintf(log->strings[slot], 128, "%s", src[i]);
            *dst[i] = log->strings[slot];
        }
    }
    copy.samples = NULL;
    log->events[log->count++] = copy;
    pthread_cond_broadcast(&log->cond);
    pthread_mutex_unlock(&log->mutex);
}

/* wait until the log holds at least n events; returns actual count */
static int log_wait(struct event_log *log, int n, int seconds) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += seconds;
    pthread_mutex_lock(&log->mutex);
    while (log->count < n) {
        if (pthread_cond_timedwait(&log->cond, &log->mutex, &ts) != 0) break;
    }
    int count = log->count;
    pthread_mutex_unlock(&log->mutex);
    return count;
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

/*----------------------------------------------------------------------------*/
/* receiver fixture                                                           */
/*----------------------------------------------------------------------------*/
static char g_root[64];
static int g_deviceIndex;

static bool g_metadata = true;
static uint16_t g_port = 0;   /* fixture: fixed HTTP port (0=auto) */
static bool g_zero_ap2 = false;
static struct event_log g_log2;
static struct event_log *g_make_log;   /* fixture: per-receiver log */
static const char *g_uuid = "uuid:test-device";
static bool g_flush = true;   /* fixture toggle: config.flush */

static receiver_t *make_receiver(void) {
    char dir[96];
    static char exePath[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/aircast", g_root);
    mkdir(g_root, 0700);
    mkdir(dir, 0700);

    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.kind = RECEIVER_AIRPLAY2;
    config.name = "Kitchen+";
    config.model = "aircast";
    config.codec = "wav";
    config.runtime_root = dir;
    assert(realpath(CHILD_PATH, exePath) != NULL);
    config.airplay2_executable = exePath;
    inet_pton(AF_INET, "127.0.0.1", &config.host);
    config.port_base = g_port;
    config.port_range = g_port ? 1 : 0;
    config.airplay2_port = g_zero_ap2 ? 0
                                       : (uint16_t) (7301 + g_deviceIndex++);
    config.http_length = 0;
    config.metadata = g_metadata;
    config.flush = g_flush;
    uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    memcpy(config.mac, mac, 6);
    receiver_airplay2_derive_id("aircast", g_uuid, mac, config.airplay2_id);
    return receiver_create(&config, log_record, NULL,
                           g_make_log ? g_make_log : &g_log);
}

static void set_mode(const char *mode) {
    if (mode == NULL) unsetenv("ACAP_CHILD_MODE");
    else setenv("ACAP_CHILD_MODE", mode, 1);
}

/*----------------------------------------------------------------------------*/
/* tests                                                                      */
/*----------------------------------------------------------------------------*/
static void log_reset(void) {
    pthread_mutex_lock(&g_log.mutex);
    g_log.count = 0;
    g_log.string_next = 0;
    pthread_mutex_unlock(&g_log.mutex);
}

/* forward: defined with the fetch helpers below */
static long fetch_wav_body(const char *url, uint8_t *out, size_t cap);

/* audit 2026-11-30 #1: two PCM records coalesced into one read must both
 * deliver their exact bytes; the old reader compacted the parser buffer
 * over rec.pcm before dispatch */
static void test_coalesced_records_exact_payload(void) {
    set_mode("coalesce");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 2, 8) >= 2);
    pthread_mutex_lock(&g_log.mutex);
    char url[192];
    snprintf(url, sizeof(url), "%s", g_log.events[1].url);
    pthread_mutex_unlock(&g_log.mutex);

    uint8_t body[2048];
    long got = fetch_wav_body(url, body, sizeof(body));
    assert(got >= 44 + 800);
    assert(memcmp(body, "RIFF", 4) == 0);
    for (int i = 0; i < 400; i++)
        assert(body[44 + i] == (uint8_t) (i * 7 + 11));
    for (int i = 0; i < 400; i++)
        assert(body[44 + 400 + i] == (uint8_t) (255 - i * 13));

    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  coalesced_records_exact_payload ok\n");
}

/* audit #2: automatic ports must be real and distinct, not the 5000
 * fallback produced by the truncated getsockname length */
static void test_auto_service_ports(void) {
    set_mode("basic");
    g_zero_ap2 = true;
    receiver_t *rx1, *rx2;
    g_uuid = "uuid:auto-port-a";
    rx1 = make_receiver();
    g_uuid = "uuid:auto-port-b";
    rx2 = make_receiver();
    assert(rx1 != NULL && rx2 != NULL);
    assert(receiver_start(rx1));
    assert(receiver_start(rx2));

    unsigned p1 = 0, p2 = 0;
    struct { const char *uuid; unsigned *out; } want[2] = {
        { "uuid:auto-port-a", &p1 }, { "uuid:auto-port-b", &p2 } };
    for (int w = 0; w < 2; w++) {
        uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
        uint8_t id[6];
        char hex[13];
        receiver_airplay2_derive_id("aircast", want[w].uuid, mac, id);
        receiver_airplay2_format_id(id, hex);
        char path[512];
        snprintf(path, sizeof(path), "%s/aircast/%s/shairport-sync.conf",
                 g_root, hex);
        char cfg[8192];
        for (int waited = 0; waited < 40 && *want[w].out == 0; waited++) {
            FILE *f = fopen(path, "r");
            if (f != NULL) {
                size_t n = fread(cfg, 1, sizeof(cfg) - 1, f);
                cfg[n] = 0;
                fclose(f);
                char *pp = strstr(cfg, "port = ");
                if (pp != NULL) *want[w].out = (unsigned) atoi(pp + 7);
            }
            usleep(100000);
        }
        assert(*want[w].out != 0);
    }
    assert(p1 != p2);
    receiver_stop(rx1); receiver_destroy(rx1);
    receiver_stop(rx2); receiver_destroy(rx2);
    g_uuid = "uuid:test-device";
    g_zero_ap2 = false;
    printf("  auto_service_ports ok\n");
}

/* audit #3: a child that dies before its first IPC connect must be
 * reaped and respawned, not waited on forever */
static void test_child_exit_before_connect(void) {
    set_mode("preconnect_exit");
    char marker[128];
    snprintf(marker, sizeof(marker), "%s/first-died", g_root);
    unlink(marker);
    setenv("ACAP_CHILD_FILE", marker, 1);

    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    /* first launch exits before connecting; the respawn behaves basic */
    bool streamed = log_wait_kind(&g_log, RX_STREAM_START, 10);
    unsetenv("ACAP_CHILD_FILE");
    assert(streamed && "bridge must respawn a pre-connect child death");
    receiver_stop(rx);
    receiver_destroy(rx);
    unlink(marker);
    printf("  child_exit_before_connect ok\n");
}

/* audit #4: a silent stalled -V probe must be cut off at the deadline,
 * never wedge receiver_start in a blocking read */
static void test_silent_version_deadline(void) {
    set_mode("hangv");
    receiver_t *rx = make_receiver();
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(!receiver_start(rx));
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 +
              (t1.tv_nsec - t0.tv_nsec) / 1000000;
    assert(ms >= 9000 && ms < 13000);   /* deadline + scheduling slack */
    receiver_destroy(rx);
    printf("  silent_version_deadline ok (%ld ms)\n", ms);
}

/* audit #5: BEGIN without FORMAT is rejected; the following valid
 * FORMAT+BEGIN still establishes the session */
static void test_begin_requires_format(void) {
    set_mode("begin_nofmt");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 1, 8));
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.events[0].kind == RX_ERROR);
    pthread_mutex_unlock(&g_log.mutex);
    /* RX_STOP is deduped by the core: no session was ever active */
    assert(log_wait(&g_log, 3, 8));
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.events[1].kind == RX_STREAM_START);
    assert(g_log.events[2].kind == RX_PLAY);
    pthread_mutex_unlock(&g_log.mutex);
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  begin_requires_format ok\n");
}

/* audit #5: unsupported FORMAT mid-stream releases the live HTTP source
 * and a following valid session carries the new payload */
static void test_bad_format_midstream(void) {
    set_mode("badformat");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 6, 10));
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.events[0].kind == RX_STREAM_START);
    assert(g_log.events[1].kind == RX_PLAY);
    assert(g_log.events[2].kind == RX_ERROR);
    assert(g_log.events[3].kind == RX_STOP);
    assert(g_log.events[4].kind == RX_STREAM_START);
    assert(g_log.events[5].kind == RX_PLAY);
    char url1[192], url2[192];
    snprintf(url1, sizeof(url1), "%s", g_log.events[1].url);
    snprintf(url2, sizeof(url2), "%s", g_log.events[5].url);
    pthread_mutex_unlock(&g_log.mutex);

    uint8_t body[2048];
    long got = fetch_wav_body(url2, body, sizeof(body));
    assert(got >= 44 + 400);
    for (int i = 0; i < 400; i++)
        assert(body[44 + i] == (uint8_t) (i * 101 + 101));
    /* the rejected generation's source is gone: no bytes on the old URL */
    assert(fetch_wav_body(url1, body, sizeof(body)) == -1);

    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  bad_format_midstream ok\n");
}

/* audit #7: a rename during an active session must not exempt that
 * child's next crash from the restart budget */
static void test_rename_active_keeps_budget(void) {
    set_mode("crashonfile");
    char marker[128];
    snprintf(marker, sizeof(marker), "%s/crash-now", g_root);
    unlink(marker);
    setenv("ACAP_CHILD_FILE", marker, 1);

    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 8));
    receiver_update_name(rx, "Renamed Active");
    usleep(300000);
    int fd = open(marker, O_CREAT | O_WRONLY, 0600);   /* kill the child */
    assert(fd >= 0);
    close(fd);

    int starts = 0;
    for (int waited = 0; waited < 300 && starts < 4; waited++) {
        usleep(100000);
        pthread_mutex_lock(&g_log.mutex);
        starts = 0;
        for (int i = 0; i < g_log.count; i++)
            if (g_log.events[i].kind == RX_STREAM_START) starts++;
        pthread_mutex_unlock(&g_log.mutex);
    }
    /* budget {1,2,4}s: c1 crashes, restarts 1..3 spawn c2..c4, the fourth
     * crash gives up; an exempted first crash would produce a fifth */
    sleep(4);
    pthread_mutex_lock(&g_log.mutex);
    starts = 0;
    for (int i = 0; i < g_log.count; i++)
        if (g_log.events[i].kind == RX_STREAM_START) starts++;
    pthread_mutex_unlock(&g_log.mutex);
    unsetenv("ACAP_CHILD_FILE");
    assert(starts == 4);
    receiver_stop(rx);
    receiver_destroy(rx);
    unlink(marker);
    printf("  rename_active_keeps_budget ok\n");
}

/* review 2026-11-30: the operator-rename restart of an idle child must
 * respawn for free; a crashed child afterwards still gets all 3 slots */
static void test_idle_rename_is_free(void) {
    set_mode("idlehold");
    char marker[128];
    snprintf(marker, sizeof(marker), "%s/crash-after-rename", g_root);
    unlink(marker);
    setenv("ACAP_CHILD_FILE", marker, 1);

    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 8));
    assert(log_wait_kind(&g_log, RX_STOP, 8));   /* END -> idle, alive */
    receiver_update_name(rx, "Idle Renamed");    /* budget-free restart */

    usleep(500000);                              /* respawn connected */
    int fd = open(marker, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);

    /* c1 ENDs; rename respawns c2 for free; marker kills c2..c5 through
     * the 3 budget slots; a rename that ate a slot would stop at 4 */
    int starts = 0;
    for (int waited = 0; waited < 400 && starts < 5; waited++) {
        usleep(100000);
        pthread_mutex_lock(&g_log.mutex);
        starts = 0;
        for (int i = 0; i < g_log.count; i++)
            if (g_log.events[i].kind == RX_STREAM_START) starts++;
        pthread_mutex_unlock(&g_log.mutex);
    }
    sleep(4);
    pthread_mutex_lock(&g_log.mutex);
    starts = 0;
    for (int i = 0; i < g_log.count; i++)
        if (g_log.events[i].kind == RX_STREAM_START) starts++;
    pthread_mutex_unlock(&g_log.mutex);
    unsetenv("ACAP_CHILD_FILE");
    assert(starts == 5);
    receiver_stop(rx);
    receiver_destroy(rx);
    unlink(marker);
    printf("  idle_rename_is_free ok\n");
}

/* audit #6: stop racing an active reader must stay race-free
 * (run this suite under SAN=1 / TSAN=1) */
static void test_stop_active_stream_cycles(void) {
    set_mode("stream");
    for (int cycle = 0; cycle < 6; cycle++) {
        receiver_t *rx1 = make_receiver();
        receiver_t *duplicate = make_receiver();
        g_uuid = "uuid:surviving-device";
        g_make_log = &g_log2;
        receiver_t *rx2 = make_receiver();
        g_make_log = NULL;
        g_uuid = "uuid:test-device";
        assert(receiver_start(rx1));
        assert(!receiver_start(duplicate));
        receiver_destroy(duplicate);
        assert(receiver_start(rx2));
        assert(log_wait_kind(&g_log, RX_PLAY, 8));
        assert(log_wait_kind(&g_log2, RX_PLAY, 8));

        pthread_mutex_lock(&g_log2.mutex);
        char url2[192];
        snprintf(url2, sizeof(url2), "%s", g_log2.events[1].url);
        pthread_mutex_unlock(&g_log2.mutex);

        receiver_stop(rx1);         /* reader mid-poll on connFd while
                                     * rx2 keeps streaming */
        receiver_destroy(rx1);      /* frees fds rx2 may have recycled */
        uint8_t body[2048];
        assert(fetch_wav_body(url2, body, sizeof(body)) >= 44 + 400);
        receiver_stop(rx2);
        receiver_destroy(rx2);
        log_reset();
        pthread_mutex_lock(&g_log2.mutex);
        g_log2.count = 0;
        g_log2.string_next = 0;
        pthread_mutex_unlock(&g_log2.mutex);
    }
    printf("  stop_active_stream_cycles ok\n");
}

static void test_missing_executable(void) {
    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(rx != NULL);
    /* replace the executable with a nonexistent absolute path */
    /* create() validated the given path; start must fail cleanly */
    receiver_destroy(rx);

    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.kind = RECEIVER_AIRPLAY2;
    config.name = "Kitchen+";
    config.codec = "wav";
    config.runtime_root = g_root;
    config.airplay2_executable = "/nonexistent/shairport-sync";
    inet_pton(AF_INET, "127.0.0.1", &config.host);
    config.airplay2_port = 7401;
    rx = receiver_create(&config, log_record, NULL, &g_log);
    assert(rx != NULL);
    assert(!receiver_start(rx));
    receiver_destroy(rx);
    printf("  missing_executable ok\n");
}

static void test_relative_path_rejected(void) {
    receiver_config_t config;
    memset(&config, 0, sizeof(config));
    config.kind = RECEIVER_AIRPLAY2;
    config.name = "Kitchen+";
    config.codec = "wav";
    config.runtime_root = g_root;
    config.airplay2_executable = "acap_fake_child"; /* not absolute */
    inet_pton(AF_INET, "127.0.0.1", &config.host);
    config.airplay2_port = 7402;
    assert(receiver_create(&config, log_record, NULL, &g_log) == NULL);
    printf("  relative_path_rejected ok\n");
}

/* fetch the complete WAV body (header + samples) of a stream URL;
 * returns the body length, or -1 when the source is already gone */
static long fetch_wav_body(const char *url, uint8_t *out, size_t cap) {
    const char *p = strstr(url, "://");
    if (p == NULL) return -1;
    p += 3;
    const char *slash = strchr(p, '/');
    if (slash == NULL) return -1;
    int port = atoi(strrchr(p, ':') + 1);
    char path[128];
    snprintf(path, sizeof(path), "%s", slash);

    int fd = -1;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000 };
    for (int i = 0; i < 40; i++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t) port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0) break;
        close(fd);
        fd = -1;
        nanosleep(&ts, NULL);
    }
    if (fd < 0) return -1;
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                     path);
    assert(write(fd, req, (size_t) n) == n);

    uint8_t raw[16384];
    size_t total = 0;
    while (total < sizeof(raw)) {
        ssize_t got = read(fd, raw + total, 1);
        if (got < 0) { if (errno == EINTR) continue; break; }
        if (got == 0) break;
        total += (size_t) got;
    }
    close(fd);
    char *hdr = (char *) memmem(raw, total, "\r\n\r\n", 4);
    if (hdr == NULL || strstr((char *) raw, "200") == NULL) return -1;
    size_t body = total - (size_t) (hdr + 4 - (char *) raw);
    if (body > cap) body = cap;
    memcpy(out, hdr + 4, body);
    return (long) body;
}

static void fetch_head_check(const char *url, bool expectRiff) {
    const char *p = strstr(url, "://");
    assert(p != NULL);
    p += 3;
    const char *slash = strchr(p, '/');
    assert(slash != NULL);
    int port = atoi(strrchr(p, ':') + 1);
    char path[128];
    snprintf(path, sizeof(path), "%s", slash);

    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000 };
    int fd = -1;
    for (int i = 0; i < 40; i++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t) port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0) break;
        close(fd);
        fd = -1;
        nanosleep(&ts, NULL);
    }
    assert(fd >= 0);
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                     path);
    assert(write(fd, req, (size_t) n) == n);
    char buf[8192];
    size_t total = 0;
    bool headerDone = false;
    uint8_t riff[4] = {0};
    while (total < sizeof(buf) - 1) {
        ssize_t got = read(fd, buf + total, 1);
        if (got <= 0) break;
        total += (size_t) got;
        buf[total] = 0;
        if (!headerDone && strstr(buf, "\r\n\r\n") != NULL) headerDone = true;
        if (headerDone && total >= (size_t) (strstr(buf, "\r\n\r\n") - buf) + 4 + 4) {
            const char *body = strstr(buf, "\r\n\r\n") + 4;
            memcpy(riff, body, 4);
            break;
        }
    }
    close(fd);
    assert(strstr(buf, "200") != NULL);
    if (expectRiff) assert(memcmp(riff, "RIFF", 4) == 0);
}

static void test_basic_playback(void) {
    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(rx != NULL);
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 2, 8) >= 2);
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.events[0].kind == RX_STREAM_START);
    assert(g_log.events[1].kind == RX_PLAY);
    assert(g_log.events[1].url != NULL);
    assert(strstr(g_log.events[1].url, "/stream-") != NULL);
    assert(strstr(g_log.events[1].url, ".wav") != NULL);
    char url[192];
    snprintf(url, sizeof(url), "%s", g_log.events[1].url);
    pthread_mutex_unlock(&g_log.mutex);

    fetch_head_check(url, true);

    assert(log_wait_kind(&g_log, RX_STOP, 10));
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  basic_playback ok\n");
}

static const char *kind_name(receiver_event_kind_t k) {
    switch (k) {
    case RX_STREAM_START: return "STREAM_START";
    case RX_AUDIO: return "AUDIO";
    case RX_PLAY: return "PLAY";
    case RX_PAUSE: return "PAUSE";
    case RX_FLUSH: return "FLUSH";
    case RX_STOP: return "STOP";
    case RX_VOLUME: return "VOLUME";
    case RX_METADATA: return "METADATA";
    case RX_ERROR: return "ERROR";
    default: return "?";
    }
}

static void log_dump(struct event_log *log) {
    pthread_mutex_lock(&log->mutex);
    for (int i = 0; i < log->count; i++) {
        fprintf(stderr, "  ev[%d]=%s gen=%llu url=%s\n", i,
                kind_name(log->events[i].kind),
                (unsigned long long) log->events[i].generation,
                log->events[i].url != NULL ? log->events[i].url : "-");
    }
    pthread_mutex_unlock(&log->mutex);
}

static void test_flush_boundary(void) {
    set_mode("flush");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    if (log_wait(&g_log, 5, 10) < 5) {
        log_dump(&g_log);
        assert(false && "flush sequence incomplete");
    }

    int kinds[8];
    unsigned long long gens[8];
    char url1[192] = "", url2[192] = "";
    int count;
    pthread_mutex_lock(&g_log.mutex);
    count = g_log.count;
    for (int i = 0; i < count && i < 8; i++) {
        kinds[i] = (int) g_log.events[i].kind;
        gens[i] = g_log.events[i].generation;
        if (i == 1 && g_log.events[i].url) strcpy(url1, g_log.events[i].url);
        if (i == 3 && g_log.events[i].url) strcpy(url2, g_log.events[i].url);
    }
    pthread_mutex_unlock(&g_log.mutex);
    if (count < 5 || kinds[0] != RX_STREAM_START || kinds[1] != RX_PLAY ||
        kinds[2] != RX_FLUSH || kinds[3] != RX_PLAY || kinds[4] != RX_STOP) {
        log_dump(&g_log);
        assert(false && "unexpected flush sequence");
    }
    /* the replacement session must carry a new URL and generation */
    assert(gens[3] > gens[1]);
    assert(url1[0] != 0 && url2[0] != 0);
    assert(strcmp(url1, url2) != 0);

    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  flush_boundary ok\n");
}

static void test_child_crash_reports_and_restarts(void) {
    set_mode("crash");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_ERROR, 6));

    /* bounded recovery: a second session must begin within the 1 s delay */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int starts = 0;
    for (int elapsed = 0; elapsed < 8 && starts < 2; elapsed++) {
        pthread_mutex_lock(&g_log.mutex);
        starts = 0;
        for (int i = 0; i < g_log.count; i++) {
            if (g_log.events[i].kind == RX_STREAM_START) starts++;
        }
        pthread_mutex_unlock(&g_log.mutex);
        if (starts >= 2) break;
        sleep(1);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        elapsed = (int) (t1.tv_sec - t0.tv_sec);
    }
    assert(starts >= 2);

    /* the restarted session must actually reach PLAY with a fresh URL:
     * regression guard for child/pipeline generation divergence */
    int plays = 0;
    char firstUrl[192] = "", lastUrl[192] = "";
    for (int waited = 0; waited < 8 && plays < 2; waited++) {
        pthread_mutex_lock(&g_log.mutex);
        plays = 0;
        for (int i = 0; i < g_log.count; i++) {
            if (g_log.events[i].kind == RX_PLAY && g_log.events[i].url) {
                plays++;
                if (plays == 1) strcpy(firstUrl, g_log.events[i].url);
                strcpy(lastUrl, g_log.events[i].url);
            }
        }
        pthread_mutex_unlock(&g_log.mutex);
        if (plays < 2) sleep(1);
    }
    if (plays < 2) log_dump(&g_log);
    assert(plays >= 2);
    assert(firstUrl[0] && lastUrl[0] && strcmp(firstUrl, lastUrl) != 0);

    struct timespec t2, t3;
    clock_gettime(CLOCK_MONOTONIC, &t2);
    receiver_stop(rx);
    clock_gettime(CLOCK_MONOTONIC, &t3);
    assert(t3.tv_sec - t2.tv_sec <= 3); /* child reaped promptly */
    receiver_destroy(rx);
    printf("  child_crash_reports_and_restarts ok\n");
}

static void test_partial_header_assembled(void) {
    set_mode("partial");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 2, 8) >= 2);
    assert(log_wait_kind(&g_log, RX_STOP, 8));
    pthread_mutex_lock(&g_log.mutex);
    assert(g_log.events[0].kind == RX_STREAM_START);
    assert(g_log.events[1].kind == RX_PLAY);
    pthread_mutex_unlock(&g_log.mutex);
    receiver_destroy(rx);
    printf("  partial_header_assembled ok\n");
}

static void test_garbage_fails_session(void) {
    set_mode("garbage");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_ERROR, 5));
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  garbage_fails_session ok\n");
}

static void test_bad_version_rejected(void) {
    set_mode("badv");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_ERROR, 5));
    pthread_mutex_lock(&g_log.mutex);
    for (int i = 0; i < g_log.count; i++) {
        assert(g_log.events[i].kind != RX_STREAM_START); /* no session */
    }
    pthread_mutex_unlock(&g_log.mutex);
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  bad_version_rejected ok\n");
}

static void test_metadata_volume_and_title(void) {
    set_mode("meta");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_VOLUME, 6));
    assert(log_wait_kind(&g_log, RX_METADATA, 8));

    int volumes = 0;
    bool titleSeen = false;
    const char *lastArtist = NULL;
    double lastVolume = -1;
    /* the child writes pvol/mdst/mast in one burst; the first METADATA
     * wake-up can precede the artist event, so settle before asserting */
    for (int round = 0; round < 40; round++) {
        pthread_mutex_lock(&g_log.mutex);
        volumes = 0; titleSeen = false; lastArtist = NULL; lastVolume = -1;
        for (int i = 0; i < g_log.count; i++) {
            if (g_log.events[i].kind == RX_VOLUME) {
                volumes++;
                lastVolume = g_log.events[i].volume;
            }
            if (g_log.events[i].kind == RX_METADATA &&
                g_log.events[i].title != NULL &&
                strcmp(g_log.events[i].title, "Never Gonna Give You Up") == 0) {
                titleSeen = true;
            }
            if (g_log.events[i].kind == RX_METADATA &&
                g_log.events[i].artist != NULL) {
                lastArtist = g_log.events[i].artist;
            }
        }
        pthread_mutex_unlock(&g_log.mutex);
        if (titleSeen && lastArtist != NULL &&
            strcmp(lastArtist, "Take On Me") == 0) break;
        usleep(50000);
    }
    if (!titleSeen || lastArtist == NULL) log_dump(&g_log);
    assert(volumes >= 1);
    assert(lastVolume == 0.5); /* -15 dB -> slider 0.5 */
    assert(titleSeen);
    /* malformed base64 and length-mismatched items were dropped: the
     * last artist ever reported is the one valid mast item */
    assert(lastArtist != NULL && strcmp(lastArtist, "Take On Me") == 0);

    assert(log_wait_kind(&g_log, RX_STOP, 8)); /* malformed item survived */
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  metadata_volume_and_title ok\n");
}

/* metadata=false must silence the metadata thread entirely: the child
 * still writes the FIFO, but no RX_METADATA/RX_VOLUME may surface */
static void test_metadata_disabled_silence(void) {
    g_metadata = false;
    set_mode("meta");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 8));
    usleep(500000); /* the meta child writes metadata within ms of BEGIN */
    pthread_mutex_lock(&g_log.mutex);
    int meta = 0, vol = 0;
    for (int i = 0; i < g_log.count; i++) {
        if (g_log.events[i].kind == RX_METADATA) meta++;
        if (g_log.events[i].kind == RX_VOLUME) vol++;
    }
    pthread_mutex_unlock(&g_log.mutex);
    if (meta || vol) log_dump(&g_log);
    assert(meta == 0 && vol == 0);
    receiver_stop(rx);
    receiver_destroy(rx);
    g_metadata = true;
    printf("  metadata_disabled_silence ok\n");
}

static void test_volume_normalization(void) {
    double v;
    assert(receiver_airplay2_normalize_volume(-144.0, &v) && v == 0.0);
    assert(receiver_airplay2_normalize_volume(-30.0, &v) && v == 0.0);
    assert(receiver_airplay2_normalize_volume(-15.0, &v) && v == 0.5);
    assert(receiver_airplay2_normalize_volume(0.0, &v) && v == 1.0);
    assert(receiver_airplay2_normalize_volume(-20.0, &v) &&
           fabs(v - 1.0 / 3.0) < 1e-9);
    assert(!receiver_airplay2_normalize_volume(NAN, &v));
    assert(!receiver_airplay2_normalize_volume(INFINITY, &v));
    printf("  volume_normalization ok\n");
}

static void test_id_derivation(void) {
    uint8_t mac[6] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    uint8_t a[6], b[6], c[6];
    receiver_airplay2_derive_id("aircast", "uuid:one", mac, a);
    receiver_airplay2_derive_id("aircast", "uuid:one", mac, b);
    receiver_airplay2_derive_id("aircast", "uuid:two", mac, c);
    assert(memcmp(a, b, 6) == 0);
    assert(memcmp(a, c, 6) != 0);
    assert((a[0] & 0x02) != 0);  /* locally administered */
    assert((a[0] & 0x01) == 0);  /* unicast */

    char hex[13];
    receiver_airplay2_format_id(a, hex);
    uint8_t back[6];
    assert(receiver_airplay2_parse_id(hex, back));
    assert(memcmp(back, a, 6) == 0);
    assert(!receiver_airplay2_parse_id("zz1234567890", back));
    printf("  id_derivation ok\n");
}

static void test_config_file_contents(void) {
    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));

    /* the ID for this device is deterministic from the fixture */
    uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t id[6];
    receiver_airplay2_derive_id("aircast", "uuid:test-device", mac, id);
    char hex[13];
    receiver_airplay2_format_id(id, hex);
    char path[256];
    snprintf(path, sizeof(path), "%s/aircast/%s/shairport-sync.conf",
             g_root, hex);

    FILE *f = fopen(path, "r");
    assert(f != NULL && "per-device receiver config must exist");
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    assert(strstr(buf, "Kitchen+") != NULL);
    {   /* the key the pinned receiver actually consumes (4.3.7) */
        char want[64];
        snprintf(want, sizeof(want), "airplay_device_id = 0x%sL;", hex);
        assert(strstr(buf, want) != NULL);
    }
    assert(strstr(buf, "nqptp_shared_memory_interface_name") == NULL);
    assert(strstr(buf, "ignore_volume_control") != NULL);
    char pipeSetting[512];
    snprintf(pipeSetting, sizeof(pipeSetting), "pipe_name = \"%s/aircast/%s/metadata\";", g_root, hex);
    assert(strstr(buf, pipeSetting) != NULL);
    assert(strstr(buf, "enabled = \"yes\";") != NULL);
    assert(strstr(buf, "output_backend") != NULL);

    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  config_file_contents ok\n");
}

static void test_remove_during_stream(void) {
    set_mode("stream");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait(&g_log, 2, 8) >= 2); /* streaming now */

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    receiver_destroy(rx); /* must reap child and join threads */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(t1.tv_sec - t0.tv_sec <= 5);
    printf("  remove_during_stream ok (%lds)\n", t1.tv_sec - t0.tv_sec);
}

static void test_unsupported_sender_controls(void) {
    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    /* the fake child exposes no remote control facility: the adapter must
     * report unsupported, not pretend */
    assert(!receiver_set_volume(rx, 0.5));
    assert(!receiver_notify(rx, RX_PAUSE));
    receiver_destroy(rx);
    printf("  unsupported_sender_controls ok\n");
}

/*----------------------------------------------------------------------------*/
static void test_maxchunk_accepted(void) {
    /* the ACAP patch emits play() chunks of 16384 stereo frames; the
     * parser once rejected them (>8192 guard) and killed real children
     * (architect review F1) */
    set_mode("maxchunk");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 6));
    /* framing failure would emit RX_ERROR and restart the child */
    assert(!log_wait_kind(&g_log, RX_ERROR, 2));
    receiver_destroy(rx);
    printf(" maxchunk_accepted ok\n");
}

static void test_flush_disabled_keeps_mapping(void) {
    /* flush-disabled parity keeps the stream URL alive across a child
     * flush; the child restarts its frame index, so the adapter must
     * rebase it onto the stream's frame domain or the mapping never
     * re-locks after the flush (review regression) */
    g_flush = false;
    set_mode("timedflush");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 6));

    sample_time_t st;
    bool ok = false;
    for (int waited = 0; waited < 600 && !ok; waited++) {
        ok = receiver_stream_position(rx, RX_POSITION_WRITTEN, &st, NULL);
        if (!ok) usleep(10000);   /* 10 ms: the window is sub-second */
    }
    g_flush = true;
    assert(ok);
    /* stream kept: same generation all along, no re-lock */
    assert(st.clock_epoch == 0);
    assert(st.uncertainty_ns < 5000000);
    receiver_destroy(rx);
    printf(" flush_disabled_keeps_mapping ok\n");
}

static void test_timed_position_mapping(void) {
    set_mode("timed");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 6));

    sample_time_t st;
    uint64_t queued = 0;
    bool ok = false;
    for (int waited = 0; waited < 6 && !ok; waited++) {
        ok = receiver_stream_position(rx, RX_POSITION_WRITTEN, &st, &queued);
        if (!ok) sleep(1);
    }
    assert(ok);
    assert(st.clock_epoch == 0);
    assert(st.source_frame_index > 431);
    assert(st.uncertainty_ns < 5000000);   /* child schedule is exact */

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t now_ns = (int64_t) now.tv_sec * 1000000000LL + now.tv_nsec;
    /* scheduled 250 ms ahead of process start; the child runs faster than
     * real time, so the newest written frame is predicted in the future */
    assert(st.source_presentation_ns > now_ns - 500000000);
    assert(st.source_presentation_ns < now_ns + 3500000000);

    sample_time_t st2;
    assert(receiver_stream_position(rx, RX_POSITION_SENT, &st2, &queued));
    assert(st2.source_frame_index <= st.source_frame_index);

    receiver_destroy(rx);
    printf(" timed_position_mapping ok\n");
}

static void test_untimed_has_no_position(void) {
    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 6));
    sample_time_t st;
    assert(!receiver_stream_position(rx, RX_POSITION_WRITTEN, &st, NULL));
    receiver_destroy(rx);
    printf("  untimed_has_no_position ok\n");
}

static void test_timed_jump_bumps_epoch(void) {
    set_mode("timedjump");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 6));
    sample_time_t st;
    bool seen = false;
    for (int waited = 0; waited < 10 && !seen; waited++) {
        if (receiver_stream_position(rx, RX_POSITION_WRITTEN, &st, NULL) &&
            st.clock_epoch >= 1) seen = true;
        else sleep(1);
    }
    assert(seen);
    assert(st.clock_epoch == 1);
    receiver_destroy(rx);
    printf("  timed_jump_bumps_epoch ok\n");
}

/*----------------------------------------------------------------------------*/
/* wire-valid zero-frame PCM is a protocol error: session fails cleanly
 * (ERROR+STOP) and never reaches PLAY (audit N9/I2) */
static void test_zero_frame_rejected(void) {
    set_mode("zeroframe");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_ERROR, 5));
    assert(log_wait_kind(&g_log, RX_STOP, 2));
    pthread_mutex_lock(&g_log.mutex);
    int play = 0, err = 0;
    for (int i = 0; i < g_log.count; i++) {
        if (g_log.events[i].kind == RX_PLAY) play++;
        if (g_log.events[i].kind == RX_ERROR) err++;
    }
    pthread_mutex_unlock(&g_log.mutex);
    if (play) log_dump(&g_log);
    assert(play == 0 && err >= 1);
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  zero_frame_rejected ok\n");
}

/* stream_source create failure (audit N4/I2): pre-bind the fixture's
 * fixed HTTP port so the first open_source fails. The failed leg must
 * emit exactly one ERROR (not a second one from the child exit path --
 * the session state must already be closed), and once the port frees,
 * the restarted child must establish a fresh session with its own
 * RX_STREAM_START (the state machine must not be stuck in PREPARING) */
static void test_open_failure_recovers(void) {
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    assert(probe >= 0);
    int one = 1;
    setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    sa.sin_port = 0;
    assert(bind(probe, (struct sockaddr *) &sa, sizeof(sa)) == 0);
    socklen_t slen = sizeof(sa);
    assert(getsockname(probe, (struct sockaddr *) &sa, &slen) == 0);
    assert(listen(probe, 1) == 0);
    g_port = ntohs(sa.sin_port);

    set_mode("basic");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_ERROR, 5));
    close(probe);   /* free the port: the restarted child can now bind */

    assert(log_wait_kind(&g_log, RX_PLAY, 12));
    pthread_mutex_lock(&g_log.mutex);
    int errors = 0, starts = 0;
    for (int i = 0; i < g_log.count; i++) {
        if (g_log.events[i].kind == RX_ERROR) errors++;
        if (g_log.events[i].kind == RX_STREAM_START) starts++;
    }
    pthread_mutex_unlock(&g_log.mutex);
    if (errors != 1 || starts < 1) log_dump(&g_log);
    assert(errors == 1 && starts >= 1);
    receiver_stop(rx);
    receiver_destroy(rx);
    g_port = 0;
    printf("  open_failure_recovers ok\n");
}

/* an immediate-exit child must consume exactly the restart budget and
 * then stay failed (audit N3/I2) */
static void test_restart_budget_exhausted(void) {
    set_mode("crash");
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    int errors = 0;
    for (int waited = 0; waited < 25 && errors < 4; waited += 1) {
        sleep(1);
        pthread_mutex_lock(&g_log.mutex);
        errors = 0;
        for (int i = 0; i < g_log.count; i++)
            if (g_log.events[i].kind == RX_ERROR) errors++;
        pthread_mutex_unlock(&g_log.mutex);
    }
    assert(errors == 4);
    sleep(3);   /* a fifth restart would need another <=4 s slot */
    pthread_mutex_lock(&g_log.mutex);
    errors = 0;
    for (int i = 0; i < g_log.count; i++)
        if (g_log.events[i].kind == RX_ERROR) errors++;
    pthread_mutex_unlock(&g_log.mutex);
    assert(errors == 4);
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  restart_budget_exhausted ok\n");
}

/* rename rewrites the generated config with the name escaped (N5) */
static void test_rename_escapes_config(void) {
    set_mode("stream");   /* endless session: no restart needed */
    receiver_t *rx = make_receiver();
    assert(receiver_start(rx));
    assert(log_wait_kind(&g_log, RX_PLAY, 8));
    receiver_update_name(rx, "Salon \"Hi-Fi\"");

    uint8_t mac[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t id[6];
    char hex[13];
    receiver_airplay2_derive_id("aircast", "uuid:test-device", mac, id);
    receiver_airplay2_format_id(id, hex);
    char path[512];
    snprintf(path, sizeof(path), "%s/aircast/%s/shairport-sync.conf",
             g_root, hex);
    char cfg[8192];
    int found = 0;
    for (int waited = 0; waited < 20 && !found; waited++) {
        FILE *f = fopen(path, "r");
        if (f != NULL) {
            size_t n = fread(cfg, 1, sizeof(cfg) - 1, f);
            cfg[n] = '\0';
            fclose(f);
            found = strstr(cfg, "name = \"Salon \\\"Hi-Fi\\\"\";") != NULL;
        }
        usleep(100000);
    }
    if (!found) printf("config at %s:\n%s\n", path, cfg);
    assert(found);
    receiver_stop(rx);
    receiver_destroy(rx);
    printf("  rename_escapes_config ok\n");
}

int main(void) {
    snprintf(g_root, sizeof(g_root), "/tmp/ap2testXXXXXX");
    assert(mkdtemp(g_root) != NULL);
    log_init(&g_log);
    log_init(&g_log2);

    test_missing_executable();      log_reset();
    test_relative_path_rejected();  log_reset();
    test_volume_normalization();    log_reset();
    test_id_derivation();           log_reset();
    test_basic_playback();          log_reset();
    test_config_file_contents();    log_reset();
    test_flush_boundary();          log_reset();
    test_partial_header_assembled(); log_reset();
    test_garbage_fails_session();   log_reset();
    test_bad_version_rejected();    log_reset();
    test_metadata_volume_and_title(); log_reset();
    test_metadata_disabled_silence(); log_reset();
    test_child_crash_reports_and_restarts(); log_reset();
    test_unsupported_sender_controls(); log_reset();
    test_remove_during_stream();      log_reset();
    test_timed_position_mapping();    log_reset();
    test_flush_disabled_keeps_mapping();  log_reset();
    test_maxchunk_accepted();          log_reset();
    test_untimed_has_no_position();   log_reset();
    test_timed_jump_bumps_epoch();      log_reset();
    test_zero_frame_rejected();         log_reset();
    test_open_failure_recovers();         log_reset();
    test_rename_escapes_config();       log_reset();
    test_restart_budget_exhausted();    log_reset();
    test_coalesced_records_exact_payload(); log_reset();
    test_auto_service_ports();          log_reset();
    test_child_exit_before_connect();   log_reset();
    test_silent_version_deadline();     log_reset();
    test_begin_requires_format();       log_reset();
    test_bad_format_midstream();        log_reset();
    test_rename_active_keeps_budget();  log_reset();
    test_idle_rename_is_free();         log_reset();
    test_stop_active_stream_cycles();

    printf("receiver_airplay2_test: all tests passed\n");
    return 0;
}
