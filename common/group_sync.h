/*
 *  Group synchronization controller for one AirPlay 2 virtual speaker.
 *  Compares predicted acoustic emission with the AirPlay presentation
 *  target and returns a bounded correction. Phase 2 group sync only.
 *
 *  Per plan: only a device adapter that can produce render_observation_t
 *  from *rendered* output may call this. HOLD = joining/recovering, keep
 *  muted. UNSYNCABLE = this session cannot meet its timing contract;
 *  stop claiming group support, never hide offset behind a fixed delay.
 *
 *  See LICENSE
 */

#ifndef GROUP_SYNC_H
#define GROUP_SYNC_H

#include <stdbool.h>
#include <stdint.h>

#include "playout_clock.h"

typedef enum {
    GROUP_SYNC_OK,         /* inside the acceptance window */
    GROUP_SYNC_HOLD,       /* joining/recovering: muted, no claim */
    GROUP_SYNC_UNSYNCABLE  /* contract broken for this session */
} group_sync_status_t;

typedef struct {
    /* output sample rate of the stream being synchronized */
    uint32_t rate_hz;
    /* absolute |error| below which the device counts as aligned */
    int64_t acceptance_window_ns;
    /* never command a larger one-step correction than this */
    int64_t max_correction_ns;
    /* never change the correction faster than this per second */
    int64_t max_correction_rate_ns_per_s;
    /* observation uncertainty above this destroys confidence */
    int64_t uncertainty_limit_ns;
    /* observations older than this are stale */
    int64_t observation_ttl_ns;
} group_sync_config_t;

typedef struct {
    group_sync_config_t cfg;
    uint64_t generation;        /* the stream this controller is bound to */
    bool     bound;
    int64_t  current_correction_ns;   /* what is currently applied */
    int64_t  last_error_ns;           /* last computed error, for logs */
    int64_t  last_eval_ns;            /* bridge time of previous evaluation */
    int64_t  last_obs_bridge_ns;
    uint64_t unsyncable_streak;   /* consecutive out-of-contract evals */
} group_sync_t;

/* conservative defaults matching the phase 2 acceptance target
 * (20 ms p95 / 50 ms p99 acoustic) */
extern const group_sync_config_t group_sync_default_config;

void group_sync_init(group_sync_t *gs, const group_sync_config_t *cfg,
                     uint64_t generation);

/* Rebind to a new stream generation (restart/re-lock): clears all state;
 * the device starts HOLD again and must re-align before unmuting. */
void group_sync_reset_generation(group_sync_t *gs, uint64_t generation);

/* target: predicted sound time for the marker frame (from playout_clock).
 * obs: latest render feedback, or NULL when none exists yet.
 * now_ns: bridge clock at evaluation time.
 * correction_ns (optional out): the bounded correction to apply now,
 * relative to the currently applied one (delta), 0 when aligned.
 *
 * Rules (unit-tested):
 *  - target or obs from a different generation than the bound one, or
 *    target and obs from different clock epochs than each other, or an
 *    obs outside the TTL -> HOLD (stale data must never move the device).
 *    A playout-clock re-lock is rebound by the caller through
 *    group_sync_reset_generation(); the TTL bounds pre-bump stale pairs.
 *  - obs == NULL, or obs older than observation_ttl -> HOLD
 *  - target or obs uncertainty above uncertainty_limit -> UNSYNCABLE
 *  - error = predicted_acoustic_ns - target.source_presentation_ns where
 *    predicted_acoustic_ns = obs.bridge_monotonic_ns +
 *    (target.frame - obs.rendered_frame) * 1e9/rate_hz;
 *    positive = predicted sound is late
 *  - |error| <= acceptance_window -> OK, zero delta
 *  - otherwise OK-with-correction while corrections stay bounded;
 *    delta clamped to max_correction_ns and slew-limited by
 *    max_correction_rate_ns_per_s against the previous evaluation
 */
group_sync_status_t group_sync_evaluate(group_sync_t *gs,
                                        const sample_time_t *target,
                                        const render_observation_t *obs,
                                        int64_t now_ns,
                                        int64_t *correction_delta_ns);

#endif /* GROUP_SYNC_H */
