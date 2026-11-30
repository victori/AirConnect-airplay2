/*
 *  Receiver-neutral contract for AirPlay receivers (classic RAOP / AirPlay 2)
 *
 *  See LICENSE
 *
 *  One receiver owns exactly one advertised AirPlay service and its audio
 *  session. Events are delivered synchronously and serialized per receiver;
 *  buffers and strings inside an event are valid until the callback returns.
 *  The callback owner must remain alive until receiver_destroy returns.
 */

#ifndef RECEIVER_H
#define RECEIVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun)
#include <netinet/in.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#endif

#include "playout_clock.h"

#ifdef __cplusplus
extern "C" {
#endif

struct mdnsd;
struct key_data_s;

typedef struct receiver receiver_t;
typedef enum { RECEIVER_CLASSIC, RECEIVER_AIRPLAY2 } receiver_kind_t;
typedef enum { RX_SAMPLE_S16_NATIVE } receiver_sample_format_t;
typedef enum {
    RX_STREAM_START, RX_AUDIO, RX_PLAY, RX_PAUSE, RX_FLUSH,
    RX_STOP, RX_VOLUME, RX_METADATA, RX_ERROR
} receiver_event_kind_t;
/* Contract: RX_ERROR is terminal and must always be immediately followed
 * by RX_STOP from the same backend; receiver_emit forwards RX_ERROR without
 * touching state or generation, so a lone RX_ERROR would leave a stale
 * session. Backends that emit RX_ERROR are responsible for the STOP. */

typedef struct {
    receiver_event_kind_t kind;
    uint64_t generation;
    const char *url;
    const int16_t *samples;
    size_t frames;
    uint32_t sample_rate;
    uint8_t channels;
    receiver_sample_format_t sample_format;
    double volume;
    const char *title;
    const char *artist;
    const char *album;
    const char *artwork;
    int error_code;
} receiver_event_t;

typedef void (*receiver_event_cb_t)(void *owner, const receiver_event_t *event);
typedef void (*receiver_http_cb_t)(void *owner, struct key_data_s *headers,
                                   struct key_data_s *response);

typedef struct {
    receiver_kind_t kind;
    struct in_addr host;
    struct mdnsd *mdns;
    const char *name;
    const char *model;
    const char *codec;
    const char *latency;
    const char *airplay2_executable;
    const char *runtime_root;
    uint8_t mac[6];
    uint8_t airplay2_id[6];
    uint16_t port_base;
    uint16_t port_range;
    uint16_t airplay2_port;
    /* Opaque pointer handed to the backend implementation, never read by
     * the generic layer (e.g. per-device receiver identity or a test
     * fixture). */
    void *backendOwner;
    int http_length;
    bool metadata;
    bool drift;
    bool flush;
} receiver_config_t;

/* receiver_create copies all strings it needs. It does not advertise and
 * never calls back. receiver_start returns true after bounded startup
 * readiness; on failure it releases partial resources. receiver_stop stops
 * the service and waits for callbacks/threads to finish; it is safe when
 * already stopped and allows a later start. receiver_destroy calls stop
 * once and frees. receiver_set_volume is downstream-to-sender feedback in
 * normalized 0..1 units; receiver_notify accepts only RX_PLAY, RX_PAUSE and
 * RX_STOP downstream notifications. Neither re-emits the event into the
 * application; both return false for an unsupported operation. */
receiver_t *receiver_create(const receiver_config_t *config,
                            receiver_event_cb_t callback,
                            receiver_http_cb_t http_callback, void *owner);
bool receiver_start(receiver_t *receiver);
void receiver_stop(receiver_t *receiver);
void receiver_update_name(receiver_t *receiver, const char *name);
bool receiver_set_volume(receiver_t *receiver, double volume);
bool receiver_notify(receiver_t *receiver, receiver_event_kind_t kind);

/* Which source sample position has reached a stage of the pipeline.
 * WRITTEN: accepted into the stream source queue; SENT: handed to the
 * network (frame position is exact only for 1:1 codecs such as wav;
 * other codecs report false for SENT). On success *out describes the
 * frame's intended AirPlay presentation time in bridge CLOCK_MONOTONIC
 * with measured uncertainty; *queued_bytes (optional) receives the
 * encoded bytes still buffered. False = no timing mapping yet (HOLD);
 * classic backends never have one. */
typedef enum { RX_POSITION_WRITTEN, RX_POSITION_SENT }
    receiver_position_stage_t;

bool receiver_stream_position(receiver_t *receiver,
                              receiver_position_stage_t stage,
                              sample_time_t *out, uint64_t *queued_bytes);
void receiver_destroy(receiver_t *receiver);

#ifdef __cplusplus
}
#endif

#endif /* RECEIVER_H */
