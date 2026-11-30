/*
 *  playout_clock mapping tests (plan Task 8: timestamp mapping).
 *  See LICENSE
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "playout_clock.h"

#define RATE 44100u
#define FRAME_NS (1000000000LL / RATE)
#define BLOCK 352u   /* one RTP packet of frames */

static int64_t abs64(int64_t v) { return v < 0 ? -v : v; }

static void feed(playout_clock_t *pc, uint64_t gen, uint64_t frame,
                 int64_t pres, int64_t bridge) {
    playout_clock_sample(pc, gen, frame, pres, bridge);
}

static void shouldRefusePredictionWithoutTwoAnchors(void) {
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    sample_time_t st;
    assert(!playout_clock_predict(&pc, 1, 0, &st));
    feed(&pc, 1, 0, 1000000000000LL, 1000000000000LL);
    /* one anchor is not a line */
    assert(!playout_clock_predict(&pc, 1, 0, &st));
    printf(" refuse_prediction_without_two_anchors ok\n");
}

static void shouldTrackPerfectSchedule(void) {
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 500000000000LL;
    int64_t offset = 50000000LL;   /* bridge sees frames 50 ms after sched */
    for (uint64_t f = 0, i = 0; i < 200; f += BLOCK, i++) {
        int64_t pres = base + (int64_t)f * FRAME_NS;
        feed(&pc, 1, f, pres, pres + offset);
    }
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, 44100, &st));
    int64_t expect = base + 44100LL * FRAME_NS;
    assert(abs64(st.source_presentation_ns - expect) <= 1000);
    assert(st.generation == 1);
    assert(st.clock_epoch == 0);
    printf(" track_perfect_schedule ok\n");
}

static void shouldTrackClockDrift(void) {
    /* presentation schedule runs 100 ppm fast against frame math over
     * 60 s; the two-anchor line must keep endpoint error small */
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 900000000000LL;
    for (uint64_t f = 0; f < RATE * 60; f += BLOCK) {
        int64_t pres = base + (int64_t)f * FRAME_NS +
                       (int64_t)f * FRAME_NS / 10000;   /* +100 ppm */
        feed(&pc, 1, f, pres, pres + 40000000LL);
    }
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, RATE * 30, &st));
    int64_t expect = base + (int64_t)(RATE * 30) * FRAME_NS +
                     (int64_t)(RATE * 30) * FRAME_NS / 10000;
    assert(abs64(st.source_presentation_ns - expect) < 1000000);  /* < 1 ms */
    printf(" track_clock_drift ok\n");
}

static void shouldBumpEpochOnPresentationJump(void) {
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 100000000000LL;
    uint64_t f;
    for (f = 0; f < 200 * BLOCK; f += BLOCK)
        feed(&pc, 1, f, base + (int64_t)f * FRAME_NS, 0);
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, f, &st));
    uint64_t epoch0 = st.clock_epoch;

    /* sender re-locks: presentation jumps +500 ms with no frame jump */
    int64_t jumped = base + (int64_t)f * FRAME_NS + 500000000LL;
    feed(&pc, 1, f, jumped, 0);
    assert(pc.clock_epoch == epoch0 + 1);
    /* right after the jump there is no valid line yet */
    assert(!playout_clock_predict(&pc, 1, f + 10 * BLOCK, &st));
    /* two new anchors unlock again on the new epoch */
    feed(&pc, 1, f + BLOCK, jumped + (int64_t)BLOCK * FRAME_NS, 0);
    feed(&pc, 1, f + 2 * BLOCK, jumped + (int64_t)2 * BLOCK * FRAME_NS, 0);
    assert(playout_clock_predict(&pc, 1, f + BLOCK, &st));
    assert(st.clock_epoch == epoch0 + 1);
    printf(" bump_epoch_on_presentation_jump ok\n");
}

static void shouldRejectStaleGenerationAndFrame(void) {
    playout_clock_t pc;
    playout_clock_init(&pc, 7);
    assert(!playout_clock_sample(&pc, 6, 0, 1000, 1000));   /* old gen */
    assert(playout_clock_sample(&pc, 7, 1000, 1000000000LL, 0));
    assert(!playout_clock_sample(&pc, 7, 500, 999000000LL, 0)); /* old frame */
    printf(" reject_stale_generation_and_frame ok\n");
}

static void shouldStayPreciseWithHugeBase(void) {
    /* absolute presentation near 2^60: integer math must not lose ns */
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 0x0FFFFFFFFFFFF000LL;
    for (uint64_t f = 0; f < RATE * 600; f += RATE)   /* 1 s steps, 10 min */
        feed(&pc, 1, f, base + (int64_t)f * FRAME_NS, 0);
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, RATE * 300, &st));
    int64_t expect = base + (int64_t)(RATE * 300) * FRAME_NS;
    assert(abs64(st.source_presentation_ns - expect) < 1000000);  /* < 1 ms */
    printf(" stay_precise_with_huge_base ok\n");
}

static void shouldReportUncertaintyCoveringJitter(void) {
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 300000000000LL;
    uint64_t f = 0;
    for (uint64_t i = 0; i < 100; i++, f += BLOCK) {
        int64_t jitter = (i % 2 ? 2000000 : -2000000);   /* +/- 2 ms */
        feed(&pc, 1, f, base + (int64_t)f * FRAME_NS + jitter, 0);
    }
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, f / 2, &st));
    assert(st.uncertainty_ns >= 1000000);   /* must reflect real jitter */
    printf(" report_uncertainty_covering_jitter ok\n");
}

static void shouldStayPreciseOver24Hours(void) {
    /* radio-style session: no flush for 24 h; anchor span ~3.8e9 frames
     * overflowed the old split-multiply (review finding) */
    playout_clock_t pc;
    playout_clock_init(&pc, 1);
    int64_t base = 400000000000LL;
    for (uint64_t s = 0; s <= 86400; s++) {
        uint64_t f = s * RATE;
        /* f = s * RATE, so the true schedule is exactly base + s seconds;
         * the anchor slope still carries the fractional ns/frame */
        feed(&pc, 1, f, base + (int64_t)s * 1000000000LL, 0);
    }
    sample_time_t st;
    assert(playout_clock_predict(&pc, 1, 43200ULL * RATE, &st));
    int64_t expect = base + 43200LL * 1000000000LL;
    assert(abs64(st.source_presentation_ns - expect) < 1000000);  /* < 1 ms */
    printf(" stay_precise_over_24_hours ok\n");
}

int main(void) {
    shouldRefusePredictionWithoutTwoAnchors();
    shouldTrackPerfectSchedule();
    shouldTrackClockDrift();
    shouldBumpEpochOnPresentationJump();
    shouldRejectStaleGenerationAndFrame();
    shouldStayPreciseWithHugeBase();
    shouldStayPreciseOver24Hours();
    shouldReportUncertaintyCoveringJitter();
    printf("timestamp_test: all tests passed\n");
    return 0;
}
