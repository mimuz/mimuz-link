/*
 * Programmed by Claude Code
 *
 * seqmidi: creates MIDI ports with the ALSA sequencer (kernel interface). See seqmidi.h for the description
 */
#define _GNU_SOURCE
#include "seqmidi.h"

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>
#include <sound/asequencer.h>

#ifndef SNDRV_SEQ_EXT_MASK
#define SNDRV_SEQ_EXT_MASK 0xc0000000u  /* the top 2 bits of ext.len are flags (kernel-internal definition) */
#endif

int seqmidi_open_client(seqmidi_t *s, const char *client_name)
{
    memset(s, 0, sizeof(*s));
    s->port = -1;
    s->fd = open("/dev/snd/seq", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (s->fd < 0) return -errno;
    int id = -1;
    if (ioctl(s->fd, SNDRV_SEQ_IOCTL_CLIENT_ID, &id) < 0) goto fail;
    s->client = id;
    struct snd_seq_client_info ci;
    memset(&ci, 0, sizeof(ci));
    ci.client = id;
    if (ioctl(s->fd, SNDRV_SEQ_IOCTL_GET_CLIENT_INFO, &ci) < 0) goto fail;
    snprintf(ci.name, sizeof(ci.name), "%s", client_name);
    if (ioctl(s->fd, SNDRV_SEQ_IOCTL_SET_CLIENT_INFO, &ci) < 0) goto fail;
    return 0;
fail:;
    int e = -errno;
    close(s->fd);
    s->fd = -1;
    return e;
}

static void port_info(seqmidi_t *s, struct snd_seq_port_info *pi, int port, const char *name)
{
    memset(pi, 0, sizeof(*pi));
    pi->addr.client = (unsigned char)s->client;
    pi->addr.port = (unsigned char)(port < 0 ? 0 : port);
    snprintf(pi->name, sizeof(pi->name), "%s", name);
    pi->capability = SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_SUBS_READ | SNDRV_SEQ_PORT_CAP_WRITE | SNDRV_SEQ_PORT_CAP_SUBS_WRITE;
    pi->type = SNDRV_SEQ_PORT_TYPE_MIDI_GENERIC | SNDRV_SEQ_PORT_TYPE_HARDWARE | SNDRV_SEQ_PORT_TYPE_PORT;
    pi->midi_channels = 16;
}

int seqmidi_add_port(seqmidi_t *s, const char *port_name)
{
    struct snd_seq_port_info pi;
    port_info(s, &pi, -1, port_name);
    if (ioctl(s->fd, SNDRV_SEQ_IOCTL_CREATE_PORT, &pi) < 0) return -errno;
    if (s->port < 0) s->port = pi.addr.port;
    return pi.addr.port;
}

int seqmidi_rename_port(seqmidi_t *s, int port, const char *port_name)
{
    struct snd_seq_port_info pi;
    port_info(s, &pi, port, port_name);
    pi.flags = 0;
    return ioctl(s->fd, SNDRV_SEQ_IOCTL_SET_PORT_INFO, &pi) < 0 ? -errno : 0;
}

int seqmidi_open(seqmidi_t *s, const char *client_name, const char *port_name)
{
    int e = seqmidi_open_client(s, client_name);
    if (e) return e;
    e = seqmidi_add_port(s, port_name);
    if (e < 0) {
        seqmidi_close(s);
        return e;
    }
    return 0;
}

void seqmidi_close(seqmidi_t *s)
{
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
}

void seqmidi_set_sysex(seqmidi_t *s, void (*cb)(int port, const uint8_t *d, size_t n, void *user), void *user)
{
    s->sysex_cb = cb;
    s->sysex_user = user;
}

/* Adds a piece of SysEx read on a port; hands a whole message to the callback */
static void sysex_feed(seqmidi_t *s, int port, const uint8_t *d, size_t n)
{
    if (!s->sysex_cb || port < 0 || port >= SEQMIDI_SYSEX_PORTS) { s->rx_ignored++; return; }
    seqmidi_sx_t *x = &s->sx[port];
    for (size_t i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (c == 0xF0) { x->on = 1; x->over = 0; x->len = 0; }
        if (!x->on) continue;
        if (x->len < SEQMIDI_SYSEX_MAX) x->d[x->len++] = c;
        else x->over = 1;
        if (c == 0xF7) {
            x->on = 0;
            if (!x->over) {
                s->rx_sysex++;
                s->sysex_cb(port, x->d, x->len, s->sysex_user);
            }
        }
    }
}

int seqmidi_write_sysex(seqmidi_t *s, int port, const uint8_t *d, size_t n)
{
    unsigned char buf[sizeof(struct snd_seq_event) + SEQMIDI_SYSEX_MAX] __attribute__((aligned(8)));
    if (n > SEQMIDI_SYSEX_MAX) return -EINVAL;
    struct snd_seq_event e;
    memset(&e, 0, sizeof(e));
    e.type = SNDRV_SEQ_EVENT_SYSEX;
    e.flags = SNDRV_SEQ_EVENT_LENGTH_VARIABLE;
    e.queue = SNDRV_SEQ_QUEUE_DIRECT;
    e.source.client = (unsigned char)s->client;
    e.source.port = (unsigned char)port;
    e.dest.client = SNDRV_SEQ_ADDRESS_SUBSCRIBERS;
    e.dest.port = SNDRV_SEQ_ADDRESS_UNKNOWN;
    e.data.ext.len = (unsigned int)n;  /* the data follows the event in the same write */
    memcpy(buf, &e, sizeof(e));
    memcpy(buf + sizeof(e), d, n);
    ssize_t w = write(s->fd, buf, sizeof(e) + n);
    if (w != (ssize_t)(sizeof(e) + n)) {
        s->tx_err++;
        return w < 0 ? -errno : -EIO;
    }
    s->tx_events++;
    return 0;
}

static uint8_t u7(int v)
{
    return (uint8_t)(v & 0x7F);
}

/* Turns an event into MIDI messages (up to 4). Returns the number of messages */
static int ev_to_midi(const struct snd_seq_event *e, uint8_t out[4][3])
{
    memset(out, 0, 4 * 3);
    uint8_t ch = e->data.note.channel & 0x0F;
    switch (e->type) {
    case SNDRV_SEQ_EVENT_NOTEON:
        out[0][0] = 0x90 | ch; out[0][1] = u7(e->data.note.note); out[0][2] = u7(e->data.note.velocity); return 1;
    case SNDRV_SEQ_EVENT_NOTEOFF:
        out[0][0] = 0x80 | ch; out[0][1] = u7(e->data.note.note); out[0][2] = u7(e->data.note.velocity); return 1;
    case SNDRV_SEQ_EVENT_KEYPRESS:
        out[0][0] = 0xA0 | ch; out[0][1] = u7(e->data.note.note); out[0][2] = u7(e->data.note.velocity); return 1;
    default: break;
    }
    ch = e->data.control.channel & 0x0F;
    int v = e->data.control.value;
    unsigned prm = e->data.control.param;
    switch (e->type) {
    case SNDRV_SEQ_EVENT_CONTROLLER:
        out[0][0] = 0xB0 | ch; out[0][1] = u7((int)prm); out[0][2] = u7(v); return 1;
    case SNDRV_SEQ_EVENT_PGMCHANGE: out[0][0] = 0xC0 | ch; out[0][1] = u7(v); return 1;
    case SNDRV_SEQ_EVENT_CHANPRESS: out[0][0] = 0xD0 | ch; out[0][1] = u7(v); return 1;
    case SNDRV_SEQ_EVENT_PITCHBEND: {
        int b = v + 8192;
        if (b < 0) b = 0;
        if (b > 16383) b = 16383;
        out[0][0] = 0xE0 | ch; out[0][1] = u7(b); out[0][2] = u7(b >> 7);
        return 1;
    }
    case SNDRV_SEQ_EVENT_CONTROL14:  /* 14-bit CC: split into two CCs, MSB and LSB */
        if (prm < 32) {
            out[0][0] = out[1][0] = 0xB0 | ch;
            out[0][1] = u7((int)prm); out[0][2] = u7(v >> 7);
            out[1][1] = u7((int)prm + 32); out[1][2] = u7(v);
            return 2;
        }
        out[0][0] = 0xB0 | ch; out[0][1] = u7((int)prm); out[0][2] = u7(v);
        return 1;
    case SNDRV_SEQ_EVENT_NONREGPARAM:
    case SNDRV_SEQ_EVENT_REGPARAM: {  /* NRPN/RPN: two CCs for the number and two CCs for the value (Data Entry) */
        bool nr = e->type == SNDRV_SEQ_EVENT_NONREGPARAM;
        for (int i = 0; i < 4; i++) out[i][0] = 0xB0 | ch;
        out[0][1] = nr ? 99 : 101; out[0][2] = u7((int)(prm >> 7));
        out[1][1] = nr ? 98 : 100; out[1][2] = u7((int)prm);
        out[2][1] = 6; out[2][2] = u7(v >> 7);
        out[3][1] = 38; out[3][2] = u7(v);
        return 4;
    }
    case SNDRV_SEQ_EVENT_SONGPOS: out[0][0] = 0xF2; out[0][1] = u7(v); out[0][2] = u7(v >> 7); return 1;
    case SNDRV_SEQ_EVENT_SONGSEL: out[0][0] = 0xF3; out[0][1] = u7(v); return 1;
    case SNDRV_SEQ_EVENT_QFRAME: out[0][0] = 0xF1; out[0][1] = u7(v); return 1;
    case SNDRV_SEQ_EVENT_START: out[0][0] = 0xFA; return 1;
    case SNDRV_SEQ_EVENT_CONTINUE: out[0][0] = 0xFB; return 1;
    case SNDRV_SEQ_EVENT_STOP: out[0][0] = 0xFC; return 1;
    case SNDRV_SEQ_EVENT_CLOCK: out[0][0] = 0xF8; return 1;
    case SNDRV_SEQ_EVENT_TUNE_REQUEST: out[0][0] = 0xF6; return 1;
    case SNDRV_SEQ_EVENT_RESET: out[0][0] = 0xFF; return 1;
    case SNDRV_SEQ_EVENT_SENSING: out[0][0] = 0xFE; return 1;
    default: return 0;
    }
}

typedef struct { void (*cb)(const uint8_t m[3], void *user); void *user; } one_t;
static void one_cb(int port, const uint8_t m[3], void *user)
{
    (void)port;
    one_t *o = user;
    o->cb(m, o->user);
}

int seqmidi_read(seqmidi_t *s, void (*cb)(const uint8_t m[3], void *user), void *user)
{
    one_t o = {cb, user};
    return seqmidi_read_ports(s, one_cb, &o);
}

int seqmidi_read_ports(seqmidi_t *s, void (*cb)(int port, const uint8_t m[3], void *user), void *user)
{
    unsigned char buf[4096] __attribute__((aligned(8)));
    int msgs = 0;
    for (;;) {
        ssize_t n = read(s->fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) return msgs;
            return msgs ? msgs : -errno;
        }
        size_t off = 0;
        while (off + sizeof(struct snd_seq_event) <= (size_t)n) {
            struct snd_seq_event e;
            memcpy(&e, buf + off, sizeof(e));
            off += sizeof(e);
            if ((e.flags & SNDRV_SEQ_EVENT_LENGTH_MASK) == SNDRV_SEQ_EVENT_LENGTH_VARIABLE) {
                size_t xl = e.data.ext.len & ~SNDRV_SEQ_EXT_MASK;  /* the payload of SysEx etc. follows the event */
                if (e.type == SNDRV_SEQ_EVENT_SYSEX && off + xl <= (size_t)n) {
                    s->rx_events++;
                    sysex_feed(s, e.dest.port, buf + off, xl);
                    off += xl;
                    continue;
                }
                off += xl;
            }
            s->rx_events++;
            uint8_t m[4][3];
            int k = ev_to_midi(&e, m);
            if (!k) s->rx_ignored++;
            for (int i = 0; i < k; i++) cb(e.dest.port, m[i], user);
            msgs += k;
        }
    }
}

int seqmidi_write(seqmidi_t *s, const uint8_t m[3])
{
    return seqmidi_write_port(s, s->port, m);
}

int seqmidi_write_port(seqmidi_t *s, int port, const uint8_t m[3])
{
    struct snd_seq_event e;
    memset(&e, 0, sizeof(e));
    e.queue = SNDRV_SEQ_QUEUE_DIRECT;
    e.source.client = (unsigned char)s->client;
    e.source.port = (unsigned char)port;
    e.dest.client = SNDRV_SEQ_ADDRESS_SUBSCRIBERS;
    e.dest.port = SNDRV_SEQ_ADDRESS_UNKNOWN;
    uint8_t st = m[0], ch = st & 0x0F;
    switch (st & 0xF0) {
    case 0x80: case 0x90: case 0xA0:
        e.type = (st & 0xF0) == 0x80 ? SNDRV_SEQ_EVENT_NOTEOFF : (st & 0xF0) == 0x90 ? SNDRV_SEQ_EVENT_NOTEON : SNDRV_SEQ_EVENT_KEYPRESS;
        e.data.note.channel = ch; e.data.note.note = m[1]; e.data.note.velocity = m[2];
        break;
    case 0xB0: e.type = SNDRV_SEQ_EVENT_CONTROLLER; e.data.control.channel = ch; e.data.control.param = m[1]; e.data.control.value = m[2]; break;
    case 0xC0: e.type = SNDRV_SEQ_EVENT_PGMCHANGE; e.data.control.channel = ch; e.data.control.value = m[1]; break;
    case 0xD0: e.type = SNDRV_SEQ_EVENT_CHANPRESS; e.data.control.channel = ch; e.data.control.value = m[1]; break;
    case 0xE0: e.type = SNDRV_SEQ_EVENT_PITCHBEND; e.data.control.channel = ch; e.data.control.value = ((m[2] << 7) | m[1]) - 8192; break;
    default:
        switch (st) {
        case 0xF1: e.type = SNDRV_SEQ_EVENT_QFRAME; e.data.control.value = m[1]; break;
        case 0xF2: e.type = SNDRV_SEQ_EVENT_SONGPOS; e.data.control.value = (m[2] << 7) | m[1]; break;
        case 0xF3: e.type = SNDRV_SEQ_EVENT_SONGSEL; e.data.control.value = m[1]; break;
        case 0xF6: e.type = SNDRV_SEQ_EVENT_TUNE_REQUEST; break;
        case 0xF8: e.type = SNDRV_SEQ_EVENT_CLOCK; break;
        case 0xFA: e.type = SNDRV_SEQ_EVENT_START; break;
        case 0xFB: e.type = SNDRV_SEQ_EVENT_CONTINUE; break;
        case 0xFC: e.type = SNDRV_SEQ_EVENT_STOP; break;
        case 0xFE: e.type = SNDRV_SEQ_EVENT_SENSING; break;
        case 0xFF: e.type = SNDRV_SEQ_EVENT_RESET; break;
        default: return -EINVAL;
        }
    }
    if (write(s->fd, &e, sizeof(e)) != (ssize_t)sizeof(e)) {
        s->tx_err++;
        return -errno;
    }
    s->tx_events++;
    return 0;
}
