/*
 *  stream_source tests — real HTTP boundary with raw-socket fixtures.
 *
 *  See LICENSE
 */

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

#include "stream_source.h"

#define TEST_HOST "127.0.0.1"
#define SINE_FRAMES 4410

/*----------------------------------------------------------------------------*/
/* tiny HTTP fixture                                                          */
/*----------------------------------------------------------------------------*/
struct http_resp {
    int status;
    char headers[4096];
    size_t header_len;
};

static int timeout_ms = 10000;

static void set_recv_timeout(int fd, int ms) {
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int connect_local(int port) {
    for (int attempt = 0; attempt < 100; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t) port);
        inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
        if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0) {
            set_recv_timeout(fd, timeout_ms);
            return fd;
        }
        close(fd);
        usleep(20000);
    }
    return -1;
}
static void parse_url(const char *url, int *port, char *path, size_t pathlen) {
    const char *p = strstr(url, "://");
    assert(p != NULL);
    p += 3;
    const char *slash = strchr(p, '/');
    assert(slash != NULL);
    const char *colon = strrchr(p, ':');
    assert(colon != NULL && colon < slash);
    *port = atoi(colon + 1);
    snprintf(path, pathlen, "%s", slash);
}

static void send_request(int fd, const char *method, const char *path) {
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\nHost: " TEST_HOST
                     "\r\nConnection: close\r\n\r\n", method, path);
    assert(write(fd, req, (size_t) n) == n);
}

/* read until end of headers; returns bytes of body already buffered */
static size_t read_head(int fd, struct http_resp *r, char *buf, size_t buflen) {
    size_t total = 0;
    char *end = NULL;

    while (total < buflen - 1) {
        ssize_t got = read(fd, buf + total, 1);
        if (got <= 0) break;
        total += (size_t) got;
        buf[total] = 0;
        if (total >= 4 && (end = strstr(buf, "\r\n\r\n")) != NULL) break;
    }
    assert(end != NULL);
    r->header_len = (size_t) (end - buf) + 4;
    assert(sscanf(buf, "HTTP/%*s %d", &r->status) == 1);
    snprintf(r->headers, sizeof(r->headers), "%.*s",
             (int) r->header_len, buf);
    return total - r->header_len; /* buffered body bytes */
}

static size_t read_exact(int fd, uint8_t *out, size_t want, size_t have,
                         const char *buf) {
    size_t got = 0;
    if (have > 0) {
        got = have < want ? have : want;
        memcpy(out, buf, got);
    }
    while (got < want) {
        ssize_t n = read(fd, out + got, want - got);
        if (n <= 0) break;
        got += (size_t) n;
    }
    return got;
}

/*----------------------------------------------------------------------------*/
/* PCM fixtures                                                               */
/*----------------------------------------------------------------------------*/
static size_t make_sine(int16_t *pcm, size_t frames) {
    for (size_t i = 0; i < frames; i++) {
        int16_t v = (int16_t) (8000.0 * sin(2.0 * M_PI * 1000.0 * i / 44100.0));
        pcm[2 * i] = v;
        pcm[2 * i + 1] = v;
    }
    return frames;
}

static int16_t g_sine[SINE_FRAMES * 2];

/*----------------------------------------------------------------------------*/
/* tests                                                                      */
/*----------------------------------------------------------------------------*/
static void test_open_url_and_reject_unknown_path(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 7, NULL, NULL);
    assert(src != NULL);

    const char *url = stream_source_url(src);
    assert(strstr(url, "http://" TEST_HOST ":") == url);
    assert(strstr(url, "-7.wav") != NULL);
    int port;
    char path[128];
    parse_url(url, &port, path, sizeof(path));

    int fd = connect_local(port);
    assert(fd >= 0);
    send_request(fd, "GET", "/not-our-path.wav");
    struct http_resp r;
    char buf[4096];
    read_head(fd, &r, buf, sizeof(buf));
    assert(r.status == 404);
    close(fd);

    stream_source_close(src);
    printf("  open_url_and_reject_unknown_path ok\n");
}

static void test_head_then_get(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 1, NULL, NULL);
    int port;
    char path[128];
    parse_url(stream_source_url(src), &port, path, sizeof(path));

    int fd = connect_local(port);
    send_request(fd, "HEAD", path);
    struct http_resp r;
    char buf[4096];
    read_head(fd, &r, buf, sizeof(buf));
    assert(r.status == 200);
    assert(strcasestr(r.headers, "Content-Type: audio/wav") != NULL ||
           strcasestr(r.headers, "Content-Type:audio/wav") != NULL);
    close(fd);

    /* HEAD must not consume the single active GET slot */
    make_sine(g_sine, SINE_FRAMES);
    assert(stream_source_write(src, g_sine, SINE_FRAMES, 1));

    fd = connect_local(port);
    send_request(fd, "GET", path);
    char body[8192];
    size_t buffered = read_head(fd, &r, buf, sizeof(buf));
    assert(r.status == 200);

    uint8_t wav[44 + SINE_FRAMES * 4];
    size_t got = read_exact(fd, wav, sizeof(wav), buffered, body);
    close(fd);
    assert(got == sizeof(wav));
    assert(memcmp(wav, "RIFF", 4) == 0);
    assert(memcmp(wav + 8, "WAVE", 4) == 0);
    assert(memcmp(wav + 36, "data", 4) == 0);
    /* WAV header is 44 bytes; payload must be our exact PCM */
    assert(memcmp(wav + 44, g_sine, SINE_FRAMES * 4) == 0);

    stream_source_close(src);
    printf("  head_then_get ok\n");
}

static void test_concurrent_get_rejected(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 2, NULL, NULL);
    int port;
    char path[128];
    parse_url(stream_source_url(src), &port, path, sizeof(path));

    int fd1 = connect_local(port);
    send_request(fd1, "GET", path);
    /* second GET while first is active must be rejected with 409 */
    int fd2 = connect_local(port);
    send_request(fd2, "GET", path);
    struct http_resp r2;
    char buf[4096];
    read_head(fd2, &r2, buf, sizeof(buf));
    assert(r2.status == 409);
    close(fd2);

    close(fd1);
    stream_source_close(src);
    printf("  concurrent_get_rejected ok\n");
}

static void test_stale_generation_write(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 5, NULL, NULL);
    make_sine(g_sine, 64);
    assert(stream_source_write(src, g_sine, 64, 5));
    assert(!stream_source_write(src, g_sine, 64, 4)); /* stale */
    assert(!stream_source_write(src, g_sine, 64, 0)); /* invalid */
    stream_source_close(src);
    printf("  stale_generation_write ok\n");
}

static void test_interrupted_get_ends_session(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 3, NULL, NULL);
    int port;
    char path[128];
    parse_url(stream_source_url(src), &port, path, sizeof(path));

    make_sine(g_sine, 128);
    assert(stream_source_write(src, g_sine, 128, 3));

    int fd = connect_local(port);
    send_request(fd, "GET", path);
    struct http_resp r;
    char buf[4096];
    read_head(fd, &r, buf, sizeof(buf));
    assert(r.status == 200);
    close(fd); /* abrupt disconnect */

    /* the session must now be dead: a later write fails, not crashes */
    bool ok = true;
    for (int i = 0; i < 200 && ok; i++) {
        ok = stream_source_write(src, g_sine, 128, 3);
        usleep(10000);
    }
    assert(!ok);
    stream_source_close(src);
    printf("  interrupted_get_ends_session ok\n");
}

struct slow_reader_args {
    int port;
    char path[128];
};

static void *slow_reader(void *arg) {
    struct slow_reader_args *a = (struct slow_reader_args *) arg;
    int fd = connect_local(a->port);
    assert(fd >= 0);
    send_request(fd, "GET", a->path);
    struct http_resp r;
    char buf[8192];
    read_head(fd, &r, buf, sizeof(buf));
    sleep(3); /* never drain: writer must hit the bounded queue limit */
    close(fd);
    return NULL;
}

static void test_backpressure_bounded(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, 0, 4, NULL, NULL);
    struct slow_reader_args args;
    parse_url(stream_source_url(src), &args.port, args.path, sizeof(args.path));

    pthread_t reader;
    pthread_create(&reader, NULL, slow_reader, &args);

    make_sine(g_sine, SINE_FRAMES);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool ok = true;
    int writes = 0;
    while (ok && writes < 100) { /* 100 * 100 ms = 10 s of audio */
        ok = stream_source_write(src, g_sine, SINE_FRAMES, 4);
        writes++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double) (t1.tv_sec - t0.tv_sec) +
                  (double) (t1.tv_nsec - t0.tv_nsec) / 1e9;

    assert(!ok);          /* session ended rather than growing memory */
    /* bounded = queue (20 x 100 ms) + capped socket buffers (~30) with
     * slack; the product caps SO_SNDBUF so this holds on any host sysctl,
     * not the ~10 s (100 writes) an uncapped kernel could absorb */
    assert(writes < 80);
    assert(secs < 5.0);   /* bounded blocking, per 250 ms policy */
    pthread_join(reader, NULL);
    stream_source_close(src);
    printf("  backpressure_bounded ok (%d writes, %.2fs)\n", writes, secs);
}

static void test_close_frees_port(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 53420, 4, 0, 9,
                                              NULL, NULL);
    int port;
    char path[128];
    parse_url(stream_source_url(src), &port, path, sizeof(path));
    stream_source_close(src);

    /* same port must be bindable again immediately */
    stream_source_t *again = stream_source_open(host, "wav", (uint16_t) port, 1,
                                                0, 10, NULL, NULL);
    assert(again != NULL);
    assert(strstr(stream_source_url(again), "-10.wav") != NULL);
    stream_source_close(again);
    printf("  close_frees_port ok\n");
}

static void test_two_concurrent_devices(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *a = stream_source_open(host, "wav", 53430, 8, 0, 1, NULL, NULL);
    stream_source_t *b = stream_source_open(host, "wav", 53430, 8, 0, 2, NULL, NULL);
    assert(a != NULL && b != NULL);
    assert(strcmp(stream_source_url(a), stream_source_url(b)) != 0);

    int pa, pb;
    char pata[128], pathb[128];
    parse_url(stream_source_url(a), &pa, pata, sizeof(pata));
    parse_url(stream_source_url(b), &pb, pathb, sizeof(pathb));
    assert(pa != pb);

    make_sine(g_sine, SINE_FRAMES);
    assert(stream_source_write(a, g_sine, SINE_FRAMES, 1));
    assert(stream_source_write(b, g_sine, SINE_FRAMES, 2));

    int fda = connect_local(pa);
    send_request(fda, "GET", pata);
    struct http_resp ra;
    char bufa[4096];
    read_head(fda, &ra, bufa, sizeof(bufa));
    assert(ra.status == 200);

    int fdb = connect_local(pb);
    send_request(fdb, "GET", pathb);
    struct http_resp rb;
    char bufb[4096];
    read_head(fdb, &rb, bufb, sizeof(bufb));
    assert(rb.status == 200);

    close(fda);
    close(fdb);
    stream_source_close(a);
    stream_source_close(b);
    printf("  two_concurrent_devices ok\n");
}

static void test_chunked_mode(void) {
    struct in_addr host;
    inet_pton(AF_INET, TEST_HOST, &host);
    stream_source_t *src = stream_source_open(host, "wav", 0, 0, -3, 6, NULL, NULL);
    int port;
    char path[128];
    parse_url(stream_source_url(src), &port, path, sizeof(path));

    make_sine(g_sine, SINE_FRAMES);
    assert(stream_source_write(src, g_sine, SINE_FRAMES, 6));

    int fd = connect_local(port);
    send_request(fd, "GET", path);
    struct http_resp r;
    char buf[8192];
    read_head(fd, &r, buf, sizeof(buf));
    assert(r.status == 200);
    assert(strcasestr(r.headers, "Transfer-Encoding: chunked") != NULL);

    /* de-chunk: first chunk line */
    char line[32] = {0};
    size_t li = 0;
    while (li < sizeof(line) - 1) {
        ssize_t n = read(fd, line + li, 1);
        assert(n == 1);
        if (line[li] == '\n') break;
        li++;
    }
    unsigned hexlen = (unsigned) strtoul(line, NULL, 16);
    assert(hexlen > 44);
    uint8_t wav[44];
    assert(read_exact(fd, wav, 44, 0, "") == 44);
    assert(memcmp(wav, "RIFF", 4) == 0);
    close(fd);
    stream_source_close(src);
    printf("  chunked_mode ok\n");
}

/*----------------------------------------------------------------------------*/
int main(void) {
    test_open_url_and_reject_unknown_path();
    test_head_then_get();
    test_concurrent_get_rejected();
    test_stale_generation_write();
    test_interrupted_get_ends_session();
    test_backpressure_bounded();
    test_close_frees_port();
    test_two_concurrent_devices();
    test_chunked_mode();
    printf("stream_source_test: all tests passed\n");
    return 0;
}
