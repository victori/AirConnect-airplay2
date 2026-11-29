/*
 *  stream_source — bounded PCM-to-HTTP source for external receivers.
 *
 *  See LICENSE
 *
 *  One handle owns one immutable session generation and one URL. A GET on
 *  the URL streams the encoded PCM; at most one active GET is served. An
 *  interrupted or completed GET ends the session: a retry requires a new
 *  handle with a new generation and URL (and a fresh downstream load).
 *  close() releases the handle; a replacement gets a new generation.
 *
 *  Phase 1 format is fixed at 44,100 Hz / 2 channels / interleaved S16.
 */

#ifndef STREAM_SOURCE_H
#define STREAM_SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#include "receiver.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stream_source stream_source_t;

/* open() allocates a port from [port_base, port_base+port_range), binds
 * only `host`, builds "/stream-<instance-token>-<generation>.<codec>" and
 * returns only after the HTTP listener is ready. http_length follows the
 * classic modes: -3 chunked (HTTP/1.1), 0 no Content-Length, >0 fixed. */
stream_source_t *stream_source_open(struct in_addr host, const char *codec,
                                    uint16_t port_base, uint16_t port_range,
                                    int http_length, uint64_t generation,
                                    receiver_http_cb_t http_callback,
                                    void *owner);

/* URL to hand to the downstream player (valid until close) */
const char *stream_source_url(const stream_source_t *source);

/* Write interleaved S16 frames. Returns false when the session is over
 * (stale generation, queue timeout, interrupted GET, closed). Blocks at
 * most 250 ms when the bounded queue is full. */
bool stream_source_write(stream_source_t *source, const int16_t *samples,
                         size_t frames, uint64_t generation);

/* Queue accounting telemetry. written_frames counts PCM frames accepted by
 * write(); queued_bytes is encoded bytes sitting in the bounded queue
 * (enqueued minus handed to the socket; includes any codec stream header
 * not yet sent). */
typedef struct {
    uint64_t written_frames;
    uint64_t queued_bytes;
} stream_source_stats_t;

void stream_source_stats(const stream_source_t *source,
                         stream_source_stats_t *out);

void stream_source_close(stream_source_t *source);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_SOURCE_H */
