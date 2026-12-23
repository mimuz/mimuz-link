/*
 * Programmed by Claude Code
 *
 * test_seqmidi: round-trip test of seqmidi (no radio). Creates 2 ports, connects them, sends every kind of message
 * that is carried, and checks that the same messages arrive. Run by a user who can open /dev/snd/seq (audio group):
 * ./build/test-seqmidi
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sound/asound.h>
#include <sound/asequencer.h>

#include "seqmidi.h"

static uint8_t got[64][3];
static int ngot;

static void cb(const uint8_t m[3], void *u)
{
    (void)u;
    if (ngot < 64) memcpy(got[ngot++], m, 3);
}

int main(void)
{
    seqmidi_t a, b;
    if (seqmidi_open(&a, "seqmidi-test-a", "a") || seqmidi_open(&b, "seqmidi-test-b", "b")) { perror("open"); return 1; }
    struct snd_seq_port_subscribe sub;
    memset(&sub, 0, sizeof(sub));
    sub.sender.client = (unsigned char)a.client;
    sub.sender.port = (unsigned char)a.port;
    sub.dest.client = (unsigned char)b.client;
    sub.dest.port = (unsigned char)b.port;
    if (ioctl(a.fd, SNDRV_SEQ_IOCTL_SUBSCRIBE_PORT, &sub) < 0) { perror("subscribe"); return 1; }
    static const uint8_t msgs[][3] = {
        {0x90, 60, 100}, {0x81, 61, 64}, {0xA2, 62, 30}, {0xB3, 7, 127}, {0xC4, 5, 0}, {0xD5, 99, 0},
        {0xE6, 0x00, 0x40}, {0xE7, 0x7F, 0x7F}, {0xE8, 0x00, 0x00}, {0xF1, 0x23, 0}, {0xF2, 0x10, 0x20}, {0xF3, 9, 0},
        {0xF6, 0, 0}, {0xF8, 0, 0}, {0xFA, 0, 0}, {0xFB, 0, 0}, {0xFC, 0, 0}, {0xFE, 0, 0}, {0xFF, 0, 0}, {0x9F, 127, 0},
    };
    int n = (int)(sizeof(msgs) / sizeof(msgs[0]));
    for (int i = 0; i < n; i++)
        if (seqmidi_write(&a, msgs[i])) { fprintf(stderr, "write %d failed\n", i); return 1; }
    struct pollfd pf = {.fd = b.fd, .events = POLLIN};
    for (int t = 0; t < 50 && ngot < n; t++) {
        poll(&pf, 1, 20);
        seqmidi_read(&b, cb, NULL);
    }
    int bad = 0;
    for (int i = 0; i < n; i++) {
        bool ok = i < ngot && memcmp(got[i], msgs[i], 3) == 0;
        if (!ok) {
            bad++;
            printf("NG %2d: sent %02X %02X %02X, got %02X %02X %02X\n", i, msgs[i][0], msgs[i][1], msgs[i][2], i < ngot ? got[i][0] : 0,
                   i < ngot ? got[i][1] : 0, i < ngot ? got[i][2] : 0);
        }
    }
    printf("sent %d, received %d, mismatches %d (client %d:%d -> %d:%d)\n", n, ngot, bad, a.client, a.port, b.client, b.port);
    seqmidi_close(&a);
    seqmidi_close(&b);
    return bad || ngot != n;
}
