/*
 *  Group synchronization controller for one AirPlay 2 virtual speaker.
 *  See LICENSE and common/group_sync.h for the contract.
 *
 *  See LICENSE
 */

#include "group_sync.h"

#include <string.h>

const group_sync_config_t group_sync_default_config = {
    .rate_hz = 44100,
    .acceptance_window_ns = 10000000LL,          /* 10 ms */
    .max_correction_ns = 250000000LL,            /* 250 ms */
    .max_correction_rate_ns_per_s = 50000000LL,  /* 50 ms per second */
    .uncertainty_limit_ns = 15000000LL,          /* 15 ms */
    .observation_ttl_ns = 2000000000LL,          /* 2 s */
};

static int64_t abs64(int64_t v) { return v < 0 ? -v : v; }

void group_sync_init(group_sync_t *gs, const group_sync_config_t *cfg,
                     uint64_t generation) {
    memset(gs, 0, sizeof(*gs));
    gs->cfg = *cfg;
    gs->generation = generation;
    gs->bound = true;
}

void group_sync_reset_generation(group_sync_t *gs, uint64_t generation) {
    gs->generation = generation;
    gs->current_correction_ns = 0;
    gs->last_error_ns = 0;
    gs->last_eval_ns = 0;
    gs->last_obs_bridge_ns = 0;
    gs->unsyncable_streak = 0;
}

group_sync_status_t group_sync_evaluate(group_sync_t *gs,
                                        const sample_time_t *target,
                                        const render_observation_t *obs,
                                        int64_t now_ns,
                                        int64_t *correction_delta_ns) {
    if (correction_delta_ns != NULL) *correction_delta_ns = 0;
    if (!gs->bound || target == NULL) return GROUP_SYNC_HOLD;

    /* stale or mismatched data must never move the device */
    if (target->generation != gs->generation) return GROUP_SYNC_HOLD;
    if (obs == NULL) return GROUP_SYNC_HOLD;
    if (obs->generation != gs->generation) return GROUP_SYNC_HOLD;
    if (target->clock_epoch != obs->clock_epoch) return GROUP_SYNC_HOLD;
    if (obs->bridge_monotonic_ns > now_ns ||
        now_ns - obs->bridge_monotonic_ns > gs->cfg.observation_ttl_ns)
        return GROUP_SYNC_HOLD;

    if (target->uncertainty_ns > gs->cfg.uncertainty_limit_ns ||
        obs->uncertainty_ns > gs->cfg.uncertainty_limit_ns) {
        gs->unsyncable_streak++;
        return GROUP_SYNC_UNSYNCABLE;
    }

    int64_t frame_ns = 1000000000LL / (int64_t) gs->cfg.rate_hz;
    int64_t predicted_acoustic_ns = obs->bridge_monotonic_ns +
        (int64_t)(target->source_frame_index - obs->rendered_frame_index) *
            frame_ns;
    int64_t error_ns = predicted_acoustic_ns - target->source_presentation_ns;
    gs->last_error_ns = error_ns;
    gs->last_obs_bridge_ns = obs->bridge_monotonic_ns;

    int64_t window = gs->cfg.acceptance_window_ns;
    if (error_ns >= -window && error_ns <= window) {
        gs->unsyncable_streak = 0;
        gs->last_eval_ns = now_ns;
        return GROUP_SYNC_OK;   /* aligned: zero delta */
    }

    /* an error no bounded correction can ever absorb breaks the
     * contract once it repeats */
    int64_t maxc = gs->cfg.max_correction_ns;
    if (abs64(error_ns) > 2 * maxc) {
        gs->unsyncable_streak++;
        if (gs->unsyncable_streak >= 3) return GROUP_SYNC_UNSYNCABLE;
    } else {
        gs->unsyncable_streak = 0;
    }

    /* desired total correction pulls sound against the error */
    int64_t desired = -error_ns;
    if (desired > maxc) desired = maxc;
    if (desired < -maxc) desired = -maxc;
    int64_t delta = desired - gs->current_correction_ns;

    /* slew limit changes between evaluations; cap the elapsed term first
     * so rate * elapsed cannot overflow int64 after a long HOLD gap */
    if (gs->last_eval_ns != 0 && now_ns > gs->last_eval_ns) {
        int64_t elapsed_ns = now_ns - gs->last_eval_ns;
        int64_t rate = gs->cfg.max_correction_rate_ns_per_s;
        int64_t slew_cap;
        if (rate <= 0) {
            slew_cap = 0;
        } else {
            int64_t full_sweep_ns = maxc * 1000000000LL / rate;
            slew_cap = elapsed_ns >= full_sweep_ns
                     ? maxc
                     : rate * elapsed_ns / 1000000000LL;
        }
        if (delta > slew_cap) delta = slew_cap;
        if (delta < -slew_cap) delta = -slew_cap;
    }

    gs->current_correction_ns += delta;
    gs->last_eval_ns = now_ns;
    if (correction_delta_ns != NULL) *correction_delta_ns = delta;
    return GROUP_SYNC_OK;
}
