/*
 *  AirPlay 2 identity and volume helpers. Portable and dependency-free
 *  so applications can link them even when the build excludes the
 *  AirPlay 2 adapter (ENABLE_AIRPLAY2=0).
 *
 *  See LICENSE
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "receiver_airplay2.h"

bool receiver_airplay2_normalize_volume(double db, double *normalized) {
    if (!isfinite(db)) return false;
    if (db <= -30.0) *normalized = 0.0;
    else if (db >= 0.0) *normalized = 1.0;
    else *normalized = (db + 30.0) / 30.0;
    return true;
}

void receiver_airplay2_derive_id(const char *app, const char *udn,
                                 const uint8_t mac[6], uint8_t out[6]) {
    /* FNV-1a over app:udn:mac; take six bytes; locally administered,
     * unicast */
    uint64_t h = 0xcbf29ce484222325ULL;
    const char *parts[3] = { app != NULL ? app : "",
                             udn != NULL ? udn : "", "" };
    for (int p = 0; p < 3; p++) {
        for (const char *s = parts[p]; s != NULL && *s != 0; s++) {
            h ^= (uint8_t) *s;
            h *= 0x100000001b3ULL;
        }
        h ^= ':';
        h *= 0x100000001b3ULL;
    }
    if (mac != NULL) {
        for (int i = 0; i < 6; i++) {
            char hex[3];
            snprintf(hex, sizeof(hex), "%02x", mac[i]);
            h ^= (uint8_t) hex[0];
            h *= 0x100000001b3ULL;
            h ^= (uint8_t) hex[1];
            h *= 0x100000001b3ULL;
        }
    }
    for (int i = 0; i < 6; i++) out[i] = (uint8_t) (h >> (8 * i));
    out[0] |= 0x02;
    out[0] &= (uint8_t) ~0x01;
}

void receiver_airplay2_format_id(const uint8_t id[6], char out[13]) {
    for (int i = 0; i < 6; i++) {
        snprintf(out + 2 * i, 3, "%02x", id[i]);
    }
    out[12] = 0;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool receiver_airplay2_parse_id(const char *hex, uint8_t out[6]) {
    if (hex == NULL || strlen(hex) != 12) return false;
    for (int i = 0; i < 6; i++) {
        int hi = hexval(hex[2 * i]), lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t) ((hi << 4) | lo);
    }
    return true;
}
