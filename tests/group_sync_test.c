/*
 *  group_sync controller tests (plan Task 9 deterministic cases).
 *  See LICENSE
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "group_sync.h"

#define RATE 44100u
#define FRAME_NS (1000000000LL / RATE)
#define NOW 1000000000000LL

static group_sync_config_t test_cfg(void) {
    group_sync_config_t c;
    memset(&c, 0, sizeof(c));
    c.rate_hz = RATE;
    c.acceptance_window_ns = 10000000LL;          /* 10 ms */
    c.max_correction_ns = 250000000LL;            /* 250 ms */
    c.max_correction_rate_ns_per_s = 50000000LL;  /* 50 ms per second */
    c.uncertainty_limit_ns = 15000000LL;          /* 15 ms */
    c.observation_ttl_ns = 2000000000LL;          /* 2 s */
    return c;
}

/* target: frame T scheduled to be heard at NOW + 1s */
static sample_time_t target_at(uint64_t frame, int64_t heard_ns,
                               int64_t unc) {
    sample_time_t t;
    memset(&t, 0, sizeof(t));
    t.generation = 1;
    t.clock_epoch = 0;
    t.source_frame_index = frame;
    t.source_presentation_ns = heard_ns;
    t.bridge_monotonic_ns = NOW;
    t.uncertainty_ns = unc;
    return t;
}

/* rendered_frame had left the speaker at bridge time render_ns */
static render_observation_t obs_at(uint64_t rendered, int64_t render_ns,
                                   int64_t unc) {
    render_observation_t o;
    memset(&o, 0, sizeof(o));
    o.generation = 1;
    o.clock_epoch = 0;
    o.rendered_frame_index = rendered;
    o.destination_time_ns = render_ns;
    o.bridge_monotonic_ns = render_ns;
    o.uncertainty_ns = unc;
    return o;
}

static void shouldReportOkOnZeroError(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    /* frame T heard exactly at target: rendered T at the target instant */
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW, 1000000);
    int64_t corr = 12345;
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_OK);
    assert(corr == 0);
    printf(" ok_on_zero_error ok\n");
}

static void shouldCorrectLateDevice(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    /* +30 ms late: frame T reaches the speaker 30 ms after its schedule */
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW + 30000000LL,
                                    1000000);
    int64_t corr = 0;
    /* evaluation must happen after the observation instant */
    group_sync_status_t s = group_sync_evaluate(&gs, &t, &o, NOW + 30000001LL,
                                                &corr);
    assert(s == GROUP_SYNC_OK);
    /* late sound -> negative delta (pull playout earlier) */
    assert(corr < 0);
    assert(corr >= -30000000LL - 10000000LL);   /* error magnitude, bounded */
    /* second eval with the same observation: desired == applied, so the
     * controller must converge, not keep pushing */
    int64_t corr2 = 0;
    assert(group_sync_evaluate(&gs, &t, &o, NOW + 200000000LL,
                               &corr2) == GROUP_SYNC_OK);
    assert(corr2 == 0);
    printf(" correct_late_device ok\n");
}

static void shouldSlewLimitRateOfChange(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    int64_t corr = 0;
    /* first correction: -30 ms applied in full (no previous eval) */
    render_observation_t o1 = obs_at(T, NOW + 30000000LL, 1000000);
    assert(group_sync_evaluate(&gs, &t, &o1, NOW + 30000001LL,
                               &corr) == GROUP_SYNC_OK);
    assert(corr == -30000000LL);
    /* error jumps to +100 ms 70 ms later: desired moves -70 ms but the
     * 50 ms/s slew limit allows only ~3.5 ms in that interval */
    render_observation_t o2 = obs_at(T, NOW + 100000000LL, 1000000);
    assert(group_sync_evaluate(&gs, &t, &o2, NOW + 100000000LL,
                               &corr) == GROUP_SYNC_OK);
    assert(corr < 0);
    assert(corr > -4000000);      /* capped near 50e6 * 70e-6 = 3.5 ms */
    assert(corr < -3000000);
    printf(" slew_limit_rate_of_change ok\n");
}

static void shouldCorrectEarlyDevice(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW - 30000000LL,
                                    1000000);
    int64_t corr = 0;
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_OK);
    assert(corr > 0);
    printf(" correct_early_device ok\n");
}

static void shouldHoldOnStaleData(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW, 1000000);
    int64_t corr = 0;

    o.generation = 2;   /* feedback from another stream */
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_HOLD);
    o.generation = 1;

    t.clock_epoch = 3;  /* target and feedback from different clock epochs */
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_HOLD);
    t.clock_epoch = 0;

    /* missing observation */
    assert(group_sync_evaluate(&gs, &t, NULL, NOW, &corr) == GROUP_SYNC_HOLD);

    /* stale observation: older than TTL relative to now */
    render_observation_t old = obs_at(T, NOW - 5000000000LL, 1000000);
    assert(group_sync_evaluate(&gs, &t, &old, NOW, &corr) == GROUP_SYNC_HOLD);
    assert(corr == 0);
    printf(" hold_on_stale_data ok\n");
}

static void shouldDeclareUnsyncableOnBadUncertainty(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW, 20000000);  /* >15ms */
    int64_t corr = 0;
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr)
           == GROUP_SYNC_UNSYNCABLE);

    /* uncertainty on the target side destroys confidence too */
    group_sync_t gs2;
    group_sync_config_t cfg2 = test_cfg();
    group_sync_init(&gs2, &cfg2, 1);
    sample_time_t t2 = target_at(T, NOW, 40000000);
    assert(group_sync_evaluate(&gs2, &t2, &o, NOW, &corr)
           == GROUP_SYNC_UNSYNCABLE);
    printf(" declare_unsyncable_on_bad_uncertainty ok\n");
}

static void shouldClampCorrectionToOneStepMax(void) {
    group_sync_t gs;
    group_sync_config_t c = test_cfg();
    c.acceptance_window_ns = 1000000;   /* 1 ms so big error stays */
    group_sync_init(&gs, &c, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    /* 5 s late: far beyond max_correction_ns */
    render_observation_t o = obs_at(T, NOW + 5000000000LL,
                                    1000000);
    int64_t corr = 0;
    group_sync_status_t s = group_sync_evaluate(&gs, &t, &o, NOW + 5000000001LL,
                                               &corr);
    /* first miss: correction still commanded, clamped to one-step max */
    assert(s == GROUP_SYNC_OK);
    assert(corr == -c.max_correction_ns);
    /* repeats of an uncorrectable error latch to UNSYNCABLE */
    assert(group_sync_evaluate(&gs, &t, &o, NOW + 5000000002LL,
                               &corr) == GROUP_SYNC_OK);
    s = group_sync_evaluate(&gs, &t, &o, NOW + 5000000003LL, &corr);
    assert(s == GROUP_SYNC_UNSYNCABLE);
    assert(corr == 0);
    printf(" clamp_correction_to_one_step_max ok\n");
}

static void shouldHoldAgainAfterGenerationReset(void) {
    group_sync_t gs;
    group_sync_config_t cfg = test_cfg();
    group_sync_init(&gs, &cfg, 1);
    uint64_t T = 441000;
    sample_time_t t = target_at(T, NOW, 1000000);
    render_observation_t o = obs_at(T, NOW, 1000000);
    int64_t corr = 0;
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_OK);

    group_sync_reset_generation(&gs, 2);
    /* old-generation data must HOLD; aligned data on gen 2 restores OK */
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_HOLD);
    t.generation = 2;
    o.generation = 2;
    assert(group_sync_evaluate(&gs, &t, &o, NOW, &corr) == GROUP_SYNC_OK);
    printf(" hold_again_after_generation_reset ok\n");
}

int main(void) {
    shouldReportOkOnZeroError();
    shouldCorrectLateDevice();
    shouldSlewLimitRateOfChange();
    shouldCorrectEarlyDevice();
    shouldHoldOnStaleData();
    shouldDeclareUnsyncableOnBadUncertainty();
    shouldClampCorrectionToOneStepMax();
    shouldHoldAgainAfterGenerationReset();
    printf("group_sync_test: all tests passed\n");
    return 0;
}
