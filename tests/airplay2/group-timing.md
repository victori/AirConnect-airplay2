# Destination render-time capability probe (Task 7)

Task 7 decides, per destination model/firmware, whether actual acoustic
output can be *observed* and *corrected* well enough for group sync.
Generic UPnP and stock Cast receivers remain **unsupported for sync**
until measurements prove control. This file records the protocol-level
desk research; every row stays `hardware-pending` until the acoustic
setup from `timing.md` measures it on the named model.

## What counts as evidence

* **Render telemetry**: an API returning *rendered* sample/frame position
  (not HTTP bytes received, not an estimated media position).
* **Clock mapping**: that position tied to a clock the bridge can compare
  against (monotonic, or calibratable against one).
* **Corrective control**: schedule, seek, buffer-depth, or rate control
  with measured response latency and repeatability.
* **Look-ahead**: audio available at the bridge before its presentation
  deadline by more than the measured path delay + 20 ms (budget formula
  in the plan; buffered and realtime sender modes evaluated separately).

## Per-model capability table

| Destination class | Render-time telemetry | Clock mapping | Corrective control | Measured jitter | Verdict |
| --- | --- | --- | --- | --- | --- |
| Chromecast (Cast v2 protocol) | None exposed to control point: `STREAM` receiver state reports idle/playing only; no rendered-position query | n/a | seek only (restarts playout buffer; audible artifact) | hardware-pending | **hardware-pending, unlikely to pass** — no telemetry + coarse control |
| Generic UPnP renderer (avtransport) | `GetPositionInfo` `RelTime` — renderer's *estimate* of play position, quality unspecified by standard | renderer clock = wall-clock seconds, no monotonic tie, drift unknown | seek; some renderers accept buffer hints (non-standard) | hardware-pending | **hardware-pending** — `RelTime` is an estimate, not rendered-sample evidence |
| Sonos (UPnP + proprietary) | proprietary progress endpoint, sub-second, model-dependent | undocumented | seek / group adjustments by controller | hardware-pending | **hardware-pending** |
| Native AirPlay 2 speaker (reference) | n/a — used as the acoustic reference | PTP (same as sender) | n/a | hardware-pending | reference device |
| Custom receiver on controllable hardware (e.g. AirConnect-adjacent player with loopback) | obtainable by design (loopback capture clock = host clock) | host CLOCK_MONOTONIC | scheduled playout / rate adjust by design | hardware-pending | candidate class for Task 9 prototype |

## Procedure (per candidate, when hardware is available)

1. Run the `timing.md` acoustic setup with two bridged speakers of the
   candidate class plus a native reference.
2. Poll the class's position API at 10 Hz while playing the marker
   fixture; correlate API-reported position against microphone-detected
   onset to get telemetry bias, jitter (p95), and lag vs reality.
3. Issue one corrective action (seek/buffer change) per run; measure
   applied-latency and artifact presence from the capture.
4. Record look-ahead: bridge-side `stream_source_stats` queue depth and
   `receiver_stream_position` presentation time vs the moment the
   destination API reports the frame as rendered.
5. Fill the table row: numbers + pass/fail + reason. A pass requires the
   acceptance target in `timing.md` with the estimator's uncertainty
   included, on three cold starts.

## Bridge-side instrumentation available now

`receiver_stream_position(RX_POSITION_WRITTEN/SENT)` +
`stream_source_stats` give the bridge half of step 4 on any Linux host
with the ACAP-patched receiver; the destination half needs the device.
