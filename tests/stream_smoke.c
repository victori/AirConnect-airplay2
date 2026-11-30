/*
 *  Manual smoke helper: opens a stream source, feeds a 1 kHz sine for a
 *  fixed duration, prints the URL. Used with curl + a decoder check.
 *
 *  See LICENSE
 */

#include <math.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "stream_source.h"

int main(int argc, char **argv) {
    const char *codec = argc > 1 ? argv[1] : "wav";
    int seconds = argc > 2 ? atoi(argv[2]) : 3;

    struct in_addr host;
    inet_pton(AF_INET, "127.0.0.1", &host);
    stream_source_t *src = stream_source_open(host, codec, 0, 0, 0, 1,
                                              NULL, NULL);
    if (src == NULL) {
        fprintf(stderr, "open failed\n");
        return 1;
    }
    printf("%s\n", stream_source_url(src));
    fflush(stdout);

    static int16_t pcm[4410 * 2];
    for (int s = 0; s < seconds * 10; s++) {
        for (size_t i = 0; i < 4410; i++) {
            int16_t v = (int16_t) (12000.0 *
                sin(2.0 * M_PI * 1000.0 * (s * 4410 + i) / 44100.0));
            pcm[2 * i] = v;
            pcm[2 * i + 1] = v;
        }
        if (!stream_source_write(src, pcm, 4410, 1)) break;
        usleep(100000); /* feed at ~real time so a GET can attach */
    }
    stream_source_close(src);
    return 0;
}
