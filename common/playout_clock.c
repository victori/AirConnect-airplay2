/*
 *  Output-frame -> AirPlay presentation-time mapping for one stream
 *  generation. Integer affine line through two anchors: a fixed early
 *  anchor and the newest accepted sample, so slope estimation spans a
 *  long interval while absolute timestamps lose no precision.
 *
 *  See LICENSE
 */

#include "playout_clock.h"

#include <string.h>

static int64_t abs64(int64_t v) { return v < 0 ? -v : v; }

/* a1_pres + (frame - a1_frame) * dp / df, exact within int64 results.
 * With 128-bit integers (every 64-bit target here) the product is exact
 * for any session length. Without them, sample() slides a1 before the
 * anchor span can make delta * frac overflow: df stays below 2^31 frames
 * (~13.5 h) and predictions within two spans stay inside int64. */
static int64_t line_at(uint64_t a1_frame, int64_t a1_pres,
                       int64_t dp, uint64_t df, uint64_t frame) {
    int64_t delta = (int64_t)(frame - a1_frame);
#if defined(__SIZEOF_INT128__)
    return a1_pres +
           (int64_t)((__int128)delta * (__int128)dp / (__int128)df);
#else
    int64_t slope = dp / (int64_t)df;
    int64_t frac = dp - slope * (int64_t)df;
    return a1_pres + delta * slope + delta * frac / (int64_t)df;
#endif
}

void playout_clock_init(playout_clock_t *pc, uint64_t generation) {
    memset(pc, 0, sizeof(*pc));
    pc->generation = generation;
}

bool playout_clock_sample(playout_clock_t *pc, uint64_t generation,
                          uint64_t frame_index, int64_t pres_ns,
                          int64_t bridge_ns) {
    (void) bridge_ns;   /* staleness is the caller's; the line ignores it */
    if (generation != pc->generation) return false;
    if (pc->samples != 0 && frame_index <= pc->last_frame) return false;

    if (pc->samples == 0) {
        pc->have_a1 = true;
        pc->a1_frame = frame_index;
        pc->a1_pres_ns = pres_ns;
        pc->last_frame = frame_index;
        pc->samples = 1;
        return true;
    }

    if (pc->have_a2 && pc->a2_frame > pc->a1_frame &&
        frame_index - pc->a1_frame >= PLAAYOUT_MIN_SPAN_FRAMES) {
        /* check the sample against the current line before accepting */
        int64_t dp = pc->a2_pres_ns - pc->a1_pres_ns;
        uint64_t df = pc->a2_frame - pc->a1_frame;
        int64_t pred = line_at(pc->a1_frame, pc->a1_pres_ns, dp, df,
                               frame_index);
        int64_t residual = abs64(pres_ns - pred);
        if (residual > PLAAYOUT_DISCONTINUITY_NS) {
            /* clock re-lock: epoch advances, anchors restart here */
            pc->clock_epoch++;
            pc->a1_frame = frame_index;
            pc->a1_pres_ns = pres_ns;
            pc->have_a2 = false;
            pc->residual_ns = 0;
            pc->samples = 1;
            pc->last_frame = frame_index;
            return true;
        }
        if (residual > pc->residual_ns) pc->residual_ns = residual;
#if !defined(__SIZEOF_INT128__)
        /* keep the anchor span small enough that line_at cannot overflow */
        if (frame_index - pc->a1_frame > (1ULL << 31)) {
            pc->a1_frame = pc->a2_frame;
            pc->a1_pres_ns = pc->a2_pres_ns;
        }
#endif
    }

    if (!pc->have_a2) {
        pc->have_a2 = true;
    }
    pc->a2_frame = frame_index;
    pc->a2_pres_ns = pres_ns;
    pc->last_frame = frame_index;
    pc->samples++;
    return true;
}

bool playout_clock_predict(const playout_clock_t *pc, uint64_t generation,
                           uint64_t frame_index, sample_time_t *out) {
    if (generation != pc->generation) return false;
    if (!pc->have_a1 || !pc->have_a2) return false;
    if (pc->a2_frame - pc->a1_frame < PLAAYOUT_MIN_SPAN_FRAMES) return false;

    int64_t dp = pc->a2_pres_ns - pc->a1_pres_ns;
    uint64_t df = pc->a2_frame - pc->a1_frame;

    out->generation = pc->generation;
    out->clock_epoch = pc->clock_epoch;
    out->source_frame_index = frame_index;
    out->source_presentation_ns = line_at(pc->a1_frame, pc->a1_pres_ns, dp, df,
                                          frame_index);
    out->bridge_monotonic_ns = 0;   /* prediction, not an observation */
    out->uncertainty_ns = pc->residual_ns;
    return true;
}
