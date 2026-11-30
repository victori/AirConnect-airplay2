# AirPlay 2 receiver test area

Harness for the optional AirPlay 2 path: a pinned Shairport Sync process
per exposed speaker, feeding AirConnect through the framed ACAP IPC
contract defined in `docs/superpowers/plans/2026-11-28-airplay2-upgrade.md`
("framed output extension"). Software-side behavior is covered by
`tests/receiver_airplay2_test.c` (fake child process, no hardware); this
directory holds host probes, the receiver build recipe, and the phase 2
timing procedure (`timing.md`, `measure_group.py`).

## Build-host probe record (2026-11-29)

| Host | OS / arch | Compilers | Notes |
| --- | --- | --- | --- |
| astro (astro.lamer0.com) | Ubuntu 24.04, Linux 6.8.0-147 x86_64, 1 core | gcc 13.3.0, clang absent, pkg-config absent (installed `pkg-config` for the receiver build) | designated Linux x86_64 build/run host for the receiver and sanitizer checks |
| bender (bender.lamer0.com) | FreeBSD 15.1-RELEASE-p6 x86_64 | clang 19.1.7, pkg-config present | not a phase 1 target (plan targets Linux x86_64 + Pi-class); AirConnect app builds verified here for portability only |

Local macOS builds compile the adapter but cannot run the receiver
process contract end to end; unit tests use the fake child there.

## Pinned receiver

* Shairport Sync tag `4.3.7`, commit `0b1c4391ffd398e7b145eb4b98416261380adeea`.
* nqptp: `mikebrady/nqptp` master (1.2.9), required runtime dependency
  for AirPlay 2 timing.

## Building the receiver on the Linux host

Verified 2026-11-29 on astro: `shairport-sync -V` reports
`4.3.7-AirPlay2-smi10-OpenSSL-pipe-sysconfdir:/usr/local/etc`;
`/usr/local/bin/nqptp` installed.

```
sudo apt-get install -y pkg-config autoconf automake libtool git \
    libdaemon-dev libavahi-client-dev libssl-dev libpopt-dev libcap-dev \
    libconfig-dev libplist-dev libsodium-dev libgcrypt-dev \
    libavutil-dev libavcodec-dev libavformat-dev libsoxr-dev uuid-dev
git clone https://github.com/mikebrady/nqptp.git && (cd nqptp && \
    autoreconf --install && ./configure --prefix=/usr/local && \
    make && sudo make install)
git clone https://github.com/mikebrady/shairport-sync.git
cd shairport-sync && git checkout 4.3.7
autoreconf --install
./configure --prefix=/usr/local --with-airplay-2 --with-pipe --with-metadata --with-avahi --with-ssl=openssl
make && sudo make install && sudo ldconfig
shairport-sync -V   # must report airplay2 and pipe
```

Neither tagged tree ships `autogen.sh`/`configure`; `autoreconf --install`
is the bootstrap for git clones.

## ACAP output extension

The adapter drives the child through a framed unix-socket output
("ACAP", see `common/receiver_airplay2.c`), not the raw FIFO. The patch
`shairport-4.3.7-acap.patch` adds the `acap` output backend
(`audio_acap.c`) and makes `-V` advertise `ACAP1`, which the adapter's
version gate requires. Apply it to the pinned checkout before building:

```
cd shairport-sync            # at tag 4.3.7, clean tree
git apply shairport-4.3.7-acap.patch
autoreconf --install
./configure --prefix=/usr/local --with-airplay-2 --with-pipe --with-metadata --with-avahi --with-ssl=openssl
make && sudo make install && sudo ldconfig
shairport-sync -V   # must end in -ACAP1
```

Verified 2026-11-29 on astro: patched `-V` reads
`4.3.7-AirPlay2-smi10-OpenSSL-pipe-sysconfdir:/usr/local/etc-ACAP1`.
`sh acap_child_smoke.sh` (needs the patched install + nqptp) proves the
child selects the `acap` backend from an adapter-style config and
connects to the receiver IPC socket; `acap_listener.c` parses and prints
every record for the hardware probe.

## Status / gates

* **Pinned receiver builds:** DONE on astro — Shairport Sync 4.3.7
  (AirPlay2 + pipe) + ACAP patch (`ACAP1` in `-V`) and nqptp 1.2.9
  installed under `/usr/local`; child smoke passes.
* **Timed PCM (phase 2 Task 8):** the patch forwards Shairport's timed
  blocks with presentation times converted RAW→MONOTONIC at the source;
  untimed silence carries no schedule. Bridge mapping is covered by
  `make -C tests timestamp_test receiver_airplay2_test`.
* **Framed-output extension (ordered FORMAT/BEGIN/PCM/FLUSH/END
  boundaries with generations):** DONE — `shairport-4.3.7-acap.patch`
  applied and installed on astro; real children can now replace
  `tests/acap_fake_child.c`, which stays the deterministic test double.
* **Single-speaker playback probe (iPhone/Mac → bridged speaker, PCM
  verified):** BLOCKED — needs a physical AirPlay sender and speaker at
  the host site; cannot be automated from this repository.
* **Group sync (Tasks 7/9/11 acoustic gates):** BLOCKED on hardware;
  capability desk-research in `group-timing.md`, measurement spec in
  `timing.md`. No group-sync capability is published.
* **Receiver identity / spawn fixes (2026-11-30):** the adapter passed
  `--service-type=airplay2`, which the pinned build rejects as an unknown
  option (child died instantly; `service_type` comes from the config
  file). The per-device identity key is `general.airplay_device_id`
  (int64) — the previously written `airplay2_device_id` and
  `nqptp_shared_memory_interface_name` are not 4.3.7 keys and were
  silently ignored, so every child advertised the host MAC as its AirPlay
  2 id and senders saw one duplicate device (grouping impossible).
  Verified on astro: two children now start `-c cfg` only and report
  distinct ids (`11:22:33:44:55:66` / `aa:bb:cc:dd:ee:ff`). All children
  share the default `/nqptp` segment (no per-instance key exists; the
  shm is read-only clock data). Upstream `AIRPLAY2.md` still warns that
  senders can be confused by multiple AP2 players on one IP — grouping
  stays hardware-gated.

## Verification command index (phase 2 additions)

| Work | Command | Result on 2026-11-29 |
| --- | --- | --- |
| Timestamp mapping | `make -C tests timestamp_test` + `run_timestamp_test` | pass (drift, re-lock epoch, stale gen/frame, huge-base precision, 24 h span, jitter uncertainty) |
| Group controller | `make -C tests group_sync_test` + `run_group_sync_test` | pass (zero/+30/-30 ms, stale, uncertainty, slew rate, unsyncable latch, reset) |
| Group lifecycle | `make -C tests group_lifecycle_test` + `run_group_lifecycle_test` | pass (2 instances, distinct nqptp shm, leave isolation, rejoin) |
| Adapter timing | `make -C tests run_receiver_airplay2_test` | pass (timed position, untimed none, jump→epoch, flush-disabled frame rebase with 10 ms polling, 16384-frame chunk accepted = patch max chunk) |
| Feature gate | `make -C aircast HOST=macos PLATFORM=arm64 ENABLE_AIRPLAY2=0` then `=1` | both link; ops symbol absent/present; separate object dirs, FORCE prerequisite relinks even on sub-second mode toggles |

## Fixture test

`python3 measure_group.py --self-test` (or `make -C tests fixture`)
validates the timing analyzer against a synthetic capture with a known
10 ms offset and 1 ms/min drift.
