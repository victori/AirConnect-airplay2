# AirPlay 2 Receiver — Third-Pass Audit: New Findings & Improvements

Date: 2026-11-29 · Host: macOS arm64
Scope: `common/receiver*.{c,h}`, `common/stream_source.{c,h}`, `common/playout_clock.{c,h}`, `common/group_sync.{c,h}`, app integration in `aircast/src/{aircast,config_cast}.c` and `airupnp/src/{airupnp,config_upnp,mr_util}.c`, both Makefiles, `tests/`.
Method: fresh full read of the AirPlay 2 surface after the F1–F13 dispositions in `2026-11-29-airplay2-audit.md` (nothing listed there as fixed is re-reported); every finding below was verified against the current source (quoted lines) and, where a claim needed runtime evidence, a scoped check (`make -C tests run_receiver_airplay2_test` — green, 19 cases, 11.6 s).

---

## 1. Findings

| ID | Sev | Location | Failure scenario / rationale | Fix direction |
| --- | --- | --- | --- | --- |
| N1 | High | `airupnp/src/mr_util.c:150-163` | `FlushMRDevices` calls `receiver_destroy` **while holding `Device->Mutex`** — the exact F2 pattern, at a third site the F2 fix missed. Shutdown/reload during an active session deadlocks the whole process. | Detach `p->Rx` under the lock, destroy after unlocking (same closing-state pattern as the two fixed F2 sites). |
| N2 | High | `common/receiver_airplay2.c:271-303, 1103-1106` | `ap->pid` is shared between the reader thread and the control thread (`ap2_set_name` → `kill_child`) without synchronization; `kill_child`/`reap_child` re-read `ap->pid` after `waitpid`, so a concurrent rename + child death can execute `kill(-1, SIGKILL)` / `waitpid(-1, …)`. | Guard `pid` with `smMutex` (or a dedicated child mutex); snapshot the pid once and never re-read it after waiting. |
| N3 | Medium | `common/receiver_airplay2.c:554-581, 188, 1103-1106` | Intentional rename restarts consume the crash-restart budget; `intentionalRestart` is written (3 sites) but never read. Three renames in 10 min leave the device permanently dead on the next real child crash, with no give-up log. | Skip `restarts++` for intentional restarts (use the existing flag), reset budget in `ap2_start`, log when giving up. |
| N4 | Medium | `common/receiver_airplay2.c:442-446, 499` | Both `open_source` failure legs emit a lone `RX_ERROR`, violating the pairing contract the F12 fix just wrote into `receiver.h:42-45`; `receiver.c` state sticks at PREPARING and the next session's `RX_STREAM_START` is silently dropped. | Emit `RX_STOP` after `RX_ERROR` (and kill the child, or schedule a restart) so the session closes cleanly. |
| N5 | Medium | `common/receiver_airplay2.c:371` | The device name is written unescaped into the generated Shairport config (`name = \"%s\";`). A LAN-controllable friendlyName containing `"` breaks (or injects into) the libconfig file → child exits at startup → restart-loop budget exhaustion. | Escape `\` and `"` (or filter to printable-safe chars) when writing `name`. |
| N6 | Medium | `airupnp/src/airupnp.c:1245-1249`, `aircast/src/aircast.c:839-842`, `common/receiver_airplay2.c:902, 313-314, 366, 1007-1014` | Runtime root falls back to world-writable `/tmp/airconnect/<app>` (macOS never sets `XDG_RUNTIME_DIR`; plain systemd units may not either). Pre-created dirs are accepted with no ownership check; config/stderr are opened without `O_NOFOLLOW`; the IPC socket is chmod'ed only after `bind`. A local user can DoS the device, redirect file writes via symlink, or race-connect the IPC socket. | Fail (or relocate) when the directory exists but is not uid-owned/mode 0700; open config/stderr with `O_NOFOLLOW`; create the socket under a `umask 077` window or `fchmod` via `SO_`-less bind-and-fchmod-before-listen. |
| N7 | Medium | `common/receiver_airplay2.c:303-350`, `common/crosstools/src/cross_net.c:689-702` | No `FD_CLOEXEC`/`SOCK_CLOEXEC` anywhere (`grep` over `common/crosstools/src`: zero hits); `spawn_child` adds only the stderr `dup2`. The child inherits the bridge's entire fd table — unix listener, `O_RDWR` metadata FIFO, and every app socket (Chromecast TCP, mdns, UPnP). Inherited TCP sockets delay FIN until the child dies; inherited listeners keep ports/sock inodes alive. | Set `FD_CLOEXEC` centrally (bind_socket/accept/FIFO/unix socket) or add `posix_spawn_file_actions_addclose` for the bridge's known fds before spawn. |
| N8 | Low | `common/receiver_airplay2.c:1005-1009` | `snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ap->sockPath)` truncates silently past 104/108 bytes; the bridge binds the truncated path while the child is told the full path via `ACAP_SOCK` → silent no-audio with deep cache paths. | Check `strlen(ap->sockPath) < sizeof(addr.sun_path)` in `ap2_create` and fail with a diagnostic. |
| N9 | Low | `common/receiver_airplay2.c:152-160` vs `common/stream_source.c:476` | Parser accepts `kind==PCM, frames==0, payloadBytes==0` (guards pass: `0 > 65536/(2*2)` false, `0 == 0*2*2`), but `stream_source_write` returns false on `frames == 0`, so a wire-valid zero-frame record tears the session down (`RX_ERROR`+`RX_STOP`). The pinned patch never emits one; the parser/adapter disagree anyway. | Reject `frames == 0` PCM in `acap_parse_one` (treat as protocol error) or no-op it in `handle_record`. |
| N10 | Low | `common/receiver_airplay2.c:313-314` | `ap->errFd = open(ap->errPath, O_WRONLY | O_CREAT | O_APPEND, 0600);` — the per-device `stderr.log` is append-only forever: every restart supervisor cycle appends verbose Shairport output with no size cap or rotation; unbounded disk growth on flash devices (astro). | Truncate (`O_TRUNC`) at `ap2_start`, or rotate when size exceeds a cap. |
| N11 | Low | `common/receiver_airplay2.c:384-388, 912` | `write_config` hardcodes `metadata.enabled = "yes"` and `ap2_create` always allocates the 1 MiB `metaBuf` + runs `meta_thread`, ignoring `receiver_metadata_enabled()` (which `receiver_classic.c:115` honors). A user setting `metadata 0` still pays 1 MiB/device and full metadata parsing. | Honor the accessor: write `enabled` from config, skip buffer/thread when off. |
| N12 | Low | `airupnp/src/airupnp.c:898-901` | Master-promotion branch runs `createReceiver` (child `-V` probe up to `STARTUP_TIMEOUT_MS` 10 s + spawn + port scan) **under `Device->Mutex`**, stalling that device's UPnP events and receiver callbacks for up to ~10 s. A hung executable stalls every shutdown path behind it too. | Build the receiver outside the lock and install it under, mirroring the F2 detach pattern. |

### Detail and evidence

**N1 — `FlushMRDevices` still destroys under the device lock.** `mr_util.c:150-163`:

```c
pthread_mutex_lock(&p->Mutex);
if (p->Running) {
    if (p->RxState == RX_PLAY) AVTStop(p);
    receiver_destroy(p->Rx);      // line 157 — under p->Mutex
```

`receiver_destroy` → `ap2_stop` (`receiver_airplay2.c:1061-1064`) joins `readerT`; the reader can be inside `receiver_emit` → `HandleReceiver` → `CheckAndLock` (`mr_util.c:231-244`) waiting on the same `p->Mutex`. `Stop()` (airupnp.c:1315) runs on SIGINT/SIGTERM/SIGHUP (handlers at airupnp.c:1495-1501), so a Ctrl-C or config reload while any AirPlay 2 child is mid-callback (pvol/metadata bursts are routine) hangs the bridge and orphans the children (they hold ports until killed by hand). The two removal paths fixed for F2 prove the intended pattern; this site was missed.

**N2 — unsynchronized `ap->pid` across threads.** `ap2_set_name` (control thread: aircast mdns callback at `aircast.c:543`, airupnp `UpdateThread` at `airupnp.c:888`) checks `idle && ap->pid > 0` (line 1103) then calls `kill_child`, whose tail re-reads the pid:

```c
kill(ap->pid, SIGKILL);          // line 302
waitpid(ap->pid, &status, 0);    // line 303
```

Meanwhile the reader thread's `child_died` → `reap_child` (lines 271-283) can reap and store `ap->pid = -1`. Consequences, in increasing order of likelihood: `waitpid(-1, WNOHANG)` inside the term-grace loop reaps **another receiver's** child (that receiver then spins 2 s and SIGKILLs a possibly-recycled pid); `kill(-1, SIGKILL)` at line 302 signals every process the bridge user may signal; `waitpid(-1, …, 0)` at line 303 blocks the control thread until any child dies. `child_died` sets `sm = SM_IDLE` *before* reaping (lines 592-600), which is exactly the window in which `ap2_set_name`'s `idle` check passes.

**N3 — rename eats the crash budget.** `ap2_set_name` kills the idle child (line 1105); the reader's `child_died` funnels into `schedule_restart`, which unconditionally does `ap->restarts++` (line 568) against `RESTART_MAX 3` in a 600 s window; when exhausted it returns silently (`/* leave failed until explicit action */`, line 563) — no `LOG_ERROR`, no event to the app. Player auto-renames (friendlyName changes at `airupnp.c:888`, `aircast.c:543`) are user-visible routine operations; three of them inside 10 minutes convert the next ordinary child crash into a permanently dead device until the app is restarted. `ap->intentionalRestart` (188, 577-579, 1104) is never read — the distinction was intended but not wired.

**N4 — lone `RX_ERROR`.** `receiver.h:42-45`: "RX_ERROR is terminal and must always be immediately followed by RX_STOP from the same backend". `ACAP_BEGIN` open failure (442-446) and `ACAP_FLUSH` open failure (499: `if (!ok) emit_simple(ap, RX_ERROR);`) both stop at ERROR. `receiver_emit` forwards RX_ERROR without touching state (`receiver.c:383-387`), so the pipeline stays PREPARING/PLAYING; the next session's `RX_STREAM_START` is then dropped as "duplicate begin" (`receiver.c:337-339`) and generation never advances. Recovery happens only incidentally because the app acts on the following `RX_PLAY`. Also note the child is not killed on these legs, so the session stays half-declared to the sender until the sender stops on its own.

**N5 — name injection.** `write_config` (371): `  name = \"%s\";`. The name originates from LAN-visible strings (mDNS TXT `fn`, UPnP `friendlyName`) persisted into `Device->Config.Name`. A name like `a"; port = 0x1; }; general = { x = "b` yields a config Shairport rejects (or reinterprets); the child dies at startup on every restart, draining the N3 budget. airupnp's duplicate-`airplay2_id` scan shows the author validates device-supplied identity data — the name deserves the same treatment.

**N6 — `/tmp` runtime root.** `airupnp.c:1246-1248` (identical `aircast.c:839-841`):

```c
snprintf(glRuntimeRoot, sizeof(glRuntimeRoot), "%s/airconnect/airupnp",
         (xdg != NULL && *xdg) ? xdg : "/tmp");
```

The comment says "private per-user runtime root" but `/tmp/airconnect/airupnp` is world-visible and predictable. `ap2_create` then accepts a pre-existing `<root>/<idHex>` (902: `if (mkdir(ap->dir, 0700) != 0 && errno != EEXIST)` — an attacker-owned 0777 dir passes), `write_config` `fopen`s through symlinks (366), `spawn_child` appends through a symlinked `stderr.log` (314), and the IPC socket is accessible between `bind` (1008) and `chmod` (1014). The device id is derivable from the public MAC (`receiver_airplay2_derive_id`), so all paths are guessable. Impact on a multi-user host: DoS (own the dir), arbitrary file write/append (symlinked conf/log), audio-session hijack (socket race window). Single-user appliances (astro) are unaffected.

**N7 — fd inheritance.** `posix_spawn` with only `adddup2(stderr)` (318, 350) passes the whole descriptor table: the unix listener, the `O_RDWR` FIFO fd, the previous `errFd` dup, and — because crosstools never sets `FD_CLOEXEC` — every aircast Chromecast TCP socket / airupnp libupnp+mdns socket open at spawn time. Concrete effects: a closed Cast connection is not FINed until the child exits (ChromeCast sees half-open sockets after device removal, since `schedule_restart` respawns within seconds); the child can read/keepalive app sockets it should never touch. `version_check` already uses `addclose` for `fds[0]` (930) — the precedent exists.

**N8 — `sun_path` truncation.** `sockPath` is `PATH_MAX`-sized (`char sockPath[PATH_MAX]`), `sun_path` is 104 (macOS)/108 (Linux). `snprintf` truncates, `bind` succeeds on the truncated name, the child is handed the untruncated `ACAP_SOCK` and never connects; the reader just polls the listener forever.

### Improvements (non-defect)

- **I1 — chunked queue copies** (`stream_source.c:128-131, 153-156`): enqueue/dequeue move bytes one at a time with a modulo per byte; at the patch's real 16384-frame chunks that is 65536 iterations per record, ~5.4 records/s per stream. Two-segment `memcpy` (wrap split) removes the per-byte work with no behavior change.
- **I2 — test the supervisor's failure legs**: no suite covers rename (`ACAP_CHILD_MODE` is per-process; a `setname` driver case would pin N3), `open_source` failure (set `port_range 1` with the port pre-bound → pins N4), zero-frame PCM (N9), or budget exhaustion logging (N3). Each is a fake-child mode plus one assertion, matching the existing red/green style.
- **I3 — reconcile the FIFO EOF branch** (`receiver_airplay2.c:836-846`): the bridge opens `O_RDWR` (1019), so it is itself a writer and `read` can never return 0 — the F13 reopen branch is unreachable while that fd is open. Either open `O_RDONLY | O_NONBLOCK` (making EOF/reopen live and dropping the bridge's write end) or delete the branch with a comment, so the next reader does not trust a path that cannot execute.
- **I4 — `version_check` pipe write end** (`receiver_airplay2.c:929`): `fds[1]` is `dup2`'d to stdout but also inherited as-is; a hung `-V` child keeps the write end open. Add `posix_spawn_file_actions_addclose(&actions, fds[1])` after the dup2.
- **I5 — instance token** (`stream_source.c:75-80`): `srandom(time ^ pid)` re-seeds the process-global PRNG (side effect on any other `random()` user in the app) and is guessable; read 4 bytes from `/dev/urandom` (or mix `clock_gettime` ns) instead.

---

## 2. Clean areas

The following were checked and passed. **ACAP parser strictness**: magic/version/kind range, `payloadBytes ≤ 65536`, non-zero payload only for PCM, reserved field at offset 68 rejected, and the F1-fixed frames cap `ACAP_MAX_PAYLOAD / (channels * 2)` with overflow-safe arithmetic (152-160); the F11 strict-base64 + advertised-length path and the F6 epoch consistency were re-read and hold. **stream_source HTTP surface**: single-GET 409 gate, HEAD, 404 on path mismatch, Range clamp with 206, `SO_NOSIGPIPE`/`MSG_NOSIGNAL`, and — importantly — `stream_source_close` correctly `shutdown()`s the active/pending sockets before joining, so a stalled HTTP client cannot hang close (my initial hang hypothesis was disproven by reading 519-527). **WAV math**: the 4096-frame `STREAM_MAX_FRAMES` cap exactly fits the pinned buffer (`wav_open` sizes `2*8192 + 44 = 16428` bytes; 44 + 4096·4 = 16428). **playout_clock / group_sync**: anchor slide on non-int128 targets, HOLD guards for generation/epoch/TTL mismatches, and slew-cap ordering are correct and covered by their suites. **Lock discipline elsewhere**: `receiver_emit` never calls back under `stateMutex`; `smMutex → source mutex` stays one-way; no lock is held across `posix_spawn`; `ap2_stop` joins threads before closing fds, so stop-vs-reader fd races are benign. **F2/F9 fixes verified in place** at both airupnp removal sites (`airupnp.c:814-821`, `:910-916`) and aircast `UpdateDevices` (`aircast.c:424-451`; its `ndoomed` overflow branch is dead since `glMaxDevices ≤ MAX_RENDERERS`). **Portability spot-checks**: `O_RDWR | O_NONBLOCK` FIFO open is correct on Linux too; no app code installs `SIGCHLD` or calls `waitpid`, so the supervisor's reaping cannot be starved; both apps pin `setlocale(LC_NUMERIC, "C")` (`aircast.c:1054`, `airupnp.c:1508`), so the `pvol` `sscanf("%lf,…")` parse is locale-safe; signals target the child pid, never a process group. **Identity/config**: duplicate-`airplay2_id` scan in `createReceiver` (`airupnp.c:481-489`), `realpath` validation of `airplay2_executable`, per-app runtime subdirectory plus id-hex device dir, and per-device nqptp shm name `/airconnect-<idHex>`. **Baseline**: `receiver_airplay2_test` re-run during this audit: all 19 cases pass (11.6 s).

## 3. Resolution (same day)

All twelve findings and the five improvements were fixed and verified on
macOS/arm64 (`make -C tests run`, 7 suites; `make` builds both apps).

| ID | Status | Fix |
| --- | --- | --- |
| N1 | Fixed | `FlushMRDevices` detaches `p->Rx` under the mutex and destroys it after unlocking, before re-locking for `DelMRDevice`. |
| N2 | Fixed | Dedicated `childMutex` serializes all pid use; `reap_child`/`kill_child` snapshot the pid once and never re-read `ap->pid` after waiting. |
| N3 | Fixed | `schedule_restart` consumes the operator-restart expectation tied to the exact spawn sequence (review follow-up: a plain flag could be consumed by an unrelated death): rename restarts bypass the budget; budget resets in `ap2_start`; give-up logs `LOG_ERROR`. Pinned by `restart_budget_exhausted`. |
| N4 | Fixed | Both `open_source` failure legs set `SM_IDLE` and emit `RX_STOP` after `RX_ERROR`. Pinned by `open_failure_recovers` (exactly one ERROR, fresh `RX_STREAM_START` after recovery). |
| N5 | Fixed | `conf_escape` escapes `\`/`"`, maps control chars to spaces; applied to the generated `name`. Pinned by `rename_escapes_config`. |
| N6 | Fixed | Adapter rejects a runtime root that is group/world-writable and a device dir that is not uid-owned mode 0700; config and stderr open with `O_NOFOLLOW`; both apps `chmod(root, 0700)` after `makeDirs` and disable AirPlay 2 receivers if that fails (foreign pre-created dir). |
| N7 | Fixed (scope) | `FD_CLOEXEC` on every bridge-owned fd: unix listener, accepted IPC connection, metadata FIFO (including the EOF reopen), stderr, config, and the `stream_source` listener/accepted sockets. App-wide crosstools sockets left unchanged (pinned submodule); children inheriting *app* sockets remains a documented limitation. |
| N8 | Fixed | `ap2_create` fails with a diagnostic when `sockPath` would truncate `sun_path`. |
| N9 | Fixed | `acap_parse_one` rejects `frames == 0` PCM as a protocol error. Pinned by `zero_frame_rejected` (fake-child `zeroframe` mode). |
| N10 | Fixed | stderr log opens `O_TRUNC` per start. |
| N11 | Fixed | `write_config` writes `enabled` from `receiver_metadata_enabled()`; buffer and metadata thread are skipped when off. Pinned by `metadata_disabled_silence`. |
| N12 | Fixed | Master promotion detaches under `Device->Mutex`, creates the receiver lock-free, installs under. (The discovery-path `createReceiver` at ~951 holds no mutex; unchanged.) |
| I1 | Fixed | Ring enqueue/dequeue copy in at most two `memcpy` segments. |
| I2 | Fixed | New fake-child modes/cases: `zeroframe`; open-failure recovery; rename escaping; restart-budget exhaustion; metadata-off silence. |
| I3 | Fixed | Metadata FIFO opens `O_RDONLY \| O_NONBLOCK`, making the writer-gone EOF/reopen branch live. |
| I4 | Fixed | `version_check` adds `addclose(fds[1])` after the `dup2`. |
| I5 | Fixed | Instance token reads 4 bytes from `/dev/urandom` (clock fallback); no global PRNG side effects. |

Second-pass review follow-ups, also fixed and re-verified:
`metaRunning` is set only when `meta_thread` actually exists (joining a
zeroed `pthread_t` is UB and segfaults on glibc); the metadata FIFO EOF
reopen is paced at 50 ms (with no writer the non-blocking reopen made the
thread spin a core) and carries `O_CLOEXEC`; the Sonos promotion path
destroys the detached old receiver and skips installing the new one if the
device was flushed during the lock-free create window (orphaned child),
and `FlushMRDevices` re-detaches `p->Rx` after its unlocked window so a
promotion that raced the flush cannot orphan a receiver. Accepted sockets
now cap `SO_SNDBUF` at 256 KiB: the bounded-memory contract is the queue
plus this cap, not the host's `wmem_max` (a 4 MB default absorbed an
entire stalled-client test stream on Linux). All suites re-verified on
macOS/arm64 and Linux x86_64/glibc.
