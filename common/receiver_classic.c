/*
 *  Classic RAOP receiver backend — thin adapter over libraop raopsr_*.
 *
 *  See LICENSE
 *
 *  Preserves classic behavior: libraop owns the RTSP/HTTP stream and its
 *  URL; this adapter only maps RAOP_* events to receiver events and builds
 *  the same stream URL the applications used to build themselves.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#ifndef _WIN32
#include <arpa/inet.h>
#endif

#include "raop_server.h"
#include "receiver_int.h"

struct classic_state {
    struct raopsr_s *ctx;
    char model[64];
    char codecExt[32];
    uint32_t streamCount;
};

/*----------------------------------------------------------------------------*/
static void classic_cb(void *owner, raopsr_event_t event, ...) {
    receiver_t *receiver = (receiver_t *) owner;
    struct classic_state *st = (struct classic_state *) receiver_backend_state(receiver);
    receiver_event_t ev;
    char url[128];
    va_list args;

    memset(&ev, 0, sizeof(ev));
    va_start(args, event);

    switch (event) {
    case RAOP_STREAM:
        ev.kind = RX_STREAM_START;
        break;
    case RAOP_PLAY: {
        uint32_t port = va_arg(args, uint32_t);
        snprintf(url, sizeof(url), "http://%s:%u/stream-%u.%s",
                 inet_ntoa(receiver_host(receiver)), port,
                 st->streamCount++, st->codecExt);
        ev.kind = RX_PLAY;
        ev.url = url;
        break;
    }
    case RAOP_FLUSH:
        ev.kind = RX_FLUSH;
        break;
    case RAOP_PAUSE:
        ev.kind = RX_PAUSE;
        break;
    case RAOP_STOP:
        ev.kind = RX_STOP;
        break;
    case RAOP_VOLUME:
        ev.kind = RX_VOLUME;
        ev.volume = va_arg(args, double); /* libraop already 0..1 */
        break;
    case RAOP_METADATA:
    case RAOP_ARTWORK: {
        raopsr_metadata_t *md = va_arg(args, raopsr_metadata_t *);
        ev.kind = RX_METADATA;
        if (md != NULL) {
            ev.title = md->title;
            ev.artist = md->artist;
            ev.album = md->album;
            ev.artwork = md->artwork;
        }
        break;
    }
    default:
        va_end(args);
        return;
    }

    (void) receiver_emit(receiver, &ev);
    va_end(args);
}

/*----------------------------------------------------------------------------*/
static bool classic_create(receiver_t *receiver,
                           const receiver_config_t *config) {
    struct classic_state *st = calloc(1, sizeof(*st));
    if (st == NULL) return false;

    snprintf(st->model, sizeof(st->model), "%s",
             config->model != NULL ? config->model : "aircast");
    /* codec extension only, as the applications did ("%31[^:]") */
    if (sscanf(config->codec, "%31[^:]", st->codecExt) != 1) {
        snprintf(st->codecExt, sizeof(st->codecExt), "flac");
    }
    receiver_set_backend_state(receiver, st);
    return true;
}

/*----------------------------------------------------------------------------*/
static void classic_http_cb(void *owner, struct key_data_s *headers, struct key_data_s *response) {
    receiver_t *receiver = owner;
    receiver_http_callback(receiver)(receiver_owner(receiver), headers, response);
}

static bool classic_start(receiver_t *receiver) {
    struct classic_state *st =
        (struct classic_state *) receiver_backend_state(receiver);
    unsigned char *mac = (unsigned char *) receiver_mac(receiver);
    char *codec = NULL;

    /* raopsr_create takes non-const char* but parses without retaining */
    codec = strdup(receiver_codec(receiver));
    if (codec == NULL) return false;

    st->ctx = raopsr_create(receiver_host(receiver), receiver_mdns(receiver),
                            (char *) receiver_name(receiver), st->model, mac,
                            codec,
                            receiver_metadata_enabled(receiver),
                            receiver_drift_enabled(receiver),
                            receiver_flush_enabled(receiver),
                            (char *) receiver_latency(receiver),
                            receiver, classic_cb,
                            receiver_http_callback(receiver) ? classic_http_cb : NULL,
                            receiver_port_base(receiver),
                            receiver_port_range(receiver),
                            receiver_http_length(receiver));
    free(codec);
    return st->ctx != NULL;
}

/*----------------------------------------------------------------------------*/
static void classic_stop(receiver_t *receiver) {
    struct classic_state *st =
        (struct classic_state *) receiver_backend_state(receiver);

    if (st->ctx != NULL) {
        raopsr_delete(st->ctx);  /* joins RTSP/search threads */
        st->ctx = NULL;
    }
}

/*----------------------------------------------------------------------------*/
static void classic_set_name(receiver_t *receiver, const char *name) {
    struct classic_state *st =
        (struct classic_state *) receiver_backend_state(receiver);
    if (st->ctx != NULL) raopsr_update(st->ctx, (char *) name, st->model);
}

/*----------------------------------------------------------------------------*/
static bool classic_set_volume(receiver_t *receiver, double volume) {
    struct classic_state *st =
        (struct classic_state *) receiver_backend_state(receiver);
    if (st->ctx == NULL) return false;
    raopsr_notify(st->ctx, RAOP_VOLUME, &volume);
    return true;
}

/*----------------------------------------------------------------------------*/
static bool classic_notify(receiver_t *receiver, receiver_event_kind_t kind) {
    struct classic_state *st =
        (struct classic_state *) receiver_backend_state(receiver);
    raopsr_event_t event;

    if (st->ctx == NULL) return false;
    switch (kind) {
    case RX_PLAY:  event = RAOP_PLAY;  break;
    case RX_PAUSE: event = RAOP_PAUSE; break;
    case RX_STOP:  event = RAOP_STOP;  break;
    default: return false;
    }
    raopsr_notify(st->ctx, event, NULL);
    return true;
}

/*----------------------------------------------------------------------------*/
static void classic_destroy(receiver_t *receiver) {
    free(receiver_backend_state(receiver));
    receiver_set_backend_state(receiver, NULL);
}

/*----------------------------------------------------------------------------*/
const receiver_backend_ops_t receiver_classic_ops = {
    .create = classic_create,
    .start = classic_start,
    .stop = classic_stop,
    .set_name = classic_set_name,
    .set_volume = classic_set_volume,
    .notify = classic_notify,
    .destroy = classic_destroy,
};
