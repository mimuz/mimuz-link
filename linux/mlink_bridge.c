/*
 * Programmed by Claude Code
 *
 * mlink-bridge: a mimuz-link bridge on Linux (experimental implementation). On the ta-link Linux HAL (port/linux of
 * ta-link), it accepts mimuz-link clients (ESP32-C6 or mlink-port) and exposes 8 ports on the ALSA sequencer
 * (as the ESP32 bridge exposes 8 USB MIDI ports).
 * The rules follow the ESP32 bridge (mimuz_link_bridge.h). The packet definitions are shared via mimuz_link_wire.h.
 *
 *   sudo ./mlink-bridge <if> [options]
 *     --ch N           Radio channel (default: the saved one, otherwise 13). It does not survey channels to pick one
 *     --state FILE     State file (default /var/lib/mimuz-link/bridge-<if>.conf): the channel and the registered clients
 *     --ctl PATH       FIFO that receives commands (default: bridge-<if>.ctl in the same directory as the state file)
 *     --no-pair        Do not accept pairing (registration) requests
 *     --rate N         PHY rate index (0 = 1M, 1 = 6M, 2 = 24M; default 1; the same rate is used for every peer)
 *     --tack US        ta-link T_ack (default 2000, fixed)
 *     --tack-adaptive  Adjust T_ack per peer automatically. With USB dongles the time until an ACK arrives varies a lot;
 *                      the automatic adjustment shrank T_ack to about 1.4 ms, and resends caused by late ACKs and
 *                      undelivered sends increased (2026-12-22, MT7612U <-> ESP32-C6, results in the README), so the
 *                      default is fixed
 *     --setup          Put the IF into monitor mode (or the method in the dongle table) and remove it from NetworkManager
 *     --rt PRIO        Run the receive thread with SCHED_FIFO
 *     --hw-retries N   Dongle retries for frames sent to a peer (default -1 = do not request an ACK; 0 = leave it to the
 *                      driver; 1-15 = up to that many). ta-link resends by itself, so dongle retries are not needed.
 *                      With MT7612U, retries to a hard-to-reach peer piled up 222 frames in the driver queue, and the
 *                      round trip exceeded 1 second and broke down. -1 fixed it (2026-12-23).
 *                      1-15 (radiotap DATA_RETRIES) had no effect with mt76
 *     -v               Log connections, labels, and statistics every 10 seconds
 *
 *   Commands (echo "ports" > FIFO; the results appear in the log on standard output):
 *     ports, registry, unregister <MAC|all>, switch_channel <1-13>, label_request [<port>|all], stats
 *
 * Same as the ESP32 bridge:
 *   - Registration: accept PAIR_REQ only when the RSSI is ENM_PAIR_RSSI_MIN or more. Reply with PAIR_ACK carrying the
 *     channel
 *   - Connection: give a registered client's CONNECT the lowest free port (the same client gets the same port).
 *     An unregistered client gets REJECT (unregistered); when all ports are taken, REJECT (full). If anything arrives from
 *     a registered client without a port, a port is assigned on the spot (after a bridge restart, clients come back
 *     without searching again)
 *   - Send: one packet at a time per client (queued). Messages that pile up are packed into one packet (up to 64).
 *     Only the Note Offs of an undelivered packet are resent with PKT_MIDI_RETRY (give up after 1 second).
 *     Note Ons that waited 80 ms or more are dropped.
 *     MIDI to a client that failed 3 times in a row is dropped, and now and then a single probe is sent (the interval
 *     doubles from 250 ms up to 1 second)
 *   - Receive: drop duplicates of the same packet. Accept a RETRY only if it is newer than the last number received
 *   - Routing by receive channel: MIDI goes to the other clients that listen on its channel (CONNECT and SUBSCRIBE)
 *   - Label: if no label arrives within 2 seconds of connecting, ask with LABEL_REQ (up to 5 times). Shown in the ALSA
 *     port name
 *   - Idle sleep (PKT_POWER): approve it, and do not send to that client while it sleeps
 *   - Free a port when nothing arrives for 16 seconds
 *   - Channel change: send CH_SWITCH twice to the connected clients, then move
 *
 * Not done yet: surveying channels to pick one, relaying config commands (port <n> ...), queries over SysEx,
 * per-client PHY rate (the Linux HAL sends at one rate)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mimuz_link_wire.h"
#include "seqmidi.h"
#include "ta_link.h"
#include "ta_link_linux.h"

#define NET_ID 0x4D4C   /* mimuz-link's network ID on ta-link (MLTL_NET_ID in mimuz_link_tl.h) */
#define RETRIES 3       /* ta-link resend count (MLTL_RETRIES in mimuz_link_tl.h) */
#define NUM_PORTS 8
#define REG_MAX 64
#define PTX_LEN 64
#define TX_FAIL_STREAK_MAX 3
#define TX_PROBE_FIRST_MS 250
#define TX_PROBE_MAX_MS 1000
#define TX_RESULT_TIMEOUT_MS 100
#define LABEL_REQ_GAP_MS 2000
#define LABEL_REQ_MAX 5
#define TAG_MIDI 0x80000000u
#define PKT_BUF (ENM_HDR_LEN + (5 * ENM_RETRY_MAX > 3 * ENM_BATCH_MAX ? 5 * ENM_RETRY_MAX : 3 * ENM_BATCH_MAX))

/* ---- Settings ---- */
static struct {
    char ifname[32];
    char state_path[256];
    char ctl_path[300];
    bool no_pair;
    uint8_t rate;
    bool verbose, tack_adaptive;
} C = {.rate = ENM_RATE_DEFAULT};

static uint8_t channel;
static seqmidi_t SEQ;
static int alsa_port[NUM_PORTS];
static int wake_fd = -1, ctl_fd = -1;
static volatile sig_atomic_t stop_;
static pthread_mutex_t M;   /* Recursive. Do not call ta-link functions (tl_send, tl_peer_*, tl_now, etc.) while holding M:
                             * ta-link calls on_result while holding its own lock, and on_result takes M, so the lock order
                             * is reversed and they deadlock */

/* ---- Registration (saved in the state file) ---- */
typedef struct {
    uint8_t mac[6];
    char label[ENM_LABEL_MAX + 1];
    char name[ENM_DEVNAME_MAX + 1];
    char model[ENM_MODEL_MAX + 1];
} reg_t;
static reg_t reg[REG_MAX];
static int reg_n, reg_next;
static bool reg_dirty;

/* ---- Ports ---- */
typedef struct { uint8_t m[3]; uint8_t mac[6]; uint64_t t_enq; } txe_t;
typedef struct {
    bool active;
    uint8_t mac[6];
    uint64_t last_rx_ms, last_act_ms;
    uint32_t sleep_ms;
    uint8_t rate;
    uint16_t tx_seq;
    uint8_t fail_streak;
    uint64_t probe_ms;
    uint16_t probe_gap;
    int8_t rssi;
    uint32_t tx_fail_cnt;
    uint16_t rx_mask;
    uint8_t sub_flags;
    char label[ENM_LABEL_MAX + 1];
    char dev_name[ENM_DEVNAME_MAX + 1];
    char model[ENM_MODEL_MAX + 1];
    bool label_known, name_dirty;
    uint64_t label_req_ms;
    uint8_t label_req_n;
    uint16_t rx_last_seq, rx_pkt_seq;
    bool rx_have_seq;
    uint32_t rx_pkt_tus;
    uint8_t rx_pkt_cnt;
    /* Send */
    txe_t ring[PTX_LEN];
    unsigned head, tail;
    bool inflight, have_pkt, is_retry;
    int result;              /* 0 = pending, 1 = delivered, 2 = not delivered */
    uint64_t sent_ms;
    uint8_t pkt[PKT_BUF];
    size_t len;
    uint8_t n, pmac[6];
    uint16_t seq0;
    struct { uint16_t seq; uint8_t m[3]; } rq[ENM_RETRY_MAX];
    uint8_t rq_n, rq_mac[6];
    uint64_t rq_since, rq_hold_until;
} port_t;
static port_t ports[NUM_PORTS];
/* Peers to remove from ta-link (stored here so that tl_peer_del is called after releasing M) */
static uint8_t del_mac[NUM_PORTS * 2][6];
static int del_n;

/* Statistics */
static struct {
    uint32_t midi_in, midi_out, routed, route_drop, txq_drop, tx_asleep, tx_skipped, tx_pkts, tx_fail, tx_timeout, tx_full;
    uint32_t noteon_expired, off_retried, off_recovered, off_giveup, rx_dup, retry_acc, retry_dup, rejects, pairs, connects;
} ST;

/* Application time. Do not use tl_now(), which takes the ta-link lock: calling tl_now() while holding our own lock
 * (M) deadlocks with the receive thread, which waits for M in on_result while holding the ta-link lock (seen on real
 * hardware on 2026-12-23) */
static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static uint64_t now_ms(void) { return now_us() / 1000; }

static void logf_(const char *fmt, ...)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char b[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    printf("%02d:%02d:%02d.%03ld %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000, b);
    fflush(stdout);
}
#define MACF "%02x:%02x:%02x:%02x:%02x:%02x"
#define MACA(m) (m)[0], (m)[1], (m)[2], (m)[3], (m)[4], (m)[5]

static void wake(void)
{
    uint64_t one = 1;
    if (write(wake_fd, &one, sizeof(one)) < 0) { /* even if the counter is full, the reason to wake up is still there */ }
}

static bool parse_mac(const char *s, uint8_t mac[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)v[i];
    return true;
}

/* ---- State file: ch=N, and reg=MAC<TAB>label<TAB>device name<TAB>model ---- */
static void field(char *dst, size_t n, const char *src)
{
    snprintf(dst, n, "%s", src ? src : "");
    char *nl = strpbrk(dst, "\r\n");
    if (nl) *nl = 0;
}

static void state_load(void)
{
    FILE *f = fopen(C.state_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned ch;
        if (sscanf(line, "ch=%u", &ch) == 1 && ch >= 1 && ch <= 13) {
            if (!channel) channel = (uint8_t)ch;
        } else if (!strncmp(line, "reg=", 4) && reg_n < REG_MAX) {
            char *p = line + 4;
            char *mac = strsep(&p, "\t"), *lb = strsep(&p, "\t"), *nm = strsep(&p, "\t"), *md = strsep(&p, "\t");
            reg_t *r = &reg[reg_n];
            memset(r, 0, sizeof(*r));
            if (!mac || !parse_mac(mac, r->mac)) continue;
            field(r->label, sizeof(r->label), lb);
            field(r->name, sizeof(r->name), nm);
            field(r->model, sizeof(r->model), md);
            reg_n++;
        }
    }
    fclose(f);
    reg_next = reg_n % REG_MAX;
}

static void state_save(void)
{
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", C.state_path);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
        *sl = 0;
        mkdir(dir, 0755);
    }
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", C.state_path);
    FILE *f = fopen(tmp, "w");
    if (!f) { logf_("cannot save the state: %s (%s)", tmp, strerror(errno)); return; }
    pthread_mutex_lock(&M);
    fprintf(f, "ch=%u\n", channel);
    fprintf(f, "radio=%s\n", enm_radio_name(ENM_RADIO_TALINK));  /* the radio the registrations were made on */
    for (int i = 0; i < reg_n; i++)
        fprintf(f, "reg=" MACF "\t%s\t%s\t%s\n", MACA(reg[i].mac), reg[i].label, reg[i].name, reg[i].model);
    reg_dirty = false;
    pthread_mutex_unlock(&M);
    fclose(f);
    rename(tmp, C.state_path);
}

static int reg_find(const uint8_t *mac)
{
    for (int i = 0; i < reg_n; i++)
        if (!memcmp(reg[i].mac, mac, 6)) return i;
    return -1;
}

static void reg_add(const uint8_t *mac)
{
    if (reg_find(mac) >= 0) return;
    int i = reg_n < REG_MAX ? reg_n++ : reg_next;  /* when full, overwrite the oldest one */
    reg_next = (i + 1) % REG_MAX;
    memset(&reg[i], 0, sizeof(reg[i]));
    memcpy(reg[i].mac, mac, 6);
    reg_dirty = true;
}

/* ---- Ports (call with M held) ---- */
static bool port_asleep(const port_t *pt)
{
    uint32_t t = pt->sleep_ms;
    return t && now_ms() - pt->last_act_ms >= (uint64_t)(t - ENM_SLEEP_GUARD_MS);
}

static int port_find(const uint8_t *mac)
{
    for (int i = 0; i < NUM_PORTS; i++)
        if (ports[i].active && !memcmp(ports[i].mac, mac, 6)) return i;
    return -1;
}

static bool peer_add_needed;  /* used only by the receive thread */
static int port_assign(const uint8_t *mac, uint8_t rate)
{
    int i = port_find(mac);
    if (i < 0) {
        for (int k = 0; k < NUM_PORTS && i < 0; k++)
            if (!ports[k].active) i = k;
        if (i < 0) return -1;
        port_t *p = &ports[i];
        bool inflight = p->inflight;
        int result = p->result;
        uint64_t sent = p->sent_ms;
        memset(p, 0, sizeof(*p));
        p->inflight = inflight;  /* the result of a send to the previous client may still arrive */
        p->result = result;
        p->sent_ms = sent;
        memcpy(p->mac, mac, 6);
        p->last_rx_ms = p->last_act_ms = p->label_req_ms = now_ms();
        p->active = true;
        p->name_dirty = true;
        peer_add_needed = true;  /* tl_peer_add is called after releasing M (at the end of on_recv) */
        logf_("port %d <- " MACF " (connected)", i + 1, MACA(mac));
    }
    if (rate < ENM_RATE_NUM) ports[i].rate = rate;
    return i;
}

static void port_free(int i, const char *why)
{
    port_t *p = &ports[i];
    if (!p->active) return;
    p->active = false;
    p->name_dirty = true;
    p->head = p->tail = 0;
    p->rq_n = 0;
    p->have_pkt = false;
    if (del_n < NUM_PORTS * 2) memcpy(del_mac[del_n++], p->mac, 6);
    logf_("port %d freed (%s) " MACF, i + 1, why, MACA(p->mac));
}

/* ---- Send (call without holding M) ---- */
static int send_raw(const uint8_t *dst, const void *d, size_t n, uint32_t tag)
{
    tl_send_opt_t o = {.ack = dst != NULL, .retries = RETRIES, .tag = tag};
    return tl_send(dst, d, n, &o);
}

static void reply(const uint8_t *mac, uint8_t type, uint16_t aux, uint16_t seq)
{
    enm_pkt_t r;
    enm_pkt_init(&r, type);
    r.aux = aux;
    r.seq = seq;
    r.t_us = (uint32_t)now_us();
    send_raw(mac, &r, sizeof(r), 0);
}

/* Put into the send queue (call with M held). Dropped when the client is asleep or unresponsive, or the queue is full */
static bool skip_peer(port_t *pt)
{
    if (pt->fail_streak < TX_FAIL_STREAK_MAX) { pt->probe_gap = 0; return false; }
    uint64_t ms = now_ms();
    if (!pt->probe_gap) { pt->probe_gap = TX_PROBE_FIRST_MS; pt->probe_ms = ms; return true; }
    if (ms - pt->probe_ms >= pt->probe_gap) {  /* send one probe */
        pt->probe_ms = ms;
        pt->probe_gap = pt->probe_gap * 2 > TX_PROBE_MAX_MS ? TX_PROBE_MAX_MS : pt->probe_gap * 2;
        return false;
    }
    return true;
}

static bool enqueue(int i, const uint8_t m[3])
{
    port_t *pt = &ports[i];
    if (!pt->active) return false;
    if (port_asleep(pt)) { ST.tx_asleep++; return false; }
    if (skip_peer(pt)) { ST.tx_skipped++; return false; }
    if (pt->head - pt->tail >= PTX_LEN) { ST.txq_drop++; return false; }
    txe_t *e = &pt->ring[pt->head % PTX_LEN];
    memcpy(e->m, m, 3);
    memcpy(e->mac, pt->mac, 6);
    e->t_enq = now_us();
    pt->head++;
    return true;
}

/* Routing by receive channel: to the clients listening on that channel (call with M held) */
static void bus_route(int src, const uint8_t *m)
{
    if (!midi_len(m[0])) return;
    uint16_t bit = m[0] < 0xF0 ? (uint16_t)(1u << (m[0] & 0x0F)) : 0xFFFF;
    for (int j = 0; j < NUM_PORTS; j++) {
        if (!ports[j].active || !(ports[j].rx_mask & bit)) continue;
        if (j == src && !(ports[j].sub_flags & ENM_SUB_SELF)) continue;
        if (enqueue(j, m)) ST.routed++;
        else ST.route_drop++;
    }
}

static void midi_to_alsa(int i, const uint8_t *m)
{
    uint8_t L = midi_len(m[0]);
    if (!L) return;
    uint8_t x[3] = {m[0], L > 1 ? m[1] : 0, L > 2 ? m[2] : 0};
    seqmidi_write_port(&SEQ, alsa_port[i], x);
    ST.midi_out++;
}

/* ---- ta-link callbacks (receive thread) ---- */
static void on_recv(const uint8_t src[6], const uint8_t *d, size_t n, const tl_rx_info_t *info, void *user)
{
    (void)user;
    if (!enm_valid(d, (int)n)) return;
    enm_pkt_t p;
    memcpy(&p, d, sizeof(p));
    int8_t rssi = info->rssi;
    static uint64_t last_weak_ms, last_reject_ms;
    /* Replies are sent after releasing M */
    struct { bool on; uint8_t type; uint16_t aux, seq; } rp = {0};
    bool pong = false;

    pthread_mutex_lock(&M);
    if (p.type == PKT_PAIR_REQ) {
        if (C.no_pair) goto out;
        if (rssi < ENM_PAIR_RSSI_MIN) {
            if (now_ms() - last_weak_ms > 1000) {
                last_weak_ms = now_ms();
                logf_("pairing request ignored (RSSI %d < %d) " MACF, rssi, ENM_PAIR_RSSI_MIN, MACA(src));
            }
            goto out;
        }
        bool is_new = reg_find(src) < 0;
        reg_add(src);
        rp.on = true; rp.type = PKT_PAIR_ACK; rp.aux = channel;
        ST.pairs++;
        logf_("%s " MACF " (RSSI %d)", is_new ? "registered" : "already registered", MACA(src), rssi);
        goto out;
    }
    if (p.type == PKT_CONNECT) {
        if (reg_find(src) < 0) {
            rp.on = true; rp.type = PKT_REJECT; rp.aux = ENM_REJECT_UNREGISTERED;
            logf_("connection rejected (not registered) " MACF, MACA(src));
            goto out;
        }
        bool again = port_find(src) >= 0;
        int i = port_assign(src, (uint8_t)p.aux);
        if (i < 0) {
            rp.on = true; rp.type = PKT_REJECT; rp.aux = ENM_REJECT_FULL;
            logf_("connection rejected (no free port) " MACF, MACA(src));
            goto out;
        }
        port_t *pt = &ports[i];
        if (again) {
            pt->label_known = false;
            pt->label_req_ms = now_ms();
            pt->label_req_n = 0;
            logf_("port %d <- " MACF " (reconnected)", i + 1, MACA(src));
        }
        pt->last_rx_ms = pt->last_act_ms = now_ms();
        pt->rx_have_seq = false;  /* if the client restarted, both sequence numbers start from 0 */
        pt->rx_pkt_cnt = 0;
        pt->tx_fail_cnt = 0;
        pt->fail_streak = 0;
        pt->tx_seq = 0;
        pt->sleep_ms = 0;
        pt->rx_mask = p.seq;  /* the listen channels are reported on every CONNECT */
        pt->sub_flags = p.len;
        rp.on = true; rp.type = PKT_CONNECT_OK; rp.aux = (uint16_t)i; rp.seq = channel;
        ST.connects++;
        goto out;
    }

    /* From here on: from clients that hold a port */
    int i = port_find(src);
    if (i < 0) {
        uint8_t reason = ENM_REJECT_UNREGISTERED;
        if (reg_find(src) >= 0) {  /* if registered, assign a port on the spot (e.g. after a bridge restart) */
            i = port_assign(src, ENM_RATE_DEFAULT);
            reason = ENM_REJECT_FULL;
        }
        if (i < 0) {
            ST.rejects++;
            if (now_ms() - last_reject_ms > 1000) {
                last_reject_ms = now_ms();
                rp.on = true; rp.type = PKT_REJECT; rp.aux = reason;
                logf_("packet rejected (%s) " MACF, reason == ENM_REJECT_FULL ? "no free port" : "not registered", MACA(src));
            }
            goto out;
        }
    }
    port_t *pt = &ports[i];
    pt->last_rx_ms = now_ms();
    pt->rssi = rssi;
    pt->fail_streak = 0;
    switch (p.type) {
    case PKT_PING:
        pong = true;
        break;
    case PKT_MIDI: {
        uint8_t cnt = d[3];
        if (cnt < 1 || cnt > ENM_BATCH_MAX || n < (size_t)(ENM_HDR_LEN + 3 * cnt)) break;
        if (pt->rx_pkt_cnt && p.seq == pt->rx_pkt_seq && p.t_us == pt->rx_pkt_tus && cnt == pt->rx_pkt_cnt) { ST.rx_dup++; break; }
        pt->rx_pkt_seq = p.seq; pt->rx_pkt_tus = p.t_us; pt->rx_pkt_cnt = cnt;
        pt->last_act_ms = now_ms();
        for (uint8_t k = 0; k < cnt; k++) {
            const uint8_t *m = d + ENM_HDR_LEN + 3 * k;
            midi_to_alsa(i, m);
            bus_route(i, m);
        }
        pt->rx_last_seq = (uint16_t)(p.seq + cnt - 1);
        pt->rx_have_seq = true;
        break;
    }
    case PKT_MIDI_RETRY: {
        uint8_t cnt = d[3];
        if (cnt < 1 || cnt > ENM_RETRY_MAX || n < (size_t)(ENM_HDR_LEN + 5 * cnt)) break;
        pt->last_act_ms = now_ms();
        bool any = false;
        uint16_t newest = pt->rx_last_seq;
        for (uint8_t k = 0; k < cnt; k++) {
            const uint8_t *q = d + ENM_HDR_LEN + 5 * k;
            uint16_t sq = (uint16_t)(q[0] | (q[1] << 8));
            if (pt->rx_have_seq && !enm_seq_newer(sq, pt->rx_last_seq)) { ST.retry_dup++; continue; }
            midi_to_alsa(i, q + 2);
            bus_route(i, q + 2);
            ST.retry_acc++;
            if (!any || enm_seq_newer(sq, newest)) newest = sq;
            any = true;
        }
        if (any) { pt->rx_last_seq = newest; pt->rx_have_seq = true; }
        break;
    }
    case PKT_POWER: {
        uint32_t ms = (uint32_t)p.aux * 100;
        if (ms && ms < ENM_SLEEP_MIN_MS) break;
        pt->last_act_ms = now_ms();
        if (ms != pt->sleep_ms) logf_("port %d idle sleep: %u ms", i + 1, ms);
        pt->sleep_ms = ms;
        rp.on = true; rp.type = PKT_POWER_OK; rp.aux = p.aux;
        break;
    }
    case PKT_KEEPALIVE: {
        uint32_t ms = (uint32_t)p.aux * 100;
        if (ms == pt->sleep_ms || (ms && ms < ENM_SLEEP_MIN_MS)) break;
        pt->last_act_ms = now_ms() - ms;  /* a client sends KEEPALIVE only when idle: take it to be asleep until it shows activity */
        pt->sleep_ms = ms;
        logf_("port %d idle sleep: %u ms (from KEEPALIVE)", i + 1, ms);
        break;
    }
    case PKT_SUBSCRIBE:
        pt->rx_mask = p.aux;
        pt->sub_flags = p.len;
        if (C.verbose) logf_("port %d listen channels: 0x%04x (flags %u)", i + 1, p.aux, p.len);
        break;
    case PKT_LABEL: {
        uint8_t len = d[3];
        char buf[ENM_LABEL_MAX + 1];
        if (len > ENM_LABEL_MAX || n < (size_t)(ENM_HDR_LEN + len)) break;
        memcpy(buf, d + ENM_HDR_LEN, len);
        buf[len] = 0;
        if (!enm_label_valid(buf)) break;
        bool changed = strcmp(buf, pt->label) != 0;
        snprintf(pt->label, sizeof(pt->label), "%s", buf);
        bool have_name = false, have_model = false;
        size_t at = ENM_HDR_LEN + len;
        if (n > at) {  /* device name (older clients do not send it) */
            uint8_t dn = d[at];
            if (dn <= ENM_DEVNAME_MAX && n >= at + 1 + dn) {
                char nm[ENM_DEVNAME_MAX + 1];
                memcpy(nm, d + at + 1, dn);
                nm[dn] = 0;
                for (uint8_t k = 0; k < dn; k++)
                    if (nm[k] <= ' ' || nm[k] > '~') nm[k] = '_';
                changed |= strcmp(nm, pt->dev_name) != 0;
                snprintf(pt->dev_name, sizeof(pt->dev_name), "%s", nm);
                have_name = true;
                at += 1 + dn;
                if (n > at) {  /* model (older clients do not send it) */
                    uint8_t mn = d[at];
                    if (mn <= ENM_MODEL_MAX && n >= at + 1 + mn) {
                        char md[ENM_MODEL_MAX + 1];
                        memcpy(md, d + at + 1, mn);
                        md[mn] = 0;
                        if (enm_model_valid(md)) {
                            snprintf(pt->model, sizeof(pt->model), "%s", md);
                            have_model = true;
                        }
                    }
                }
            }
        }
        int r = reg_find(src);
        if (r >= 0) {
            reg_t *g = &reg[r];
            if (strcmp(g->label, pt->label) || (have_name && strcmp(g->name, pt->dev_name)) || (have_model && strcmp(g->model, pt->model))) {
                snprintf(g->label, sizeof(g->label), "%s", pt->label);
                if (have_name) snprintf(g->name, sizeof(g->name), "%s", pt->dev_name);
                if (have_model) snprintf(g->model, sizeof(g->model), "%s", pt->model);
                reg_dirty = true;
            }
        }
        if (changed || !pt->label_known) {
            pt->name_dirty = true;
            if (C.verbose) logf_("port %d: label %s, name %s, model %s", i + 1, pt->label[0] ? pt->label : "(none)", pt->dev_name, pt->model);
        }
        pt->label_known = true;
        break;
    }
    case PKT_CFG:
        if (p.aux < ENM_RATE_NUM) pt->rate = (uint8_t)p.aux;
        break;
    default:
        break;
    }
out:
    pthread_mutex_unlock(&M);
    if (peer_add_needed) {
        peer_add_needed = false;
        tl_peer_add(src);
    }
    if (pong) {
        p.type = PKT_PONG;
        send_raw(src, &p, sizeof(p), 0);
    }
    if (rp.on) reply(src, rp.type, rp.aux, rp.seq);
    wake();
}

static void on_result(uint32_t tag, tl_result_t r, const tl_tx_info_t *info, void *user)
{
    (void)info; (void)user;
    if (!(tag & TAG_MIDI)) return;
    int i = (int)(tag & 0xFF);
    if (i >= NUM_PORTS) return;
    bool ok = r == TL_R_DELIVERED || r == TL_R_SENT;
    pthread_mutex_lock(&M);
    port_t *pt = &ports[i];
    if (pt->inflight && !pt->result) pt->result = ok ? 1 : 2;
    if (pt->active && !memcmp(pt->mac, pt->pmac, 6)) {
        if (ok) pt->fail_streak = 0;
        else {
            pt->tx_fail_cnt++;
            if (pt->fail_streak < 255) pt->fail_streak++;
        }
    }
    pthread_mutex_unlock(&M);
    wake();
}

static void on_event(tl_event_t ev, const void *arg, void *user)
{
    (void)user;
    if (!C.verbose) return;
    const tl_peer_ev_t *pe = arg;
    if (ev == TL_EV_PEER_RESTARTED) logf_("ta-link: " MACF " restarted", MACA(pe->mac));
    else if (ev == TL_EV_PEER_UNRESPONSIVE) logf_("ta-link: " MACF " is unresponsive", MACA(pe->mac));
    else if (ev == TL_EV_PEER_RESPONSIVE) logf_("ta-link: " MACF " responded", MACA(pe->mac));
}

/* ---- MIDI from ALSA (main thread) ---- */
static void on_seq_midi(int aport, const uint8_t m[3], void *user)
{
    (void)user;
    if (!midi_len(m[0])) return;
    for (int i = 0; i < NUM_PORTS; i++)
        if (alsa_port[i] == aport) {
            ST.midi_in++;
            pthread_mutex_lock(&M);
            enqueue(i, m);
            pthread_mutex_unlock(&M);
            return;
        }
}

/* Clean up a packet whose result is known (call with M held). r: 1 = delivered, 2 = not delivered */
static void ptx_complete(port_t *q, int r)
{
    q->inflight = false;
    q->have_pkt = false;
    if (q->is_retry) {
        if (r == 1) { ST.off_recovered += q->rq_n; q->rq_n = 0; }
        else if (now_ms() - q->rq_since > ENM_RETRY_GIVEUP_MS) { ST.off_giveup += q->rq_n; q->rq_n = 0; }
        else q->rq_hold_until = now_ms() + 2;
        return;
    }
    if (r != 2) return;
    ST.tx_fail++;
    for (uint8_t k = 0; k < q->n && q->rq_n < ENM_RETRY_MAX; k++) {  /* resend only the Note Offs */
        const uint8_t *m = q->pkt + ENM_HDR_LEN + 3 * k;
        if (enm_is_note_off(m)) {
            q->rq[q->rq_n].seq = (uint16_t)(q->seq0 + k);
            memcpy(q->rq[q->rq_n].m, m, 3);
            q->rq_n++;
        }
    }
    if (q->rq_n) {
        ST.off_retried += q->rq_n;
        q->rq_since = now_ms();
        q->rq_hold_until = 0;
        memcpy(q->rq_mac, q->pmac, 6);
    }
}

/* Build the next packet to send (call with M held) */
static bool ptx_build(port_t *q)
{
    enm_pkt_t h;
    if (q->rq_n) {
        if (!q->active || memcmp(q->mac, q->rq_mac, 6)) { ST.off_giveup += q->rq_n; q->rq_n = 0; return false; }
        if ((int64_t)(now_ms() - q->rq_hold_until) < 0) return false;
        enm_pkt_init(&h, PKT_MIDI_RETRY);
        h.len = q->rq_n;
        h.t_us = (uint32_t)now_us();
        memcpy(q->pkt, &h, ENM_HDR_LEN);
        for (uint8_t k = 0; k < q->rq_n; k++) {
            uint8_t *d = q->pkt + ENM_HDR_LEN + 5 * k;
            d[0] = q->rq[k].seq & 0xFF;
            d[1] = q->rq[k].seq >> 8;
            memcpy(d + 2, q->rq[k].m, 3);
        }
        q->len = ENM_HDR_LEN + 5 * q->rq_n;
        q->is_retry = true;
        memcpy(q->pmac, q->rq_mac, 6);
        return true;
    }
    uint8_t n = 0;
    uint64_t t = now_us();
    while (n < ENM_BATCH_MAX && q->tail != q->head) {
        txe_t *x = &q->ring[q->tail % PTX_LEN];
        q->tail++;
        if (!q->active || memcmp(q->mac, x->mac, 6)) { ST.tx_skipped++; continue; }
        if (enm_is_note_on(x->m) && t - x->t_enq > (uint64_t)ENM_NOTEON_MAX_AGE_MS * 1000) { ST.noteon_expired++; continue; }
        if (!n) memcpy(q->pmac, x->mac, 6);
        memcpy(q->pkt + ENM_HDR_LEN + 3 * n, x->m, 3);
        n++;
    }
    if (!n) return false;
    enm_pkt_init(&h, PKT_MIDI);
    h.len = n;
    q->seq0 = q->tx_seq;
    h.seq = q->seq0;
    q->tx_seq = (uint16_t)(q->tx_seq + n);
    h.t_us = (uint32_t)now_us();
    memcpy(q->pkt, &h, ENM_HDR_LEN);
    q->n = n;
    q->len = ENM_HDR_LEN + 3 * n;
    q->is_retry = false;
    ST.tx_pkts++;
    return true;
}

/* Send progress: one packet at a time per client (the same rules as txTask of the ESP32 bridge) */
static void tx_pump(void)
{
    for (int i = 0; i < NUM_PORTS; i++) {
        port_t *q = &ports[i];
        uint8_t buf[PKT_BUF], mac[6];
        size_t len;
        pthread_mutex_lock(&M);
        if (q->inflight) {
            int r = q->result;
            if (!r) {
                if (now_ms() - q->sent_ms < TX_RESULT_TIMEOUT_MS) { pthread_mutex_unlock(&M); continue; }
                ST.tx_timeout++;  /* no result arrived (does not normally happen) */
                r = 2;
            }
            ptx_complete(q, r);
        }
        if (!q->have_pkt) {
            if ((!q->rq_n && q->head == q->tail) || !ptx_build(q)) { pthread_mutex_unlock(&M); continue; }
            q->have_pkt = true;
        }
        q->inflight = true;
        q->result = 0;
        q->sent_ms = now_ms();
        memcpy(buf, q->pkt, q->len);
        len = q->len;
        memcpy(mac, q->pmac, 6);
        pthread_mutex_unlock(&M);
        int e = send_raw(mac, buf, len, TAG_MIDI | (uint32_t)i);
        if (e == TL_OK) continue;
        pthread_mutex_lock(&M);
        if (e == TL_ERR_FULL) {  /* no free ta-link slot: keep the built packet and send it next time */
            q->inflight = false;
            ST.tx_full++;
        } else {
            ptx_complete(q, 2);
        }
        pthread_mutex_unlock(&M);
    }
}

/* ---- Channel change ---- */
static void switch_channel(uint8_t ch)
{
    if (ch == channel) { logf_("already on ch %u", ch); return; }
    uint8_t macs[NUM_PORTS][6];
    int n = 0;
    pthread_mutex_lock(&M);
    for (int i = 0; i < NUM_PORTS; i++)
        if (ports[i].active && !port_asleep(&ports[i])) memcpy(macs[n++], ports[i].mac, 6);  /* sleeping clients will search and find the bridge */
    pthread_mutex_unlock(&M);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 2; k++) {
            reply(macs[i], PKT_CH_SWITCH, ch, 0);
            usleep(15000);
        }
    usleep(30000);
    uint64_t t0 = now_ms();
    if (tl_set_channel(ch) != TL_OK) { logf_("cannot set the channel to %u", ch); return; }
    pthread_mutex_lock(&M);
    channel = ch;
    for (int i = 0; i < NUM_PORTS; i++)
        if (ports[i].active) ports[i].last_rx_ms = now_ms();
    pthread_mutex_unlock(&M);
    state_save();
    logf_("moved to ch %u (notified %d clients; the move took %llu ms)", ch, n, (unsigned long long)(now_ms() - t0));
}

/* ---- Commands (from the FIFO) ---- */
static void print_ports(void)
{
    struct { int port; port_t p; } v[NUM_PORTS];
    int cnt = 0;
    uint64_t ms = now_ms();
    bool asleep[NUM_PORTS];
    pthread_mutex_lock(&M);
    for (int i = 0; i < NUM_PORTS; i++)
        if (ports[i].active) {
            v[cnt].port = i;
            v[cnt].p = ports[i];
            asleep[cnt] = port_asleep(&ports[i]);
            cnt++;
        }
    pthread_mutex_unlock(&M);
    for (int k = 0; k < cnt; k++) {  /* tl_peer_info is called after releasing M */
        const port_t *p = &v[k].p;
        tl_peer_info_t ti;
        memset(&ti, 0, sizeof(ti));
        tl_peer_info(p->mac, &ti);
        logf_("+ port=%d mac=" MACF " tack_us=%u noack_run=%u rx_channels=0x%04x phy_rate=%u idle_ms=%llu rssi=%d tx_fail=%u sleep_ms=%u asleep=%d label=%s name=%s model=%s",
              v[k].port + 1, MACA(p->mac), ti.tack_us, ti.noack_run, p->rx_mask, p->rate, (unsigned long long)(ms - p->last_rx_ms), p->rssi, p->tx_fail_cnt,
              p->sleep_ms, asleep[k], p->label, p->dev_name, p->model);
    }
    logf_("ok count=%d channel=%u", cnt, channel);
}

static void print_registry(void)
{
    pthread_mutex_lock(&M);
    for (int i = 0; i < reg_n; i++)
        logf_("+ reg=%d mac=" MACF " connected=%d label=%s name=%s model=%s", i + 1, MACA(reg[i].mac), port_find(reg[i].mac) >= 0 ? port_find(reg[i].mac) + 1 : 0,
              reg[i].label, reg[i].name, reg[i].model);
    pthread_mutex_unlock(&M);
    logf_("ok count=%d", reg_n);
}

static void print_stats(void)
{
    tl_stats_t s;
    tl_get_stats(&s);
    logf_("MIDI in %u out %u | routed %u (dropped %u) | sent %u packets (not delivered %u, no result %u, waited for a slot %u), dropped %u, "
          "asleep %u, unresponsive %u, stale Note On %u | "
          "Note Off resent %u recovered %u gave up %u | received duplicate %u, RETRY received %u duplicate %u | registered %u, "
          "connected %u, rejected %u | ta-link retry %u noack %u late ACK %u (last one %u us after the first send) | "
          "ALSA ignored %u write failed %u",
          ST.midi_in, ST.midi_out, ST.routed, ST.route_drop, ST.tx_pkts, ST.tx_fail, ST.tx_timeout, ST.tx_full, ST.txq_drop, ST.tx_asleep, ST.tx_skipped,
          ST.noteon_expired, ST.off_retried, ST.off_recovered, ST.off_giveup, ST.rx_dup, ST.retry_acc, ST.retry_dup, ST.pairs, ST.connects, ST.rejects,
          s.tx_retry, s.res_no_ack, s.rx_ack_nomatch, s.dbg_late_age, SEQ.rx_ignored, SEQ.tx_err);
}

static void label_request(int only)
{
    uint8_t macs[NUM_PORTS][6];
    int n = 0;
    pthread_mutex_lock(&M);
    for (int i = 0; i < NUM_PORTS; i++)
        if (ports[i].active && (only < 0 || only == i)) {
            ports[i].label_known = false;
            ports[i].label_req_ms = now_ms();
            ports[i].label_req_n = 0;
            memcpy(macs[n++], ports[i].mac, 6);
        }
    pthread_mutex_unlock(&M);
    for (int i = 0; i < n; i++) reply(macs[i], PKT_LABEL_REQ, 0, 0);
    logf_("ok label_request=%d", n);
}

static void run_command(char *line)
{
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = 0;
    char cmd[32] = "", arg[32] = "";
    if (sscanf(line, "%31s %31s", cmd, arg) < 1) return;
    logf_("> %s", line);
    if (!strcmp(cmd, "ports")) print_ports();
    else if (!strcmp(cmd, "registry")) print_registry();
    else if (!strcmp(cmd, "stats")) print_stats();
    else if (!strcmp(cmd, "switch_channel")) {
        int ch = atoi(arg);
        if (ch < 1 || ch > 13) logf_("err bad_value");
        else switch_channel((uint8_t)ch);
    } else if (!strcmp(cmd, "label_request")) {
        int p = !arg[0] || !strcmp(arg, "all") ? -1 : atoi(arg) - 1;
        label_request(p);
    } else if (!strcmp(cmd, "unregister")) {
        uint8_t mac[6];
        bool all = !strcmp(arg, "all");
        if (!all && !parse_mac(arg, mac)) { logf_("err bad_value"); return; }
        int removed = 0;
        pthread_mutex_lock(&M);
        for (int i = reg_n - 1; i >= 0; i--)
            if (all || !memcmp(reg[i].mac, mac, 6)) {
                int pi = port_find(reg[i].mac);
                if (pi >= 0) port_free(pi, "registration removed");
                memmove(&reg[i], &reg[i + 1], (size_t)(reg_n - i - 1) * sizeof(reg_t));
                reg_n--;
                removed++;
            }
        reg_next = reg_n % REG_MAX;
        reg_dirty = true;
        pthread_mutex_unlock(&M);
        logf_("ok removed=%d", removed);
    } else logf_("err unknown_command");
}

static void read_ctl(void)
{
    static char buf[512];
    static size_t have;
    for (;;) {
        ssize_t n = read(ctl_fd, buf + have, sizeof(buf) - 1 - have);
        if (n <= 0) break;
        have += (size_t)n;
        buf[have] = 0;
        char *nl;
        while ((nl = strchr(buf, '\n'))) {
            *nl = 0;
            run_command(buf);
            size_t used = (size_t)(nl + 1 - buf);
            memmove(buf, nl + 1, have - used + 1);
            have -= used;
        }
        if (have >= sizeof(buf) - 1) have = 0;  /* drop a line that is too long and has no newline */
    }
}

/* ---- Periodic processing (the same rules as loop() of the ESP32 bridge) ---- */
static void periodic(void)
{
    uint8_t req[NUM_PORTS][6];
    int nreq = 0;
    struct { int alsa; char name[64]; } ren[NUM_PORTS];
    int nren = 0;
    bool save;
    pthread_mutex_lock(&M);
    uint64_t ms = now_ms();
    for (int i = 0; i < NUM_PORTS; i++) {
        port_t *p = &ports[i];
        if (p->active && ms - p->last_rx_ms > ENM_PORT_TIMEOUT_MS && (int64_t)(ms - p->last_rx_ms) > 0) port_free(i, "nothing received");
        if (p->active && !p->label_known && p->label_req_n < LABEL_REQ_MAX && ms - p->label_req_ms >= LABEL_REQ_GAP_MS && !port_asleep(p)) {
            p->label_req_ms = ms;
            p->label_req_n++;
            memcpy(req[nreq++], p->mac, 6);
        }
        if (p->name_dirty) {
            p->name_dirty = false;
            ren[nren].alsa = alsa_port[i];
            if (!p->active) snprintf(ren[nren].name, sizeof(ren[nren].name), "Port %d", i + 1);
            else snprintf(ren[nren].name, sizeof(ren[nren].name), "Port %d %.30s", i + 1, p->label[0] ? p->label : p->dev_name);
            nren++;
        }
    }
    save = reg_dirty;
    uint8_t dels[NUM_PORTS * 2][6];
    int ndel = del_n;
    memcpy(dels, del_mac, sizeof(dels));
    del_n = 0;
    pthread_mutex_unlock(&M);
    for (int i = 0; i < ndel; i++) {  /* do not remove peers that reconnected in the meantime */
        pthread_mutex_lock(&M);
        bool back = port_find(dels[i]) >= 0;
        pthread_mutex_unlock(&M);
        if (!back) tl_peer_del(dels[i]);
    }
    for (int i = 0; i < nreq; i++) reply(req[i], PKT_LABEL_REQ, 0, 0);
    for (int i = 0; i < nren; i++) seqmidi_rename_port(&SEQ, ren[i].alsa, ren[i].name);
    if (save) state_save();
}

static void on_sig(int s)
{
    (void)s;
    stop_ = 1;
}

static void usage(void)
{
    fprintf(stderr, "Usage: mlink-bridge <if> [--ch N] [--state FILE] [--ctl PATH] [--no-pair] [--rate N] [--tack US] [--tack-adaptive] [--setup] [--rt PRIO] [--hw-retries N] [-v]\n");
}

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] == '-') { usage(); return 2; }
    snprintf(C.ifname, sizeof(C.ifname), "%s", argv[1]);
    snprintf(C.state_path, sizeof(C.state_path), "/var/lib/mimuz-link/bridge-%s.conf", C.ifname);
    tl_linux_opt_t o = {.ifname = C.ifname, .hw_retries = -1};
    tl_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.net_id = NET_ID;
    cfg.tack_us = 2000;
    uint8_t ch_arg = 0;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-pair")) C.no_pair = true;
        else if (!strcmp(a, "--setup")) o.setup_if = true;
        else if (!strcmp(a, "-v")) C.verbose = true;
        else if (!strcmp(a, "--tack-adaptive")) C.tack_adaptive = true;
        else if (!v) { usage(); return 2; }
        else if (!strcmp(a, "--ch")) { ch_arg = (uint8_t)atoi(v); i++; }
        else if (!strcmp(a, "--state")) { snprintf(C.state_path, sizeof(C.state_path), "%s", v); i++; }
        else if (!strcmp(a, "--ctl")) { snprintf(C.ctl_path, sizeof(C.ctl_path), "%s", v); i++; }
        else if (!strcmp(a, "--rate")) { C.rate = (uint8_t)atoi(v); i++; }
        else if (!strcmp(a, "--tack")) { cfg.tack_us = (uint32_t)atol(v); i++; }
        else if (!strcmp(a, "--rt")) { o.rt_prio = atoi(v); i++; }
        else if (!strcmp(a, "--hw-retries")) { o.hw_retries = atoi(v); i++; }
        else { usage(); return 2; }
    }
    if (ch_arg && (ch_arg < 1 || ch_arg > 13)) { fprintf(stderr, "the channel must be 1-13\n"); return 2; }
    if (C.rate >= ENM_RATE_NUM) C.rate = ENM_RATE_DEFAULT;
    o.tx_rate_500k = enm_rate_500k(C.rate);
    if (!C.ctl_path[0]) {
        char dir[256];
        snprintf(dir, sizeof(dir), "%s", C.state_path);
        char *sl = strrchr(dir, '/');
        if (sl) *sl = 0; else snprintf(dir, sizeof(dir), ".");
        snprintf(C.ctl_path, sizeof(C.ctl_path), "%s/bridge-%s.ctl", dir, C.ifname);
    }

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&M, &ma);

    if (ch_arg) channel = ch_arg;
    state_load();
    if (!channel) channel = 13;

    int e = seqmidi_open_client(&SEQ, "mimuz-link bridge");
    if (e) { fprintf(stderr, "cannot open the ALSA sequencer (%s)\n", strerror(-e)); return 1; }
    for (int i = 0; i < NUM_PORTS; i++) {
        char nm[16];
        snprintf(nm, sizeof(nm), "Port %d", i + 1);
        alsa_port[i] = seqmidi_add_port(&SEQ, nm);
        if (alsa_port[i] < 0) { fprintf(stderr, "cannot create an ALSA port (%s)\n", strerror(-alsa_port[i])); return 1; }
    }
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    unlink(C.ctl_path);
    {   /* the folder of the FIFO may not exist yet on the first start (state_save creates it only when saving) */
        char dir[sizeof(C.ctl_path)];
        snprintf(dir, sizeof(dir), "%s", C.ctl_path);
        char *sl = strrchr(dir, '/');
        if (sl && sl != dir) {
            *sl = 0;
            mkdir(dir, 0755);
        }
    }
    if (mkfifo(C.ctl_path, 0660) == 0 || errno == EEXIST) ctl_fd = open(C.ctl_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (ctl_fd < 0) logf_("cannot create the command FIFO: %s (%s); continuing without commands", C.ctl_path, strerror(errno));
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    o.channel = channel;
    cfg.cb.on_recv = on_recv;
    cfg.cb.on_result = on_result;
    cfg.cb.on_event = on_event;
    e = tl_linux_init(&o, &cfg);
    if (e) { fprintf(stderr, "cannot start ta-link (%s)\n", strerror(-e)); seqmidi_close(&SEQ); return 1; }
    tl_set_tack(cfg.tack_us, C.tack_adaptive);
    state_save();
    logf_("mimuz-link %s (ENM_VERSION %d) bridge, Linux version, radio talink (ta-link %s, spec %s). ch %u, %d registered, ALSA %d:%d-%d, commands %s", MIMUZ_LINK_VERSION, ENM_VERSION, TL_LIB_VERSION, TL_SPEC_VERSION, channel, reg_n,
          SEQ.client, alsa_port[0], alsa_port[NUM_PORTS - 1], C.ctl_path);

    uint64_t last_stat = now_ms();
    struct pollfd pf[3] = {{.fd = SEQ.fd, .events = POLLIN}, {.fd = wake_fd, .events = POLLIN}, {.fd = ctl_fd, .events = POLLIN}};
    while (!stop_) {
        int pr = poll(pf, ctl_fd >= 0 ? 3 : 2, 2);
        if (pr < 0 && errno != EINTR) break;
        if (pf[1].revents & POLLIN) {
            uint64_t x;
            if (read(wake_fd, &x, sizeof(x)) < 0) { /* just woken up */ }
        }
        if (pf[0].revents & POLLIN) seqmidi_read_ports(&SEQ, on_seq_midi, NULL);
        if (ctl_fd >= 0 && (pf[2].revents & POLLIN)) read_ctl();
        tx_pump();
        periodic();
        if (C.verbose && now_ms() - last_stat >= 10000) {
            last_stat = now_ms();
            print_stats();
        }
    }
    print_stats();
    tl_linux_deinit();
    state_save();
    seqmidi_close(&SEQ);
    if (ctl_fd >= 0) { close(ctl_fd); unlink(C.ctl_path); }
    return 0;
}
