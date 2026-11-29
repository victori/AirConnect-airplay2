/*
 *  Internal receiver contract — NOT part of the public API.
 *
 *  Backend dispatch for receiver_create() plus the event pipeline that all
 *  backends must emit through, so session/generation filtering lives in one
 *  place. Tests inject a fake backend through receiver_create_with_backend.
 *
 *  See LICENSE
 */

#ifndef RECEIVER_INT_H
#define RECEIVER_INT_H

#include "receiver.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Backend operations. create() receives a config whose string members point
 * into the receiver's private copies and whose backendOwner comes from the
 * caller's config copy; it may keep the pointers for the receiver's lifetime.
 * stop() must guarantee that no receiver_emit() call for this receiver is
 * running or will run again once it returns. destroy() releases backend
 * resources after a stop. */
typedef struct receiver_backend_ops {
    bool (*create)(receiver_t *receiver, const receiver_config_t *config);
    bool (*start)(receiver_t *receiver);
    void (*stop)(receiver_t *receiver);
    void (*set_name)(receiver_t *receiver, const char *name);
    bool (*set_volume)(receiver_t *receiver, double volume);
    bool (*notify)(receiver_t *receiver, receiver_event_kind_t kind);
    /* optional: stream position -> presentation-time mapping; NULL for
     * backends without timing (classic) */
    bool (*position)(receiver_t *receiver, receiver_position_stage_t stage,
                     sample_time_t *out, uint64_t *queued_bytes);
    void (*destroy)(receiver_t *receiver);
} receiver_backend_ops_t;

/* Opaque handle layout is private to receiver.c; backends and tests use the
 * accessors below. */
receiver_t *receiver_create_with_backend(const receiver_config_t *config,
                                         receiver_event_cb_t callback,
                                         receiver_http_cb_t http_callback,
                                         void *owner,
                                         const receiver_backend_ops_t *ops);

/* Backend accessors (valid from create() until destroy() returns) */
void       *receiver_backend_owner(receiver_t *receiver);
const char *receiver_name(receiver_t *receiver);
const char *receiver_codec(receiver_t *receiver);
const char *receiver_latency(receiver_t *receiver);
const char *receiver_runtime_root(receiver_t *receiver);
const char *receiver_executable(receiver_t *receiver);
struct mdnsd *receiver_mdns(receiver_t *receiver);
struct in_addr receiver_host(receiver_t *receiver);
uint16_t receiver_port_base(receiver_t *receiver);
uint16_t receiver_port_range(receiver_t *receiver);
uint16_t receiver_airplay2_port(receiver_t *receiver);
int receiver_http_length(receiver_t *receiver);
bool receiver_metadata_enabled(receiver_t *receiver);
bool receiver_flush_enabled(receiver_t *receiver);
bool receiver_drift_enabled(receiver_t *receiver);
const uint8_t *receiver_mac(receiver_t *receiver);
const uint8_t *receiver_airplay2_id(receiver_t *receiver);
receiver_http_cb_t receiver_http_callback(receiver_t *receiver);
void *receiver_owner(receiver_t *receiver);

/* Per-receiver private slot for the backend's own state, valid between
 * create() and destroy(). */
void *receiver_backend_state(receiver_t *receiver);
void receiver_set_backend_state(receiver_t *receiver, void *state);

/* Event pipeline. Backends report raw events through this; the pipeline
 * assigns session generations, applies the state machine, drops stale or
 * duplicate terminal events, and serializes delivery to the application
 * callback. Returns true when the event was forwarded. */
bool receiver_emit(receiver_t *receiver, const receiver_event_t *event);

/* True once stop/destroy began; backends use it to abandon late work. */
bool receiver_is_closing(receiver_t *receiver);

#ifdef __cplusplus
}
#endif

#endif /* RECEIVER_INT_H */
