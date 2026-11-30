/*
 *  Fake AirPlay 2 receiver child for adapter tests.
 *
 *  Speaks the ACAP framed protocol on the Unix socket given by $ACAP_SOCK
 *  and scripts behaviors selected by $ACAP_CHILD_MODE. Stands in for the
 *  patched Shairport Sync build; validates the production parser, framing,
 *  and supervisor against a real process boundary.
 *
 *  See LICENSE
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>

#define HDR_LEN 80

static uint8_t buf[HDR_LEN + 65536];

static void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
static void put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t) (v >> (8 * i));
}

static ssize_t write_all(int fd, const void *data, size_t len) {
    const uint8_t *p = data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n <= 0) return n;
        off += (size_t) n;
    }
    return (ssize_t) len;
}

/* timed-PCM modes: presentation scheduled from process start */
static int g_timed = 0;
static int g_jump = 0;
static int64_t g_pres_base = 0;

static size_t build_header(uint8_t *h, uint16_t kind, uint32_t payload,
                           uint32_t frames, uint64_t child, uint64_t gen,
                           int64_t frameIndex, uint32_t rate,
                           uint16_t channels, uint16_t format,
                           uint16_t version) {
    memset(h, 0, HDR_LEN);
    memcpy(h, "ACAP", 4);
    put16(h + 4, version);
    put16(h + 6, kind);
    put32(h + 8, payload);
    put32(h + 12, frames);
    put64(h + 16, child);
    put64(h + 24, gen);
    put64(h + 32, (uint64_t) frameIndex);
    if (g_timed && kind == 2) {
        /* schedule: base lead + frame position, +500 ms after the jump */
        int64_t pres = g_pres_base + frameIndex * 22675;
        if (g_jump && frameIndex >= 22050) pres += 500000000;
        put64(h + 40, (uint64_t) pres);
        put32(h + 64, 1);          /* flags: timed */
    } else {
        put64(h + 40, 0);          /* presentation time */
        put32(h + 64, 0);          /* flags: untimed */
    }
    put64(h + 48, 0);          /* clock epoch: bridge-owned, child sends 0 */
    put32(h + 56, rate);
    put16(h + 60, channels);
    put16(h + 62, format);
    put32(h + 68, 0);
    put64(h + 72, 0);
    return HDR_LEN;
}

static int connect_sock(void) {
    const char *path = getenv("ACAP_SOCK");
    if (path == NULL) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    for (int i = 0; i < 200; i++) {
        if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0) {
            return fd;
        }
        usleep(25000);
    }
    return -1;
}

static int emit_pcm(int fd, uint64_t child, uint64_t gen, int64_t *index,
                    uint32_t blocks, uint32_t framesPerBlock) {
    for (uint32_t b = 0; b < blocks; b++) {
        size_t n = build_header(buf, 2 /* PCM */, framesPerBlock * 4,
                                framesPerBlock, child, gen, *index,
                                44100, 2, 1, 1);
        for (uint32_t i = 0; i < framesPerBlock * 2; i++) {
            int16_t v = (int16_t) ((*index + i) & 0x3FF);
            buf[n + 2 * i] = (uint8_t) v;
            buf[n + 2 * i + 1] = (uint8_t) (v >> 8);
        }
        n += framesPerBlock * 4;
        *index += framesPerBlock;
        if (write_all(fd, buf, n) < 0) return -1;
        usleep(20000);
    }
    return 0;
}

static int g_metaFd = -1;
static void write_meta(const char *item) {
    const char *path = getenv("ACAP_META");
    if (path == NULL) return;
    if (g_metaFd < 0) {
        /* hold one writer open for the whole session like the real
         * shairport metadata pipe: per-item open/close races the
         * reader's EOF handling and silently drops items */
        for (int i = 0; i < 200 && g_metaFd < 0; i++) {
            g_metaFd = open(path, O_WRONLY | O_NONBLOCK);
            if (g_metaFd < 0) usleep(25000);
        }
        if (g_metaFd < 0) return;
    }
    if (write_all(g_metaFd, item, strlen(item)) < 0) {
        close(g_metaFd);
        g_metaFd = -1;   /* reader gone; reopen on the next item */
    }
}

static const char b64chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_encode(const char *in, char *out, size_t outCap) {
    size_t n = strlen(in), o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned char) in[i] << 16;
        if (i + 1 < n) v |= (unsigned char) in[i + 1] << 8;
        if (i + 2 < n) v |= (unsigned char) in[i + 2];
        if (o + 4 >= outCap) break;
        out[o++] = b64chars[(v >> 18) & 0x3F];
        out[o++] = b64chars[(v >> 12) & 0x3F];
        out[o++] = i + 1 < n ? b64chars[(v >> 6) & 0x3F] : '=';
        out[o++] = i + 2 < n ? b64chars[v & 0x3F] : '=';
    }
    out[o] = 0;
}

static void meta_item(const char *type, const char *code, const char *data) {
    char item[1024], enc[768];
    if (data != NULL) {
        b64_encode(data, enc, sizeof(enc));
        snprintf(item, sizeof(item),
                 "<item><type>%s</type><code>%s</code><length>%zu</length>"
                 "\n<data encoding=\"base64\">\n%s</data></item>\n",
                 type, code, strlen(data), enc);
    } else {
        snprintf(item, sizeof(item),
                 "<item><type>%s</type><code>%s</code><length>0</length></item>\n",
                 type, code);
    }
    write_meta(item);
}

/*----------------------------------------------------------------------------*/
/* PCM block with a seed-specific byte pattern for payload verification */
static int emit_pcm_pattern(int fd, uint64_t child, uint64_t gen,
                            int64_t *index, uint32_t frames, uint8_t seed) {
    size_t n = build_header(buf, 2 /* PCM */, frames * 4, frames, child,
                            gen, *index, 44100, 2, 1, 1);
    for (uint32_t i = 0; i < frames * 4; i++)
        buf[n + i] = (uint8_t) (i * seed + seed);
    n += frames * 4;
    *index += frames;
    return write_all(fd, buf, n) < 0 ? -1 : 0;
}

/*----------------------------------------------------------------------------*/
int main(int argc, char **argv) {
    const char *mode_pre = getenv("ACAP_CHILD_MODE");
    if (argc > 1 && strcmp(argv[1], "-V") == 0) {
        if (mode_pre && !strcmp(mode_pre, "hangv")) {
            /* silent stalled probe: prints nothing, never exits */
            sleep(60);
            return 1;
        }
        printf("shairport-sync-ap2probe 0.0-test ACAP1 pipe metadata\n");
        return 0;
    }
    /* adapter passes the fixed config argument vector; ignore it */

    const char *mode = getenv("ACAP_CHILD_MODE");
    if (mode == NULL) mode = "basic";
    const char *cfile = getenv("ACAP_CHILD_FILE");
    if (!strcmp(mode, "preconnect_exit")) {
        /* first launch dies before opening IPC (config-parse crash);
         * once the marker exists behave like basic: proves the bridge
         * notices and respawns instead of waiting for a connect */
        if (cfile != NULL && access(cfile, F_OK) != 0) {
            FILE *f = fopen(cfile, "w");
            if (f != NULL) { fputs("x", f); fclose(f); }
            _exit(1);
        }
        mode = "basic";
    }
    if (!strcmp(mode, "timed") || !strcmp(mode, "timedjump") ||
        !strcmp(mode, "timedflush")) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        g_timed = 1;
        g_jump = !strcmp(mode, "timedjump");
        g_pres_base = (int64_t) now.tv_sec * 1000000000LL + now.tv_nsec +
                      250000000;   /* 250 ms scheduling lead */
    }
    int fd = connect_sock();
    if (fd < 0) return 2;
    uint64_t child = 0xC0FFEE0000000001ULL;
    int64_t index = 0;

    if (!strcmp(mode, "exit")) return 3;

    if (!strcmp(mode, "garbage")) {
        for (int i = 0; i < 200; i++) buf[i] = (uint8_t) (i * 7 + 1);
        write_all(fd, buf, 200);
        sleep(1);
        return 0;
    }
    if (!strcmp(mode, "badv")) {
        size_t n = build_header(buf, 5 /* FORMAT */, 0, 0, child, 1, 0,
                                44100, 2, 1, 2 /* bad version */);
        write_all(fd, buf, n);
        sleep(1);
        return 0;
    }
    if (!strcmp(mode, "crash")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1 /* BEGIN */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm(fd, child, 1, &index, 1, 100);
        _exit(7);
    }
    if (!strcmp(mode, "zeroframe")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 2 /* PCM */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);              /* frames = 0, payload = 0 */
        n = build_header(buf, 4, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        return 0;
    }
    if (!strcmp(mode, "partial")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, 3);              /* split header across writes */
        usleep(100000);
        write_all(fd, buf + 3, n - 3);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm(fd, child, 1, &index, 3, 100);
        n = build_header(buf, 4 /* END */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        return 0;
    }
    if (!strcmp(mode, "flush")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm(fd, child, 1, &index, 2, 100);
        usleep(100000);
        n = build_header(buf, 3 /* FLUSH */, 0, 0, child, 2 /* gen */, 0,
                         44100, 2, 1, 1);
        write_all(fd, buf, n);
        index = 0;
        emit_pcm(fd, child, 2, &index, 2, 100);
        usleep(100000);
        n = build_header(buf, 4, 0, 0, child, 2, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        return 0;
    }
    if (!strcmp(mode, "meta")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        usleep(100000);
        meta_item("73736e63", "70766f6c", "-15.0,0.0,-30.0,-144.0");
        meta_item("636f7265", "6d696e6d", "Never Gonna Give You Up");
        meta_item("636f7265", "61736172", "Take On Me");
        /* strict base64 regressions (audit F11): invalid characters and
         * an advertised-length mismatch must never reach metadata state,
         * and the parser must still recover at the next boundary */
        write_meta("<item><type>636f7265</type><code>61736172</code><length>7</length>"
                   "<data encoding=\"base64\">!!!Zm9v!!!</data></item>\n");
        write_meta("<item><type>636f7265</type><code>61736172</code><length>99</length>"
                   "<data encoding=\"base64\">RmlubmF5</data></item>\n");
        write_meta("<type>ssnc</type><code>broken"); /* truncated item */
        usleep(300000);
        emit_pcm(fd, child, 1, &index, 2, 100);
        n = build_header(buf, 4, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        return 0;
    }
    if (!strcmp(mode, "timed") || !strcmp(mode, "timedjump")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        /* ~3 s of scheduled audio, faster than real time */
        for (int round = 0; round < 60; round++) {
            if (emit_pcm(fd, child, 1, &index, 5, 441) < 0) return 0;
            usleep(20000);
        }
        return 0;
    }
    if (!strcmp(mode, "timedflush")) {
        /* timed stream with a mid-stream flush: frame index restarts at 0
         * but the presentation schedule continues (what a real child does);
         * too few frames per side to lock the mapping on its own before
         * the flush, so only correct frame-domain rebasing unlocks it */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        if (emit_pcm(fd, child, 1, &index, 9, 44) < 0) return 0;
        n = build_header(buf, 3 /* FLUSH */, 0, 0, child, 2 /* gen */, 0,
                         44100, 2, 1, 1);
        write_all(fd, buf, n);
        g_pres_base += (int64_t) index * 22675;   /* schedule keeps running */
        index = 0;
        /* 8 blocks = 352 frames < MIN_SPAN: alone never unlocks the
         * mapping -- only correct rebasing onto the pre-flush frames
         * does; then hold the stream open until the adapter stops us */
        if (emit_pcm(fd, child, 2, &index, 8, 44) < 0) return 0;
        for (int i = 0; i < 300; i++) {
            static const char ping[1] = {0};
            if (write(fd, ping, 0) < 0) return 0;   /* pipe dead? */
            sleep(1);
        }
        return 0;
    }
    if (!strcmp(mode, "maxchunk")) {
        /* the patched Shairport chunks play() at
         * ACAP_MAX_PAYLOAD/(channels*2) = 16384 stereo frames; the first
         * record must survive the adapter's guards (review F1) */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        if (emit_pcm(fd, child, 1, &index, 1, 16384) < 0) return 0;
        n = build_header(buf, 4, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        sleep(1);
        return 0;
    }
    if (!strcmp(mode, "coalesce")) {
        /* two PCM records in ONE write: the reader must dispatch the
         * first before compacting its buffer over rec.pcm */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        uint8_t blk[2 * (HDR_LEN + 400)];
        size_t a = build_header(blk, 2, 400, 100, child, 1, 0, 44100, 2, 1, 1);
        for (int i = 0; i < 400; i++) blk[a + i] = (uint8_t) (i * 7 + 11);
        size_t b = build_header(blk + a + 400, 2, 400, 100, child, 1, 100,
                                44100, 2, 1, 1);
        for (int i = 0; i < 400; i++)
            blk[a + 400 + b + i] = (uint8_t) (255 - i * 13);
        write_all(fd, blk, a + 400 + b + 400);
        sleep(2);
        return 0;
    }
    if (!strcmp(mode, "begin_nofmt")) {
        size_t n = build_header(buf, 1 /* BEGIN without FORMAT */, 0, 0,
                                child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        usleep(500000);
        n = build_header(buf, 5, 0, 0, child, 2, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 2, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm(fd, child, 2, &index, 5, 441);
        sleep(2);
        return 0;
    }
    if (!strcmp(mode, "badformat")) {
        /* valid session, then an unsupported FORMAT mid-stream: the old
         * HTTP source must be released, and a following valid FORMAT +
         * BEGIN must open a fresh, verifiable session */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm_pattern(fd, child, 1, &index, 100, 3);
        usleep(200000);
        n = build_header(buf, 5, 0, 0, child, 1, 0, 48000 /* bad */,
                         2, 1, 1);
        write_all(fd, buf, n);
        usleep(300000);
        n = build_header(buf, 5, 0, 0, child, 2, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 2, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        index = 0;
        emit_pcm_pattern(fd, child, 2, &index, 100, 101);
        sleep(3);
        return 0;
    }
    if (!strcmp(mode, "crashonfile")) {
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        for (int round = 0; round < 3000; round++) {
            if (cfile != NULL && access(cfile, F_OK) == 0) _exit(9);
            if (emit_pcm(fd, child, 1, &index, 2, 441) < 0) return 0;
        }
        return 0;
    }
    if (!strcmp(mode, "idlehold")) {
        /* clean session end while the child stays alive: state machine
         * returns to idle, the operator-rename restart path can run */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        emit_pcm(fd, child, 1, &index, 2, 441);
        n = build_header(buf, 4 /* END */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        for (int round = 0; round < 3000; round++) {
            if (cfile != NULL && access(cfile, F_OK) == 0) _exit(9);
            static const char ping[1] = {0};
            if (write(fd, ping, 0) < 0) return 0;
            usleep(50000);
        }
        return 0;
    }
    if (!strcmp(mode, "stream")) {   /* endless stream for removal tests */
        size_t n = build_header(buf, 5, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        n = build_header(buf, 1, 0, 0, child, 1, 0, 44100, 2, 1, 1);
        write_all(fd, buf, n);
        for (int round = 0; round < 500; round++) {
            if (emit_pcm(fd, child, 1, &index, 5, 441) < 0) return 0;
        }
        return 0;
    }

    /* basic */
    size_t n = build_header(buf, 5 /* FORMAT */, 0, 0, child, 1, 0,
                            44100, 2, 1, 1);
    write_all(fd, buf, n);
    n = build_header(buf, 1 /* BEGIN */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
    write_all(fd, buf, n);
    emit_pcm(fd, child, 1, &index, 10, 441);
    n = build_header(buf, 4 /* END */, 0, 0, child, 1, 0, 44100, 2, 1, 1);
    write_all(fd, buf, n);
    return 0;
}
