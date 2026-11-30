/*
 *  raopsr_* link stubs for tests that exercise receiver dispatch without
 *  pulling libraop. Signatures come from the pinned raop_server.h.
 *
 *  See LICENSE
 */

#include <stdlib.h>
#include "raop_server.h"

struct raopsr_s *raopsr_create(struct in_addr serverAddress,
                               struct mdnsd *mdnsContext,
                               char *instanceName, char *model,
                               unsigned char mac[6], char *codec,
                               bool metadata, bool drift, bool flush,
                               char *latency, void *owner,
                               raopsr_cb_t callback,
                               raop_http_cb_t http_callback,
                               unsigned short port_base,
                               unsigned short port_range,
                               int http_length) {
    (void) serverAddress; (void) mdnsContext; (void) instanceName;
    (void) model; (void) mac; (void) codec; (void) metadata; (void) drift;
    (void) flush; (void) latency; (void) owner; (void) callback;
    if (http_callback) http_callback(owner, NULL, NULL);
     (void) port_base; (void) port_range;
    (void) http_length;
    return calloc(1, 64);   /* opaque non-NULL handle */
}

void raopsr_delete(struct raopsr_s *context) {
    free(context);
}

void raopsr_update(struct raopsr_s *context, char *name, char *model) {
    (void) context; (void) name; (void) model;
}

void raopsr_notify(struct raopsr_s *context, raopsr_event_t event,
                   void *value) {
    (void) context; (void) event; (void) value;
}
