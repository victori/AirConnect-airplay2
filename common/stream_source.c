/*
 *  stream_source — bounded PCM-to-HTTP source for external receivers.
 *
 *  See LICENSE
 *
 *  Producer (receiver adapter) encodes and enqueues; one HTTP thread serves
 *  at most one GET. Queue is bounded to 2 s of phase 1 PCM; a full queue
 *  blocks the producer at most 250 ms, then the session ends rather than
 *  growing memory or dropping samples silently.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "cross_util.h"
#include "cross_net.h"
#include "encoder.h"

#include "stream_source.h"

/* 44100 Hz * 2 channels * 2 bytes * 2 seconds */
#define QUEUE_MAX_BYTES   352800
#define WRITE_TIMEOUT_MS  250
#define SEND_CHUNK_BYTES  16384
/* The pinned wav encoder sizes its output buffer at 2*ENCODER_MAX_FRAMES
 * bytes and prepends a 44-byte header, so one encoder_encode() call must
 * not exceed 4096 frames (ASan-verified against the pinned source). */
#define STREAM_MAX_FRAMES 4096
#define AAC_BLOCK_FRAMES 512

struct stream_source {
    char url[192];
    char path[96];
    char codecExt[32];
    size_t blockFrames;
    int httpLength;
    uint64_t generation;
    struct in_addr host;
    int listener;
    pthread_t acceptThread, serveThread;
    bool threadsStarted;

    receiver_http_cb_t httpCb;
    void *owner;

    struct encoder_s *encoder;

    pthread_mutex_t mutex;
    pthread_cond_t notEmpty;
    pthread_cond_t notFull;
    pthread_cond_t serveWake;
    uint8_t queue[QUEUE_MAX_BYTES];
    size_t head, tail, count;
    uint64_t writtenFrames;   /* PCM frames accepted (mutex-protected) */

    /* pending GET handed from the accept thread to the serve thread */
    int requestSock;               /* socket being parsed by the accept thread */
    int pendingSock;
    key_data_t *pendingHeaders;   /* malloc'd key_data_t[64] */
    bool servePending;
    int activeSock;               /* socket the serve thread is writing to */

    bool servedGet;     /* the single GET slot has been taken */
    bool sessionOver;   /* no more data will flow on this URL */
    bool closing;
};

/*----------------------------------------------------------------------------*/
static char instanceToken[16];
static pthread_once_t instanceTokenOnce = PTHREAD_ONCE_INIT;

static void make_instance_token(void) {
    unsigned v = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t got = read(fd, &v, sizeof v);
        close(fd);
        if (got != (ssize_t) sizeof v) v = 0;
    }
    if (v == 0) {
        /* urandom unavailable: fall back without disturbing the app's
         * process-global PRNG state */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        v = (unsigned) ts.tv_nsec ^ ((unsigned) getpid() << 16);
    }
    snprintf(instanceToken, sizeof(instanceToken), "%x", v);
}

/*----------------------------------------------------------------------------*/
static void cond_timedwait_ms(pthread_cond_t *cond, pthread_mutex_t *mutex,
                              int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long) (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(cond, mutex, &ts);
}

/*----------------------------------------------------------------------------*/
/* enqueue encoded bytes; false on timeout (session ends)                     */
/*----------------------------------------------------------------------------*/
static bool enqueue(struct stream_source *src, const uint8_t *data,
                    size_t bytes) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&src->mutex);
    size_t off = 0;
    while (off < bytes) {
        if (src->closing || src->sessionOver) {
            pthread_mutex_unlock(&src->mutex);
            return false;
        }
        if (src->count == QUEUE_MAX_BYTES) {
            cond_timedwait_ms(&src->notFull, &src->mutex, 50);
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t used = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                           (now.tv_nsec - start.tv_nsec) / 1000000;
            if (used >= WRITE_TIMEOUT_MS) {
                src->sessionOver = true;
                pthread_cond_broadcast(&src->notEmpty);
                pthread_mutex_unlock(&src->mutex);
                return false;
            }
            continue;
        }
        size_t room = QUEUE_MAX_BYTES - src->count;
        size_t n = (bytes - off) < room ? (bytes - off) : room;
        /* the ring wraps at most once: copy it in up to two chunks */
        size_t first = QUEUE_MAX_BYTES - src->head;
        if (first > n) first = n;
        memcpy(&src->queue[src->head], data + off, first);
        if (n > first) memcpy(&src->queue[0], data + off + first, n - first);
        src->head = (src->head + n) % QUEUE_MAX_BYTES;
        src->count += n;
        off += n;
        pthread_cond_broadcast(&src->notEmpty);
    }
    pthread_mutex_unlock(&src->mutex);
    return true;
}

/*----------------------------------------------------------------------------*/
/* dequeue up to want bytes into buf; returns count, 0 on session end         */
/*----------------------------------------------------------------------------*/
static size_t dequeue(struct stream_source *src, uint8_t *buf, size_t want) {
    pthread_mutex_lock(&src->mutex);
    while (src->count == 0 && !src->sessionOver && !src->closing) {
        pthread_cond_wait(&src->notEmpty, &src->mutex);
    }
    if (src->count == 0) {
        pthread_mutex_unlock(&src->mutex);
        return 0;
    }
    size_t n = src->count < want ? src->count : want;
    size_t first = QUEUE_MAX_BYTES - src->tail;
    if (first > n) first = n;
    memcpy(buf, &src->queue[src->tail], first);
    if (n > first) memcpy(buf + first, &src->queue[0], n - first);
    src->tail = (src->tail + n) % QUEUE_MAX_BYTES;
    src->count -= n;

    pthread_cond_broadcast(&src->notFull);
    pthread_mutex_unlock(&src->mutex);
    return n;
}

/*----------------------------------------------------------------------------*/
static bool send_all(struct stream_source *src, int sock, const uint8_t *data,
                     size_t bytes) {
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    while (bytes > 0) {
        ssize_t sent = send(sock, data, bytes, flags);
        if (sent <= 0) return false;
        data += (size_t) sent;
        bytes -= (size_t) sent;
    }
    return true;
}

static bool send_payload(struct stream_source *src, int sock,
                         const uint8_t *data, size_t bytes) {
    if (src->httpLength == -3) {
        char line[32];
        int n = snprintf(line, sizeof(line), "%zX\r\n", bytes);
        if (!send_all(src, sock, (const uint8_t *) line, (size_t) n)) return false;
        if (!send_all(src, sock, data, bytes)) return false;
        if (!send_all(src, sock, (const uint8_t *) "\r\n", 2)) return false;
        return true;
    }
    return send_all(src, sock, data, bytes);
}

/*----------------------------------------------------------------------------*/
static void respond(int sock, const char *status, key_data_t *resp) {
    kd_add(resp, "Connection", "close");
    char *out = http_send(sock, status, resp);
    NFREE(out);
}

/*----------------------------------------------------------------------------*/
/* accept thread: parse the request and answer everything that does not need
 * the stream; hand the single GET to the serve thread                        */
/*----------------------------------------------------------------------------*/
static void handle_request(struct stream_source *src, int sock) {
    char method[16], resource[128], proto[16];
    key_data_t *headers = calloc(64, sizeof(key_data_t));
    key_data_list_t headerList = { 63, headers };
    char *request = NULL;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int nosig = 1;
    setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

    if (headers == NULL ||
        !http_parse_simple(sock, &request, &headerList, NULL, NULL, 0) ||
        request == NULL || sscanf(request, "%15s %127s %15s", method, resource, proto) != 3) {
        free(request);
        kd_free(headers);
        free(headers);
        goto close_request;
    }
    free(request);

    key_data_t resp[16] = { { NULL, NULL } };
    kd_add(resp, "Server", "AirConnect");
    kd_add(resp, "Content-Type", encoder_mimetype(src->encoder));

    if (strcmp(resource, src->path) != 0) {
        respond(sock, "HTTP/1.1 404 Not Found", resp);
        goto handled;
    }
    if (strcasecmp(method, "HEAD") == 0) {
        respond(sock, "HTTP/1.0 200 OK", resp);
        goto handled;
    }
    if (strcasecmp(method, "GET") != 0) {
        respond(sock, "HTTP/1.1 405 Method Not Allowed", resp);
        goto handled;
    }

    pthread_mutex_lock(&src->mutex);
    if (src->servedGet || src->sessionOver || src->closing ||
        src->servePending) {
        pthread_mutex_unlock(&src->mutex);
        respond(sock, "HTTP/1.1 409 Conflict", resp);
        goto handled;
    }
    src->requestSock = -1;
    src->servedGet = true;
    src->pendingSock = sock;
    src->pendingHeaders = headers; /* ownership moves to serve thread */
    src->servePending = true;
    pthread_cond_broadcast(&src->serveWake);
    pthread_mutex_unlock(&src->mutex);
    kd_free(resp);          /* headers belong to the serve thread now */
    return;

handled:
    kd_free(resp);
    kd_free(headers);
    free(headers);
close_request:
    pthread_mutex_lock(&src->mutex);
    src->requestSock = -1;
    close(sock);
    pthread_mutex_unlock(&src->mutex);
}

/*----------------------------------------------------------------------------*/
static void *accept_thread(void *arg) {
    struct stream_source *src = (struct stream_source *) arg;

    for (;;) {
        struct pollfd pfd = { .fd = src->listener, .events = POLLIN };
        pthread_mutex_lock(&src->mutex);
        bool closing = src->closing;
        pthread_mutex_unlock(&src->mutex);
        if (closing) break;

        if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
            int sock = accept(src->listener, NULL, NULL);
            if (sock < 0) continue;
            pthread_mutex_lock(&src->mutex);
            if (src->closing) {
                pthread_mutex_unlock(&src->mutex);
                close(sock);
                break;
            }
            src->requestSock = sock;
            pthread_mutex_unlock(&src->mutex);
            (void) fcntl(sock, F_SETFD, FD_CLOEXEC);
            int sndbuf = 262144;
            (void) setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            handle_request(src, sock);
        }
    }
    return NULL;
}

/*----------------------------------------------------------------------------*/
/* serve thread: owns the single active GET and streams the encoded queue    */
/*----------------------------------------------------------------------------*/
static void *serve_thread(void *arg) {
    struct stream_source *src = (struct stream_source *) arg;

    for (;;) {
        pthread_mutex_lock(&src->mutex);
        while (!src->servePending && !src->closing) {
            pthread_cond_wait(&src->serveWake, &src->mutex);
        }
        if (src->closing) {
            pthread_mutex_unlock(&src->mutex);
            break;
        }
        int sock = src->pendingSock;
        key_data_t *headers = src->pendingHeaders;
        src->pendingHeaders = NULL;
        src->servePending = false;
        src->activeSock = sock;
        pthread_mutex_unlock(&src->mutex);

        key_data_t resp[16] = { { NULL, NULL } };
        kd_add(resp, "Server", "AirConnect");
        kd_add(resp, "Content-Type", encoder_mimetype(src->encoder));

        /* classic answered 206 to nonzero Range offsets (Chromecast
         * non-compliance); a live stream has no cache to resume from, so
         * the offset is clamped to the current position like classic does */
        const char *range = kd_lookup(headers, (char *) "Range");
        size_t rangeOffset = 0;
        if (range != NULL) sscanf(range, "bytes=%zu", &rangeOffset);
        bool partial = rangeOffset != 0;

        if (src->httpLength == -3) {
            char *conn = kd_lookup(headers, (char *) "Connection");
            kd_add(resp, "Connection", conn != NULL ? conn : "close");
            kd_add(resp, "Transfer-Encoding", "chunked");
        } else {
            /* content-length is only for the current payload, meaningless
             * on a resumed range like classic */
            if (src->httpLength > 0 && !partial) kd_vadd(resp, "Content-Length", "%d",
                                             src->httpLength);
            kd_add(resp, "Connection", "close");
        }
        if (partial) kd_add(resp, "Content-Range", "bytes 0-*/0");

        /* let the owner customize the response, as classic HandleHTTP does */
        if (src->httpCb != NULL) src->httpCb(src->owner, headers, resp);

        char *out = http_send(sock,
                              src->httpLength == -3
                                  ? (partial ? "HTTP/1.1 206 Partial Content"
                                             : "HTTP/1.1 200 OK")
                                  : (partial ? "HTTP/1.0 206 Partial Content"
                                             : "HTTP/1.0 200 OK"),
                              resp);
        NFREE(out);
        kd_free(resp);
        kd_free(headers);
        free(headers);

        uint8_t buf[SEND_CHUNK_BYTES];
        for (;;) {
            size_t got = dequeue(src, buf, sizeof(buf));
            if (got == 0) break;
            if (!send_payload(src, sock, buf, got)) {
                pthread_mutex_lock(&src->mutex);
                src->sessionOver = true; /* interrupted GET ends session */
                pthread_cond_broadcast(&src->notFull);
                pthread_mutex_unlock(&src->mutex);
                break;
            }
        }
        if (src->httpLength == -3) {
            send_all(src, sock, (const uint8_t *) "0\r\n\r\n", 5);
        }

        /* the session is over: a retry needs a new generation and URL */
        pthread_mutex_lock(&src->mutex);
        src->sessionOver = true;
        src->activeSock = -1;
        close(sock);
        pthread_cond_broadcast(&src->notFull);
        pthread_mutex_unlock(&src->mutex);
    }

    /* drain a pending handoff on shutdown */
    pthread_mutex_lock(&src->mutex);
    if (src->servePending && src->pendingSock >= 0) {
        close(src->pendingSock);
        kd_free(src->pendingHeaders);
        free(src->pendingHeaders);
        src->servePending = false;
    }
    pthread_mutex_unlock(&src->mutex);
    return NULL;
}

/*----------------------------------------------------------------------------*/
stream_source_t *stream_source_open(struct in_addr host, const char *codec,
                                    uint16_t port_base, uint16_t port_range,
                                    int http_length, uint64_t generation,
                                    receiver_http_cb_t http_callback,
                                    void *owner) {
    struct stream_source *src = calloc(1, sizeof(*src));
    if (src == NULL || generation == 0) {
        free(src);
        return NULL;
    }

    pthread_once(&instanceTokenOnce, make_instance_token);
    if (sscanf(codec, "%31[^:]", src->codecExt) != 1) {
        snprintf(src->codecExt, sizeof(src->codecExt), "flac");
    }

    /* FAAC allocates one output packet per encode call. */
    src->blockFrames = strncasecmp(codec, "aac", 3) == 0 ? AAC_BLOCK_FRAMES : STREAM_MAX_FRAMES;
    src->host = host;
    src->httpLength = http_length;
    src->generation = generation;
    src->httpCb = http_callback;
    src->owner = owner;
    src->listener = -1;
    src->requestSock = -1;
    src->pendingSock = -1;
    src->activeSock = -1;
    pthread_mutex_init(&src->mutex, NULL);
    pthread_cond_init(&src->notEmpty, NULL);
    pthread_cond_init(&src->notFull, NULL);
    pthread_cond_init(&src->serveWake, NULL);

    char *codec_copy = strdup(codec);
    if (codec_copy == NULL) goto fail;
    size_t icy_interval = 0;
    src->encoder = encoder_create(codec_copy, 44100, 2, 2, 0, &icy_interval);
    free(codec_copy);
    if (src->encoder == NULL || !encoder_open(src->encoder)) goto fail;

    /* allocate a port from the configured range, bound to host only */
    uint16_t span = port_range > 0 ? port_range : 1;
    unsigned short port = port_base;
    for (uint16_t i = 0; i < span; i++) {
        unsigned short candidate = (uint16_t) (port_base + i);
        src->listener = bind_socket(host, &candidate, SOCK_STREAM);
        if (src->listener >= 0)
            (void) fcntl(src->listener, F_SETFD, FD_CLOEXEC);
        if (src->listener >= 0) {
            port = candidate;
            break;
        }
    }
    if (src->listener < 0) goto fail;
    if (listen(src->listener, 4) != 0) goto fail;

    snprintf(src->path, sizeof(src->path), "/stream-%s-%llu.%s",
             instanceToken, (unsigned long long) generation, src->codecExt);
    snprintf(src->url, sizeof(src->url), "http://%s:%u%s",
             inet_ntoa(host), port, src->path);

    if (pthread_create(&src->serveThread, NULL, serve_thread, src) != 0) {
        goto fail;
    }
    if (pthread_create(&src->acceptThread, NULL, accept_thread, src) != 0) {
        pthread_mutex_lock(&src->mutex);
        src->closing = true;
        pthread_cond_signal(&src->serveWake);
        pthread_mutex_unlock(&src->mutex);
        pthread_join(src->serveThread, NULL);
        goto fail;
    }
    src->threadsStarted = true;
    return src;

fail:
    if (src->listener >= 0) close(src->listener);
    if (src->encoder != NULL) encoder_delete(src->encoder);
    pthread_mutex_destroy(&src->mutex);
    pthread_cond_destroy(&src->notEmpty);
    pthread_cond_destroy(&src->notFull);
    pthread_cond_destroy(&src->serveWake);
    free(src);
    return NULL;
}

/*----------------------------------------------------------------------------*/
const char *stream_source_url(const stream_source_t *source) {
    return source->url;
}

/*----------------------------------------------------------------------------*/
bool stream_source_write(stream_source_t *source, const int16_t *samples,
                         size_t frames, uint64_t generation) {
    struct stream_source *src = source;

    if (generation != src->generation || frames == 0) return false;

    pthread_mutex_lock(&src->mutex);
    bool dead = src->closing || src->sessionOver;
    pthread_mutex_unlock(&src->mutex);
    if (dead) return false;

    /* split into encoder-safe blocks and feed the bounded queue */
    while (frames > 0) {
        size_t block = frames > src->blockFrames ? src->blockFrames
                                                  : frames;
        size_t bytes = 0;
        uint8_t *encoded = encoder_encode(src->encoder, (int16_t *) samples,
                                          block, &bytes);
        samples += block * 2;
        frames -= block;
        if (encoded == NULL) return false;
        if (bytes && !enqueue(src, encoded, bytes)) return false;
        pthread_mutex_lock(&src->mutex);
        src->writtenFrames += block;
        pthread_mutex_unlock(&src->mutex);
    }
    return true;
}

/*----------------------------------------------------------------------------*/
void stream_source_stats(const stream_source_t *source,
                         stream_source_stats_t *out) {
    const struct stream_source *src = source;
    if (src == NULL || out == NULL) return;
    pthread_mutex_lock((pthread_mutex_t *) &src->mutex);
    out->written_frames = src->writtenFrames;
    out->queued_bytes = src->count;   /* exact: same lock */
    pthread_mutex_unlock((pthread_mutex_t *) &src->mutex);
}

/*----------------------------------------------------------------------------*/
void stream_source_close(stream_source_t *source) {
    struct stream_source *src = source;
    if (src == NULL) return;

    pthread_mutex_lock(&src->mutex);
    src->closing = true;
    src->sessionOver = true;
    if (src->requestSock >= 0) shutdown(src->requestSock, SHUT_RDWR);
    if (src->activeSock >= 0) shutdown(src->activeSock, SHUT_RDWR);
    pthread_cond_broadcast(&src->notEmpty);
    pthread_cond_broadcast(&src->notFull);
    pthread_cond_broadcast(&src->serveWake);
    pthread_mutex_unlock(&src->mutex);

    if (src->threadsStarted) {
        pthread_join(src->acceptThread, NULL);
        pthread_join(src->serveThread, NULL);
    }
    if (src->listener >= 0) close(src->listener);
    if (src->encoder != NULL) encoder_delete(src->encoder);
    pthread_mutex_destroy(&src->mutex);
    pthread_cond_destroy(&src->notEmpty);
    pthread_cond_destroy(&src->notFull);
    pthread_cond_destroy(&src->serveWake);
    free(src);
}
