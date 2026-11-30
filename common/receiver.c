/*
 *  Receiver-neutral contract — generic pipeline and lifecycle.
 *
 *  See LICENSE
 *
 *  Backends (classic RAOP, AirPlay 2) report raw events through
 *  receiver_emit(); this file owns session generations, the playback state
 *  machine, stale/duplicate filtering, and serialized callback delivery.
 *  The application callback is never invoked while the state mutex is held.
 */

#include <stdlib.h>
#include <string.h>

#include "receiver.h"
#include "receiver_int.h"
#include "cross_log.h"

extern log_level util_loglevel;
static log_level *loglevel = &util_loglevel;

#if defined(__linux__) || defined(__FreeBSD__) || defined(__sun)
#include <pthread.h>
#else
#include <pthread.h>
#endif

/* Backends are linked per build configuration so that a build without a
 * feature does not need its object files. */
#ifdef RECEIVER_CLASSIC_ENABLED
extern const receiver_backend_ops_t receiver_classic_ops;
#endif
#ifdef RECEIVER_AIRPLAY2_ENABLED
extern const receiver_backend_ops_t receiver_airplay2_ops;
#endif

enum receiver_state {
    RX_ST_STOPPED,    /* created or stopped; not advertised */
    RX_ST_IDLE,       /* started, no playback session */
    RX_ST_PREPARING,  /* stream started, waiting for first PCM */
    RX_ST_PLAYING,
    RX_ST_PAUSED
};

struct receiver {
    const receiver_backend_ops_t *ops;
    void *backendState;

    receiver_event_cb_t    callback;
    receiver_http_cb_t     httpCallback;
    void                  *owner;

    /* private copies of configuration strings */
    char *name;
    char *model;
    char *codec;
    char *latency;
    char *executable;
    char *runtimeRoot;

    struct in_addr host;
    struct mdnsd  *mdns;
    uint8_t mac[6];
    uint8_t airplay2Id[6];
    uint16_t portBase;
    uint16_t portRange;
    uint16_t airplay2Port;
    void *backendOwner;
    int httpLength;
    bool metadata;
    bool drift;
    bool flush;

    pthread_mutex_t stateMutex;    /* guards state, generation, flags, name */
    pthread_mutex_t callbackMutex; /* serializes application callbacks */
    enum receiver_state state;
    uint64_t generation;
    bool started;
    bool closing;
};

/*----------------------------------------------------------------------------*/
static char *dup_or_null(const char *s) {
    return s != NULL ? strdup(s) : NULL;
}

static void free_strings(struct receiver *rx) {
    free(rx->name);       rx->name = NULL;
    free(rx->model);      rx->model = NULL;
    free(rx->codec);      rx->codec = NULL;
    free(rx->latency);    rx->latency = NULL;
    free(rx->executable); rx->executable = NULL;
    free(rx->runtimeRoot); rx->runtimeRoot = NULL;
}

/*----------------------------------------------------------------------------*/
receiver_t *receiver_create_with_backend(const receiver_config_t *config,
                                         receiver_event_cb_t callback,
                                         receiver_http_cb_t http_callback,
                                         void *owner,
                                         const receiver_backend_ops_t *ops) {
    struct receiver *rx = calloc(1, sizeof(*rx));
    if (rx == NULL) return NULL;

    rx->name = dup_or_null(config->name);
    rx->model = dup_or_null(config->model);
    rx->codec = dup_or_null(config->codec);
    rx->latency = dup_or_null(config->latency);
    rx->executable = dup_or_null(config->airplay2_executable);
    rx->runtimeRoot = dup_or_null(config->runtime_root);

    char **copies[] = { &rx->name, &rx->model, &rx->codec, &rx->latency,
                        &rx->executable, &rx->runtimeRoot };
    const char *originals[] = { config->name, config->model, config->codec,
                                config->latency, config->airplay2_executable,
                                config->runtime_root };
    bool oom = rx->name == NULL || rx->codec == NULL;
    for (size_t i = 0; i < sizeof(copies) / sizeof(copies[0]); i++) {
        if (originals[i] != NULL && copies[i][0] == NULL) oom = true;
    }
    if (oom) {
        free_strings(rx);
        free(rx);
        return NULL;
    }

    rx->host = config->host;
    rx->mdns = config->mdns;
    memcpy(rx->mac, config->mac, sizeof(rx->mac));
    memcpy(rx->airplay2Id, config->airplay2_id, sizeof(rx->airplay2Id));
    rx->portBase = config->port_base;
    rx->portRange = config->port_range;
    rx->airplay2Port = config->airplay2_port;
    rx->backendOwner = config->backendOwner;
    rx->httpLength = config->http_length;
    rx->metadata = config->metadata;
    rx->drift = config->drift;
    rx->flush = config->flush;

    rx->ops = ops;
    rx->callback = callback;
    rx->httpCallback = http_callback;
    rx->owner = owner;
    rx->state = RX_ST_STOPPED;
    pthread_mutex_init(&rx->stateMutex, NULL);
    pthread_mutex_init(&rx->callbackMutex, NULL);

    /* hand the backend a config whose strings point into our copies */
    receiver_config_t owned = *config;
    owned.name = rx->name;
    owned.model = rx->model;
    owned.codec = rx->codec;
    owned.latency = rx->latency;
    owned.airplay2_executable = rx->executable;
    owned.runtime_root = rx->runtimeRoot;

    if (!ops->create(rx, &owned)) {
        free_strings(rx);
        pthread_mutex_destroy(&rx->stateMutex);
        pthread_mutex_destroy(&rx->callbackMutex);
        free(rx);
        return NULL;
    }
    return rx;
}

/*----------------------------------------------------------------------------*/
receiver_t *receiver_create(const receiver_config_t *config,
                            receiver_event_cb_t callback,
                            receiver_http_cb_t http_callback, void *owner) {
#ifdef RECEIVER_CLASSIC_ENABLED
    if (config->kind == RECEIVER_CLASSIC) {
        return receiver_create_with_backend(config, callback, http_callback,
                                            owner, &receiver_classic_ops);
    }
#endif
#ifdef RECEIVER_AIRPLAY2_ENABLED
    if (config->kind == RECEIVER_AIRPLAY2) {
        return receiver_create_with_backend(config, callback, http_callback,
                                            owner, &receiver_airplay2_ops);
    }
#else
    if (config->kind == RECEIVER_AIRPLAY2) {
        LOG_ERROR("[%p]: AirPlay 2 receiver requested but this build lacks "
                  "it (ENABLE_AIRPLAY2=0)", owner);
        return NULL;
    }
#endif
    (void) callback; (void) http_callback; (void) owner;
    return NULL;
}

/*----------------------------------------------------------------------------*/
bool receiver_start(receiver_t *receiver) {
    struct receiver *rx = receiver;
    bool started;

    if (rx == NULL) return false;

    pthread_mutex_lock(&rx->stateMutex);
    started = rx->started;
    if (!started && !rx->closing) {
        rx->started = true;
        rx->state = RX_ST_IDLE;
    }
    pthread_mutex_unlock(&rx->stateMutex);
    if (started) return true;
    if (rx->closing) return false;

    if (!rx->ops->start(rx)) {
        pthread_mutex_lock(&rx->stateMutex);
        rx->started = false;
        rx->state = RX_ST_STOPPED;
        pthread_mutex_unlock(&rx->stateMutex);
        return false;
    }
    return true;
}

/*----------------------------------------------------------------------------*/
void receiver_stop(receiver_t *receiver) {
    struct receiver *rx = receiver;

    if (rx == NULL) return;
    pthread_mutex_lock(&rx->stateMutex);
    if (!rx->started) {
        pthread_mutex_unlock(&rx->stateMutex);
        return;
    }
    rx->started = false;
    rx->state = RX_ST_STOPPED;
    pthread_mutex_unlock(&rx->stateMutex);

    /* backend stop guarantees no further receiver_emit() runs; draining the
     * callback mutex then proves no delivery is in flight */
    rx->ops->stop(rx);
    pthread_mutex_lock(&rx->callbackMutex);
    pthread_mutex_unlock(&rx->callbackMutex);
}

/*----------------------------------------------------------------------------*/
void receiver_destroy(receiver_t *receiver) {
    struct receiver *rx = receiver;

    if (rx == NULL) return;
    pthread_mutex_lock(&rx->stateMutex);
    rx->closing = true;
    bool started = rx->started;
    rx->started = false;
    rx->state = RX_ST_STOPPED;
    pthread_mutex_unlock(&rx->stateMutex);

    if (started) {
        rx->ops->stop(rx);
    }
    pthread_mutex_lock(&rx->callbackMutex);
    pthread_mutex_unlock(&rx->callbackMutex);

    rx->ops->destroy(rx);

    free_strings(rx);
    pthread_mutex_destroy(&rx->stateMutex);
    pthread_mutex_destroy(&rx->callbackMutex);
    free(rx);
}

/*----------------------------------------------------------------------------*/
void receiver_update_name(receiver_t *receiver, const char *name) {
    struct receiver *rx = receiver;
    if (rx == NULL || name == NULL) return;
    char *copy = strdup(name);
    if (copy == NULL) return;

    pthread_mutex_lock(&rx->stateMutex);
    free(rx->name);
    rx->name = copy;
    pthread_mutex_unlock(&rx->stateMutex);

    if (rx->ops->set_name != NULL) rx->ops->set_name(rx, name);
}

/*----------------------------------------------------------------------------*/
bool receiver_set_volume(receiver_t *receiver, double volume) {
    struct receiver *rx = receiver;

    if (rx == NULL || rx->ops->set_volume == NULL) return false;
    pthread_mutex_lock(&rx->stateMutex);
    bool ok = rx->started && !rx->closing;
    pthread_mutex_unlock(&rx->stateMutex);
    if (!ok) return false;

    /* result is downstream-to-sender feedback; never re-emitted */
    return rx->ops->set_volume(rx, volume);
}

/*----------------------------------------------------------------------------*/
bool receiver_notify(receiver_t *receiver, receiver_event_kind_t kind) {
    struct receiver *rx = receiver;

    if (rx == NULL || rx->ops->notify == NULL) return false;
    if (kind != RX_PLAY && kind != RX_PAUSE && kind != RX_STOP) return false;

    pthread_mutex_lock(&rx->stateMutex);
    bool ok = rx->started && !rx->closing;
    pthread_mutex_unlock(&rx->stateMutex);
    if (!ok) return false;

    return rx->ops->notify(rx, kind);
}

bool receiver_stream_position(receiver_t *receiver,
                              receiver_position_stage_t stage,
                              sample_time_t *out, uint64_t *queued_bytes) {
    struct receiver *rx = receiver;

    if (rx == NULL || out == NULL || rx->ops->position == NULL) return false;
    return rx->ops->position(rx, stage, out, queued_bytes);
}

/*----------------------------------------------------------------------------*/
bool receiver_emit(receiver_t *receiver, const receiver_event_t *event) {
    struct receiver *rx = receiver;
    receiver_event_t out;
    bool forward = true;

    pthread_mutex_lock(&rx->stateMutex);
    if (rx->closing || !rx->started) {
        pthread_mutex_unlock(&rx->stateMutex);
        return false;
    }

    /* stale producer generations are dropped; 0 means "assign current" */
    if (event->generation != 0 && event->generation < rx->generation) {
        pthread_mutex_unlock(&rx->stateMutex);
        return false;
    }

    switch (event->kind) {
    case RX_STREAM_START:
        if (rx->state != RX_ST_IDLE) {
            forward = false; /* duplicate begin for the same producer */
        } else {
            rx->generation = event->generation > rx->generation
                           ? event->generation : rx->generation + 1;
            rx->state = RX_ST_PREPARING;
        }
        break;
    case RX_PLAY:
        if (rx->state == RX_ST_PLAYING) {
            forward = false; /* keep URL and generation, no re-load */
        } else if (rx->state == RX_ST_PREPARING || rx->state == RX_ST_PAUSED) {
            rx->state = RX_ST_PLAYING;
        } else {
            forward = false;
        }
        break;
    case RX_PAUSE:
        if (rx->state == RX_ST_PLAYING) rx->state = RX_ST_PAUSED;
        else forward = false;
        break;
    case RX_FLUSH:
        if (rx->state == RX_ST_IDLE) {
            forward = false;
        } else {
            rx->generation++;
            rx->state = RX_ST_PREPARING;
        }
        break;
    case RX_STOP:
        if (rx->state == RX_ST_IDLE) {
            forward = false; /* duplicate terminal event */
        } else {
            rx->generation++;
            rx->state = RX_ST_IDLE;
        }
        break;
    case RX_AUDIO:
        if (rx->state != RX_ST_PREPARING && rx->state != RX_ST_PLAYING) {
            forward = false;
        }
        break;
    case RX_VOLUME:
    case RX_METADATA:
        if (rx->state == RX_ST_IDLE) forward = false;
        break;
    case RX_ERROR:
        /* terminal, forwarded as-is: the backend must follow with RX_STOP
         * (see receiver_event_kind_t contract); state and generation are
         * closed by that STOP */
        break;
    default:
        forward = false;
        break;
    }

    out = *event;
    out.generation = rx->generation;
    pthread_mutex_unlock(&rx->stateMutex);

    if (!forward || rx->callback == NULL) return forward;

    pthread_mutex_lock(&rx->callbackMutex);
    rx->callback(rx->owner, &out);
    pthread_mutex_unlock(&rx->callbackMutex);
    return true;
}

/*----------------------------------------------------------------------------*/
/* accessors                                                                  */
/*----------------------------------------------------------------------------*/
void *receiver_backend_state(receiver_t *receiver) {
    return receiver->backendState;
}

void receiver_set_backend_state(receiver_t *receiver, void *state) {
    receiver->backendState = state;
}

bool receiver_is_closing(receiver_t *receiver) {
    struct receiver *rx = receiver;
    pthread_mutex_lock(&rx->stateMutex);
    bool closing = rx->closing;
    pthread_mutex_unlock(&rx->stateMutex);
    return closing;
}

void *receiver_owner(receiver_t *receiver) {
    return receiver->owner;
}

const char *receiver_name(receiver_t *receiver) {
    return receiver->name;
}

const char *receiver_codec(receiver_t *receiver) {
    return receiver->codec;
}

const char *receiver_latency(receiver_t *receiver) {
    return receiver->latency;
}

const char *receiver_runtime_root(receiver_t *receiver) {
    return receiver->runtimeRoot;
}

const char *receiver_executable(receiver_t *receiver) {
    return receiver->executable;
}

struct mdnsd *receiver_mdns(receiver_t *receiver) {
    return receiver->mdns;
}

struct in_addr receiver_host(receiver_t *receiver) {
    return receiver->host;
}

uint16_t receiver_port_base(receiver_t *receiver) {
    return receiver->portBase;
}

uint16_t receiver_port_range(receiver_t *receiver) {
    return receiver->portRange;
}

uint16_t receiver_airplay2_port(receiver_t *receiver) {
    return receiver->airplay2Port;
}

int receiver_http_length(receiver_t *receiver) {
    return receiver->httpLength;
}

bool receiver_metadata_enabled(receiver_t *receiver) {
    return receiver->metadata;
}

bool receiver_flush_enabled(receiver_t *receiver) {
    return receiver->flush;
}

bool receiver_drift_enabled(receiver_t *receiver) {
    return receiver->drift;
}

const uint8_t *receiver_mac(receiver_t *receiver) {
    return receiver->mac;
}

const uint8_t *receiver_airplay2_id(receiver_t *receiver) {
    return receiver->airplay2Id;
}

receiver_http_cb_t receiver_http_callback(receiver_t *receiver) {
    return receiver->httpCallback;
}
