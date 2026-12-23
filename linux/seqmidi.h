/*
 * Programmed by Claude Code
 *
 * seqmidi: creates MIDI ports (one or more) on the ALSA sequencer and reads and writes MIDI messages (up to 3 bytes).
 * It uses the kernel interface (/dev/snd/seq and <sound/asequencer.h>) directly instead of libasound
 * (no development package needs to be installed; this part of the kernel ABI has not changed for a long time).
 *
 * The created ports can be connected with aconnect or from a DAW, like any other MIDI device.
 * SysEx: messages read are handed whole (F0 ... F7, assembled from the pieces ALSA may deliver them in) to the callback
 * set with seqmidi_set_sysex, if any, and counted and dropped otherwise; seqmidi_write_sysex sends one. mimuz-link uses
 * SysEx only between the computer and the bridge (inquiries and config commands); it carries none over the radio.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SEQMIDI_SYSEX_MAX 512   /* longest SysEx message handed to the callback (longer ones are dropped) */
#define SEQMIDI_SYSEX_PORTS 16  /* ports whose SysEx is assembled (port numbers 0-15) */

typedef struct {
    uint8_t d[SEQMIDI_SYSEX_MAX];
    size_t len;
    int on, over;
} seqmidi_sx_t;

typedef struct {
    int fd;
    int client;            /* ALSA client number */
    int port;              /* number of the first port created (used by seqmidi_read / seqmidi_write; -1 if none yet) */
    uint32_t rx_events;    /* events read */
    uint32_t rx_ignored;   /* events that do not become a MIDI message (SysEx, etc.) */
    uint32_t tx_events;    /* events written */
    uint32_t tx_err;       /* number that could not be written (the queue was full) */
    uint32_t rx_sysex;     /* SysEx messages handed to the callback */
    void (*sysex_cb)(int port, const uint8_t *d, size_t n, void *user);
    void *sysex_user;
    seqmidi_sx_t sx[SEQMIDI_SYSEX_PORTS];
} seqmidi_t;

/* Creates a client and a port. 0 = success, negative = -errno */
int seqmidi_open(seqmidi_t *s, const char *client_name, const char *port_name);
/* For multiple ports: creates only the client; add ports with seqmidi_add_port */
int seqmidi_open_client(seqmidi_t *s, const char *client_name);
/* Adds a port. Returns the port number (negative = -errno) */
int seqmidi_add_port(seqmidi_t *s, const char *port_name);
/* Renames a port (DAWs and others see the new name after reconnecting). 0 = success */
int seqmidi_rename_port(seqmidi_t *s, int port, const char *port_name);
void seqmidi_close(seqmidi_t *s);
/* Reads all readable events and calls cb for each MIDI message (m is 3 bytes; unused bytes are 0).
 * Returns the number of messages read (0 if none, negative on failure) */
int seqmidi_read(seqmidi_t *s, void (*cb)(const uint8_t m[3], void *user), void *user);
/* Same, but also passes the port (port number) the message arrived on */
int seqmidi_read_ports(seqmidi_t *s, void (*cb)(int port, const uint8_t m[3], void *user), void *user);
/* Sends one MIDI message to the connected peers (subscribers). 0 = success */
int seqmidi_write(seqmidi_t *s, const uint8_t m[3]);
/* Sends from the given port */
int seqmidi_write_port(seqmidi_t *s, int port, const uint8_t m[3]);
/* SysEx read on a port (F0 ... F7, whole) goes to cb from seqmidi_read / seqmidi_read_ports */
void seqmidi_set_sysex(seqmidi_t *s, void (*cb)(int port, const uint8_t *d, size_t n, void *user), void *user);
/* Sends one SysEx message (F0 ... F7) from the given port to its subscribers. Never waits: when the queue is full, it is
 * not sent (-EAGAIN). 0 = success */
int seqmidi_write_sysex(seqmidi_t *s, int port, const uint8_t *d, size_t n);
