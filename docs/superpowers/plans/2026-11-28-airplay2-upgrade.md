# AirPlay 2 Receiver Upgrade Implementation Plan

> **For agentic workers:** Use Superpowers executing-plans task by task. Do not commit or push; the repository owner keeps that step.

**Goal:** Phase 1 lets an AirPlay 2 sender play audio to one AirConnect virtual UPnP or Chromecast speaker while preserving classic AirPlay. Phase 2 investigates and, only where technically possible, adds synchronized playback in AirPlay 2 speaker groups.

**Architecture:** Keep `libraop` for classic mode. Add an optional AirPlay 2 receiver adapter that runs a pinned Shairport Sync build per exposed speaker, accepts decoded PCM and control metadata, then feeds AirConnect's existing HTTP audio stream and downstream player control paths. The adapter must own each receiver process, stream, and device identity. Do not advertise synchronized multiroom playback until measured end-to-end timing supports it.

**Tech stack:** C11, current Makefiles and submodules, Shairport Sync with AirPlay 2 enabled, `nqptp`, local IPC/PCM, existing UPnP and Chromecast clients. Phase 1 pins receiver output to 44,100 Hz, stereo, signed 16-bit little-endian PCM because the recorded `libcodecs` encoder accepts `int16_t *` input. Start with Linux x86_64 and a Raspberry Pi class Linux target; expand platforms only after their dependencies and runtime are proven.

**Spec:** The scope and interface contract in this plan are the working design. The user confirmed *single speaker playback* as the first milestone. Synchronized group playback is a separate, conditional second phase below. Video audio sync remains outside both phases.

## Global constraints and decisions

- Start from `master`; `origin/2.x` is older and still uses classic RAOP.
- Preserve classic behavior and the current UPnP/Chromecast output choices. Make receiver mode explicit in configuration (`classic` by default, `airplay2` opt-in).
- Use a separately installed Shairport Sync executable at first. Check its pinned version, build flags, platform support, and third party license notices before packaging. No source vendoring in the first milestone.
- Keep a stable, unique AirPlay device ID and advertised name per discovered destination across restarts. Do not run classic and AirPlay 2 advertisements with the same identity.
- Protect receiver callbacks and process lifetimes against device removal and concurrent stream events.
- No claim of synchronized group playback unless a device class passes the phase 2 gates on real hardware. Video playback remains outside this plan.
- Do not commit or push. Before editing any existing untracked file, create a timestamped `.bak` copy.

## Current code map

- `aircast/src/aircast.c:168` and `airupnp/src/airupnp.c:277` translate `RAOP_*` events to Chromecast and UPnP controls. Both create `raopsr` instances near the discovery paths.
- `aircast/src/aircast.h` and `airupnp/src/airupnp.h` store `Raop` and `RaopState` directly in device state; these need a receiver-neutral owner and state.
- `common/libraop` supplies both classic protocol handling and the HTTP stream used by the downstream player. An AirPlay 2 adapter must replace **both** functions for its mode.
- `aircast/Makefile` and `airupnp/Makefile` link `libraop` and codecs. Most submodule directories are empty in this checkout, so the first implementation step is to initialize them in a disposable build environment.
- [The README's timing explanation](../../../README.md) states that the HTTP consumer controls its own buffering and playback time. That is the limiting factor for multiroom sync.

## Task 1: Establish a reproducible baseline and receiver capability gate

**Files:** Add `tests/Makefile`, `tests/airplay2/README.md`, and a minimal build/run script under `tests/airplay2/`; update this plan with the pinned receiver version during execution.

**Deliverable:** A repeatable classic build and a standalone AirPlay 2 receiver probe on Linux, with dependency and license notes.

- [ ] Initialize the recorded submodules in a disposable checkout; build `aircast` and `airupnp` using the repository's documented build entry points. Record exact commands and outcomes.
- [ ] Build a pinned Shairport Sync release with AirPlay 2 and pipe or stdout output enabled; install its required `nqptp` service. Verify a single test service appears as an AirPlay 2 target and produces PCM from an iPhone or Mac.
- [ ] Verify the chosen receiver exposes a reliable stream start/stop signal, format information, volume, and metadata through documented outputs or IPC. Prove PCM and flush events have an unambiguous ordering using the Task 4 boundary test below. Record the exact API or output framing. If any are absent, prototype the smallest upstream-compatible extension before modifying AirConnect.
- [ ] Confirm dynamic dependency, license, and packaging requirements on Linux x86_64 and the chosen ARM target. Define the minimum supported platform set from evidence, not from the current classic binary list.

**Gate:** Stop if the receiver cannot reliably expose decoded audio and lifecycle signals per virtual device, or if its distribution terms prevent the intended packaging. Do not start by modifying `libraop` to impersonate AirPlay 2.

## Task 2: Define and test the receiver-neutral contract

**Files:** Create `common/receiver.h`, `common/receiver.c`, and `tests/receiver_test.c`; modify both application Makefiles to build the new files.

**Interface:** Use the declarations in the Task 2 implementation details below, including distinct event and HTTP-header callbacks. Callbacks report `STREAM_START`, `AUDIO`, `PLAY`, `PAUSE`, `FLUSH`, `STOP`, `VOLUME`, `METADATA`, and `ERROR`. `AUDIO` is optional for a receiver that already supplies a stream URL. `PLAY` carries that URL: the classic adapter uses the existing `libraop` HTTP endpoint; the AirPlay 2 adapter uses Task 3's endpoint. `AUDIO` carries sample rate, channel count, sample format, frame count, and a session generation number; its buffer is valid only during the callback.

- [ ] Write a failing test for ordered start/audio/stop events, duplicate stops, device removal during callback, and stale audio from a prior session.
- [ ] Implement the contract and lifecycle state with the narrowest changes to current device state. Keep a classic adapter around `raopsr`, passing through its existing HTTP URL without PCM conversion, so current mode still compiles and behaves the same.
- [ ] Run the focused receiver tests under AddressSanitizer, then build both applications. Review the diff for ownership and lock ordering.

**Gate:** Both applications still discover and play through classic AirPlay before proceeding.

## Task 3: Provide an HTTP stream for external PCM

**Files:** Create `common/stream_source.h`, `common/stream_source.c`, and `tests/stream_source_test.c`; update codec linkage in the Makefiles only as needed.

**Interface:** Use the exact `stream_source_open`, `stream_source_write`, and `stream_source_close` declarations below. A handle owns one immutable generation and one URL. Flush closes that handle; a replacement handle gets a new generation and URL. Encoder selection uses the configured codec and the fixed phase 1 PCM format; reject other formats before encoding.

- [ ] Inspect `libraop` and `libcodecs` after submodule bootstrap. Extract or reuse the existing HTTP and encoding logic without changing classic mode's observable stream behavior.
- [ ] Write tests using a fake slow HTTP reader: verify initial headers and codec, backpressure, bounded memory, abrupt disconnect, flush, format change, and two concurrent devices.
- [ ] Implement the smallest PCM-to-HTTP path using the fixed receiver output format and the pinned `libcodecs` encoder API. Reject an unexpected format instead of silently encoding it. Ensure a player never receives bytes from an old session after a flush.
- [ ] Run the focused stream tests with sanitizers and manually fetch a generated stream with `curl` while feeding known PCM. Validate output with a decoder such as `ffprobe` or `ffmpeg`.

**Gate:** A local HTTP client can decode a continuous stream, and memory remains bounded when it reads slowly.

## Task 4: Add the AirPlay 2 process adapter

**Files:** Create `common/receiver_airplay2.c` and `tests/receiver_airplay2_test.c`; add configuration fields in `aircast/src/config_cast.c`, `airupnp/src/config_upnp.c`, and their headers.

**Interface:** The adapter implements Task 2's receiver contract. Each device has isolated Shairport Sync configuration, identity, IPC endpoints, and stream ownership. The process supervisor reports startup failure, exit, restart, and device deletion without leaving an advertisement behind.

- [ ] Write a fake-process integration test for startup failure, interrupted PCM, device deletion, and restart. Assert no orphan process or socket remains.
- [ ] Implement process launch and teardown using argument arrays, fixed executable paths, and per-device runtime directories. Validate that the configured receiver version has AirPlay 2 and the selected output features.
- [ ] Translate PCM and metadata into Task 2 events. Normalize volume once, and prevent feedback loops when the destination sends a volume update.
- [ ] Run the adapter test suite and verify two virtual receiver instances advertise distinct names and IDs on a test LAN.

**Gate:** Two independent services can receive audio sequentially, and removing one cannot stop or corrupt the other.

## Task 5: Connect each downstream player and preserve classic mode

**Files:** Modify `aircast/src/aircast.c`, `airupnp/src/airupnp.c`, `airupnp/src/mr_util.c`, device headers, relevant config parsers, and `README.md`.

- [ ] Write focused tests around the shared event-to-player mapping: `RX_STREAM_START` prepares state and `RX_PLAY` loads the new Task 3 HTTP URL; play/pause/stop/flush issue the existing downstream commands; metadata and volume keep their current scaling and echo guards.
- [ ] Replace the direct `RAOP_*` callback dependence in each application with Task 2 receiver events. Keep the existing classic adapter as the default.
- [ ] Add opt-in configuration and startup diagnostics for missing Shairport Sync or `nqptp`, port collisions, and unsupported platforms. Document the actual supported platform matrix and runtime setup.
- [ ] Run classic regression tests, build both applications, and test real single-speaker playback on one UPnP/Sonos device and one Chromecast: discovery, ten-minute stream, track change, pause/resume, sender volume and physical volume controls, metadata where supported, disconnect, and rediscovery. Record whether physical volume changes can update the sender slider; an unsupported feedback operation must be reported explicitly.

**Gate:** Both destination types work in AirPlay 2 mode and classic mode remains usable. A receiver that cannot start must fail clearly for that device without disrupting other devices.

## Task 6: Measure synchronization and decide product claims

**Files:** Add `tests/airplay2/timing.md` with measurement procedure/results; revise `README.md` support language.

- [ ] Record a simultaneous audio impulse from a native AirPlay 2 speaker and the bridged destination, using synchronized capture. Measure start offset, offset drift over at least ten minutes, and behavior after pause, seek, and track change. Repeat on both UPnP and Chromecast destinations.
- [ ] Record whether the downstream device exposes a trustworthy playback clock, scheduled playback, or a controllable playout buffer. Capture the exact API and observed precision for each tested model.
- [ ] Publish observed behavior and measurement uncertainty. Do not advertise AirPlay 2 multiroom compatibility merely because the sender can select the virtual target in a group.

**Gate:** Phase 1 ships as single-speaker reception. Its timing report supplies the baseline and candidate models for phase 2; it does not itself authorize a group-sync claim.

## Phase 2: Synchronized AirPlay 2 speaker groups

**Goal:** A sender can select supported AirConnect virtual speakers alongside each other or native AirPlay 2 speakers and hear the same program at nearly the same wall-clock time. Support is per destination model and firmware, not a blanket property of UPnP or Chromecast.

**Prerequisite:** Tasks 1–6 are complete. Phase 2 starts with a feasibility spike and can legitimately end with a documented no-go for a destination class. AirPlay 2's source clock and `nqptp` timing alone do not establish when a bridged speaker emits sound. Shairport Sync explicitly calls pipe/stdout output only *partial* synchronization because the following output chain is outside its control. See [Shairport Sync's synchronization description](https://github.com/mikebrady/shairport-sync/blob/master/README.md#synchronised-audio) and [AirConnect's own bridge limitation](https://github.com/philippe44/AirConnect/discussions/340).

**Acceptance target for a supported configuration:** With at least two bridged speakers and one native AirPlay 2 reference, the measured acoustic onset offset from the reference is at most 20 ms at the 95th percentile and 50 ms at the 99th percentile over a 30-minute session. There must be no sustained drift, audible correction artifacts, or stale audio after pause, resume, track change, group join/leave, and a short network disruption. These are proposed engineering thresholds, not a claim that the current bridge can meet them. Record measurement uncertainty and repeat on three cold starts.

### Task 7: Prove render-time observability and control per destination

**Files:** Create `tests/airplay2/group-timing.md` and `tests/airplay2/measure_group.py`; update the supported-device table in `README.md` only after evidence is collected.

- [ ] Build a synchronized capture setup: one microphone channel per speaker or loopback where available, a common recording clock, and repeated impulse or click markers embedded in a known audio stream. Record the exact sender, receiver, speaker model, firmware, network, and sample rate.
- [ ] Measure baseline offset and drift for two virtual speakers of the same destination type, mixed UPnP/Chromecast speakers, and each with one native AirPlay 2 speaker. Include 30-minute playback, repeated starts, pause/resume, track changes, and group membership changes.
- [ ] Probe each downstream API for **actual rendered sample time or a calibrated render position**, plus a way to schedule, rate-adjust, seek, or flush output. Distinguish estimated media position and HTTP bytes received from sound emitted; neither proves render timing. Test precision and repeatability against the microphone capture.
- [ ] Measure audio availability before its native AirPlay presentation deadline, then apply the look-ahead budget below. Test buffered and realtime sender modes separately. Reject a mode whose audio arrives too late even if render feedback is accurate.
- [ ] Write a per-model capability table: render-time telemetry, clock mapping, corrective control, measured jitter, and pass/fail reason. Generic UPnP and stock Cast receivers remain unsupported for sync unless measurements demonstrate sufficient control.

**Gate:** Continue for a model and sender mode only if audio arrives with enough look-ahead and actual acoustic output can be estimated and adjusted repeatably within the proposed acceptance target. If no destination passes, phase 2 ends with the measurements and a documented limitation; do not add a group-sync switch.

### Task 8: Carry source timestamps through the receiver and stream path

**Files:** Modify `common/receiver.h`, `common/receiver_airplay2.c`, `common/stream_source.h`, `common/stream_source.c`; add `tests/airplay2/timestamp_test.c`.

**Interface:** Extend audio events with source sample index, AirPlay 2 presentation time, local monotonic clock mapping, and clock confidence. Add stream-queue accounting so a session can report which source sample has reached each stage. Use a monotonically increasing session generation to reject samples and timing reports from an earlier stream.

- [ ] First verify that the pinned Shairport Sync build exposes source presentation timestamps and `nqptp` clock mapping at the pipe boundary. If it does not, design and test the smallest upstream-compatible output extension; raw PCM arrival time is insufficient.
- [ ] Test timestamp continuity across packet loss, sample-rate change, pause/resume, stream restart, and clock re-lock. Reject invalid or stale mappings rather than silently substituting wall-clock receive time.
- [ ] Carry timestamps through decode, resample, encode, and HTTP buffering without changing phase 1's audio payload. Record queue depth and processing delay as telemetry.

**Gate:** Given a source sample index, the bridge can identify its intended AirPlay presentation time and account for its own buffering with measured uncertainty.

### Task 9: Implement one controllable destination prototype

**Files:** Create `common/playout_clock.h`, `common/playout_clock.c`, `common/group_sync.h`, `common/group_sync.c`, and focused tests. Add a model-specific adapter in the corresponding `aircast/src/` or `airupnp/src/` integration path; do not alter unsupported models' playback path.

**Interface:** `playout_clock` maps destination render position to the bridge's monotonic clock with an uncertainty value. `group_sync` compares predicted acoustic emission time with AirPlay presentation time and returns a bounded correction or `UNSYNCABLE`. The adapter reports measured output position and applies supported scheduling, buffer, seek, or rate controls.

- [ ] Prototype on the best candidate from Task 7. Prefer a destination with an explicit render clock and scheduled playout. If stock protocols lack these, evaluate a custom receiver on controllable hardware as a separate supported device class.
- [ ] Write deterministic tests for clock drift, network jitter, stale feedback, wraparound, abrupt buffer growth, and group member removal. Check that corrections do not produce audible clicks or unstable oscillation.
- [ ] Implement bounded correction with a documented maximum adjustment rate. On lost timing confidence, mark the device unsynchronized and stop claiming group support for that session.
- [ ] Re-run Task 7's acoustic test. Keep the prototype only if it meets the acceptance target repeatedly.

**Gate:** One named destination model meets the group timing target with a native AirPlay 2 reference. Failure is a no-go for that model, not a reason to hide offset behind a fixed delay setting.

### Task 10: Add safe group lifecycle and multiple receiver clocks

**Files:** Modify `common/receiver_airplay2.c`, `common/group_sync.c`, `aircast/src/aircast.c`, `airupnp/src/airupnp.c`; add `tests/airplay2/group_lifecycle_test.c`.

- [ ] Give every AirPlay 2 receiver instance a distinct stable identity and distinct `nqptp` shared-memory interface. Verify two instances can play together and one can leave without clearing the other's clock.
- [ ] Test group start, join, leave, pause, resume, volume changes, sender handoff, and teardown with two virtual speakers and a native reference. A joining device must align before unmuting; a leaving device must not disturb survivors.
- [ ] Preserve per-device stream/session generations and corrections. A timing failure on one device must not reset another's audio or process.
- [ ] Expose a group-sync capability only for the device models that passed Task 9. Document what a sender may display for unsupported targets and how the bridge behaves if a sender still selects them in a group.

**Gate:** Group membership changes are isolated and the accepted device model remains within the acoustic timing target.

### Task 11: Expand by capability, verify, and document support

**Files:** Extend model adapters and tests only for candidates that pass Task 7; update `README.md`, release notes, and `tests/airplay2/group-timing.md`.

- [ ] Repeat Tasks 9–10 independently for each additional model or firmware family. A Sonos group, Chromecast group, generic UPnP renderer, and custom receiver are separate capability classes until measurements prove equivalence.
- [ ] Run the acoustic acceptance suite on every declared class using different sender devices and network conditions. Include 30-minute runs, three cold starts, loss/recovery, and the full group lifecycle.
- [ ] Publish the supported model/firmware list, measurement method, observed offset distribution, setup requirements, and known failure modes. Label unsupported devices as single-speaker targets.

**Gate:** Release group synchronization only for configurations that meet the measured target. If no downstream class passes, retain phase 1 support and publish the phase 2 feasibility results.

## Implementation details for Tasks 1–11

This section supplies the concrete contract for the task checklists above. Implement in task order. Each task ends with its stated test and gate; update `tests/airplay2/README.md` with the actual command and result. Names and structs below are proposed **new AirConnect APIs**. The `raopsr_*` and `encoder_*` declarations are from the gitlinked upstream headers at the commits recorded in this repository. Compile against those headers before relying on a snippet.

### Task 1: exact discovery and build record

1. Create a disposable checkout with `git worktree add --detach /tmp/airconnect-ap2-plan HEAD`, then inside it run `git submodule update --init --recursive`. `master` is already checked out here, so adding it as another branch worktree would fail. Record every submodule SHA from `git submodule status`. Do not change the project's gitlinks just to make a probe compile.
2. Record `uname -a`, `gcc --version`, `pkg-config --modversion openssl`, and `command -v x86_64-linux-gnu-gcc`. For a native Linux build, try `make -C aircast CC=gcc HOST=linux PLATFORM=x86_64` and the equivalent `airupnp` command. The cross-build script `build.sh` expects named cross compilers, so record whether a native `gcc` build needs a different invocation.
3. Check the Shairport Sync release, `shairport-sync -V`, `shairport-sync -h`, and `shairport-sync -X`. The required features are AirPlay 2, `pipe`, metadata pipe, OpenSSL, Avahi, and `nqptp`. Record the exact release tag and build flags in the probe README; the plan deliberately does not invent a version number.
4. For the first probe, configure Shairport Sync for **one** unique service using the sample below. Confirm it appears via `avahi-browse -rt _airplay._tcp` and `avahi-browse -rt _raop._tcp`, that an iPhone or Mac can select it, and that `dd if=/run/user/1000/airconnect/kitchen/audio of=/tmp/ap2-probe.pcm bs=4096 count=100` produces nonzero audio data while playing. Validate the captured file with `ffplay -f s16le -ar 44100 -ac 2 /tmp/ap2-probe.pcm` or a WAV wrapper. Substitute the actual runtime directory when the test user ID is not 1000.
5. Open the metadata FIFO before starting the receiver. Capture a play, pause, resume, flush, volume change, stop, and metadata update. Record the exact `ssnc` and `core` codes seen on the pinned build. A supported version must emit enough events to drive Task 2. Metadata may be absent from a particular source; lifecycle and volume must be verified separately.

Sample per-device Shairport Sync configuration; replace each path, port, name, and ID with values reserved for that device:

```text
general = {
  name = "Kitchen+";
  service_type = "airplay2";
  output_backend = "pipe";
  port = 7101;
  airplay_device_id = 0xBB0000000001L;
  nqptp_shared_memory_interface_name = "/airconnect-kitchen";
};
pipe = {
  name = "/run/user/1000/airconnect/kitchen/audio";
  output_rate = 44100;
  output_format = "S16_LE";
  output_channels = 2;
};
metadata = {
  enabled = "yes";
  pipe_name = "/run/user/1000/airconnect/kitchen/metadata";
};
```

The receiving process uses the argument vector `{"/absolute/path/shairport-sync", "-c", config_path, "--service-type=airplay2", NULL}`. Check the pinned version's `-h` output. Avoid `auto`: without `nqptp`, it may advertise classic service instead. A separate process gets a separate service port, ID, audio FIFO, metadata FIFO, and `nqptp` shared-memory name.

### Task 2: receiver API and event sequencing

Create the following types in `common/receiver.h`; include `<stdbool.h>`, `<stddef.h>`, `<stdint.h>`, and the repository's portable socket header for `struct in_addr` (use `<netinet/in.h>` on Linux). Forward-declare `struct mdnsd` and `struct key_data_s`. Keep `receiver_t` opaque. Copy configuration strings and URLs into the receiver's own storage. The callback owner remains alive until `receiver_destroy` returns.

```c
typedef struct receiver receiver_t;
typedef enum { RECEIVER_CLASSIC, RECEIVER_AIRPLAY2 } receiver_kind_t;
typedef enum { RX_SAMPLE_S16_NATIVE } receiver_sample_format_t;
typedef enum {
    RX_STREAM_START, RX_AUDIO, RX_PLAY, RX_PAUSE, RX_FLUSH,
    RX_STOP, RX_VOLUME, RX_METADATA, RX_ERROR
} receiver_event_kind_t;

typedef struct {
    receiver_event_kind_t kind;
    uint64_t generation;
    const char *url;
    const int16_t *samples;
    size_t frames;
    uint32_t sample_rate;
    uint8_t channels;
    receiver_sample_format_t sample_format;
    double volume;
    const char *title;
    const char *artist;
    const char *album;
    const char *artwork;
    int error_code;
} receiver_event_t;

typedef void (*receiver_event_cb_t)(void *owner, const receiver_event_t *event);
typedef void (*receiver_http_cb_t)(void *owner, struct key_data_s *headers,
                                  struct key_data_s *response);

typedef struct {
    receiver_kind_t kind;
    struct in_addr host;
    struct mdnsd *mdns;
    const char *name;
    const char *model;
    const char *codec;
    const char *latency;
    const char *airplay2_executable;
    const char *runtime_root;
    uint8_t mac[6];
    uint8_t airplay2_id[6];
    uint16_t port_base;
    uint16_t port_range;
    uint16_t airplay2_port;
    int http_length;
    bool metadata;
    bool drift;
    bool flush;
} receiver_config_t;

receiver_t *receiver_create(const receiver_config_t *config,
                            receiver_event_cb_t callback,
                            receiver_http_cb_t http_callback, void *owner);
bool receiver_start(receiver_t *receiver);
void receiver_stop(receiver_t *receiver);
void receiver_update_name(receiver_t *receiver, const char *name);
bool receiver_set_volume(receiver_t *receiver, double volume);
bool receiver_notify(receiver_t *receiver, receiver_event_kind_t kind);
void receiver_destroy(receiver_t *receiver);
```

The classic implementation calls the pinned `raopsr_create(...)` signature from `common/libraop/targets/include/raop_server.h`. `RAOP_PLAY` supplies the HTTP port as a `uint32_t` vararg; construct `http://<bound-host>:<port>/stream-<session>.<codec>` as the existing applications do. Keep the existing suffix generation and URL behavior until an integration test proves a change is safe. `RAOP_VOLUME` supplies a `double`; `RAOP_METADATA` supplies `raopsr_metadata_t *`. Map each RAOP event to one receiver event, and use `raopsr_notify` only in the classic implementation. An AirPlay 2 control operation must use a verified Shairport Sync remote-control facility; if a required operation is unavailable, mark that operation unsupported and keep receiver-driven playback functional.

The event contract is synchronous: an `RX_AUDIO` buffer and event strings live until callback return. Event delivery is serialized per receiver. Do not invoke application callbacks while holding a receiver-internal mutex. Increment `generation` on a new stream and on an effective flush/stop; duplicate terminal events are no-ops. Discard callbacks from older generations. On destroy, mark the receiver closing, stop its threads/process, join them, then free storage. A callback schedules removal on the application control thread; it must not synchronously stop or destroy its own receiver.

`receiver_create` does not advertise or call back. `receiver_start` returns true after bounded startup readiness; failure releases partial resources and returns false. `receiver_stop` stops the service and waits for callbacks/threads to finish, is safe when already stopped, and allows a later start. `receiver_destroy` calls stop and frees once. `receiver_set_volume` is downstream-to-sender feedback in normalized 0–1 units, and `receiver_notify` accepts only downstream play/pause/stop notifications. Both return false for an unsupported operation; neither re-emits the same event into the application. The HTTP callback preserves `HandleHTTP` request/response customization; the classic adapter passes it to `raopsr_create`, while the new stream server invokes it before response headers. It may be NULL. Header lists are borrowed for the call, and its owner has the same shutdown barrier as event callbacks.

Test cases in `tests/receiver_test.c`: (a) play after start, (b) duplicate stop is harmless, (c) flush makes prior audio stale, (d) rename while idle, (e) remove while audio is queued, (f) volume notification does not loop, and (g) two receiver instances do not share generation or state. Assert event order and count, not implementation internals. Compile with `-fsanitize=address,undefined -fno-omit-frame-pointer` on Linux.

Example test assertion pattern for the pure event-state helper to create in `common/receiver.c`; the exact helper may remain private to that file and be exercised through a fake receiver backend:

```c
struct event_log log = {0};
receiver_t *receiver = make_fake_receiver(record_event, &log);
fake_receiver_emit(receiver, RX_STREAM_START);
fake_receiver_emit(receiver, RX_PLAY);
fake_receiver_emit(receiver, RX_FLUSH);
fake_receiver_emit(receiver, RX_STOP);
assert(log.count == 4);
assert(log.events[0].kind == RX_STREAM_START);
assert(log.events[1].kind == RX_PLAY);
assert(log.events[2].generation > log.events[1].generation);
assert(log.events[3].kind == RX_STOP);
receiver_destroy(receiver);
```

`make_fake_receiver`, `fake_receiver_emit`, and `event_log` are test-fixture functions/types to define in `tests/receiver_test.c`; they are not existing production APIs. A reviewer should reject a test that only checks these helpers without driving the production event state machine.

### Task 3: PCM source, encoder, and HTTP contract

The pinned encoder header is `common/libcodecs/targets/include/addons/encoder.h`. Its relevant declarations are `encoder_create(char *codec, uint32_t sample_rate, uint8_t channels, uint8_t sample_size, size_t max_frames, size_t *icy_interval)`, `encoder_open`, `encoder_encode(struct encoder_s *, int16_t *pcm, size_t frames, size_t *bytes)`, and `encoder_delete`. **`sample_size` is 2 bytes**, as the existing `raop_streamer.c` call shows. Do not pass 16. Decode the fixed `S16_LE` FIFO into host-endian `int16_t` values on big-endian hosts, or keep the first implementation Linux little-endian only.

Minimal encoder setup sketch, matching the pinned header; check for `NULL` and `false` before starting the HTTP response:

```c
size_t icy_interval = 0;
char *codec_copy = strdup(codec);
if (codec_copy == NULL) return NULL;
struct encoder_s *encoder = encoder_create(codec_copy, 44100, 2, 2, 0, &icy_interval);
free(codec_copy);
if (encoder == NULL || !encoder_open(encoder)) {
    if (encoder != NULL) encoder_delete(encoder);
    return NULL;
}
```

The pinned `encoder_create` parses the codec string during the call and does not retain it. This permits `codec_copy` to be freed immediately; confirm that behavior again if the submodule SHA changes.

Define the new source API in `common/stream_source.h`; include `receiver.h` for the HTTP callback type:

```c
typedef struct stream_source stream_source_t;

stream_source_t *stream_source_open(struct in_addr host, const char *codec,
                                    uint16_t port_base, uint16_t port_range,
                                    int http_length, uint64_t generation,
                                    receiver_http_cb_t http_callback, void *owner);
const char *stream_source_url(const stream_source_t *source);
bool stream_source_write(stream_source_t *source, const int16_t *samples,
                         size_t frames, uint64_t generation);
void stream_source_close(stream_source_t *source);
```

`stream_source_open` allocates a port from the configured range, binds only the configured interface, and creates a unique `/stream-<instance-token>-<generation>.<codec>` URL. Generate a fresh instance token at application startup to prevent stale URLs becoming valid after a restart. It returns only after the HTTP listener is ready. A GET for any other path returns 404. A HEAD returns the same content type and no body. Accept at most one active GET; reject a concurrent GET with 409. For the initial implementation, an interrupted GET terminates that session: do not resume an encoded stream halfway through a container. A retry requires a new URL, new encoder header, and a fresh downstream load. Test this behavior on both destination types before release. `stream_source_close` cancels blocked I/O and joins the server thread; quiesce producers before freeing the handle.

Use a bounded producer/consumer queue. Start with **2 seconds of PCM maximum**: `44100 * 2 channels * 2 bytes * 2 seconds = 352800 bytes`; make the limit a named constant. A full queue may block for at most 250 ms; on timeout, end that session with `RX_ERROR` and require a new stream, rather than silently dropping or growing memory. Split writes into no more than `ENCODER_MAX_FRAMES` frames. An `encoder_encode` result with zero bytes may represent codec buffering; continue until a later input or close, but enforce the same queue and session timeout bounds. Match the current codec's MIME type via `encoder_mimetype`. Call `encoder_delete` on shutdown; the pinned implementation calls `encoder_close` itself. Preserve the current `http_length` modes and DLNA response headers used by `airupnp/src/airupnp.c:386`; test them separately from the audio payload.

For a first vertical slice, run `wav` and `flac` end to end. Then verify `mp3`, `aac`, and UPnP `pcm` against real destination capability and the current encoder behavior before declaring codec parity. Never silently switch the user's configured codec. A format other than 44,100 Hz / 2 channels / S16 must fail at session setup; Shairport Sync's fixed pipe output is responsible for conversion.

Test fixtures: synthetic impulse, 1 kHz sine, and silence, each in exact interleaved S16LE stereo. Tests must verify HTTP status/headers, decodable body, URL isolation, slow reader/backpressure, abrupt close, second GET, flush, and two concurrent streams. Example manual probe after a test process opens a stream:

```sh
curl --fail --max-time 10 --output /tmp/airconnect-stream.flac "$STREAM_URL"
ffprobe -v error -show_entries stream=codec_name,sample_rate,channels /tmp/airconnect-stream.flac
```

Set `STREAM_URL` to the exact URL returned by `stream_source_url` in the test process; do not use this command as an automated pass condition without asserting its output.

### Task 4: process, FIFO, metadata parser, and identity rules

The AirPlay 2 adapter creates a private runtime directory with mode 0700 and probe FIFOs with mode 0600; the framed extension uses a private Unix socket instead of the audio FIFO. Persist a separate receiver ID derived from the application name, device UDN, and saved six-byte `mac`; use a stable hash, take six bytes, set the locally administered bit, and clear the multicast bit. Do not modify the existing device MAC. Use this receiver ID for the Shairport service ID and a unique `nqptp` name. Reject duplicate IDs and port exhaustion instead of changing identities on every restart. Resolve the receiver executable to an absolute path once at startup; launch with `posix_spawn`/`execve` and an argument vector, not a shell command. Capture stderr into the existing log with device prefix. Stop by SIGTERM, wait a bounded interval, then SIGKILL and reap. On application restart, remove stale IPC files from its own runtime directory only.

The metadata pipe format is XML-like: each item has `<type>`, `<code>`, `<length>`, and optional base64 `<data>`. Use the [upstream reader](https://github.com/mikebrady/shairport-sync-metadata-reader) as the format reference. The parser must bound the advertised decoded payload (for example, 1 MiB for art and 4 KiB for text), reject malformed base64 and truncated items, and recover at the next item boundary. Compare the decoded four-character type/code, not the hex text. In the probe, record verified `ssnc` codes `pbeg` → stream start, `pend` → stop, `pfls` → flush, `paus` → pause, `prsm` → play, `pvol` → volume, and `odsc` → format verification. Production lifecycle events come from the ordered boundary mechanism below; never apply a delayed metadata lifecycle event to a new generation. Map `core/minm`, `core/asar`, `core/asal`, and `ssnc/PICT` to metadata when emitted by the pinned version. `pvol` is a dB tuple; use the explicit 0–1 conversion below rather than copying the first number as a linear volume.

Do not assume metadata arrives before PCM or `pbeg`. Open both FIFOs before launching the process and hold a small read buffer for partial PCM frames. `read` may return fewer than four bytes; assemble full stereo frames before calling `stream_source_write`. Locally assigning a generation when bytes arrive cannot identify old samples already buffered in the audio FIFO. The boundary gate below is mandatory; pipe-only output is a probe until it passes. Configure pipe `output_rate = 44100`, `output_format = "S16_LE"`, and `output_channels = 2`; `odsc` must match. Two instances must have distinct `nqptp_shared_memory_interface_name` values, since a stop-timing message on a shared name can stop another group member.

Fake-process tests should simulate metadata split across arbitrary reads, a 3-byte PCM fragment followed by 5 bytes, unexpected process exit, rapid remove/re-add, a malformed payload, and two independent devices. After each test, assert no child process or FIFO remains. The real-device acceptance test must also verify `nqptp` missing causes a clear error rather than a silent downgrade to classic service.

### Task 5: exact application integration points

In `aircast/src/aircast.h` and `airupnp/src/airupnp.h`, replace the direct `struct raopsr_s *Raop` owner with `receiver_t *Receiver` only after the classic adapter passes tests. Keep `RaopState` semantics during the migration or replace them in one reviewed change with `RX_*` state; do not leave mixed comparisons. In `aircast/src/aircast.c`, convert `raop_cb` at line 168, `raopsr_update` near line 500, creation near line 548, notifications near lines 304–348, and destruction near lines 400/693. In `airupnp/src/airupnp.c`, convert `HandleRAOP` at line 277, `HandleHTTP` at line 386, volume feedback near line 452, controls near lines 510–530, group master transitions near lines 781–804, creation near line 849, and destruction near line 714. Also change `FlushMRDevices` and `DelMRDevice` in `airupnp/src/mr_util.c`; their lock and join order needs the shutdown rule below. Search again with `rg 'raopsr_|RAOP_' aircast/src airupnp/src` after edits; remaining uses belong only in the classic adapter or must be justified.

Use `receiver_create` with mode from XML `<receiver>classic</receiver>` or `<receiver>airplay2</receiver>` in the common/device config sections. Add a bounded path field for the Shairport executable or a global `<airplay2_executable>` setting. The existing config writers `SaveConfig` and readers `LoadConfigItem` in both `config_*.c` files must round-trip both values; invalid values fail startup with the device name. Persist the derived receiver ID in a per-device `<airplay2_id>` value containing 12 hex digits, validate its length/uniqueness, and pass its decoded six bytes through `receiver_config_t.airplay2_id`. Derive it once in the application integration, where the application name and device UDN are available. `config.mac` retains its classic meaning. Default to classic when mode is absent. The mode must be selectable per destination so a failing AirPlay 2 device does not disable all classic devices.

`RX_PLAY.url` is supplied by the selected receiver. Pass it to `CastLoad`/`AVTSetURI` and keep the current MIME, `ProtocolInfo`, Sonos `x-rincon-mp3radio://` handling, metadata, group-master detection, and volume echo guards. In AirPlay 2 mode, `RX_FLUSH` ends the old HTTP source before the downstream STOP; the next `RX_PLAY` uses a new URL and generation. In classic mode, retain the current `Config.Flush` behavior, including `-noflush`. The initial AirPlay 2 implementation requires flush enabled: reject that device's incompatible setting with a diagnostic, without changing its saved config. `RX_STOP` is idempotent. Add focused fake-device tests for each mapping, then exercise one real Chromecast and one real UPnP device. Verify `-c` codec choices, XML overrides, rename, disappearance/reappearance, Sonos group master changes, and 10-minute playback.

### Task 6 and phase 2: timing measurement specification

The timing artifact must contain raw capture files or a reproducible reference to them, a machine-readable event CSV, and a summary table. Each row should include `run_id`, `speaker_id`, `model`, `firmware`, `session_generation`, `marker_index`, `source_presentation_ns`, `bridge_receive_ns`, `http_send_ns`, `estimated_render_ns`, `measured_acoustic_ns`, and `uncertainty_ns`; unknown values stay empty, never zero. Capture all speakers with the same ADC clock, or calibrate independent ADC clocks before comparing onset. A single fixed-delay setting cannot establish group synchronization because buffer depth and clock drift change over time.

`tests/airplay2/measure_group.py` should accept one WAV channel per speaker plus the known marker schedule. For each click, detect onset using a documented bandpass/threshold or cross-correlation rule, flag clipped or missing markers, compute `offset_ms = (speaker_onset_sample - reference_onset_sample) * 1000 / capture_rate`, then report median, 95th and 99th percentile of **absolute** offsets, max, and a linear drift slope in ms/min. Count every expected marker; missing or clipped markers make the run inconclusive or failed, never silently improve percentiles by being omitted. Record microphone distances and compensate propagation differences or include them in uncertainty. Include a test WAV with known 10 ms offset and a 1 ms/min synthetic drift so the analysis script itself is checked.

For phase 2, treat three clocks separately: AirPlay source presentation time, bridge `CLOCK_MONOTONIC` time, and destination acoustic/render time. The intended mapping is:

```text
target_bridge_ns = source_presentation_ns + source_to_bridge_clock_offset_ns
predicted_acoustic_ns = http_send_ns + measured_output_path_delay_ns
error_ns = predicted_acoustic_ns - target_bridge_ns
```

`http_send_ns` is the bridge's monotonic time for the marked sample, and `measured_output_path_delay_ns` is a current estimate from destination render feedback, calibrated against acoustic capture. Positive error means predicted sound is late. This is a measurement model, not an instruction to add a constant delay. Task 7 must prove a model offers render-time feedback and a controllable output path. Task 8 must correlate each output PCM sample with its source presentation timestamp; Shairport Sync's raw pipe alone does not include sample timestamps, so implement an upstream-compatible timed output extension or stop at the gate. Task 9 must estimate destination clock offset and uncertainty, then correct only while the uncertainty is below the threshold established in Task 7. A rate correction must be bounded and reset on session generation change. If a device reports only HTTP bytes received or a coarse media position, mark it `UNSYNCABLE`.

Suggested phase 2 state types in `common/playout_clock.h` and `common/group_sync.h`:

```c
typedef struct {
    uint64_t generation;
    uint64_t clock_epoch;
    uint64_t source_frame_index;
    int64_t source_presentation_ns;
    int64_t bridge_monotonic_ns;
    int64_t uncertainty_ns;
} sample_time_t;

typedef struct {
    uint64_t generation;
    uint64_t clock_epoch;
    uint64_t rendered_frame_index;
    int64_t destination_time_ns;
    int64_t bridge_monotonic_ns;
    int64_t uncertainty_ns;
} render_observation_t;

typedef enum { GROUP_SYNC_OK, GROUP_SYNC_HOLD, GROUP_SYNC_UNSYNCABLE }
    group_sync_status_t;
```

Only a device adapter that can produce `render_observation_t` from *rendered* output may call the controller. `GROUP_SYNC_HOLD` means the device is joining or recovering and remains muted; `GROUP_SYNC_UNSYNCABLE` means the current session cannot meet its timing contract. Unit tests must include a correct zero-error case, +30 ms late case, -30 ms early case, stale generation, missing observation, and observation uncertainty above the allowed bound.

For Task 10, keep `group_sync` state per virtual device, not in a global singleton. Test two simultaneous Shairport instances with different `nqptp` shared-memory names; remove one while the other stays playing. Run group lifecycle tests in the order start → join → pause → resume → leave → rejoin → stop, then repeat with a network drop and sender handoff. A newcomer remains muted until its measured offset is inside the acceptance window. The pass condition is the acoustic threshold stated above for **each supported model/firmware combination**, with no hidden fallback from sync mode to fixed delay. Unsupported devices remain available for phase 1 single-speaker playback.

### Tasks 1–5: additional implementation gates

#### 1. Prove stream boundaries before integrating the receiver

**Evidence:** The inspected [Shairport pipe backend](https://github.com/mikebrady/shairport-sync/blob/master/audio_pipe.c) writes audio without timestamps, has no flush handler, and keeps its pipe open on stop. Therefore, FIFO EOF cannot identify a playback session. Separate metadata and audio streams also have no shared ordering guarantee. This is an architectural limitation to test, not something a locally incremented counter repairs.

- [ ] In `tests/airplay2/README.md`, record a boundary experiment with distinguishable PCM patterns A and B: play A, stall the audio reader, flush/seek, begin B, then release the reader. Repeat with delayed metadata and with the opposite reader stalled. Count any A samples delivered after B's accepted boundary.
- [ ] If the pinned receiver provides no acknowledged drain/reset boundary, add a small output extension in a separately pinned Shairport checkout. Serialize format, begin, audio, flush, and end records through one ordered local transport. Assign the session identifier at the producer before buffering. Drain-and-sleep heuristics do not pass this gate.
- [ ] Keep music metadata on the existing pipe if useful; it must not be the authority for audio boundaries. Permit a track metadata update without resetting a stream. Bound its parser's encoded input as well as decoded payload so a missing closing tag cannot grow memory indefinitely.
- [ ] Add `tests/airplay2/ipc-v1.md` describing the implemented extension, build command, source commit, and compatibility check. A changed extension protocol requires a version check at startup. A raw pipe may remain the standalone probe, but release requires an ordering proof or the framed extension.

The existing [Shairport output interface](https://github.com/mikebrady/shairport-sync/blob/master/audio.h) offers `configure`, `play`, `flush`, and `stop` seams. Its `play` callback receives a sample type, timestamp, and playtime. Verify their units and clock domain at the pinned call sites before exposing them. Some output is untimed silence; never fabricate source timestamps for it. This extension is useful in phase 1 for boundaries and in phase 2 for timing, so implement it once.

For an extension, use the following proposed wire format as the starting contract. It is **new AirConnect IPC**, not an existing Shairport protocol. Serialize integers explicitly in little-endian order; never send a native C struct. Use a Unix stream socket in the private runtime directory, with one producer and one consumer. Reads must assemble a complete header and bounded payload before processing.

| Byte offset | Size | Field and validation |
| --- | --- | --- |
| 0 | 4 | ASCII `ACAP`. |
| 4 | 2 | Version, initially 1. Reject other versions. |
| 6 | 2 | Kind: 1 BEGIN, 2 PCM, 3 FLUSH, 4 END, 5 FORMAT, 6 PAUSE, 7 RESUME. |
| 8 | 4 | Payload bytes, at most 65,536. Zero except for PCM. |
| 12 | 4 | Frame count. PCM requires `payload_bytes == frames * channels * 2`, checked without overflow. |
| 16 | 8 | Child session ID, new for each process launch. |
| 24 | 8 | Producer generation, incremented on each new stream or flush. |
| 32 | 8 | First output PCM frame index within that generation. |
| 40 | 8 | Signed presentation time in bridge `CLOCK_MONOTONIC` nanoseconds, meaningful only when timed. |
| 48 | 8 | Clock mapping epoch, changed on re-lock/discontinuity. |
| 56 | 4 | Output sample rate; phase 1 requires 44,100. |
| 60 | 2 | Channels; phase 1 requires 2. |
| 62 | 2 | Sample format; 1 means interleaved S16LE. |
| 64 | 4 | Flags; bit 0 means timing valid, all other bits reserved and zero. |
| 68 | 4 | Reserved, zero. |
| 72 | 8 | Mapping uncertainty in nanoseconds; meaningful only when timed. Total header length is 80 bytes. |

FORMAT precedes BEGIN, and BEGIN precedes PCM. FLUSH uses the next generation and invalidates previous queued PCM; subsequent PCM uses that generation with a reset frame index. END closes the current producer generation. PAUSE/RESUME preserve a generation only when the producer proves continuity; otherwise it emits FLUSH and establishes a replacement. If these signals are not exposed by the output callbacks, connect the extension to the receiver's verified lifecycle source before serialization. Preserve ordered delivery with one writer queue; serialize callbacks from different producer threads before enqueuing. Bound the extension's queue by the same 2-second/250-ms policy as the bridge queue and report overflow as session failure. The adapter maps `(child session ID, producer generation)` to its own increasing receiver generation. Reject malformed records by ending the session, without scanning PCM bytes for magic. An incomplete record at EOF is an error. Untimed records have the timing flag clear; phase 1 may play them, while phase 2 holds synchronization until timed records and a valid mapping exist. If conversion into bridge monotonic time or its uncertainty cannot yet be proven, keep the flag clear.

**Tests:** One-byte reads, multiple records per read, truncated headers/payloads, oversized lengths, old child IDs, out-of-order generations, format mismatch, and the stalled A/flush/B experiment must exercise production parsing. A successful boundary test has zero A frames admitted into B's HTTP stream.

#### 2. Define startup and playback transitions

The following state machine belongs to the AirPlay 2 adapter. Keep service readiness separate from a playback session; an idle advertised receiver does not need an open HTTP stream.

| State/input | Required action | Next state |
| --- | --- | --- |
| Service stopped / start | Create IPC, launch child, validate supported version, listening service and per-device identity within 10 seconds. On failure, reap and return false. | Service ready or failed |
| Idle / ordered BEGIN + valid format | Allocate new generation and HTTP source; emit `RX_STREAM_START`. | Preparing |
| Preparing / first complete PCM block | Queue the block, emit `RX_PLAY` with the ready URL, then continue feeding bounded PCM. | Playing |
| Active / duplicate BEGIN with the same producer identity | Ignore it; do not allocate another URL or generation. A new producer generation first closes the old stream. | Unchanged or preparing |
| Playing / duplicate play signal | Keep existing URL and generation; avoid another downstream load. | Playing |
| Playing / verified pause | Emit `RX_PAUSE`; hold the current generation only if the receiver preserves its timeline and no new program frames arrive. | Paused |
| Paused / verified resume | Emit `RX_PLAY` with the existing URL only if the HTTP consumer remains connected and the ordered stream has no discontinuity. Otherwise close and prepare a replacement. | Playing or preparing |
| Preparing, playing, or paused / ordered FLUSH | Cancel old source I/O, clear partial frames and encoder state, advance generation, emit `RX_FLUSH`. | Preparing for replacement |
| Active session / ordered END | Close source, emit one `RX_STOP`, clear stream state. | Idle |
| Any / child exit, invalid framing, queue timeout | Close source, emit `RX_ERROR` and one stop for an active session; schedule bounded recovery outside callbacks. | Failed |
| Any / device removal | Mark closing, reject new work, cancel I/O, reap child and join workers before releasing owner. | Closed |

Do not wait for an HTTP GET before emitting `RX_PLAY`: the downstream device only learns the URL from that event. The initial 2-second PCM bound still applies during startup; its overflow fails the session even if the 10-second setup deadline has not elapsed. Measure slow speaker startup before increasing any queue limit, and record the memory and latency cost. Stream-start silence is not proof that program audio has begun. Reset the encoder/container after every replacement. Route EOF, protocol errors, and disconnect cleanup to the adapter control thread; no HTTP or IPC worker may close a source or receiver by joining itself.

**Tests:** A fake destination waits for `RX_PLAY` before requesting the URL; playback must start without deadlock. Cover stop during preparation, removal during startup, duplicate begin/end, pause followed by socket disconnect, and resume after flush. Use a fake clock for deadlines rather than multi-second sleeps.

#### 3. Choose one volume owner

The production choice is **destination volume control**, preserving AirConnect's existing device limits and group-volume handling. The PCM delivered to AirConnect must not also be attenuated by the same sender volume command. Probe with `general.ignore_volume_control = "yes"` in Shairport configuration, then verify that sender volume events still reach the adapter. That setting is documented in the [upstream configuration](https://github.com/mikebrady/shairport-sync/blob/master/scripts/shairport-sync.conf); the metadata behavior must be verified on the pinned build. Keep the earlier raw-pipe configuration as a probe, and add the verified setting to generated production configs.

If the setting suppresses required events, implement a supported volume callback in the output extension and prove it preserves unattenuated PCM. Do not ship with both software attenuation and downstream attenuation active. Do not force the physical speaker to maximum volume as a workaround.

Define the normalized **slider position**, not amplitude gain, from the sender's AirPlay dB field as follows. Place this helper privately in `common/receiver_airplay2.c`, with `<math.h>` and `<stdbool.h>` included:

```c
static bool normalize_airplay_volume(double db, double *normalized) {
    if (!isfinite(db)) return false;
    if (db <= -30.0) *normalized = 0.0;
    else if (db >= 0.0) *normalized = 1.0;
    else *normalized = (db + 30.0) / 30.0;
    return true;
}
```

Parse the full `pvol` tuple, require a finite sender volume, and use that field only. The mute value -144 maps to zero. Preserve the current destination `MaxVolume` scaling after normalization. Verify -144, -30, -15, and 0 produce 0, 0, 0.5, and 1; NaN and infinity must fail. With a constant test tone, compare the PCM RMS at two non-muted sender volume settings: it stays equal while the fake destination receives different volume values. Test mute/unmute acoustically and ensure one physical volume adjustment cannot generate an endless sender/destination echo. Sender-side feedback is a separate verified capability; report `receiver_set_volume == false` when unavailable instead of pretending the sender slider changed.

#### 4. Make device removal safe for joined callbacks

`FlushMRDevices` currently deletes the RAOP receiver while holding the device mutex. The new receiver waits for callbacks, and those callbacks take that same mutex. Directly replacing the delete function there can deadlock.

- [ ] Introduce a closing state in both device owners. Under the device lock, mark closing, detach the receiver pointer, and prevent discovery from reusing that slot. Release device and discovery locks before waiting for any receiver or stream worker.
- [ ] On the application control thread, stop/destroy the detached receiver, then stop/join the downstream worker using the existing device-specific teardown order. Keep device storage, locks, metadata, and HTTP callback context valid until all joins complete. Reclaim the slot last.
- [ ] Do not treat `Running = false` alone as permission to reuse a slot. A delayed callback must not act on a newly discovered device occupying the same address. Either hold the slot until all callbacks finish, as required here, or introduce a separate lifetime token before allowing reuse.
- [ ] Add a deterministic regression test that holds a callback just before its device-lock acquisition, begins removal, then releases the callback. Both operations must finish within the test deadline. Repeat while an HTTP-header callback runs and while the writer is blocked by a slow reader. Run this case under ASan; use TSan in a separate build if the environment supports it.

#### 5. Pin dependencies and bound recovery

Add `tests/airplay2/dependencies.md` with the exact AirConnect commit, submodule SHAs, Shairport commit/build flags, extension commit/protocol version if needed, `nqptp` version, and OS/architecture used. Shairport and `nqptp` must be a tested compatible pair; record shared-memory interface compatibility. Replace moving upstream links with commit links in the implementation evidence. Keep `nqptp` under the host service manager; stopping one virtual speaker must not stop the shared daemon or remove another speaker's resources.

Allocate runtime resources under `<runtime-root>/<application>/<stable-device-id>/`, where application distinguishes `aircast` and `airupnp`; pass the application-specific root to `receiver_create`. Keep saved identity and any required pairing credentials in persistent per-device state, separate from disposable FIFOs/config files. Determine whether the pinned receiver needs a persistent store and test trusted reconnect after bridge restart; do not invent a config key. Use an exclusive application-instance lock for the runtime directory and a central registry for port/identity allocations. A child bind failure is authoritative if another process races for a port; fail clearly instead of killing that process. Check simultaneous `aircast` and `airupnp` operation, using unique IDs when both represent the same physical speaker.

Default proposed supervisor limits: startup 10 seconds, termination grace 2 seconds, then SIGKILL and `waitpid`; recovery delays 1, 2, and 4 seconds, at most three restarts in 10 minutes. After exhaustion, leave the device failed until explicit restart or configuration change. Reaping and timers run outside device locks. Never auto-fallback to a classic advertisement. Child stderr must be drained continuously with bounded log buffering. After a crash, clear stale state only within the owned directory and only after establishing the previous owner is gone; do not signal a PID taken from an unchecked stale file.

Fault tests cover missing executable, unsupported build/version, unavailable `nqptp`, occupied TCP port, missing runtime permissions, disk full while writing config, child crash during playback, stalled metadata reader, and restart exhaustion. Each failure reports the affected device and reason, releases owned resources, and leaves another playing device working.

### Tasks 7–10: timing feasibility details

#### 1. Require enough audio look-ahead

For each source mode, codec, and destination model, measure:

```text
available_ns = target_bridge_ns - pcm_available_ns
measured_path_ns = bridge_queue_ns + encode_ns + transport_ns + destination_buffer_ns
required_ns = measured_path_ns + safety_margin_ns
slack_ns = available_ns - required_ns
```

`pcm_available_ns` is the earliest time a complete timed block can be handed to the bridge, not when its scheduled pipe write happens. The required durations cover that same block from handoff to acoustic output, with no double counting between terms. Record distributions under load and retain raw samples. As an initial gate, require the 1st percentile of available look-ahead to exceed the 99th percentile of `measured_path_ns` plus **20 ms** safety margin; also inspect every missed deadline. These are proposed engineering limits to validate on hardware, not protocol guarantees.

Examples: 900 ms available and 650 ms required leaves 250 ms slack; 100 ms available and 650 ms required is impossible for that path. Accurate timestamps or a faster correction loop cannot recover the missing 550 ms. A pipe scheduled near presentation time may be too late; investigate a supported earlier output handoff only within the receiver's actual source-data availability. Do not delay native AirPlay 2 peers, assume extra sender buffering is negotiable, or silently disable receiver timing to make a graph look aligned. Buffered music and realtime/system-audio modes get separate support rows. If only buffered mode passes, gate the feature on positively identifying that mode; unknown mode remains unsynchronized.

#### 2. Specify clock domains and sample accounting

- [ ] Populate `clock_epoch` in `sample_time_t` and `render_observation_t`; increment on mapping discontinuity. State the units, origin, validity interval, and uncertainty of every imported clock in `tests/airplay2/timing.md`. `CLOCK_MONOTONIC_RAW`, `CLOCK_MONOTONIC`, realtime, and AirPlay/PTP time are not interchangeable.
- [ ] Use an affine mapping `bridge_ns = bridge_anchor_ns + rate_ratio * (source_ns - source_anchor_ns)`. Estimate rate as well as offset over long sessions. Compute differences relative to anchors before floating-point arithmetic to avoid losing precision on large absolute timestamps. The earlier offset-only equation is the short-interval special case where rate ratio is 1.
- [ ] Carry a 64-bit **output** frame index after receiver conversion to 44.1 kHz. Keep original source/RTP sample numbering separate. Extend wraparound only within a continuous session and known sample rate; a reconnect or re-lock starts a new epoch. Do not interpret a resampled output frame as the same numbered input sample.
- [ ] Document codec frame delay, priming/padding, and resampler group delay for every enabled sync codec. Map encoded byte ranges to source frame ranges; one successful socket `send` means bytes were accepted by the kernel, not rendered by the speaker.
- [ ] Test wraparound, 48 kHz input to 44.1 kHz output, long-run drift, clock jumps/re-lock, inserted silence, encoder delay, and stale epochs. A missing clock mapping or unknown output delay returns HOLD/UNSYNCABLE, never an invented zero offset.

Record missed deadlines, dropouts, maximum continuous drift, recovery time, and excluded measurements alongside percentiles. Capture at least one marker per second during each 30-minute run. Evaluate each speaker separately and all three cold starts separately. Any claimed pass includes the estimator's uncertainty; do not round an uncertain measurement into the target window.

### Tasks 1, 5, and 11: build, capacity, and rollout

- [ ] Add a Makefile option `ENABLE_AIRPLAY2=0` by default. With 0, compile the receiver-neutral/classic path without Linux process/IPC dependencies; selecting AirPlay 2 reports that the build lacks it. With 1, enable the Linux adapter and new stream source. Keep existing classic platform builds working.
- [ ] Add `-I$(CODECS)/include/addons` where `encoder.h` is used, and use consistent C11 settings. Both app Makefiles currently share `bin/<host>/<platform>` objects; give the new objects application- and feature-specific directories, or otherwise prove all compile flags are identical. Do not let a disabled build reuse enabled objects.
- [ ] Tests must execute, not merely compile. Both application Makefiles define `-DNDEBUG`; the test harness must omit it or append `-UNDEBUG` after imported flags. Separate binaries under `tests/build/` from phony `make -C tests receiver_test` and other run targets. A failing assertion must produce a nonzero make result. Create Python package markers if retaining the dotted unittest command below.
- [ ] Build both applications with the option off, then on, on Linux x86_64 and the chosen ARM target. Record dynamic/static linkage results separately. A package claiming static support still needs the external receiver and its documented runtime dependencies. No platform is supported merely because the classic application builds there.
- [ ] Measure idle receiver cost and active playback at 1, 4, and 8 devices, and at the configured device limit on the target machine. Record child/bridge RSS, CPU, file descriptors, sockets, startup time, underruns, and encoder utilization. The 352,800-byte PCM cap excludes child buffers, encoded queues, socket buffers, and metadata. Bound each bridge-owned queue and set a measured supported instance limit before release.
- [ ] Add a support table keyed by sender OS/app/mode, Shairport build, destination model/firmware, codec, and single/group playback. Phase 1 acceptance includes an hour-long soak, a bridge restart, destination reboot/rediscovery, and mode rollback in addition to the earlier ten-minute tests.
- [ ] Rehearse rollback: stop the affected AirPlay 2 receiver and its stream, change that device to `classic`, restart/reload through the supported configuration path, and confirm one classic advertisement and working playback. Preserve saved identity and unrelated devices. Document that switching modes ends the current session; never silently change the saved mode after a startup failure.

The release report links the dependency record, hardware matrix, failure tests, capacity measurements, and timing captures. A failed gate narrows the documented support or blocks the affected feature; passing unit tests does not override it.

### Verification command index

Run the narrowest command after each change; these commands are target names to add with the test harness, not assertions that tests already exist:

| Work | Command after implementation | Required result |
| --- | --- | --- |
| Receiver contract | `make -C tests receiver_test` | All event-order and lifetime cases pass under ASan/UBSan. |
| PCM/HTTP source | `make -C tests stream_source_test` | Headers, codec, bounds, reconnect, flush, and concurrency pass. |
| AirPlay 2 adapter | `make -C tests receiver_airplay2_test` | Fake child/FIFO/parser tests pass; no child leaks. |
| Both applications | `make -C aircast CC=gcc HOST=linux PLATFORM=x86_64 ENABLE_AIRPLAY2=1` and matching `airupnp`; repeat with `ENABLE_AIRPLAY2=0` | Both modes link against recorded submodule versions without object reuse across flags. |
| Classic regression | `make -C tests classic_integration_test` | Classic discovery, stream, control, metadata, and volume behavior pass. |
| Timestamp mapping | `make -C tests timestamp_test` | Source-to-bridge mapping survives restarts and discontinuities. |
| Group controller | `make -C tests group_sync_test` | Drift, stale feedback, and bounded correction cases pass. |
| Acoustic analysis | `python3 -m unittest tests.airplay2.test_measure_group` | Known-offset and drift fixtures produce expected values. |

The first test-harness task must create `tests/Makefile`, explicit binary build rules, and phony run targets for the commands above. Link only the source files and pinned libraries each test needs. Hardware tests are separate manual gates and require the device model, firmware, sender version, network, and raw output artifacts in the report.

## Review and completion criteria

- Review each task's diff for races, device removal, unbounded queues, stale session audio, port conflicts, and unexpected classic-mode changes. Fix findings and rerun the affected test.
- Release validation needs a clean build on each declared platform, a real sender, and at least one real destination of each type. CI and fake devices alone cannot validate downstream timing or sender compatibility.
- Keep the plan and working notes uncommitted until the repository owner reviews them. No implementation work is authorized by this plan alone.

## Source notes

- [AirConnect AirPlay 2 discussion](https://github.com/philippe44/AirConnect/discussions/340): maintainer-selected answer identifies downstream synchronization as the major bridge limitation.
- [Shairport Sync](https://github.com/mikebrady/shairport-sync): current AirPlay 2 receiver option with audio and metadata outputs.
- [Shairport Sync build flags](https://github.com/mikebrady/shairport-sync/blob/master/CONFIGURATION%20FLAGS.md): AirPlay 2 and pipe/stdout build options and platform caveats.
- [Pinned `libraop` server header](https://github.com/philippe44/libraop/blob/c14088da44df37f58ef7a45b8ce8a3cbc051c5e4/targets/include/raop_server.h) and [streamer implementation](https://github.com/philippe44/libraop/blob/c14088da44df37f58ef7a45b8ce8a3cbc051c5e4/src/raop_streamer.c): classic callbacks, HTTP stream, and encoder call.
- [Pinned `libcodecs` encoder](https://github.com/philippe44/libcodecs/blob/0271a24443658518264f1caac368d60accf1072c/addons/encoder.c): codec parsing and ownership behavior.
- [Shairport Sync metadata codes](https://github.com/mikebrady/shairport-sync/blob/master/METADATA%20CODES.md) and [configuration](https://github.com/mikebrady/shairport-sync/blob/master/scripts/shairport-sync.conf): event mapping, fixed pipe output, and per-instance clock configuration.
- [Shairport Sync pipe implementation](https://github.com/mikebrady/shairport-sync/blob/master/audio_pipe.c) and [output interface](https://github.com/mikebrady/shairport-sync/blob/master/audio.h): raw pipe limitations and candidate extension seams, inspected 2026-11-28; re-check at the pinned implementation commit.
