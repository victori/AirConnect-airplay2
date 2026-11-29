/*
 *  Mapping between output frame position and AirPlay source presentation
 *  time for one stream generation. Phase 2 group sync only.
 *
 *  Clock domains (see tests/airplay2/timing.md):
 *   - source_presentation_ns: the sender's scheduled playout time for a
 *     frame, expressed in the bridge's CLOCK_MONOTONIC domain (the child
 *     converts from its CLOCK_MONOTONIC_RAW timing before sending).
 *   - bridge_monotonic_ns: CLOCK_MONOTONIC on this machine, used for
 *     staleness/TTL only; the mapping itself is frame -> presentation.
 *   - destination_time_ns: a destination's own render clock; only the
 *     model adapter that produced it may interpret it.
 *
 *  The mapping is an affine line bridge_ns = a + (frame - f0) * num / den
 *  through the two most recent accepted anchor samples, integer fixed
 *  point so huge absolute timestamps lose no precision. Until two
 *  samples spanning a real interval are in, no prediction is offered:
 *  callers must treat a missing mapping as HOLD, never as zero error.
 *
 *  See LICENSE
 */

#ifndef PLAAYOUT_CLOCK_H
#define PLAAYOUT_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

/* one timed audio fact: source frame N was scheduled to be heard at
 * source_presentation_ns; bridge_monotonic_ns is when the bridge saw it */
typedef struct {
    uint64_t generation;
    uint64_t clock_epoch;
    uint64_t source_frame_index;
    int64_t  source_presentation_ns;
    int64_t  bridge_monotonic_ns;
    int64_t  uncertainty_ns;
} sample_time_t;

/* one observation of actual rendered output from a destination adapter */
typedef struct {
    uint64_t generation;
    uint64_t clock_epoch;
    uint64_t rendered_frame_index;
    int64_t  destination_time_ns;
    int64_t  bridge_monotonic_ns;
    int64_t  uncertainty_ns;
} render_observation_t;

typedef struct {
    uint64_t generation;      /* stream generation this clock belongs to */
    uint64_t clock_epoch;     /* incremented on every mapping discontinuity */

    /* two anchors, ordered by frame index; affine line through them */
    bool     have_a1, have_a2;
    uint64_t a1_frame, a2_frame;
    int64_t  a1_pres_ns, a2_pres_ns;

    uint64_t last_frame;      /* highest accepted frame index */
    int64_t  residual_ns;     /* max |sample - line| since last epoch reset */
    uint64_t samples;         /* accepted samples since the last epoch reset */
} playout_clock_t;

/* anchors must span at least this many frames before predictions unlock
 * (~431 frames = 10 ms at 44.1 kHz) */
#define PLAAYOUT_MIN_SPAN_FRAMES 431

/* residuals larger than this mark a clock re-lock: the epoch increments
 * and anchors reset */
#define PLAAYOUT_DISCONTINUITY_NS 25000000LL   /* 25 ms */

void playout_clock_init(playout_clock_t *pc, uint64_t generation);

/* Feed one timed PCM block. frame_index is the first output frame of the
 * block in this generation, pres_ns its presentation time in bridge
 * domain, bridge_ns the bridge's clock when the block was received.
 * Untimed blocks (ACAP flags bit 0 clear) must not be passed.
 * Returns true when the sample was accepted into the mapping, false when
 * it was rejected (stale generation, stale frame index). Increments
 * clock_epoch internally on a detected presentation discontinuity. */
bool playout_clock_sample(playout_clock_t *pc, uint64_t generation,
                          uint64_t frame_index, int64_t pres_ns,
                          int64_t bridge_ns);

/* Predict the bridge-domain time at which frame `frame_index` was
 * scheduled to be heard. False = no valid mapping yet (caller must
 * HOLD). On success *out carries generation, epoch, prediction and the
 * current uncertainty (max observed residual). */
bool playout_clock_predict(const playout_clock_t *pc, uint64_t generation,
                           uint64_t frame_index, sample_time_t *out);

#endif /* PLAAYOUT_CLOCK_H */
