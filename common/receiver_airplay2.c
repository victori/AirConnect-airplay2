/*
 *  AirPlay 2 receiver backend — process supervisor, ACAP framed IPC,
 *  metadata pipe parser, and the adapter state machine.
 *
 *  See LICENSE
 *
 *  One receiver owns one Shairport Sync child process with isolated config,
 *  identity, IPC socket, metadata FIFO, and stream ownership. Ordered audio
 *  boundaries come only from ACAP records on the single Unix socket; the
 *  metadata pipe carries music metadata and volume, never audio
 *  boundaries. Sender-driven remote control is not exposed by the pinned
 *  receiver, so downstream-to-sender operations report unsupported.
 */

#include <errno.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "receiver_int.h"
#include "receiver_airplay2.h"
#include "stream_source.h"
#include "cross_log.h"

extern log_level util_loglevel;
static log_level *loglevel = &util_loglevel;

extern char **environ;

/* ---------------------------------------------------------------- ACAP --- */
#define ACAP_MAGIC      "ACAP"
#define ACAP_HDR        80
#define ACAP_MAX_PAYLOAD 65536
#define ACAP_VERSION    1

#define ACAP_BEGIN   1
#define ACAP_PCM     2
#define ACAP_FLUSH   3
#define ACAP_END     4
#define ACAP_FORMAT  5
#define ACAP_PAUSE   6
#define ACAP_RESUME  7

/* phase 1 fixed output format */
#define AP2_RATE     44100
#define AP2_CHANNELS 2
#define AP2_FORMAT_S16LE 1

/* supervisor limits */
#define STARTUP_TIMEOUT_MS   10000
#define TERM_GRACE_MS        2000
#define RESTART_DELAYS_S     { 1, 2, 4 }
#define RESTART_MAX          3
#define RESTART_WINDOW_S     600

typedef struct {
    uint16_t version;
    uint16_t kind;
    uint32_t payloadBytes;
    uint32_t frames;
    uint64_t childId;
    uint64_t generation;
    int64_t frameIndex;
    int64_t presTimeNs;
    uint64_t epoch;
    uint32_t rate;
    uint16_t channels;
    uint16_t format;
    uint32_t flags;
    uint64_t uncertainty;
    const uint8_t *pcm;
    size_t pcmLen;
} acap_record_t;

typedef struct {
    uint8_t buf[ACAP_HDR + ACAP_MAX_PAYLOAD];
    size_t len;
} acap_parser_t;

/* ------------------------------------------------------------ helpers --- */
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t) (p[0] | (p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
           ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000,
                           .tv_nsec = (long) (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static bool elapsed_ms(struct timespec *since, int limit_ms) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000 +
           (now.tv_nsec - since->tv_nsec) / 1000000 >= limit_ms;
}

/* ------------------------------------------------------- ACAP parser ------ */
/* returns 1 record parsed, 0 need more bytes, -1 protocol error */
static int acap_parse_one(const uint8_t *buf, size_t len, acap_record_t *out,
                          size_t *consumed) {
    if (len < ACAP_HDR) {
        if (len >= 4 && memcmp(buf, ACAP_MAGIC, 4) != 0) return -1;
        return 0;
    }
    if (memcmp(buf, ACAP_MAGIC, 4) != 0) return -1;

    acap_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.version = rd16(buf + 4);
    rec.kind = rd16(buf + 6);
    rec.payloadBytes = rd32(buf + 8);
    rec.frames = rd32(buf + 12);
    rec.childId = rd64(buf + 16);
    rec.generation = rd64(buf + 24);
    rec.frameIndex = (int64_t) rd64(buf + 32);
    rec.presTimeNs = (int64_t) rd64(buf + 40);
    rec.epoch = rd64(buf + 48);
    rec.rate = rd32(buf + 56);
    rec.channels = rd16(buf + 60);
    rec.format = rd16(buf + 62);
    rec.flags = rd32(buf + 64);
    /* buf+68 reserved must be zero */
    rec.uncertainty = rd64(buf + 72);

    if (rec.version != ACAP_VERSION) return -1;
    if (rec.kind < ACAP_BEGIN || rec.kind > ACAP_RESUME) return -1;
    if (rec.payloadBytes > ACAP_MAX_PAYLOAD) return -1;
    if (rec.payloadBytes != 0 && rec.kind != ACAP_PCM) return -1;
    if (rd32(buf + 68) != 0) return -1;
    if (rec.kind == ACAP_PCM) {
        /* payload_bytes == frames * channels * 2 without overflow */
        if (rec.frames == 0) return -1;  /* stream_source rejects these */
        if (rec.channels != AP2_CHANNELS || rec.rate != AP2_RATE ||
            rec.format != AP2_FORMAT_S16LE ||
            rec.frames > ACAP_MAX_PAYLOAD / ((uint32_t) rec.channels * 2u))
            return -1;
        if (rec.payloadBytes != rec.frames * (uint32_t) rec.channels * 2u) {
            return -1;
        }
    }
    if (len < (size_t) ACAP_HDR + rec.payloadBytes) return 0;

    rec.pcm = buf + ACAP_HDR;
    rec.pcmLen = rec.payloadBytes;
    *out = rec;
    *consumed = (size_t) ACAP_HDR + rec.payloadBytes;
    return 1;
}

/* --------------------------------------------------------- adapter ------- */
enum ap2_state { SM_IDLE, SM_PREPARING, SM_PLAYING, SM_PAUSED };

struct ap2 {
    receiver_t *rx;
    char exe[PATH_MAX];
    char dir[PATH_MAX];
    char cfgPath[PATH_MAX];
    char sockPath[PATH_MAX];
    char metaPath[PATH_MAX];
    char errPath[PATH_MAX];
    char idHex[13];

    int dirFd, listenFd, connFd, metaFd, errFd;
    pid_t pid;
    _Atomic bool closing;
    uint32_t spawnSeq;        /* bumped per spawn; childMutex */
    uint32_t intentionalSeq;  /* spawnSeq whose exit is operator-expected */

    pthread_t readerT, metaT;
    bool readerRunning, metaRunning;
    uint16_t servicePort;

    pthread_mutex_t smMutex;
    pthread_mutex_t childMutex;  /* guards pid, spawnSeq, intentionalSeq */
    enum ap2_state sm;
    stream_source_t *source;
    uint64_t sourceGen;   /* stream_source generation (adapter-allocated) */
    uint64_t childGen;    /* child generation currently accepted */
    /* child frame indices restart at 0 on flush when the stream is kept
     * (flush-disabled parity); offset maps them back into the stream's
     * cumulative frame domain */
    uint64_t frameBase;
    playout_clock_t clock; /* source frame -> presentation mapping (gen sourceGen) */
    bool playEmitted;
    uint64_t childId;
    bool haveFormat;

    int restarts;
    time_t restartWindowStart;
    int restartIndex;

    acap_parser_t parser;

    char title[512], artist[512], album[512];
    char *metaBuf;
    size_t metaLen;
};

#define META_BUF_CAP (1024 * 1024)
#define META_TEXT_CAP 4096

/*----------------------------------------------------------------------------*/
static void emit_simple(struct ap2 *ap, receiver_event_kind_t kind) {
    receiver_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = kind;
    (void) receiver_emit(ap->rx, &ev);
}

static void emit_url(struct ap2 *ap, receiver_event_kind_t kind,
                     const char *url, uint64_t generation) {
    receiver_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = kind;
    ev.url = url;
    ev.generation = generation;
    (void) receiver_emit(ap->rx, &ev);
}

/* caller holds smMutex */
static void close_source(struct ap2 *ap) {
    if (ap->source != NULL) {
        stream_source_close(ap->source);
        ap->source = NULL;
    }
    ap->childGen = 0;
    ap->playEmitted = false;
}

/* caller holds smMutex */
static bool open_source(struct ap2 *ap, uint64_t childGeneration) {
    ap->sourceGen++;   /* adapter-owned, monotonic, never reused */
    ap->source = stream_source_open(receiver_host(ap->rx),
                                    receiver_codec(ap->rx),
                                    receiver_port_base(ap->rx),
                                    receiver_port_range(ap->rx),
                                    receiver_http_length(ap->rx),
                                    ap->sourceGen,
                                    receiver_http_callback(ap->rx),
                                    receiver_owner(ap->rx));
    if (ap->source == NULL) return false;
    ap->childGen = childGeneration;
    ap->playEmitted = false;
    ap->frameBase = 0;
    playout_clock_init(&ap->clock, ap->sourceGen);
    return true;
}

/*----------------------------------------------------------------------------*/
/* all pid use is serialized on childMutex and snapshots the pid once:
 * a re-read after waiting could observe -1 and become kill(-1)/
 * waitpid(-1), signaling or reaping another receiver's child (N2) */
static void reap_child(struct ap2 *ap) {
    pthread_mutex_lock(&ap->childMutex);
    pid_t pid = ap->pid;
    if (pid > 0) {
        int status;
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        /* the child must be gone before a new one is spawned: same
         * identity, port and IPC socket; never forget a live pid */
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (elapsed_ms(&start, TERM_GRACE_MS)) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            sleep_ms(10);
        }
        ap->pid = -1;
    }
    pthread_mutex_unlock(&ap->childMutex);
}

static void kill_child(struct ap2 *ap) {
    pthread_mutex_lock(&ap->childMutex);
    pid_t pid = ap->pid;
    if (pid > 0) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        kill(pid, SIGTERM);
        int status;
        while (!elapsed_ms(&start, TERM_GRACE_MS)) {
            if (waitpid(pid, &status, WNOHANG) == pid) {
                ap->pid = -1;
                pthread_mutex_unlock(&ap->childMutex);
                return;
            }
            sleep_ms(50);
        }
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        ap->pid = -1;
    }
    pthread_mutex_unlock(&ap->childMutex);
}

/*----------------------------------------------------------------------------*/
static bool spawn_child(struct ap2 *ap) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;

    if (ap->errFd >= 0) close(ap->errFd);
    /* truncate per start (N10), never follow a planted symlink, and
     * CLOEXEC so the child does not inherit the bridge's descriptors */
    ap->errFd = open(ap->errPath,
                     O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                     0600);

    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    if (ap->errFd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, ap->errFd, STDERR_FILENO);
    }
    posix_spawnattr_init(&attr);

    /* pass through the environment plus the IPC endpoints */
    size_t extra = 2;
    size_t envc = 0;
    while (environ[envc] != NULL) envc++;
    char **envp = calloc(envc + extra + 1, sizeof(char *));
    if (envp == NULL) {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        return false;
    }
    size_t n = 0;
    char sockEnv[PATH_MAX + 16], metaEnv[PATH_MAX + 16];
    snprintf(sockEnv, sizeof(sockEnv), "ACAP_SOCK=%s", ap->sockPath);
    snprintf(metaEnv, sizeof(metaEnv), "ACAP_META=%s", ap->metaPath);
    for (size_t i = 0; i < envc; i++) {
        if (strncmp(environ[i], "ACAP_SOCK=", 10) != 0 &&
            strncmp(environ[i], "ACAP_META=", 10) != 0) {
            envp[n++] = environ[i];
        }
    }
    envp[n++] = sockEnv;
    envp[n++] = metaEnv;
    envp[n] = NULL;

    char *argv[] = { ap->exe, (char *) "-c", ap->cfgPath, NULL };

    pid_t pid;
    int rc = posix_spawn(&pid, ap->exe, &actions, &attr, argv, envp);
    free(envp);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) return false;
    pthread_mutex_lock(&ap->childMutex);
    ap->pid = pid;
    ap->spawnSeq++;
    pthread_mutex_unlock(&ap->childMutex);
    return true;
}

/*----------------------------------------------------------------------------*/
/* the name arrives from LAN-visible strings (mDNS fn / friendlyName);
 * a libconfig string ends at an unescaped quote (N5) */
static void conf_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p != '\0' && o + 2 < cap; p++) {
        unsigned char c = (unsigned char) *p;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char) c; }
        else if (c < 32 || c == 127) out[o++] = ' ';
        else out[o++] = (char) c;
    }
    out[o] = '\0';
}

static bool write_config(struct ap2 *ap, const char *name,
                         uint16_t servicePort) {
    char safeName[1024];
    char safeSocket[2 * sizeof(((struct sockaddr_un *)0)->sun_path) + 2];
    char safePipe[sizeof(safeSocket)];
    conf_escape(name, safeName, sizeof(safeName));
    conf_escape(ap->sockPath, safeSocket, sizeof(safeSocket));
    conf_escape(ap->metaPath, safePipe, sizeof(safePipe));
    /* never follow a symlink planted at the predictable config path (N6) */
    int cfgFd = open(ap->cfgPath, O_WRONLY | O_CREAT | O_TRUNC |
                     O_NOFOLLOW | O_CLOEXEC, 0600);
    FILE *f = cfgFd >= 0 ? fdopen(cfgFd, "w") : NULL;
    if (f == NULL) {
        if (cfgFd >= 0) close(cfgFd);
        LOG_ERROR("[%p]: cannot write receiver config %s: %s", ap,
                  ap->cfgPath, strerror(errno));
        return false;
    }
    fprintf(f,
        "# generated by AirConnect — do not edit\n"
        "general = {\n"
        "  name = \"%s\";\n"
        "  service_type = \"airplay2\";\n"
        "  output_backend = \"acap\";\n"
        "  port = %u;\n"
        "  airplay_device_id = 0x%sL;\n"
        "  ignore_volume_control = \"yes\";\n"
        "};\n"
        "acap = {\n"
        "  socket = \"%s\";\n"
        "  output_rate = %d;\n"
        "  output_format = \"S16_LE\";\n"
        "  output_channels = %d;\n"
        "};\n"
        "metadata = {\n"
        "  enabled = \"%s\";\n"
        "  pipe_name = \"%s\";\n"
        "};\n",
        safeName, servicePort, ap->idHex,
        safeSocket, AP2_RATE, AP2_CHANNELS,
        receiver_metadata_enabled(ap->rx) ? "yes" : "no", safePipe);
    if (fclose(f) != 0) {
        LOG_ERROR("[%p]: error writing receiver config %s", ap, ap->cfgPath);
        return false;
    }
    return true;
}

/*----------------------------------------------------------------------------*/
static void handle_record(struct ap2 *ap, const acap_record_t *rec) {
    LOG_DEBUG("[%p]: ACAP kind=%u child=%llx gen=%llu frames=%u",
              ap->rx, rec->kind, (unsigned long long) rec->childId,
              (unsigned long long) rec->generation, rec->frames);
    pthread_mutex_lock(&ap->smMutex);

    if (ap->childId != 0 && rec->childId != ap->childId &&
        rec->kind != ACAP_BEGIN) {
        /* record from a stale child */
        pthread_mutex_unlock(&ap->smMutex);
        return;
    }

    switch (rec->kind) {
    case ACAP_FORMAT:
        if (rec->rate != AP2_RATE || rec->channels != AP2_CHANNELS ||
            rec->format != AP2_FORMAT_S16LE) {
            /* unsupported format mid-stream: the live source must go,
             * or a later BEGIN overwrites the orphaned handle */
            close_source(ap);
            ap->haveFormat = false;
            ap->sm = SM_IDLE;
            pthread_mutex_unlock(&ap->smMutex);
            emit_simple(ap, RX_ERROR);
            emit_simple(ap, RX_STOP);
            return;
        }
        ap->haveFormat = true;
        break;

    case ACAP_BEGIN:
        if (!ap->haveFormat) {
            /* producer violated FORMAT-before-BEGIN: reject the session
             * without opening an encoder for an unknown geometry */
            pthread_mutex_unlock(&ap->smMutex);
            emit_simple(ap, RX_ERROR);
            emit_simple(ap, RX_STOP);
            return;
        }
        if (ap->sm != SM_IDLE) {
            if (rec->childId == ap->childId &&
                rec->generation == ap->childGen) {
                break; /* duplicate begin: ignore */
            }
            /* a new producer generation closes the old stream first */
            close_source(ap);
            ap->sm = SM_IDLE;
            pthread_mutex_unlock(&ap->smMutex);
            emit_simple(ap, RX_STOP);
            pthread_mutex_lock(&ap->smMutex);
        }
        ap->childId = rec->childId;
        if (!open_source(ap, rec->generation)) {
            ap->sm = SM_IDLE;
            pthread_mutex_unlock(&ap->smMutex);
            emit_simple(ap, RX_ERROR);
            emit_simple(ap, RX_STOP);   /* terminal pairing (receiver.h) */
            return;
        }
        ap->sm = SM_PREPARING;
        pthread_mutex_unlock(&ap->smMutex);
        emit_simple(ap, RX_STREAM_START);
        return;

    case ACAP_PCM:
        if (ap->sm == SM_IDLE || ap->source == NULL) break;
        if (rec->generation != ap->childGen) break; /* stale generation */
        {
            bool ok = stream_source_write(ap->source, (const int16_t *) rec->pcm,
                                          rec->frames, ap->sourceGen);
            if (!ok) {
                close_source(ap);
                ap->sm = SM_IDLE;
                pthread_mutex_unlock(&ap->smMutex);
                emit_simple(ap, RX_ERROR);
                emit_simple(ap, RX_STOP);
                return;
            }
            if ((rec->flags & 1u) && rec->frameIndex >= 0) {
                /* timed block: presentation is already in the bridge's
                 * CLOCK_MONOTONIC domain (child converts from RAW);
                 * untimed silence never reaches the mapping */
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                int64_t now_ns = (int64_t) now.tv_sec * 1000000000LL +
                                 now.tv_nsec;
                playout_clock_sample(&ap->clock, ap->sourceGen,
                                     (uint64_t) rec->frameIndex +
                                         ap->frameBase,
                                     rec->presTimeNs, now_ns);
            }
            if (!ap->playEmitted) {
                ap->playEmitted = true;
                ap->sm = SM_PLAYING;
                char *url = strdup(stream_source_url(ap->source));
                pthread_mutex_unlock(&ap->smMutex);
                /* gen 0: the pipeline assigns it; producer staleness is
                 * already enforced through childGen/sourceGen above */
                emit_url(ap, RX_PLAY, url != NULL ? url : "", 0);
                free(url);
                return;
            }
        }
        break;

    case ACAP_FLUSH:
        if (ap->sm == SM_IDLE) break;
        if (receiver_flush_enabled(ap->rx)) {
            close_source(ap);
            {
                bool ok = open_source(ap, rec->generation);
                ap->sm = SM_PREPARING;
                pthread_mutex_unlock(&ap->smMutex);
                emit_url(ap, RX_FLUSH, NULL, 0);
                if (!ok) {
                    pthread_mutex_lock(&ap->smMutex);
                    ap->sm = SM_IDLE;
                    pthread_mutex_unlock(&ap->smMutex);
                    emit_simple(ap, RX_ERROR);
                    emit_simple(ap, RX_STOP);  /* terminal pairing */
                }
                return;
            }
        }
        /* flush disabled (classic parity): keep the same URL so the player
         * is never torn down; accept the child's new generation instead.
         * The child restarts its frame index at 0, so rebase it onto the
         * stream's cumulative frame domain before any timed sample uses it */
        stream_source_stats_t st;
        stream_source_stats(ap->source, &st);
        ap->frameBase = st.written_frames;
        ap->childGen = rec->generation;
        ap->playEmitted = false;   /* next PCM re-emits RX_PLAY: same URL */
        ap->sm = SM_PREPARING;
        pthread_mutex_unlock(&ap->smMutex);
        emit_url(ap, RX_FLUSH, NULL, 0);
        return;

    /* PAUSE/RESUME are wire-contract only: the pinned producer
     * (Shairport 4.3.7) exposes no pause hook in its output interface,
     * so it never emits them; a sender pause surfaces as silence */
    case ACAP_PAUSE:
        pthread_mutex_unlock(&ap->smMutex);
        emit_simple(ap, RX_PAUSE);
        return;

    case ACAP_RESUME:
        {
            char *url = ap->source != NULL
                      ? strdup(stream_source_url(ap->source)) : NULL;
            pthread_mutex_unlock(&ap->smMutex);
            if (url != NULL) {
                emit_url(ap, RX_PLAY, url, 0);
                free(url);
            }
            return;
        }

    case ACAP_END:
        if (ap->sm == SM_IDLE) break;
        close_source(ap);
        ap->sm = SM_IDLE;
        pthread_mutex_unlock(&ap->smMutex);
        emit_simple(ap, RX_STOP);
        return;

    default:
        break;
    }
    pthread_mutex_unlock(&ap->smMutex);
}

/*----------------------------------------------------------------------------*/
static bool restart_allowed(struct ap2 *ap) {
    time_t now = time(NULL);
    if (now - ap->restartWindowStart > RESTART_WINDOW_S) {
        ap->restartWindowStart = now;
        ap->restarts = 0;
        ap->restartIndex = 0;
    }
    return ap->restarts < RESTART_MAX;
}

static const int restartDelays[] = RESTART_DELAYS_S;

static void schedule_restart(struct ap2 *ap) {
    /* tie the expectation to the exact child instance: a flag consumed
     * by an unrelated death would miscount the budget either way */
    pthread_mutex_lock(&ap->childMutex);
    bool intentional = ap->intentionalSeq != 0 &&
                       ap->intentionalSeq == ap->spawnSeq;
    ap->intentionalSeq = 0;
    pthread_mutex_unlock(&ap->childMutex);

    if (intentional) {
        /* operator-initiated restart (rename): must not consume the
         * crash-restart budget (N3) */
        reap_child(ap);
        if (ap->closing) return;
        if (spawn_child(ap)) return;
        LOG_ERROR("[%p]: rename restart failed to spawn; falling back to"
                  " the crash budget", ap->rx);
    }
    for (;;) {
        if (ap->closing) return;
        if (!restart_allowed(ap)) {
            LOG_ERROR("[%p]: AirPlay 2 child crashed %d times within %d s;"
                      " leaving receiver failed until it is restarted", ap,
                      ap->restarts, RESTART_WINDOW_S);
            return;
        }
        int delay = restartDelays[ap->restartIndex < RESTART_MAX
                                  ? ap->restartIndex : RESTART_MAX - 1];
        ap->restarts++;
        ap->restartIndex++;

        for (int tick = 0; tick < delay * 10 && !ap->closing; tick++) {
            sleep_ms(100);
        }
        if (ap->closing) return;

        reap_child(ap);
        if (spawn_child(ap)) return;
        LOG_ERROR("[%p]: child spawn failed (attempt %d/%d), retrying",
                  ap->rx, ap->restarts, RESTART_MAX);
    }
}

/*----------------------------------------------------------------------------*/
static void child_died(struct ap2 *ap) {
    bool wasActive;

    pthread_mutex_lock(&ap->smMutex);
    wasActive = ap->sm != SM_IDLE;
    close_source(ap);
    ap->sm = SM_IDLE;
    ap->childId = 0;
    ap->haveFormat = false;
    pthread_mutex_unlock(&ap->smMutex);

    if (ap->connFd >= 0) {
        close(ap->connFd);
        ap->connFd = -1;
    }
    reap_child(ap);
    if (ap->closing) return;

    LOG_INFO("[%p]: child died, active=%d", ap->rx, wasActive);
    if (wasActive) {
        emit_simple(ap, RX_ERROR);
        emit_simple(ap, RX_STOP);
    }
    schedule_restart(ap);
}

/*----------------------------------------------------------------------------*/
/* nonblocking check that the current child is already dead; consumes its
 * exit status so a later reap_child() sees no live pid */
static bool child_exited(struct ap2 *ap) {
    bool gone = false;
    pthread_mutex_lock(&ap->childMutex);
    if (ap->pid > 0) {
        int status;
        if (waitpid(ap->pid, &status, WNOHANG) == ap->pid) {
            ap->pid = -1;
            gone = true;
        }
    }
    pthread_mutex_unlock(&ap->childMutex);
    return gone;
}

/*----------------------------------------------------------------------------*/
static void *reader_thread(void *arg) {
    struct ap2 *ap = (struct ap2 *) arg;

    while (!ap->closing) {
        struct pollfd pfd = { .fd = ap->listenFd, .events = POLLIN };
        int ready = poll(&pfd, 1, 100);
        if (ready < 0) continue;
        if (ready == 0) {
            /* no connection yet: a child that dies during config
             * parsing would otherwise leave the receiver "started"
             * forever with nobody reaping or respawning it */
            if (child_exited(ap)) goto child_gone;
            continue;
        }

        int fd = accept(ap->listenFd, NULL, NULL);
        if (fd >= 0) (void) fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (fd < 0) continue;
        if (ap->connFd >= 0) close(ap->connFd); /* one consumer */
        ap->connFd = fd;
        ap->parser.len = 0;
        pthread_mutex_lock(&ap->smMutex);
        ap->haveFormat = false;   /* FORMAT/BEGIN order is per connection */
        pthread_mutex_unlock(&ap->smMutex);

        while (!ap->closing) {
            struct pollfd cfd = { .fd = ap->connFd, .events = POLLIN };
            int r = poll(&cfd, 1, 100);
            if (r < 0) break;
            if (r == 0) continue;

            ssize_t got = read(ap->connFd,
                               ap->parser.buf + ap->parser.len,
                               sizeof(ap->parser.buf) - ap->parser.len);
            if (got == 0) break;               /* child exited/closed */
            if (got < 0 && errno != EINTR) break;
            if (got < 0) continue;
            ap->parser.len += (size_t) got;

            for (;;) {
                acap_record_t rec;
                size_t consumed = 0;
                int res = acap_parse_one(ap->parser.buf, ap->parser.len,
                                         &rec, &consumed);
                if (res == 0) break;           /* need more bytes */
                if (res < 0) {                 /* framing failure */
                    LOG_ERROR("[%p]: ACAP framing failure, %zu buffered",
                              ap->rx, ap->parser.len);
                    pthread_mutex_lock(&ap->smMutex);
                    bool active = ap->sm != SM_IDLE;
                    close_source(ap);
                    ap->sm = SM_IDLE;
                    pthread_mutex_unlock(&ap->smMutex);
                    emit_simple(ap, RX_ERROR);
                    if (active) emit_simple(ap, RX_STOP);
                    kill_child(ap);
                    goto child_gone;
                }
                /* rec.pcm aliases parser.buf: deliver before compacting
                 * or a coalesced second record overwrites the first's
                 * samples while its frame count survives */
                handle_record(ap, &rec);
                memmove(ap->parser.buf, ap->parser.buf + consumed,
                        ap->parser.len - consumed);
                ap->parser.len -= consumed;
            }
        }
child_gone:
        if (ap->connFd >= 0) {
            close(ap->connFd);
            ap->connFd = -1;
        }
        child_died(ap);
    }
    return NULL;
}

/* ------------------------------------------------------ metadata pipe ---- */
static const char *meta_find(const char *hay, const char *tag,
                             const char **valEnd) {
    char open[64], close[64];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    const char *p = strstr(hay, open);
    if (p == NULL) return NULL;
    p = strchr(p, '>');
    if (p == NULL) return NULL;
    p++;
    const char *e = strstr(p, close);
    if (e == NULL) return NULL;
    *valEnd = e;
    return p;
}

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* strict base64 (plan: reject malformed): any character outside the
 * alphabet, padding, and whitespace fails the item; whitespace is
 * tolerated because senders wrap lines. Returns false on malformed
 * input; *outLen receives the decoded length (NUL not counted) */
static bool b64_decode(const char *in, size_t inLen, char *out,
                       size_t outCap, size_t *outLen) {
    size_t o = 0;
    int quad[4], qi = 0;
    unsigned padding = 0;
    bool truncated = false;
    *outLen = 0;
    for (size_t i = 0; i < inLen; i++) {
        char c = in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') { if (++padding > 2) return false; continue; }
        if (padding) return false;          /* payload after padding */
        int v = b64val((unsigned char) c);
        if (v < 0) return false;           /* not base64 */
        quad[qi++] = v;
        if (qi == 4) {
            qi = 0;
            if (o + 3 >= outCap) { truncated = true; continue; }
            out[o++] = (char) ((quad[0] << 2) | (quad[1] >> 4));
            out[o++] = (char) ((quad[1] << 4) | (quad[2] >> 2));
            out[o++] = (char) ((quad[2] << 6) | quad[3]);
        }
    }
    if (qi == 1 || (qi + padding) % 4 != 0 || truncated) return false;             /* impossible tail */
    if (!truncated && qi >= 2 && o + 1 < outCap) {
        out[o++] = (char) ((quad[0] << 2) | (quad[1] >> 4));
        if (qi == 3 && o + 1 < outCap) out[o++] = (char) ((quad[1] << 4) |
                                                          (quad[2] >> 2));
    }
    out[o] = 0;
    *outLen = o;
    return true;
}

static void meta_copy(char *dst, size_t cap, const char *src, size_t len) {
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

static void emit_metadata(struct ap2 *ap) {
    receiver_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = RX_METADATA;
    ev.title = ap->title[0] ? ap->title : NULL;
    ev.artist = ap->artist[0] ? ap->artist : NULL;
    ev.album = ap->album[0] ? ap->album : NULL;
    (void) receiver_emit(ap->rx, &ev);
}

static void meta_process_item(struct ap2 *ap, char *item) {
    const char *end;
    const char *type = meta_find(item, "type", &end);
    if (type == NULL) return; /* malformed: recover at next boundary */
    if (end - type != 8) return;
    const char *code = meta_find(item, "code", &end);
    if (code == NULL || end - code != 8) return;
    bool volume = !memcmp(type, "73736e63", 8) && !memcmp(code, "70766f6c", 8);
    bool core = !memcmp(type, "636f7265", 8);
    char *field = NULL;
    if (core && !memcmp(code, "6d696e6d", 8)) field = ap->title;  /* minm */
    if (core && !memcmp(code, "61736172", 8)) field = ap->artist; /* asar */
    if (core && !memcmp(code, "6173616c", 8)) field = ap->album;  /* asal */
    if (!volume && field == NULL) return;

    const char *length = meta_find(item, "length", &end);
    if (length == NULL || length == end) return;
    size_t advertised = 0;
    for (const char *p = length; p < end; p++) {
        if (*p < '0' || *p > '9') return;
        advertised = advertised * 10 + (size_t)(*p - '0');
        if (advertised >= META_TEXT_CAP) return;
    }

    const char *data = meta_find(item, "data", &end);
    char decoded[META_TEXT_CAP];
    size_t decodedLen = 0;
    if (data != NULL) {
        /* malformed base64 or a length mismatch: drop the item, the
         * stream parser recovers at the next boundary */
        if (!b64_decode(data, (size_t) (end - data), decoded,
                        sizeof(decoded), &decodedLen)) {
            return;
        }
    } else {
        decoded[0] = 0;
    }
    if (decodedLen != advertised) return;

    if (volume) {
        double cur, max, min, sil;
        if (sscanf(decoded, "%lf,%lf,%lf,%lf", &cur, &max, &min, &sil) == 4) {
            double norm;
            if (receiver_airplay2_normalize_volume(cur, &norm)) {
                receiver_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = RX_VOLUME;
                ev.volume = norm;
                (void) receiver_emit(ap->rx, &ev);
            }
        }
    } else {
        meta_copy(field, sizeof(ap->title), decoded, decodedLen);
        emit_metadata(ap);
    }
}

static void *meta_thread(void *arg) {
    struct ap2 *ap = (struct ap2 *) arg;

    while (!ap->closing) {
        struct pollfd pfd = { .fd = ap->metaFd, .events = POLLIN };
        int ready = poll(&pfd, 1, 100);
        if (ready <= 0) continue;

        ssize_t got = read(ap->metaFd, ap->metaBuf + ap->metaLen,
                           META_BUF_CAP - 1 - ap->metaLen);
        if (got <= 0) {
            if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            /* EOF: the last writer closed (per-item writers, or a child
             * exit). On some platforms the read side sees EOF until it is
             * reopened, so re-acquire the FIFO non-blocking; stale bytes
             * in metaBuf persist across the reopen */
            /* no writer: the non-blocking reopen succeeds instantly and
             * read returns 0 again; pace the retry or this spins a core */
            sleep_ms(50);
            int next = open(ap->metaPath,
                            O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (next >= 0) {
                close(ap->metaFd);
                ap->metaFd = next;
            }
            continue;
        }
        ap->metaLen += (size_t) got;
        ap->metaBuf[ap->metaLen] = 0;

        char *end;
        while ((end = strstr(ap->metaBuf, "</item>")) != NULL) {
            *end = 0;
            char *item = strstr(ap->metaBuf, "<item>");
            if (item != NULL) {
                char *next;
                while ((next = strstr(item + 6, "<item>")) != NULL) item = next;
                meta_process_item(ap, item);
            }
            size_t used = (size_t)(end - ap->metaBuf) + strlen("</item>");
            memmove(ap->metaBuf, ap->metaBuf + used, ap->metaLen - used);
            ap->metaLen -= used;
            ap->metaBuf[ap->metaLen] = 0;
        }
        if (ap->metaLen > META_BUF_CAP / 2) {
            /* unterminated item: bounded memory, drop and resync */
            ap->metaLen = 0;
            ap->metaBuf[0] = 0;
        }
    }
    return NULL;
}

/* ------------------------------------------------------ backend ops ------ */
static bool private_directory(const char *path) {
    struct stat st;
    return (mkdir(path, 0700) == 0 || errno == EEXIST) &&
           lstat(path, &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == geteuid() && (st.st_mode & 0077) == 0;
}

bool receiver_airplay2_prepare(const char *app, char *exe, size_t exeSize,
                               char *root, size_t rootSize) {
    char *resolved = realpath(exe, NULL);
    if (resolved == NULL) return false;
    int len = snprintf(exe, exeSize, "%s", resolved);
    free(resolved);
    if (len < 0 || (size_t)len >= exeSize) return false;

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        struct stat st;
        if (*xdg != '/' || stat(xdg, &st) != 0 || !S_ISDIR(st.st_mode) ||
            st.st_uid != geteuid() || (st.st_mode & 0077) != 0) return false;
        len = snprintf(root, rootSize, "%s/airconnect", xdg);
    } else {
        len = snprintf(root, rootSize, "/tmp/airconnect-%lu", (unsigned long)geteuid());
    }
    if (len < 0 || (size_t)len >= rootSize || !private_directory(root)) return false;
    size_t used = (size_t)len;
    len = snprintf(root + used, rootSize - used, "/%s", app);
    return len >= 0 && (size_t)len < rootSize - used && private_directory(root);
}

static bool ap2_create(receiver_t *receiver, const receiver_config_t *config) {
    struct ap2 *ap = calloc(1, sizeof(*ap));
    if (ap == NULL) return false;

    ap->rx = receiver;
    ap->dirFd = ap->listenFd = ap->connFd = ap->metaFd = ap->errFd = -1;
    ap->pid = -1;
    ap->sm = SM_IDLE;

    const char *exe = receiver_executable(receiver);
    if (exe == NULL || exe[0] != '/') {
        free(ap);
        return false; /* absolute paths only */
    }
    snprintf(ap->exe, sizeof(ap->exe), "%s", exe);

    const uint8_t *id = receiver_airplay2_id(receiver);
    uint8_t derived[6];
    if (id[0] == 0 && id[1] == 0 && id[2] == 0 &&
        id[3] == 0 && id[4] == 0 && id[5] == 0) {
        receiver_airplay2_derive_id(config->model, NULL, receiver_mac(receiver),
                                    derived);
        id = derived;
    }
    receiver_airplay2_format_id(id, ap->idHex);

    const char *root = receiver_runtime_root(receiver);
    if (root == NULL) {
        free(ap);
        return false;
    }
    struct stat rstat;
    if (stat(root, &rstat) != 0 || !S_ISDIR(rstat.st_mode) ||
        (rstat.st_mode & 0022) != 0) {
        LOG_ERROR("[%p]: runtime root %s is missing or group/world "
                  "writable; refusing to use it", ap, root);
        free(ap);
        return false;
    }
    snprintf(ap->dir, sizeof(ap->dir), "%s/%s", root, ap->idHex);
    if (!private_directory(ap->dir)) {
        LOG_ERROR("[%p]: runtime directory %s is not private (uid/mode);"
                  " refusing to use it", ap, ap->dir);
        free(ap);
        return false;
    }
    snprintf(ap->cfgPath, sizeof(ap->cfgPath), "%s/shairport-sync.conf",
             ap->dir);
    snprintf(ap->sockPath, sizeof(ap->sockPath), "%s/ipc.sock", ap->dir);
    snprintf(ap->metaPath, sizeof(ap->metaPath), "%s/metadata", ap->dir);
    snprintf(ap->errPath, sizeof(ap->errPath), "%s/stderr.log", ap->dir);
    /* the child connects to sun_path, shorter than PATH_MAX: a longer
     * socket path would silently bind a truncated name (N8) */
    if (strlen(ap->sockPath) >=
        sizeof(((struct sockaddr_un *) NULL)->sun_path)) {
        LOG_ERROR("[%p]: runtime path too long for a unix socket: %s",
                  ap, ap->sockPath);
        free(ap);
        return false;
    }

    if (receiver_metadata_enabled(receiver)) {
        ap->metaBuf = malloc(META_BUF_CAP);
        if (ap->metaBuf == NULL) {
            free(ap);
            return false;
        }
    }
    if (pthread_mutex_init(&ap->smMutex, NULL) != 0) goto fail;
    if (pthread_mutex_init(&ap->childMutex, NULL) != 0) {
        pthread_mutex_destroy(&ap->smMutex);
        goto fail;
    }
    receiver_set_backend_state(receiver, ap);
    return true;
fail:
    free(ap->metaBuf);
    free(ap);
    return false;
}

/*----------------------------------------------------------------------------*/
static bool version_check(struct ap2 *ap) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) == -1) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    posix_spawnattr_init(&attr);

    char *argv[] = { ap->exe, (char *) "-V", NULL };
    pid_t pid;
    int rc = posix_spawn(&pid, ap->exe, &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        return false;
    }

    char out[512];
    size_t len = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int status = 0;
    bool reaped = false;
    bool eof = false;
    while (!elapsed_ms(&start, STARTUP_TIMEOUT_MS)) {
        char scratch[256];
        for (;;) {   /* drain even after the capture buffer fills: a
                     * stalled probe must never wedge this read */
            if (elapsed_ms(&start, STARTUP_TIMEOUT_MS)) break;
            ssize_t n = read(fds[0], scratch, sizeof(scratch));
            if (n > 0) {
                size_t room = sizeof(out) - 1 - len;
                size_t take = (size_t) n < room ? (size_t) n : room;
                if (take > 0) {
                    memcpy(out + len, scratch, take);
                    len += take;
                }
                continue;
            }
            if (n == 0) eof = true;
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            break;   /* EOF or error: nothing more will come */
        }
        if (!reaped && waitpid(pid, &status, WNOHANG) == pid) reaped = true;
        if (reaped && eof) break;
        sleep_ms(20);
    }
    close(fds[0]);
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        return false;
    }
    out[len] = 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
           strstr(out, "ACAP1") != NULL;
}

/*----------------------------------------------------------------------------*/
static bool start_child_threads(receiver_t *receiver, struct ap2 *ap) {

    if (!version_check(ap)) return false;

    uint16_t servicePort = receiver_airplay2_port(receiver);
    if (servicePort == 0) {
        /* no configured port: claim an ephemeral one so the generated
         * config never carries port = 0 */
        int probe = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = receiver_host(receiver).s_addr;
        if (probe >= 0 &&
            bind(probe, (struct sockaddr *) &a, sizeof(a)) == 0) {
            socklen_t n = sizeof(a);
            if (getsockname(probe, (struct sockaddr *) &a, &n) == 0) {
                servicePort = ntohs(a.sin_port);
            }
        }
        if (probe >= 0) close(probe);
        if (servicePort == 0) {
            LOG_ERROR("[%p]: cannot claim an automatic AirPlay 2 service"
                      " port", receiver);
            return false;
        }
    }
    ap->servicePort = servicePort;

    if (!write_config(ap, receiver_name(receiver), servicePort)) return false;

    unlink(ap->sockPath);
    ap->listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ap->listenFd >= 0) (void) fcntl(ap->listenFd, F_SETFD, FD_CLOEXEC);
    if (ap->listenFd < 0) return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ap->sockPath);
    if (bind(ap->listenFd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
        listen(ap->listenFd, 2) != 0) {
        close(ap->listenFd);
        ap->listenFd = -1;
        return false;
    }
    chmod(ap->sockPath, 0600);

    unlink(ap->metaPath);
    if (mkfifo(ap->metaPath, 0600) != 0 && errno != EEXIST) {
        close(ap->listenFd);
        ap->listenFd = -1;
        return false;
    }
    /* read-only: the bridge must not be its own FIFO writer, or read()
     * can never see the writer-gone EOF the reopen path handles (I3) */
    ap->metaFd = open(ap->metaPath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (ap->metaFd < 0) {
        close(ap->listenFd);
        ap->listenFd = -1;
        return false;
    }

    ap->closing = false;
    if (!spawn_child(ap)) {
        close(ap->metaFd);
        ap->metaFd = -1;
        close(ap->listenFd);
        ap->listenFd = -1;
        return false;
    }

    ap->restartWindowStart = time(NULL);
    ap->restarts = 0;
    ap->restartIndex = 0;
    if (pthread_create(&ap->readerT, NULL, reader_thread, ap) != 0) {
        kill_child(ap);
        close(ap->metaFd);   ap->metaFd = -1;
        close(ap->listenFd); ap->listenFd = -1;
        if (ap->errFd >= 0) { close(ap->errFd); ap->errFd = -1; }
        unlink(ap->sockPath);
        unlink(ap->metaPath);
        return false;
    }
    ap->readerRunning = true;
    if (ap->metaBuf != NULL &&
        pthread_create(&ap->metaT, NULL, meta_thread, ap) != 0) {
        ap->closing = true;
        kill_child(ap);
        pthread_join(ap->readerT, NULL);
        ap->readerRunning = false;
        close(ap->metaFd);   ap->metaFd = -1;
        close(ap->listenFd); ap->listenFd = -1;
        if (ap->errFd >= 0) { close(ap->errFd); ap->errFd = -1; }
        unlink(ap->sockPath);
        unlink(ap->metaPath);
        return false;
    }
    /* only when the thread actually exists: joining a zeroed
     * pthread_t is UB (SIGSEGV on glibc) */
    ap->metaRunning = (ap->metaBuf != NULL);
    return true;
}

/*----------------------------------------------------------------------------*/
static bool ap2_start(receiver_t *receiver) {
    struct ap2 *ap = receiver_backend_state(receiver);
    ap->dirFd = open(ap->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (ap->dirFd < 0) return false;
    if (flock(ap->dirFd, LOCK_EX | LOCK_NB) == 0) {
        if (start_child_threads(receiver, ap)) return true;
        unlink(ap->sockPath);
        unlink(ap->metaPath);
        if (ap->errFd >= 0) { close(ap->errFd); ap->errFd = -1; }
    } else {
        LOG_ERROR("[%p]: cannot claim AirPlay 2 identity %s: %s",
                  ap, ap->idHex, strerror(errno));
    }
    close(ap->dirFd);
    ap->dirFd = -1;
    return false;
}

static void ap2_stop(receiver_t *receiver) {
    struct ap2 *ap = (struct ap2 *) receiver_backend_state(receiver);

    ap->closing = true;
    /* connFd belongs to the reader: it closes it itself and its 100 ms
     * poll bounds the wakeup; touching it here can hit a recycled fd */

    if (ap->readerRunning) pthread_join(ap->readerT, NULL);
    ap->readerRunning = false;
    if (ap->metaRunning) pthread_join(ap->metaT, NULL);
    ap->metaRunning = false;

    kill_child(ap);

    pthread_mutex_lock(&ap->smMutex);
    close_source(ap);
    ap->sm = SM_IDLE;
    pthread_mutex_unlock(&ap->smMutex);

    if (ap->listenFd >= 0) { close(ap->listenFd); ap->listenFd = -1; }
    if (ap->connFd >= 0) { close(ap->connFd); ap->connFd = -1; }
    if (ap->metaFd >= 0) { close(ap->metaFd); ap->metaFd = -1; }
    if (ap->errFd >= 0) { close(ap->errFd); ap->errFd = -1; }
    unlink(ap->sockPath);
    unlink(ap->metaPath);
    close(ap->dirFd);
    ap->dirFd = -1;
}

/*----------------------------------------------------------------------------*/
static void ap2_set_name(receiver_t *receiver, const char *name) {
    struct ap2 *ap = (struct ap2 *) receiver_backend_state(receiver);
    if (ap->dirFd < 0) return;
    if (!write_config(ap, name, ap->servicePort != 0
                          ? ap->servicePort
                          : receiver_airplay2_port(receiver))) {
        /* a restart into an unwritten config would re-advertise the old
         * name; keep the current child running */
        LOG_ERROR("[%p]: rename config write failed; keeping current"
                  " child", receiver);
        return;
    }
    /* re-advertising the new name requires a child restart, but never tear
     * down an active session for a rename: the new name applies at the
     * next natural restart */
    pthread_mutex_lock(&ap->smMutex);
    bool idle = ap->sm == SM_IDLE;
    pthread_mutex_unlock(&ap->smMutex);
    pthread_mutex_lock(&ap->childMutex);
    /* intent pairs one-to-one with an actual termination request: a live
     * child that keeps streaming must not carry a marker that would
     * exempt its next crash from the restart budget */
    bool restartNow = idle && ap->pid > 0 && !ap->closing;
    if (restartNow) ap->intentionalSeq = ap->spawnSeq;
    if (restartNow) kill(ap->pid, SIGTERM);
    pthread_mutex_unlock(&ap->childMutex);
    /* the reader stays the single child supervisor: it observes EOF or
     * the exit (a local reap here would hide pre-connect deaths) and
     * respawns without consuming the crash budget */
}

/*----------------------------------------------------------------------------*/
static bool ap2_set_volume(receiver_t *receiver, double volume) {
    (void) receiver; (void) volume;
    /* sender-side feedback needs a verified Shairport remote-control
     * facility; the pinned build does not expose one: unsupported */
    return false;
}

static bool ap2_notify(receiver_t *receiver, receiver_event_kind_t kind) {
    (void) receiver; (void) kind;
    return false;
}

/*----------------------------------------------------------------------------*/
static void ap2_destroy(receiver_t *receiver) {
    struct ap2 *ap = (struct ap2 *) receiver_backend_state(receiver);
    if (ap == NULL) return;
    pthread_mutex_destroy(&ap->childMutex);
    pthread_mutex_destroy(&ap->smMutex);
    free(ap->metaBuf);
    free(ap);
    receiver_set_backend_state(receiver, NULL);
}

/*----------------------------------------------------------------------------*/
static bool ap2_position(receiver_t *receiver,
                         receiver_position_stage_t stage,
                         sample_time_t *out, uint64_t *queued_bytes) {
    struct ap2 *ap = (struct ap2 *) receiver_backend_state(receiver);
    bool ok = false;

    /* trylock: the producer can hold smMutex across a bounded
     * (250 ms) queue write; a correction loop must not queue behind it,
     * so a contended lock means "no sample this tick" */
    if (pthread_mutex_trylock(&ap->smMutex) != 0) return false;
    if (ap->source != NULL) {
        stream_source_stats_t st;
        stream_source_stats(ap->source, &st);
        uint64_t frame = st.written_frames;
        if (stage == RX_POSITION_SENT) {
            /* frame position is only honest for 1:1 codecs (wav: 4 bytes
             * per frame; any stream header has left the queue first);
             * lossy codecs make byte->frame unknowable */
            if (strcmp(receiver_codec(receiver), "wav") != 0) {
                pthread_mutex_unlock(&ap->smMutex);
                return false;
            }
            frame = st.written_frames > st.queued_bytes / 4
                  ? st.written_frames - st.queued_bytes / 4 : 0;
        }
        ok = playout_clock_predict(&ap->clock, ap->sourceGen, frame, out);
        if (queued_bytes != NULL) *queued_bytes = st.queued_bytes;
    }
    pthread_mutex_unlock(&ap->smMutex);
    return ok;
}

/*----------------------------------------------------------------------------*/
const receiver_backend_ops_t receiver_airplay2_ops = {
    .create = ap2_create,
    .start = ap2_start,
    .stop = ap2_stop,
    .set_name = ap2_set_name,
    .set_volume = ap2_set_volume,
    .notify = ap2_notify,
    .position = ap2_position,
    .destroy = ap2_destroy,
};
