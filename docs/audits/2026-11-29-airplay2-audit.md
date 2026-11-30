# AirPlay 2 Receiver — Architect Review & Verification

Date: 2026-11-29 · Host: macOS arm64 (local test/build); astro Linux x86_64 (receiver install claim, not re-checked here)
Scope: plan `docs/superpowers/plans/2026-11-28-airplay2-upgrade.md` vs implementation in `common/`, app integration in `aircast/` + `airupnp/`, and `tests/`.

---

## 0. Headline verdict

The architecture is sound and the build gating is excellent, but the implementation **does not pass its own verification bar**. Two real High-severity defects were found — one that breaks the real child end-to-end (F1) and one deadlock in the device-removal path (F2) — and the claimed "7/7 suites pass" is not reproducible: `receiver_airplay2_test` fails deterministically (F3). Hardware-blocked gates (iPhone playback probe, group acoustic gates, astro sanitizer builds) are correctly documented and are **not** counted as defects.

**Overall grade: B– (needs fixes before any hardware field test).** Architecture/A–, contract/C+ (F1, F2, F4), gates/A, tests/C+.

---

## 1. Verdict per dimension

### 1.1 Plan conformance (phase 1/2 task coverage)

- **Phase 1 (Tasks 1–6)**: substantially delivered. Task 1 baseline is recorded in `tests/airplay2/README.md` (pinned Shairport 4.3.7 @ `0b1c4391`, nqptp 1.2.9, ACAP patch installed on astro with `-ACAP1` in `-V`). Task 2 receiver contract, Task 3 stream source, Task 4 adapter, Task 5 app integration all exist and are exercised by their suites. Phase 2 foundations (Task 8 playout_clock/timestamps, Task 9/10 group_sync + per-device nqptp identity) are implemented as pure controllers and unit-tested.
- **Silently dropped / deviated requirements:**
  - *flush=false rejection* — the plan (Task 5) mandates "the initial AirPlay 2 implementation requires flush enabled: reject that device's incompatible setting with a diagnostic." The implementation instead ships a flush-disabled parity path. See F4.
  - *Pause/resume* — `RX_PAUSE` and ACAP kinds 6/7 are implemented in the receiver and adapter, but the pinned producer never emits them (F5).
  - *Device-removal lock discipline* — plan Task 4 §4 ("release device and discovery locks before waiting for any receiver or stream worker") was not implemented in `airupnp` (F2).
- **Hardware-blocked (accepted, documented, not defects):** single-speaker iPhone/Mac probe, Tasks 7/9/11 acoustic gates, astro Linux sanitizer builds. The README and `timing.md`/`group-timing.md` label these correctly.

### 1.2 Module boundaries & contract integrity

- **receiver vtable**: clean. `receiver_t` is opaque; `receiver_backend_ops_t` is a complete, per-backend vtable; backends are linked per build config; accessors and `receiver_emit` centralize generation/state/dedup. Classic is a thin pass-through preserving `raopsr_*` semantics (`common/receiver_classic.c`).
- **ACAP framing consistency (adapter vs fake-child vs patch):** byte layout (80-byte LE header) matches in all three. **But the guard arithmetic does not** — see F1. Sub-issue: the `epoch`/`uncertainty` wire fields are produced inconsistently (patch emits 0, fake child emits 1) and are ignored by the adapter (F6).
- **stream_source generation discipline:** sound. One immutable generation + URL per handle; `stream_source_write` rejects any generation ≠ handle's; flush closes the handle; `sourceGen` is adapter-owned and never reused; `generation==0` is rejected. The single-GET / 409 / HEAD / Range-clamp behavior is tested.
- **Threading/mutex discipline (reader thread vs `smMutex` vs source mutex):** mostly correct — callbacks are never invoked while `smMutex` is held; `smMutex → source mutex` is a one-way ordering with no inversion. Two defects: the removal-path deadlock (F2, in the app layer) and `stream_source_write`/`close_source` blocking under `smMutex`, which stalls position telemetry (F7).

### 1.3 Build gating soundness

Sound. `ENABLE_AIRPLAY2=0` is the default; feature-off objects live in a separate `-noap2` object dir (`aircast/Makefile`/`airupnp/Makefile` `BUILDDIR`); `-DRECEIVER_AIRPLAY2_ENABLED` gates the three feature `.c` files and the `receiver_create` dispatch; `receiver_airplay2_util.c` is always compiled (as designed, portability-safe). The `FORCE` prerequisite forces relink across sub-second mode toggles. Verified: see §3 toggle matrix — symbol `_receiver_airplay2_ops` absent in `=0`, present in `=1`, and re-toggling `=1→=0` within the same second still relinks correctly.

### 1.4 Test adequacy

- Production-path coverage is generally good: `receiver_test.c` drives the real `receiver_emit` state machine through a fake backend (not a tautological helper); `receiver_airplay2_test.c` drives the real adapter/parser/supervisor via a fake child; `stream_source_test.c` runs a real HTTP server and encoder; ASan/UBSan runs are clean.
- **Tautological/non-executing reach:** `test_flush_disabled_keeps_mapping` does **not** actually verify its subject — its polling granularity makes the assertion unreachable (F3). So the "flush-disabled frame-domain rebase" regression it claims to pin is currently unverified by CI (though I verified the code path independently, §3 probe #2).
- Missing adversarial case: no test ever sends a PCM record larger than 8192 frames, which is exactly where F1 hides. `acap_fake_child.c` uses `framesPerBlock` ∈ {44, 100, 441} in all modes, so the boundary is never exercised.

### 1.5 Residual risk ranking (top down)

1. F1 — 16384-frame chunk rejection breaks real child output (High, end-to-end).
2. F2 — deadlock in `airupnp` removal/slave-transition (High, crash of the whole app on device loss).
3. F3 — red test that was claimed green; flush-disabled rebase effectively untested by CI (Medium).
4. F4 — flush=false not rejected; pipeline stuck in PREPARING after flush-disabled flush (Medium).
5. F5 — pause/resume unreachable in production (Medium; hardware-blocked confirmation of exact child pause semantics).
6. F7/F9 — lock-hold latency and discovery-lock-hold (Low).
7. F6/F8/F10/F11/F12 — wire-dead fields, telemetry tear, robustness, lenient base64, RX_ERROR asymmetry (Low).

---

## 2. Findings (file:line, failure scenario, severity)

### F1 — HIGH — ACAP PCM max-frames guard contradicts the patch's chunk size

- `common/receiver_airplay2.c:156` rejects `rec.frames > ACAP_MAX_PAYLOAD / 8` (i.e. > 8192 frames).
- `tests/airplay2/shairport-4.3.7-acap.patch:197-199` chunks `play()` output at `ACAP_MAX_PAYLOAD / (out_channels * 2u)` = **16384** frames (payload = 65536 bytes ≤ the 65536 limit the parser otherwise accepts).
- **Failure scenario:** a real Shairport child handed a buffer ≥ 16384 interleaved S16 frames (nominal with `audio_backend_buffer_desired_length = 1.0`, i.e. 44 100 frames/s) emits its first 16 384-frame record; the adapter parses the valid header, hits the `>8192` guard at line 156, declares "ACAP framing failure", kills the child (`receiver_airplay2.c:632`), emits `RX_ERROR`+`RX_STOP`, and the restart supervisor repeats 3× before leaving the device failed. Phase 1 playback is effectively broken on real hardware, but this is invisible to the unit tests (which never exceed 441-frame blocks) and to the blocked hardware probe.
- **Verified:** see §3 probe #1 (adversarial child emitting frames=16384/payload=65536 produced `ACAP framing failure` and `RX_STREAM_START/RX_ERROR/RX_STOP` in two restart cycles).
- **Fix direction:** raise the guard to `ACAP_MAX_PAYLOAD / (channels * 2)` with the same overflow-safe comparison, or drop the separate frames guard and rely on the exact `payloadBytes == frames*channels*2` check (it is already overflow-safe given `payloadBytes ≤ 65536`).

### F2 — HIGH — deadlock: `receiver_destroy` called while holding the device mutex that its own callback needs

- `airupnp/src/airupnp.c:805-811` (SEARCH_TIMEOUT removal) and `airupnp/src/airupnp.c:889-896` (Sonos slave transition): `pthread_mutex_lock(&Device->Mutex)` immediately followed by `receiver_destroy(Device->Rx)`.
- `receiver_destroy` → `ap2_stop` (`common/receiver_airplay2.c:1008-1020`) synchronously `pthread_join`s the reader thread; that thread can be blocked in `receiver_emit` → `HandleReceiver` → `CheckAndLock` (`airupnp/src/mr_util.c:231-244`) on the same `Device->Mutex`.
- **Failure scenario:** a device goes into SEARCH_TIMEOUT while audio is streaming. The update thread takes `Device->Mutex`, then joins the reader thread; the reader thread is mid-callback waiting for `Device->Mutex`; neither releases → the whole `airupnp` process deadlocks on device loss (or on a Sonos master→slave handover). This is exactly the hazard plan Task 4 §4 mandated to avoid; it was not implemented.
- **Note:** the same call pattern exists in `aircast` but under `glMainMutex` (`aircast.c:424-432`), which the callback does not take, so no ABBA there — only the plan-violating lock-hold (F9). `airupnp` is the deadlock.
- **Fix direction:** implement the plan's closing state — under the device lock, mark `closing`, detach the `receiver_t*`, release the lock, then stop/destroy the detached receiver on the control thread and reclaim the slot last.

### F3 — MEDIUM — `test_flush_disabled_keeps_mapping` deterministically fails; claimed 7/7 green is wrong

- `tests/receiver_airplay2_test.c:560-572`: after `RX_PLAY`, it polls `receiver_stream_position` up to 6 s but `sleep(1)` between attempts.
- The fake child's `timedflush` session finishes in ~400 ms and its `END` record calls `close_source`, after which `ap2_position` returns false (`ap->source == NULL`). The unlocked-mapping window is ≈240–390 ms after start; a 1 s poll granularity cannot observe it.
- **Failure scenario / impact:** `make -C tests run` aborts at `Assertion failed: (ok), function test_flush_disabled_keeps_mapping, file receiver_airplay2_test.c, line 569` (reproduced 2/2). The README's "7/7 suites pass" is therefore inaccurate, and the flush-disabled frame rebase is *not* actually exercised by the shipped suite (the coverage is non-executing).
- **Verified:** §3 probe #2 (tight 2 ms polling) shows `ok=1` from ~240 ms (written 484 frames, epoch 0) through ~380 ms, then `ok=0`/`written=0` after `RX_STOP`. This also confirms the production `frameBase` rebase itself works.
- **Fix direction:** make the child emit a longer post-flush tail (or endless) in `timedflush`, and/or poll with a sub-100 ms interval; assert a strictly-bounded unlock latency instead of a 6 s deadline.

### F4 — MEDIUM — flush=false not rejected; pipeline stuck in PREPARING after a flush-disabled flush

- Plan Task 5 requires rejecting `flush=false` for AirPlay 2. Neither `aircast` nor `airupnp` does; the adapter instead implements a parity path (`common/receiver_airplay2.c:493-505`).
- In that path, `playEmitted` is **not** reset (only `open_source` resets it, line 261), and the branch does not re-open the source. After the flush, `receiver_emit(RX_FLUSH)` forces `RX_ST_PREPARING` (`common/receiver.c:~/RX_FLUSH` case) but no later `RX_PLAY` is emitted, so the receiver pipeline remains PREPARING for the rest of the session while the app (`receiver_cb`) already holds RX_PLAY. Consequence: a subsequent genuine pause (`RX_PAUSE`) is dropped by `receiver_emit` (state ≠ PLAYING), and receiver/app state silently diverge.
- **Severity note:** app-level impact today is tempered because the app treats `RX_FLUSH` as a no-op when `Config.Flush==false`, but the divergence is fragile and contradicts the plan.
- **Fix direction:** either reject `flush=false` with a diagnostic (plan's intent), or if parity is kept, re-emit `RX_PLAY` with the kept URL after the flush and reset `playEmitted` so the pipeline returns to PLAYING.

### F5 — MEDIUM — pause/resume is unreachable in the pinned producer

- `RX_PAUSE` and `ACAP_PAUSE`/`ACAP_RESUME` (kinds 6/7) are parsed and handled by the adapter (`common/receiver_airplay2.c:517-533`, `receiver.c` RX_PAUSE case). But the ACAP patch (`tests/airplay2/shairport-4.3.7-acap.patch`, `audio_acap.c`) implements only `start/play/flush/stop`, never emits PAUSE/RESUME, and the metadata parser handles only `pvol/mdst/mast/asal` (`common/receiver_airplay2.c:749-768`) — no `paus/prsm`.
- **Impact:** no production path can produce `RX_PAUSE`; sender pause will surface as silence/`FLUSH`/`END` depending on real child behavior. (Exact child pause semantics are hardware-blocked to confirm, but the *absence* of any pause record is conclusive from the patch itself.)
- **Fix direction:** add optional pause/resume emission to `audio_acap.c` (if the Shairport `audio_output` callbacks expose it) or document pause as unsupported; remove the misleading dead kind-6/7 handling if it cannot fire.

### F6 — LOW — ACAP `epoch` and `uncertainty` fields are dead wire data with inconsistent producers

- `common/receiver_airplay2.c:139` and `:143-144` parse `epoch` (offset 48) and `uncertainty` (offset 72); nothing in `handle_record` (lines ~330-520) reads them. The patch emits 0/0 (`audio_acap.c` comment "bridge derives epochs"); the fake child emits epoch=1 (`tests/acap_fake_child.c` `build_header`). A future bridge trusting the child-reported epoch would silently no-op.

### F7 — LOW — producer holds `smMutex` across blocking queue writes and source-close joins

- `common/receiver_airplay2.c:439-478`: `stream_source_write` (bounded 250 ms worst case) and `close_source→stream_source_close` (joins the serve thread) run under `ap->smMutex`. `ap2_position`/`receiver_stream_position` (group-sync telemetry) also takes `smMutex`, so telemetry can stall up to ~250 ms per blocked write. Not a deadlock (serve thread never takes `smMutex`), but it degrades the correction loop under a slow consumer.

### F8 — LOW — telemetry tear between `queued_bytes` and `written_frames`

- `common/stream_source.c:157` updates `writtenFrames` under a separate mutex acquisition from `enqueue`'s `queuedBytes` update; `stream_source_stats` readers can briefly see a mismatched pair. Telemetry-only.

### F9 — LOW — discovery lock held across `receiver_destroy` in aircast

- `aircast/src/aircast.c:424-432`: `UpdateDevices` holds `glMainMutex` while joining the receiver workers; no ABBA (callback takes `Device->Mutex`), but a stalled reader blocks discovery for up to seconds, and the plan's closing-state/slot-reuse guard (Task 4 §4) is not implemented.

### F10 — LOW — runtime-root parent and config-write errors are not surfaced

- `common/receiver_airplay2.c:842-863`: `ap2_create` assumes the `<runtime-root>/<app>` prefix already exists (relies on caller); `write_config` ignores `fopen` failure and the child then fails opaquely.

### F11 — LOW — metadata parser is lenient vs plan's "reject malformed base64"

- `common/receiver_airplay2.c:700-736`: `b64_decode` skips invalid characters rather than rejecting them; advertised `<length>` is not validated. Recovery-at-boundary and size caps (1 MiB / 4 KiB text) are correctly applied; no unbounded growth.

### F12 — LOW — `receiver_emit` RX_ERROR asymmetrically leaves state/generation to the backend

- `common/receiver.c:~/RX_ERROR` case forwards without touching `state` or `generation` (unlike `RX_STOP`). It works today only because the adapter always follows `RX_ERROR` with `RX_STOP`; a backend emitting a lone `RX_ERROR` would leave stale session state.

---

## 3. Verification log (exact commands + observed results)

All commands run in `/Users/victori/Desktop/AirConnect` on 2026-11-29 (macOS arm64).

| # | Command | Observed result |
| --- | --- | --- |
| 1 | `make -C tests run` | `receiver_test` PASS (14 cases); `stream_source_test` PASS (9); `receiver_airplay2_test` **FAIL** — `Assertion failed: (ok), function test_flush_disabled_keeps_mapping, file receiver_airplay2_test.c, line 569` (Abort trap 6); later suites not reached |
| 2 | `make -C tests run_receiver_airplay2_test` | same failure, deterministic (2/2) |
| 3 | `make -C tests run_dispatch_test` | `dispatch_test: all tests passed` |
| 4 | `make -C tests run_timestamp_test` | 7/7 (perfect schedule, drift, epoch bump, stale gen/frame, huge-base precision, 24 h, jitter uncertainty) |
| 5 | `make -C tests run_group_sync_test` | 7/7 (late/early, slew rate, stale hold, unsyncable, clamp, gen-reset hold) |
| 6 | `make -C tests run_group_lifecycle_test` | 4/4 (distinct ids/nqptp shm, joiner hold, leave isolation, rejoin) |
| 7 | `make -C tests fixture` | `VERDICT: PASS` — median 10.50 ms (~10 expected), drift 1.00 ms/min |
| 8 | `make -C tests smoke` | `smoke ok: 44100Hz stereo s16, 17640 bytes decoded` — real WAV decoded from generated stream URL |
| 9 | `make -C tests SAN=1 run_receiver_test run_stream_source_test run_dispatch_test run_group_lifecycle_test` | all PASS under ASan+UBSan; no sanitizer reports |
| 10 | `make -C aircast HOST=macos PLATFORM=arm64 ENABLE_AIRPLAY2=0` → `nm bin/aircast-macos-arm64 \| grep -c _receiver_airplay2_ops` | links; symbol count **0** |
| 11 | `make -C aircast … ENABLE_AIRPLAY2=1` → same `nm` | links; symbol count **1** |
| 12 | `make -C airupnp … ENABLE_AIRPLAY2=0` / `=1` → `nm` | links; count **0** / **1**; object dirs `arm64-noap2` vs `arm64` confirmed in link lines |
| 13 | `make -C airupnp … ENABLE_AIRPLAY2=1` then immediately `=0` (sub-second) | `FORCE` relink worked; symbol count back to **0** |
| 14 | **Adversarial probe #1** (own design): compiled `/tmp/ap2probe/chunk_child.c` emitting the patch's real max chunk — `FORMAT + BEGIN` then one `PCM` record `frames=16384, payloadBytes=65536` — and drove it through production `receiver_create`/`receiver_start` (linked against `common/receiver.c`, `receiver_airplay2.c`, `stream_source.c`, `playout_clock.c`, real `encoder.c`, crosstools). Result: `ACAP framing failure, 8192 buffered` logged twice; events `RX_STREAM_START,RX_ERROR,RX_STOP` ×2 (restart cycle), confirming F1 | **BUG confirmed** |
| 15 | **Adversarial probe #2** (own design): same production linkage, `ACAP_CHILD_MODE=timedflush`, `flush=false`, 2 ms polling sampled every 20 ms. Result: `ok=0` until t≈240 ms → `ok=1` (written 484, epoch 0) through t≈380 ms → `ok=0`/`written=0` after `RX_STOP` at t≈400 ms. Confirms F3 mechanism and that the flush-disabled `frameBase` rebase itself is correct | **test-defect confirmed; rebase works** |

The README's "make -C tests run … 7/7 suites pass" claim is **not reproduced**: one suite (`receiver_airplay2_test`) fails deterministically (finding F3).

---

## 4. Grade

**B– (Do not merge to a hardware field test until F1 and F2 are fixed; fix or justify F3/F4).**

- **Architecture:** A–. Clean vtable, central emission/state/generation pipeline, opaqueness, build gating, and clock/controller decomposition all match the plan's structure and are boring and correct.
- **Verification honesty:** C+. Sanitizer runs are clean, the fake-child approach exercises production parsing, and the fixture/smoke/position suites are meaningful — but one deterministically-red test is claimed green, and the one boundary that would have caught F1 is untested.
- **Deduction:** F1 (High, breaks real playback) and F2 (High, deadlock on device loss) each individually preclude "shippable"; F4 and F5 are plan-conformance gaps that need either implementation or explicit documentation.
- **Not counted against the grade:** Tasks 1/6/7/9/11 hardware probes and astro sanitizer builds — correctly labelled BLOCKED with the reasoning recorded, per the plan's own gate policy.

---

## 5. Disposition addendum (same day, post-audit fixes)

All findings triaged against the code; fixes verified with red/green regression evidence.

| ID | Status | Resolution |
| --- | --- | --- |
| F1 | **Fixed** | Parser frames cap is now `ACAP_MAX_PAYLOAD / (channels * 2)` = 16384 stereo frames, matching the patch's `play()` chunk. Regression: fake-child `maxchunk` mode (exact 16384-frame record) through production `receiver_create`; proven red on the old `/8` guard (no `RX_PLAY`), green on the fix. |
| F2 | **Fixed** | Both `airupnp` sites (SEARCH_TIMEOUT removal, Sonos slave transition) detach `Device->Rx` under the device lock and `receiver_destroy` the detached pointer lock-free, per plan Task 4 closing state. |
| F3 | **Fixed (flaky, not deterministic as reported)** | The old test passed or failed by restart-cycle luck (child ends ~400 ms; 1 s polling sometimes landed inside a restart's lock window). `timedflush` child now streams 8 post-flush blocks (352 frames < MIN_SPAN, self-locking impossible) and holds the pipe open; test polls at 10 ms. Proven red with `frameBase = 0`, green with the rebase — the production rebase is now genuinely pinned by CI. |
| F4 | **Fixed (plan-conformance)** | `receiver airplay2` + `flush 0` (or `--noflush`) is refused at startup with a diagnostic naming the device, in both apps. Adapter parity path additionally resets `playEmitted`, so the kept URL re-emits `RX_PLAY` after a flush-disabled flush instead of sticking in PREPARING. |
| F5 | **Fixed (as far as the pin allows) / documented** | Confirmed on the pinned host: Shairport 4.3.7 `audio.h` exposes no pause/command hook in the output interface, so the producer architecturally cannot emit PAUSE/RESUME. Wire kinds 6/7 retained with an explicit comment; README documents pause as unsupported. |
| F6 | **Fixed** | Fake child emits epoch 0 on the wire, matching the patch (bridge-owned epochs); a future bridge cannot be fooled into trusting a child-reported epoch. |
| F7 | **Fixed** | `ap2_position` uses `pthread_mutex_trylock`: a contended `smMutex` (producer blocked in a bounded 250 ms queue write) now yields "no sample this tick" instead of queueing the correction loop behind the stall. |
| F8 | **Fixed** | Removed the duplicated `queuedBytes` counter; `stream_source_stats` reports `src->count` (the queue's own byte count) under the same lock as `written_frames`, so the pair can no longer tear or drift. |
| F9 | **Fixed** | aircast `UpdateDevices` detaches doomed receivers under `glMainMutex` and destroys them after unlock; discovery no longer stalls on receiver joins. |
| F10 | **Fixed** | `write_config` returns bool, logs `fopen`/write errors, and `receiver_start` fails on error instead of letting the child fail opaquely. |
| F11 | **Fixed** | `b64_decode` is strict per the plan: any non-alphabet non-whitespace character, payload after padding, or an impossible 1-char tail fails the item; the advertised `<length>` is parsed and must equal the decoded byte count or the item is dropped (logged at debug). Regression: fake-child `meta` mode now sends an invalid-character item and a length-mismatched item after a valid `mast`; proven red (leaked artist "Finnay"/"foo") with the guards disabled, green with them on. |
| F12 | **Fixed (contract made explicit)** | `receiver.h` now states the pairing contract on `receiver_event_kind_t` (RX_ERROR is terminal and must be followed by RX_STOP from the same backend); the `receiver.c` case comment references it. |

### Second-round finding (surfaced while implementing F11)

**F13 (found during disposition, fixed):** the metadata pipe reader treated
FIFO EOF as "writer gone, sleep and retry on the same fd". On macOS the read
side of a FIFO sees EOF until it is reopened after the last writer closes, so
any item written after a writer gap was silently lost (the fake child opened
the FIFO per item). Fixed on both sides: `meta_thread` reopens the FIFO
read-side non-blocking on EOF (handles child restarts too), and the fake
child now holds one writer open for the session like real Shairport. The
metadata test additionally settles with a 50 ms retry loop because the child
bursts pvol/mdst/mast in one window (the first METADATA wake-up can precede
the artist event).

### Post-fix verification (2026-11-29)

- `make -C tests run` and `make -C tests san`: 7/7 suites pass, no sanitizer reports (includes the two new boundary cases).
- `make -C tests fixture` / `make -C tests smoke`: pass.
- `make -C {aircast,airupnp} PLATFORM=arm64 HOST=macos ENABLE_AIRPLAY2={0,1}`: 0 errors; `_receiver_airplay2_ops` present only in `=1`.
- Red/green evidence: `maxchunk_accepted` fails on the pre-fix guard; `flush_disabled_keeps_mapping` fails with the rebase removed; the metadata test leaks a forged artist with the strict-base64/length guards disabled — all pass with the fixes.
- Metadata regression run 3/3 deterministically after the settle-loop change.

**Revised blocking status:** all twelve findings are fixed or documented; none remain merely accepted. Hardware-blocked gates unchanged.
