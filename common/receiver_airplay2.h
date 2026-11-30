/*
 *  AirPlay 2 receiver adapter — public helpers used by application
 *  integration (identity derivation and sender-volume normalization).
 *
 *  See LICENSE
 */

#ifndef RECEIVER_AIRPLAY2_H
#define RECEIVER_AIRPLAY2_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool receiver_airplay2_prepare(const char *app, char *exe, size_t exeSize,
                               char *root, size_t rootSize);

/* Normalize the sender's AirPlay dB field to a slider position in 0..1.
 * The mute value -144 and anything at or below -30 dB map to 0; 0 dB maps
 * to 1; non-finite input fails. */
bool receiver_airplay2_normalize_volume(double db, double *normalized);

/* Stable per-device receiver identity derived from application name,
 * device UDN, and the saved classic MAC. The locally administered bit is
 * set and the multicast bit cleared. The classic MAC is never modified. */
void receiver_airplay2_derive_id(const char *app, const char *udn,
                                 const uint8_t mac[6], uint8_t out[6]);

/* 12 hex digits, for the persisted <airplay2_id> config value */
void receiver_airplay2_format_id(const uint8_t id[6], char out[13]);
bool receiver_airplay2_parse_id(const char *hex, uint8_t out[6]);

#ifdef __cplusplus
}
#endif

#endif /* RECEIVER_AIRPLAY2_H */
