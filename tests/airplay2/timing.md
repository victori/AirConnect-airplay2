# Group-synchronization timing measurement (phase 2 gate)

This procedure decides which speaker classes may be advertised as
synchronized AirPlay 2 group targets. Until a class passes, groups stay
classic-only (see README "AirPlay 2 receiver (experimental)").

## Acceptance target (from the plan)

With at least two bridged speakers and one native AirPlay 2 reference:

* acoustic onset offset vs the reference ≤ **20 ms at p95** and ≤ **50 ms
  at p99** over a 30-minute session;
* no sustained drift (report slope in ms/min; investigate any run whose
  slope exceeds 1 ms/min), no audible correction artifacts, no stale audio
  after pause, resume, track change, group join/leave, and a short network
  disruption;
* repeat on **three cold starts**; record measurement uncertainty; these
  are proposed engineering thresholds, not claims the bridge currently
  meets.

## Setup

1. All bridged speakers in one AirPlay 2 group plus one native AirPlay 2
   speaker as the reference. Same Wi-Fi segment; note firmware versions.
2. One measurement ADC capturing all microphones/line taps simultaneously
   (same clock). If ADC clocks differ, calibrate the skew before
   comparing onsets.
3. Play the marker fixture (periodic wideband clicks, e.g. 1 per 2 s for
   30 min) through the group. Note the exact schedule: first-marker time
   and interval.
4. Keep microphone distances per speaker; `measure_group.py --distance`
   compensates propagation (343 m/s) or the distance error counts into
   uncertainty.

## Run the analyzer

One mono WAV per speaker (or one channel of a multitrack capture via
`--channel`):

```
python3 tests/airplay2/measure_group.py \
    --reference native-ref \
    --speaker native-ref=ref.wav --speaker kitchen=kitchen.wav \
    --speaker study=study.wav \
    --start 1.0 --interval 2.0 --markers 900 \
    --distance native-ref=1.0 --distance kitchen=1.2 --distance study=0.8 \
    --model kitchen=ModelX --firmware kitchen=1.2.3 \
    --generation 4 \
    --run-id coldstart-1 --csv run1.csv
```

The script checks itself against a synthetic fixture with a known 10 ms
offset and 1 ms/min drift:

```
python3 tests/airplay2/measure_group.py --self-test    # or: make -C tests fixture
```

## Artifacts (per plan)

Each run must retain:

* raw capture WAVs (or a reproducible reference to them);
* the machine-readable event CSV (`--csv`): `run_id`, `speaker_id`,
  `model`, `firmware`, `session_generation`, `marker_index`,
  `source_presentation_ns`, `bridge_receive_ns`, `http_send_ns`,
  `estimated_render_ns`, `measured_acoustic_ns`, `uncertainty_ns`.
  Bridge-side columns stay empty until phase 2 emits them — unknown values
  stay empty, never zero;
* the printed summary table (median/p95/p99/max of absolute offsets and
  drift slope per speaker).

Store results in `tests/airplay2/results/<run-id>/`.

## Decision

Release group synchronization only for model/firmware combinations that
meet the target above, with no hidden fallback from sync mode to fixed
delay. If no downstream class passes, keep phase 1 single-speaker support
and publish these feasibility results here.

## Status

**BLOCKED — hardware gate.** Requires physical AirPlay 2 senders, bridged
speakers, and a multi-channel ADC. No run recorded yet. The bridge-side
timestamp columns additionally require the phase 2 timed-output extension
(plan Tasks 7–9) before they can be populated.

## Clock domains and bridge-side accounting (Task 8)

Three clocks are kept separate; none is interchangeable:

| Clock | Domain | Origin | Units | Validity | Uncertainty |
| --- | --- | --- | --- | --- | --- |
| AirPlay presentation time | sender's PTP-derived schedule, converted by Shairport to its **local** clock via `frame_to_local_time` | Shairport `playtime` argument (pinned `player.c` call sites 3116/3194) | ns | per stream generation; invalid across re-lock | sender-side anchor fit, not measured here |
| Shairport local clock | bridge machine's **CLOCK_MONOTONIC_RAW** (`get_absolute_time_in_ns`, pinned `common.c:1458`) | machine boot | ns | while machine up | undisciplined: diverges from CLOCK_MONOTONIC by NTP frequency correction (≤ ±500 ppm) |
| Bridge clock | **CLOCK_MONOTONIC** on the bridge | machine boot | ns | while machine up | disciplined; this is what `sample_time_t.bridge_monotonic_ns` and `playout_clock` use |

The patched child converts RAW→MONOTONIC at the source (`refresh_clock_offset`
in `audio_acap.c`, resampled every 128 records ≈ 2.9 s, bounding the
offset-staleness error to ≈ 1.5 ms at ±500 ppm). The adapter never
fabricates timestamps: only records with ACAP `flags` bit 0 set reach
`playout_clock`; untimed silence is dropped from the mapping.

Bridge-side accounting:

* `playout_clock` (frame → presentation line): uncertainty = max observed
  residual over the current anchor pair; epoch increments on any residual
  > 25 ms (re-lock); predictions are withheld (HOLD) until anchors span
  ≥ 431 frames.
* `stream_source_stats`: `written_frames` (exact PCM position) and
  `queued_bytes` (encoded bytes in the bounded queue). At 44.1 kHz stereo
  S16-wav, queued delay = `queued_bytes / 4 / 44100` s. For lossy codecs
  the SENT stage reports no frame position (byte↔frame is not invertible).
* Destination render time is **not** measured by the bridge; only a model
  adapter that can produce `render_observation_t` from rendered output may
  feed `group_sync` (Task 9 hardware gate). Until then every device is
  HOLD/UNSYNCABLE and no group-sync claim is published.
