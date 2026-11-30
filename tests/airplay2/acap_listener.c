/*
 * ACAP listener: accepts one receiver-IPC connection and prints every
 * record it parses. Used by acap_child_smoke.sh and by the hardware
 * playback probe to inspect a real patched Shairport Sync child.
 *
 * See LICENSE
 */

#include <arpa/inet.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define HDR 80

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static const char *kind_name(uint16_t kind) {
    switch (kind) {
    case 1: return "BEGIN";
    case 2: return "PCM";
    case 3: return "FLUSH";
    case 4: return "END";
    case 5: return "FORMAT";
    case 6: return "PAUSE";
    case 7: return "RESUME";
    default: return "?";
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: acap_listener SOCKET\n");
        return 2;
    }
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, argv[1], sizeof(a.sun_path) - 1);
    unlink(argv[1]);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) || listen(ls, 1)) {
        perror("bind/listen");
        return 1;
    }
    printf("LISTENING\n");
    fflush(stdout);
    int fd = accept(ls, NULL, NULL);
    if (fd < 0) {
        perror("accept");
        return 1;
    }
    printf("CONNECTED\n");
    fflush(stdout);

    uint8_t buf[HDR + 65536];
    size_t len = 0;
    for (;;) {
        ssize_t n = read(fd, buf + len, sizeof(buf) - len);
        if (n <= 0) break;
        len += (size_t)n;
        size_t off = 0;
        while (len - off >= HDR &&
               memcmp(buf + off, "ACAP", 4) == 0) {
            uint16_t ver = rd16(buf + off + 4);
            uint16_t kind = rd16(buf + off + 6);
            uint32_t payload = rd32(buf + off + 8);
            if (len - off < HDR + payload) break;
            uint64_t child = rd64(buf + off + 16);
            uint64_t gen = rd64(buf + off + 24);
            int64_t index = (int64_t)rd64(buf + off + 32);
            uint32_t rate = rd32(buf + off + 56);
            uint16_t ch = rd16(buf + off + 60);
            uint16_t fmt = rd16(buf + off + 62);
            printf("RECORD %s ver=%u child=%" PRIx64 " gen=%" PRIu64
                   " frames=%u index=%" PRId64
                   " rate=%u ch=%u fmt=%u payload=%u\n",
                   kind_name(kind), ver, child, gen,
                   rd32(buf + off + 12), index, rate, ch, fmt, payload);
            fflush(stdout);
            off += HDR + payload;
        }
        if (off) {
            memmove(buf, buf + off, len - off);
            len -= off;
        }
        if (len >= 4 && memcmp(buf, "ACAP", 4) != 0) {
            printf("FRAMING-FAILURE\n");
            fflush(stdout);
            break;
        }
    }
    printf("CLOSED\n");
    fflush(stdout);
    close(fd);
    close(ls);
    unlink(argv[1]);
    return 0;
}
