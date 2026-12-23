/*
 * Programmed by Claude Code
 *
 * mlink-port: a mimuz-link port (client) on Linux. On the ta-link Linux HAL (port/linux of ta-link), it connects to
 * a mimuz-link bridge and exposes one MIDI port on the ALSA sequencer.
 * It follows the same rules as the ESP32 client (mimuz_link_client.h). The packet definitions are shared via
 * mimuz_link_wire.h.
 *
 *   sudo ./mlink-port <if> [options]
 *     --pair           Pair (search ch 1-13 for a bridge; do it right next to the bridge). The result is saved in the
 *                      state file
 *     --state FILE     State file (default /var/lib/mimuz-link/port-<if>.conf): the bridge MAC, channel, label,
 *                      receive channels and Note On age. The application area is kept beside it (<state file>.app)
 *     --label NAME     Label (the name shown in the bridge's port list; saved)
 *     --listen MASK    MIDI channels to receive from other clients (16 bits, hex; ffff = OMNI, default 0; saved)
 *     --model NAME     Device model (default linux)
 *     --prefix NAME    First part of the device name (default mi:muz:linux, up to 19 characters).
 *                      Name = prefix + "-" + 11 characters made from the MAC
 *     --rate N         PHY rate index (0 = 1M, 1 = 6M, 2 = 24M; default 1)
 *     --tack US        ta-link T_ack (default 2000; 0.8 ms is too short with USB dongles)
 *     --setup          Put the IF into monitor mode (or the method in the dongle table) and remove it from NetworkManager
 *     --rt PRIO        Run the receive thread with SCHED_FIFO
 *     --hw-retries N   Dongle retries for frames sent to a peer (default -1 = do not request an ACK; 0 = leave it to the
 *                      driver; 1-15 = up to that many). ta-link resends by itself, so dongle retries are not needed.
 *                      With MT7612U, retries to a hard-to-reach peer piled up 222 frames in the driver queue, and the
 *                      round trip exceeded 1 second and broke down. -1 fixed it (2026-12-23).
 *                      1-15 (radiotap DATA_RETRIES) had no effect with mt76
 *     --ping N         After connecting, measure PING/PONG N times, then keep running (for diagnostics)
 *     -v               Log state changes and statistics every 10 seconds
 *
 * Rules (as written in mimuz_link_wire.h):
 *   - Connection: CONNECT twice on the saved channel (200 ms wait); if that fails, 3 rounds over ch 1-13 (70 ms wait)
 *   - MIDI send: one packet at a time. Messages that pile up until the send finishes are packed into the next packet
 *     (up to 64).
 *     Only the Note Offs of an undelivered packet are resent with PKT_MIDI_RETRY (give up after 1 second).
 *     Note Ons that waited 80 ms or more are dropped
 *   - Receive: drop duplicates of the same packet (same seq, t_us and count). Accept a RETRY only if it is newer than
 *     the last number received
 *   - KEEPALIVE: after 5 seconds without sending (300 ms right after an undelivered send). After 3 failures in a row,
 *     search again
 *   - CH_SWITCH: wait 40 ms, then move to the announced channel
 *   - Config commands relayed by the bridge (PKT_CMD, "port <n> ..." on the bridge): info, get, set (rx_channels,
 *     noteon_max_age_ms, label; model and phy_rate are read only), reset, unpair (erases the registration and exits;
 *     pair again with --pair), awake (a Linux port never sleeps: awake_max_ms=0), stat, and app (the application
 *     area, 1024 bytes, as on the ESP32 client; saved by "app flush"). Others: err unknown_command
 */
#define _GNU_SOURCE
#include <errno.h>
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
#define TXQ_LEN 512
#define TAG_MIDI 0x80000000u
#define APP_SIZE 1024   /* application area (MIMUZ_LINK_APP_SIZE of the ESP32 client) */
#define APP_CHUNK 64    /* bytes in one "app read" / "app write" */


/* ---- Settings and state ---- */
static struct {
    char ifname[32];
    char state_path[256];
    char label[ENM_LABEL_MAX + 1];
    char model[ENM_MODEL_MAX + 1];
    char prefix[24];
    uint16_t listen;
    bool listen_given;
    uint8_t rate;
    bool verbose;
} C = {.model = "linux", .prefix = "mi:muz:linux", .rate = ENM_RATE_DEFAULT};

static uint8_t bridge[6];
static uint8_t bridge_ch;   /* 0 = not registered */
static uint8_t my_port;     /* bridge port 1-8 while connected */
static uint16_t noteon_max_age_ms = ENM_NOTEON_MAX_AGE_MS;
static bool unpair_req;     /* "unpair": exit after the reply has gone */
static uint8_t app_buf[APP_SIZE];
static bool app_unsaved;
static char app_path[300];
static char dev_name[ENM_DEVNAME_MAX + 1];
static seqmidi_t SEQ;
static int wake_fd = -1;
static volatile sig_atomic_t stop_;

static pthread_mutex_t M = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t CV = PTHREAD_COND_INITIALIZER;

/* From the receive thread to the main thread (protected by M) */
static uint8_t hs_type, hs_mac[6];
static uint16_t hs_aux, hs_seq;
static int8_t hs_rssi;
static uint8_t pending_ch;
static bool label_dirty, connected;
static uint8_t rt_reject;
static uint16_t ping_wait = 0xFFFF;
static uint32_t ping_rtt;
static bool ping_got;
/* Relayed command */
static char relay_line[ENM_CMD_TEXT_MAX + 1];
static bool relay_pending;
static uint16_t relay_seq;
static uint32_t relay_tus;

/* Duplicate removal for received MIDI (used only by the receive thread) */
static uint16_t rx_last_seq, rx_pkt_seq;
static uint32_t rx_pkt_tus;
static uint8_t rx_pkt_cnt;
static bool rx_have_seq;

/* Send (used only by the main thread; the result is protected by M) */
typedef struct { uint8_t m[3]; uint64_t t_enq; } txq_ent_t;
static txq_ent_t txq[TXQ_LEN];
static unsigned txq_head, txq_tail;
static bool tx_busy;            /* waiting for the result of a MIDI packet */
static int tx_done;             /* 0 = pending, 1 = delivered, 2 = not delivered (protected by M) */
static uint8_t tx_buf[ENM_HDR_LEN + 5 * ENM_RETRY_MAX > ENM_HDR_LEN + 3 * ENM_BATCH_MAX ? ENM_HDR_LEN + 5 * ENM_RETRY_MAX
                                                                                     : ENM_HDR_LEN + 3 * ENM_BATCH_MAX];
static uint8_t tx_n;            /* number of MIDI messages in the packet being sent (0 for RETRY) */
static uint16_t tx_seq0, midi_seq;
static struct { uint16_t seq; uint8_t m[3]; } rq[ENM_RETRY_MAX];
static uint8_t rq_n;
static uint64_t rq_since;
static uint8_t fail_streak;     /* protected by M */
static uint64_t last_tx_ms;

/* Statistics */
static struct {
    uint32_t midi_in, midi_out, tx_pkts, tx_fail, txq_drop, noteon_expired, off_retried, off_recovered, off_giveup;
    uint32_t rx_pkts, rx_dup, retry_acc, retry_dup, reconnects, ch_switch, label_sent, cmd_relayed;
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
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    printf("%02d:%02d:%02d.%03ld %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000, b);
    fflush(stdout);
}

static void wake(void)
{
    uint64_t one = 1;
    if (write(wake_fd, &one, sizeof(one)) < 0) { /* even if the counter is full, the reason to wake up is still there */ }
}

/* ---- State file ---- */
static void state_load(void)
{
    FILE *f = fopen(C.state_path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        unsigned v[6], ch;
        char s[64];
        if (sscanf(line, "bridge=%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
            for (int i = 0; i < 6; i++) bridge[i] = (uint8_t)v[i];
        else if (sscanf(line, "ch=%u", &ch) == 1 && ch >= 1 && ch <= 13) bridge_ch = (uint8_t)ch;
        else if (sscanf(line, "label=%63s", s) == 1 && !C.label[0] && enm_label_valid(s)) snprintf(C.label, sizeof(C.label), "%.30s", s);
        else if (sscanf(line, "listen=%x", &ch) == 1 && !C.listen_given) C.listen = (uint16_t)ch;
        else if (sscanf(line, "noteon_max_age_ms=%u", &ch) == 1 && ch <= 2000) noteon_max_age_ms = (uint16_t)ch;
    }
    fclose(f);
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
    if (bridge_ch) {
        fprintf(f, "bridge=%02x:%02x:%02x:%02x:%02x:%02x\nch=%u\n", bridge[0], bridge[1], bridge[2], bridge[3], bridge[4], bridge[5], bridge_ch);
        fprintf(f, "radio=%s\n", enm_radio_name(ENM_RADIO_TALINK));  /* the radio the bridge was paired on (Linux: ta-link only) */
    }
    if (C.label[0]) fprintf(f, "label=%s\n", C.label);
    fprintf(f, "listen=%04x\nnoteon_max_age_ms=%u\n", C.listen, noteon_max_age_ms);
    fclose(f);
    rename(tmp, C.state_path);
}

/* ---- ta-link callbacks (receive thread) ---- */
static void midi_out(const uint8_t *m)
{
    uint8_t L = midi_len(m[0]);
    if (!L) return;
    uint8_t x[3] = {m[0], L > 1 ? m[1] : 0, L > 2 ? m[2] : 0};
    seqmidi_write(&SEQ, x);
    ST.midi_out++;
}

static void on_recv(const uint8_t src[6], const uint8_t *d, size_t n, const tl_rx_info_t *info, void *user)
{
    (void)user;
    if (!enm_valid(d, (int)n)) return;
    enm_pkt_t p;
    memcpy(&p, d, sizeof(p));
    bool from_bridge = bridge_ch && memcmp(src, bridge, 6) == 0;
    pthread_mutex_lock(&M);
    switch (p.type) {
    case PKT_PAIR_ACK:
    case PKT_CONNECT_OK:
    case PKT_REJECT:
        memcpy(hs_mac, src, 6);
        hs_aux = p.aux;
        hs_seq = p.seq;
        hs_rssi = info->rssi;
        hs_type = p.type;
        if (p.type == PKT_REJECT && connected && from_bridge) rt_reject = (uint8_t)p.aux;
        pthread_cond_broadcast(&CV);
        break;
    case PKT_CH_SWITCH:
        if (from_bridge && p.aux >= 1 && p.aux <= 13) pending_ch = (uint8_t)p.aux;
        break;
    case PKT_LABEL_REQ:
        if (from_bridge) label_dirty = true;
        break;
    case PKT_PONG:
        if (p.seq == ping_wait && !ping_got) {
            ping_rtt = (uint32_t)now_us() - p.t_us;
            ping_got = true;
            pthread_cond_broadcast(&CV);
        }
        break;
    case PKT_MIDI: {
        uint8_t cnt = d[3];
        if (!from_bridge || cnt < 1 || cnt > ENM_BATCH_MAX || n < (size_t)(ENM_HDR_LEN + 3 * cnt)) break;
        if (rx_pkt_cnt && p.seq == rx_pkt_seq && p.t_us == rx_pkt_tus && cnt == rx_pkt_cnt) { ST.rx_dup++; break; }
        rx_pkt_seq = p.seq; rx_pkt_tus = p.t_us; rx_pkt_cnt = cnt;
        ST.rx_pkts++;
        for (uint8_t k = 0; k < cnt; k++) midi_out(d + ENM_HDR_LEN + 3 * k);
        rx_last_seq = (uint16_t)(p.seq + cnt - 1);
        rx_have_seq = true;
        break;
    }
    case PKT_MIDI_RETRY: {
        uint8_t cnt = d[3];
        if (!from_bridge || cnt < 1 || cnt > ENM_RETRY_MAX || n < (size_t)(ENM_HDR_LEN + 5 * cnt)) break;
        bool any = false;
        uint16_t newest = rx_last_seq;
        for (uint8_t k = 0; k < cnt; k++) {
            const uint8_t *q = d + ENM_HDR_LEN + 5 * k;
            uint16_t sq = (uint16_t)(q[0] | (q[1] << 8));
            if (rx_have_seq && !enm_seq_newer(sq, rx_last_seq)) { ST.retry_dup++; continue; }
            midi_out(q + 2);
            ST.retry_acc++;
            if (!any || enm_seq_newer(sq, newest)) newest = sq;
            any = true;
        }
        if (any) { rx_last_seq = newest; rx_have_seq = true; }
        break;
    }
    case PKT_CMD: {
        uint8_t len = d[3];
        if (!from_bridge || len < 1 || len > ENM_CMD_TEXT_MAX || n < (size_t)(ENM_HDR_LEN + len) || relay_pending) break;
        memcpy(relay_line, d + ENM_HDR_LEN, len);
        relay_line[len] = 0;
        relay_seq = p.seq;
        relay_tus = p.t_us;
        relay_pending = true;
        break;
    }
    default: break;
    }
    pthread_mutex_unlock(&M);
    wake();
}

static void on_result(uint32_t tag, tl_result_t r, const tl_tx_info_t *info, void *user)
{
    (void)info; (void)user;
    bool ok = r == TL_R_DELIVERED || r == TL_R_SENT;
    pthread_mutex_lock(&M);
    if (!ok) { if (fail_streak < 255) fail_streak++; }
    else fail_streak = 0;
    if (tag & TAG_MIDI) tx_done = ok ? 1 : 2;
    pthread_mutex_unlock(&M);
    wake();
}

static void on_event(tl_event_t ev, const void *arg, void *user)
{
    (void)arg; (void)user;
    if (!C.verbose) return;
    if (ev == TL_EV_PEER_RESTARTED) logf_("ta-link: peer restarted");
    else if (ev == TL_EV_PEER_UNRESPONSIVE) logf_("ta-link: peer is unresponsive");
    else if (ev == TL_EV_PEER_RESPONSIVE) logf_("ta-link: peer responded");
}

/* ---- Send ---- */
static int send_pkt(const uint8_t *dst, const void *d, size_t n, uint32_t tag)
{
    tl_send_opt_t o = {.ack = dst != NULL, .retries = RETRIES, .tag = tag};
    tl_err_t e = tl_send(dst, d, n, &o);
    if (e == TL_OK) last_tx_ms = now_ms();
    return e;
}

static int send_ctl(enm_pkt_t *p)
{
    p->t_us = (uint32_t)now_us();
    return send_pkt(bridge, p, sizeof(*p), 0);
}

/* Wait for a reply. Returns type1 or type2 when it arrives. 0 = timeout */
static uint8_t wait_reply(uint8_t t1, uint8_t t2, int ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += (long)ms * 1000000L;
    dl.tv_sec += dl.tv_nsec / 1000000000L;
    dl.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&M);
    while (hs_type != t1 && hs_type != t2)
        if (pthread_cond_timedwait(&CV, &M, &dl) == ETIMEDOUT) break;
    uint8_t t = (hs_type == t1 || hs_type == t2) ? hs_type : 0;
    pthread_mutex_unlock(&M);
    return t;
}

static void arm(void)
{
    pthread_mutex_lock(&M);
    hs_type = 0;
    pthread_mutex_unlock(&M);
}

static void set_channel(uint8_t ch)
{
    if (tl_get_channel() != ch && tl_set_channel(ch) != TL_OK) logf_("cannot set the channel to %u", ch);
}

static bool pair_scan(void)
{
    logf_("pairing: searching for a nearby bridge (ch 1-13)");
    for (int round = 0; round < 2 && !stop_; round++) {
        for (uint8_t ch = 1; ch <= 13 && !stop_; ch++) {
            set_channel(ch);
            arm();
            enm_pkt_t p;
            enm_pkt_init(&p, PKT_PAIR_REQ);
            for (int k = 0; k < 2; k++) {
                p.t_us = (uint32_t)now_us();
                send_pkt(NULL, &p, sizeof(p), 0);
                usleep(15000);
            }
            if (wait_reply(PKT_PAIR_ACK, PKT_PAIR_ACK, 100)) {
                uint8_t bch = (uint8_t)hs_aux;
                if (hs_rssi >= ENM_PAIR_RSSI_MIN && bch >= 1 && bch <= 13) {
                    memcpy(bridge, hs_mac, 6);
                    bridge_ch = bch;
                    state_save();
                    logf_("pairing: registered with bridge %02x:%02x:%02x:%02x:%02x:%02x, ch %u (RSSI %d, heard on ch %u)", bridge[0], bridge[1],
                          bridge[2], bridge[3], bridge[4], bridge[5], bch, hs_rssi, ch);
                    return true;
                }
                logf_("pairing: reply ignored (RSSI %d, ch %u)", hs_rssi, bch);
            }
        }
    }
    logf_("pairing: no bridge found nearby (a bridge is accepted only when its signal is %d dBm or stronger)", ENM_PAIR_RSSI_MIN);
    return false;
}

/* 1 = connected, 0 = no reply, negative = rejected (-ENM_REJECT_*) */
static int try_connect_on(uint8_t ch, int wait_ms)
{
    set_channel(ch);
    arm();
    enm_pkt_t p;
    enm_pkt_init(&p, PKT_CONNECT);
    p.aux = C.rate;
    p.seq = C.listen;
    p.len = 0;
    send_ctl(&p);
    uint8_t r = wait_reply(PKT_CONNECT_OK, PKT_REJECT, wait_ms);
    if (r == PKT_REJECT) return -(int)hs_aux;
    if (r != PKT_CONNECT_OK) return 0;
    uint8_t real = (uint8_t)hs_seq;
    if (real < 1 || real > 13) real = ch;
    if (real != ch) set_channel(real);
    if (real != bridge_ch) {
        logf_("the bridge's channel changed: ch %u -> %u (saved)", bridge_ch, real);
        bridge_ch = real;
        state_save();
    }
    pthread_mutex_lock(&M);
    label_dirty = true;
    rx_have_seq = false;  /* the bridge's sequence numbers start from 0 on every connect */
    rx_pkt_cnt = 0;
    fail_streak = 0;
    connected = true;
    my_port = (uint8_t)(hs_aux + 1);
    pthread_mutex_unlock(&M);
    logf_("connected: bridge %02x:%02x:%02x:%02x:%02x:%02x, ch %u -> port %u", bridge[0], bridge[1], bridge[2], bridge[3], bridge[4], bridge[5],
          bridge_ch, hs_aux + 1);
    return 1;
}

static int bridge_connect(void)
{
    uint8_t saved = bridge_ch;
    for (int k = 0; k < 2 && !stop_; k++) {
        int r = try_connect_on(saved, 200);
        if (r) return r;
    }
    logf_("the bridge does not answer on ch %u; searching ch 1-13", saved);
    for (int round = 0; round < 3 && !stop_; round++)
        for (uint8_t ch = 1; ch <= 13 && !stop_; ch++) {
            int r = try_connect_on(ch, 70);
            if (r) return r;
        }
    set_channel(saved);
    return 0;
}

/* ---- MIDI from ALSA into the send queue ---- */
static void on_seq_midi(const uint8_t m[3], void *user)
{
    (void)user;
    if (!midi_len(m[0])) return;
    if (txq_head - txq_tail >= TXQ_LEN) { ST.txq_drop++; return; }
    txq_ent_t *e = &txq[txq_head % TXQ_LEN];
    memcpy(e->m, m, 3);
    e->t_enq = now_us();
    txq_head++;
    ST.midi_in++;
}

/* Send progress: one packet at a time (the same rules as c6TxTask in mimuz_link_client.h) */
static void tx_pump(void)
{
    if (tx_busy) {
        pthread_mutex_lock(&M);
        int done = tx_done;
        pthread_mutex_unlock(&M);
        if (!done) return;
        tx_busy = false;
        if (tx_n == 0) {  /* result of a RETRY */
            if (done == 1) { ST.off_recovered += rq_n; rq_n = 0; }
            else if (now_ms() - rq_since > ENM_RETRY_GIVEUP_MS) { ST.off_giveup += rq_n; rq_n = 0; }
        } else if (done == 2) {
            ST.tx_fail++;
            for (uint8_t k = 0; k < tx_n && rq_n < ENM_RETRY_MAX; k++) {
                const uint8_t *m = tx_buf + ENM_HDR_LEN + 3 * k;
                if (enm_is_note_off(m)) {
                    rq[rq_n].seq = (uint16_t)(tx_seq0 + k);
                    memcpy(rq[rq_n].m, m, 3);
                    rq_n++;
                }
            }
            if (rq_n) { ST.off_retried += rq_n; rq_since = now_ms(); }
        }
    }
    if (!connected) return;
    enm_pkt_t h;
    if (rq_n) {
        enm_pkt_init(&h, PKT_MIDI_RETRY);
        h.len = rq_n;
        h.t_us = (uint32_t)now_us();
        memcpy(tx_buf, &h, ENM_HDR_LEN);
        for (uint8_t k = 0; k < rq_n; k++) {
            uint8_t *q = tx_buf + ENM_HDR_LEN + 5 * k;
            q[0] = rq[k].seq & 0xFF;
            q[1] = rq[k].seq >> 8;
            memcpy(q + 2, rq[k].m, 3);
        }
        tx_n = 0;
        pthread_mutex_lock(&M);
        tx_done = 0;
        pthread_mutex_unlock(&M);
        if (send_pkt(bridge, tx_buf, ENM_HDR_LEN + 5 * rq_n, TAG_MIDI) == TL_OK) tx_busy = true;
        return;
    }
    uint8_t n = 0;
    uint64_t t = now_us(), first_enq = 0;
    while (n < ENM_BATCH_MAX && txq_tail != txq_head) {
        txq_ent_t *e = &txq[txq_tail % TXQ_LEN];
        txq_tail++;
        if (enm_is_note_on(e->m) && noteon_max_age_ms && t - e->t_enq > (uint64_t)noteon_max_age_ms * 1000) { ST.noteon_expired++; continue; }
        if (!n) first_enq = e->t_enq;
        memcpy(tx_buf + ENM_HDR_LEN + 3 * n, e->m, 3);
        n++;
    }
    if (!n) return;
    enm_pkt_init(&h, PKT_MIDI);
    h.len = n;
    h.seq = midi_seq;
    uint64_t waited = t - first_enq;
    h.aux = waited > 0xFFFF ? 0xFFFF : (uint16_t)waited;  /* from input to send [us] */
    h.t_us = (uint32_t)now_us();
    memcpy(tx_buf, &h, ENM_HDR_LEN);
    tx_seq0 = midi_seq;
    midi_seq = (uint16_t)(midi_seq + n);
    tx_n = n;
    pthread_mutex_lock(&M);
    tx_done = 0;
    pthread_mutex_unlock(&M);
    ST.tx_pkts++;
    if (send_pkt(bridge, tx_buf, ENM_HDR_LEN + 3 * n, TAG_MIDI) == TL_OK) {
        tx_busy = true;
    } else {
        pthread_mutex_lock(&M);
        tx_done = 2;  /* not accepted: treat it as not delivered */
        pthread_mutex_unlock(&M);
        tx_busy = true;
    }
}

/* ---- Periodic processing of the main thread (the same rules as loop() in mimuz_link_client.h) ---- */
static void send_label(void)
{
    uint8_t lb[ENM_HDR_LEN + ENM_LABEL_MAX + 1 + ENM_DEVNAME_MAX + 1 + ENM_MODEL_MAX];
    enm_pkt_t h;
    enm_pkt_init(&h, PKT_LABEL);
    size_t n = strlen(C.label), dn = strnlen(dev_name, ENM_DEVNAME_MAX), mn = strlen(C.model);
    h.len = (uint8_t)n;
    h.t_us = (uint32_t)now_us();
    memcpy(lb, &h, ENM_HDR_LEN);
    size_t at = ENM_HDR_LEN;
    memcpy(lb + at, C.label, n); at += n;
    lb[at++] = (uint8_t)dn;
    memcpy(lb + at, dev_name, dn); at += dn;
    lb[at++] = (uint8_t)mn;
    memcpy(lb + at, C.model, mn); at += mn;
    if (send_pkt(bridge, lb, at, 0) == TL_OK) {
        pthread_mutex_lock(&M);
        label_dirty = false;
        pthread_mutex_unlock(&M);
        ST.label_sent++;
    }
}

/* ---- Config commands relayed by the bridge (main thread) ---- */
static void app_load(void)
{
    FILE *f = fopen(app_path, "rb");
    if (!f) return;  /* never written: zeros */
    if (fread(app_buf, 1, APP_SIZE, f) < APP_SIZE) { /* a short file: the rest stays zero */ }
    fclose(f);
}

static bool app_save(void)
{
    char tmp[310];
    snprintf(tmp, sizeof(tmp), "%s.tmp", app_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(app_buf, 1, APP_SIZE, f) == APP_SIZE;
    ok &= fclose(f) == 0;
    if (ok) ok = rename(tmp, app_path) == 0;
    if (ok) app_unsaved = false;
    return ok;
}

static bool parse_uint(const char *str, uint32_t *v)
{
    char *e;
    *v = (uint32_t)strtoul(str, &e, 0);
    return e != str && *e == 0;
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void send_subscribe(void)
{
    enm_pkt_t sp;
    enm_pkt_init(&sp, PKT_SUBSCRIBE);
    sp.aux = C.listen;
    sp.len = 0;
    send_ctl(&sp);
}

/* Runs "<id> <command> ..." and writes the one-line reply into out */
static void cmd_run(char *line, char *out, size_t on)
{
    char *argv[10], *save = NULL;
    const char *id = NULL;
    int argc = 0;
    for (char *t = strtok_r(line, " \t", &save); t; t = strtok_r(NULL, " \t", &save)) {
        if (!id) id = t;
        else if (argc < 10) argv[argc++] = t;
    }
    if (!id) id = "";
    if (!argc) { snprintf(out, on, "@%s err empty", id); return; }
    const char *c = argv[0];
    uint32_t v, off;
    if (!strcmp(c, "info")) {
        snprintf(out, on, "@%s ok name=%s kind=client model=%s fw=%s transport=talink connected=1 port=%u radio_channel=%u "
                 "bridge=%02X:%02X:%02X:%02X:%02X:%02X awake_max_ms=0 radio=talink talink=%s talink_spec=%s talink_wire=%d paired_via=talink label=%s",
                 id, dev_name, C.model, MIMUZ_LINK_VERSION, my_port, bridge_ch, bridge[0], bridge[1], bridge[2], bridge[3], bridge[4], bridge[5],
                 TL_LIB_VERSION, TL_SPEC_VERSION, TL_VERSION, C.label);
    } else if (!strcmp(c, "get")) {
        const char *k = argc > 1 ? argv[1] : "";
        if (!*k) snprintf(out, on, "@%s ok rx_channels=0x%04X noteon_max_age_ms=%u phy_rate=%u label=%s", id, C.listen, noteon_max_age_ms, C.rate, C.label);
        else if (!strcmp(k, "rx_channels")) snprintf(out, on, "@%s ok rx_channels=0x%04X", id, C.listen);
        else if (!strcmp(k, "noteon_max_age_ms")) snprintf(out, on, "@%s ok noteon_max_age_ms=%u", id, noteon_max_age_ms);
        else if (!strcmp(k, "phy_rate")) snprintf(out, on, "@%s ok phy_rate=%u", id, C.rate);
        else if (!strcmp(k, "label")) snprintf(out, on, "@%s ok label=%s", id, C.label);
        else if (!strcmp(k, "model")) snprintf(out, on, "@%s ok model=%s", id, C.model);
        else snprintf(out, on, "@%s err unknown_key", id);
    } else if (!strcmp(c, "set")) {
        if (argc < 3) { snprintf(out, on, "@%s err usage:set_<key>_<value>", id); return; }
        const char *k = argv[1], *a = argv[2];
        if (!strcmp(k, "rx_channels")) {
            if (!strcmp(a, "omni")) v = 0xFFFF;
            else if (!strcmp(a, "none")) v = 0;
            else if (!parse_uint(a, &v) || v > 0xFFFF) { snprintf(out, on, "@%s err bad_value", id); return; }
            C.listen = (uint16_t)v;
            state_save();
            send_subscribe();
            snprintf(out, on, "@%s ok rx_channels=0x%04X", id, C.listen);
        } else if (!strcmp(k, "noteon_max_age_ms")) {
            if (!parse_uint(a, &v) || v > 2000) { snprintf(out, on, "@%s err bad_value", id); return; }
            noteon_max_age_ms = (uint16_t)v;
            state_save();
            snprintf(out, on, "@%s ok noteon_max_age_ms=%u", id, noteon_max_age_ms);
        } else if (!strcmp(k, "label")) {  /* "-" clears it */
            const char *l = strcmp(a, "-") ? a : "";
            if (!enm_label_valid(l)) { snprintf(out, on, "@%s err bad_value:up_to_30_of_A-Z_a-z_0-9_-_.", id); return; }
            snprintf(C.label, sizeof(C.label), "%s", l);
            state_save();
            pthread_mutex_lock(&M);
            label_dirty = true;  /* told to the bridge */
            pthread_mutex_unlock(&M);
            snprintf(out, on, "@%s ok label=%s", id, C.label);
        } else if (!strcmp(k, "phy_rate") || !strcmp(k, "model")) snprintf(out, on, "@%s err read_only", id);  /* rate: --rate */
        else snprintf(out, on, "@%s err unknown_key", id);
    } else if (!strcmp(c, "reset")) {  /* settings back to their defaults (label, registration and application area kept) */
        C.listen = 0;
        noteon_max_age_ms = ENM_NOTEON_MAX_AGE_MS;
        state_save();
        send_subscribe();
        snprintf(out, on, "@%s ok rx_channels=0x%04X noteon_max_age_ms=%u phy_rate=%u label=%s", id, C.listen, noteon_max_age_ms, C.rate, C.label);
    } else if (!strcmp(c, "unpair")) {
        unpair_req = true;
        snprintf(out, on, "@%s ok restarting", id);
    } else if (!strcmp(c, "awake")) {
        if (argc > 1 && (!parse_uint(argv[1], &v) || v)) { snprintf(out, on, "@%s err not_allowed", id); return; }
        snprintf(out, on, "@%s ok awake_ms=0 awake_max_ms=0 idle_sleep_ms=0", id);
    } else if (!strcmp(c, "stat")) {
        snprintf(out, on, "@%s ok midi_in=%u midi_out=%u tx_pkts=%u tx_fail=%u txq_drop=%u noteon_expired=%u", id, ST.midi_in, ST.midi_out,
                 ST.tx_pkts, ST.tx_fail, ST.txq_drop, ST.noteon_expired);
    } else if (!strcmp(c, "app")) {
        const char *sub = argc > 1 ? argv[1] : "";
        if (!*sub) snprintf(out, on, "@%s ok size=%u chunk=%u unsaved=%u", id, APP_SIZE, APP_CHUNK, app_unsaved ? 1 : 0);
        else if (!strcmp(sub, "read")) {
            if (argc != 4) { snprintf(out, on, "@%s err usage:app_read_<offset>_<length>", id); return; }
            if (!parse_uint(argv[2], &off) || !parse_uint(argv[3], &v) || v < 1 || v > APP_CHUNK) { snprintf(out, on, "@%s err bad_value", id); return; }
            if (off + v > APP_SIZE) { snprintf(out, on, "@%s err bad_range", id); return; }
            int at = snprintf(out, on, "@%s ok offset=%u length=%u data=", id, off, v);
            for (uint32_t i = 0; i < v && at + 3 < (int)on; i++) at += snprintf(out + at, on - (size_t)at, "%02X", app_buf[off + i]);
        } else if (!strcmp(sub, "write")) {
            if (argc != 4) { snprintf(out, on, "@%s err usage:app_write_<offset>_<hex>", id); return; }
            size_t hl = strlen(argv[3]);
            if (!parse_uint(argv[2], &off) || hl < 2 || (hl & 1) || hl > 2 * APP_CHUNK) { snprintf(out, on, "@%s err bad_value", id); return; }
            uint32_t n = (uint32_t)(hl / 2);
            if (off + n > APP_SIZE) { snprintf(out, on, "@%s err bad_range", id); return; }
            uint8_t b[APP_CHUNK];
            for (uint32_t i = 0; i < n; i++) {
                int hi = hex_digit(argv[3][2 * i]), lo = hex_digit(argv[3][2 * i + 1]);
                if (hi < 0 || lo < 0) { snprintf(out, on, "@%s err bad_value", id); return; }
                b[i] = (uint8_t)(hi << 4 | lo);
            }
            if (memcmp(app_buf + off, b, n)) {
                memcpy(app_buf + off, b, n);
                app_unsaved = true;
            }
            snprintf(out, on, "@%s ok offset=%u length=%u", id, off, n);
        } else if (!strcmp(sub, "clear")) {
            memset(app_buf, 0, sizeof(app_buf));
            app_unsaved = true;
            snprintf(out, on, "@%s ok size=%u", id, APP_SIZE);
        } else if (!strcmp(sub, "flush")) {
            if (app_unsaved && !app_save()) { snprintf(out, on, "@%s err save_failed", id); return; }
            snprintf(out, on, "@%s ok unsaved=0", id);
        } else snprintf(out, on, "@%s err usage:app_[read|write|clear|flush]", id);
    } else snprintf(out, on, "@%s err unknown_command", id);
}

static void relay_reply(void)
{
    static uint16_t done_seq;
    static uint32_t done_tus;
    static bool have_done;
    static uint8_t rbuf[ENM_HDR_LEN + ENM_CMD_TEXT_MAX + 1];
    static size_t rlen;
    pthread_mutex_lock(&M);
    char line[ENM_CMD_TEXT_MAX + 1];
    memcpy(line, relay_line, sizeof(line));
    uint16_t sq = relay_seq;
    uint32_t tus = relay_tus;
    pthread_mutex_unlock(&M);
    bool again = have_done && sq == done_seq && tus == done_tus;
    if (!again) {
        /* "@<id> <command> ...": run it once (a resend with the same seq and t_us gets the same reply again) */
        char *l = line[0] == '@' ? line + 1 : line;
        char *text = (char *)rbuf + ENM_HDR_LEN;
        char r[512];  /* a reply longer than ENM_CMD_TEXT_MAX is cut, as on the ESP32 client */
        cmd_run(l, r, sizeof(r));
        int len = snprintf(text, ENM_CMD_TEXT_MAX + 1, "%s", r);
        if (len > ENM_CMD_TEXT_MAX) len = ENM_CMD_TEXT_MAX;
        enm_pkt_t h;
        enm_pkt_init(&h, PKT_CMD_REPLY);
        h.len = (uint8_t)len;
        memcpy(rbuf, &h, ENM_HDR_LEN);
        rlen = (size_t)len;
        done_seq = sq; done_tus = tus; have_done = true;
        ST.cmd_relayed++;
        if (C.verbose) logf_("relayed command '%s' -> '%.*s'", line, len, text);
    }
    send_pkt(bridge, rbuf, ENM_HDR_LEN + rlen, 0);
    pthread_mutex_lock(&M);
    relay_pending = false;
    pthread_mutex_unlock(&M);
}

static void periodic(void)
{
    pthread_mutex_lock(&M);
    bool lab = label_dirty, rel = relay_pending;
    uint8_t pc = pending_ch, rj = rt_reject, fs = fail_streak;
    if (pc == bridge_ch) pending_ch = pc = 0;  /* the notice comes twice to be safe; ignore the second one */
    if (pc) pending_ch = 0;
    rt_reject = 0;
    pthread_mutex_unlock(&M);
    if (rel) relay_reply();
    if (lab) send_label();
    if (pc) {
        usleep(40000);  /* wait a little for the bridge to finish moving */
        set_channel(pc);
        logf_("the bridge announced a channel change: ch %u -> %u (saved)", bridge_ch, pc);
        bridge_ch = pc;
        state_save();
        pthread_mutex_lock(&M);
        fail_streak = 0;
        pthread_mutex_unlock(&M);
        ST.ch_switch++;
    }
    if (fs >= 3) {
        logf_("connection lost (no ACK); searching for the bridge");
        pthread_mutex_lock(&M);
        connected = false;
        pthread_mutex_unlock(&M);
        ST.reconnects++;
        int r = bridge_connect();
        if (r == -ENM_REJECT_UNREGISTERED) rj = ENM_REJECT_UNREGISTERED;
        if (r != 1) {
            logf_(r == 0 ? "bridge not found; still searching" : "rejected by the bridge");
            pthread_mutex_lock(&M);
            fail_streak = 3;
            connected = true;  /* keep sending (fail_streak returns to 0 once a packet is delivered) */
            pthread_mutex_unlock(&M);
            usleep(500000);
        }
    }
    pthread_mutex_lock(&M);
    fs = fail_streak;
    pthread_mutex_unlock(&M);
    if (now_ms() - last_tx_ms >= (fs ? 300u : (uint64_t)ENM_KEEPALIVE_MS)) {
        enm_pkt_t p;
        enm_pkt_init(&p, PKT_KEEPALIVE);
        if (send_ctl(&p) != TL_OK) last_tx_ms = now_ms();  /* even if it was not accepted, do not repeat it right away */
    }
    if (rj == ENM_REJECT_UNREGISTERED) {
        logf_("the bridge said 'not registered' -> removing the registration and exiting (pair again with --pair)");
        bridge_ch = 0;
        state_save();
        stop_ = 1;
    } else if (rj) {
        logf_("the bridge said 'no free port'");
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void ping_test(long count)
{
    uint32_t *rtt = calloc((size_t)count, sizeof(uint32_t));
    if (!rtt) return;
    long got = 0, lost = 0;
    for (long i = 0; i < count && !stop_; i++) {
        enm_pkt_t p;
        enm_pkt_init(&p, PKT_PING);
        p.seq = (uint16_t)i;
        pthread_mutex_lock(&M);
        ping_wait = p.seq;
        ping_got = false;
        pthread_mutex_unlock(&M);
        send_ctl(&p);
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 50 * 1000000L;
        dl.tv_sec += dl.tv_nsec / 1000000000L;
        dl.tv_nsec %= 1000000000L;
        pthread_mutex_lock(&M);
        while (!ping_got)
            if (pthread_cond_timedwait(&CV, &M, &dl) == ETIMEDOUT) break;
        if (ping_got) rtt[got++] = ping_rtt;
        else lost++;
        ping_wait = 0xFFFF;
        pthread_mutex_unlock(&M);
        usleep(10000);
    }
    qsort(rtt, (size_t)got, sizeof(uint32_t), cmp_u32);
    if (got) {
#define Q(q) (rtt[(size_t)((got - 1) * (q))] / 1000.0)
        logf_("PING %ld times: PONG %ld, none %ld. round trip (ms): min %.3f p50 %.3f p95 %.3f p99 %.3f max %.3f", got + lost, got, lost, rtt[0] / 1000.0, Q(0.5),
              Q(0.95), Q(0.99), rtt[got - 1] / 1000.0);
#undef Q
    } else {
        logf_("PING %ld times: no PONG", lost);
    }
    free(rtt);
}

static void print_stats(void)
{
    tl_stats_t s;
    tl_get_stats(&s);
    logf_("MIDI in %u (dropped %u, stale Note On %u) out %u | packets sent %u (not delivered %u) received %u (duplicate %u) | "
          "Note Off resent %u recovered %u gave up %u | "
          "RETRY received %u duplicate %u | searched again %u, ch changes %u | ta-link retry %u noack %u | ALSA ignored %u write failed %u",
          ST.midi_in, ST.txq_drop, ST.noteon_expired, ST.midi_out, ST.tx_pkts, ST.tx_fail, ST.rx_pkts, ST.rx_dup, ST.off_retried, ST.off_recovered,
          ST.off_giveup, ST.retry_acc, ST.retry_dup, ST.reconnects, ST.ch_switch, s.tx_retry, s.res_no_ack, SEQ.rx_ignored, SEQ.tx_err);
}

static void on_sig(int s)
{
    (void)s;
    stop_ = 1;
}

static void usage(void)
{
    fprintf(stderr,
            "Usage: mlink-port <if> [--pair] [--state FILE] [--label NAME] [--listen MASK] [--model NAME] [--prefix NAME]\n"
            "                  [--rate N] [--tack US] [--setup] [--rt PRIO] [--hw-retries N] [--ping N] [-v]\n");
}

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] == '-') { usage(); return 2; }
    snprintf(C.ifname, sizeof(C.ifname), "%s", argv[1]);
    snprintf(C.state_path, sizeof(C.state_path), "/var/lib/mimuz-link/port-%s.conf", C.ifname);
    bool pair = false;
    long ping = 0;
    tl_linux_opt_t o = {.ifname = C.ifname, .hw_retries = -1};
    tl_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.net_id = NET_ID;
    cfg.tack_us = 2000;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--pair")) pair = true;
        else if (!strcmp(a, "--setup")) o.setup_if = true;
        else if (!strcmp(a, "-v")) C.verbose = true;
        else if (!v) { usage(); return 2; }
        else if (!strcmp(a, "--state")) { snprintf(C.state_path, sizeof(C.state_path), "%s", v); i++; }
        else if (!strcmp(a, "--label")) {
            if (!enm_label_valid(v)) { fprintf(stderr, "the label must be up to %d characters of A-Z a-z 0-9 - _ .\n", ENM_LABEL_MAX); return 2; }
            snprintf(C.label, sizeof(C.label), "%.30s", v); i++;
        } else if (!strcmp(a, "--model")) {
            if (!enm_model_valid(v)) { fprintf(stderr, "the model must be up to %d characters of A-Z a-z 0-9 - _ .\n", ENM_MODEL_MAX); return 2; }
            snprintf(C.model, sizeof(C.model), "%.16s", v); i++;
        } else if (!strcmp(a, "--prefix")) { snprintf(C.prefix, sizeof(C.prefix), "%s", v); i++; }
        else if (!strcmp(a, "--listen")) { C.listen = (uint16_t)strtoul(v, NULL, 16); C.listen_given = true; i++; }
        else if (!strcmp(a, "--rate")) { C.rate = (uint8_t)atoi(v); i++; }
        else if (!strcmp(a, "--tack")) { cfg.tack_us = (uint32_t)atol(v); i++; }
        else if (!strcmp(a, "--rt")) { o.rt_prio = atoi(v); i++; }
        else if (!strcmp(a, "--hw-retries")) { o.hw_retries = atoi(v); i++; }
        else if (!strcmp(a, "--ping")) { ping = atol(v); i++; }
        else { usage(); return 2; }
    }
    if (C.rate >= ENM_RATE_NUM) C.rate = ENM_RATE_DEFAULT;
    o.tx_rate_500k = enm_rate_500k(C.rate);
    bool label_given = C.label[0] != 0;
    state_load();
    if (label_given || C.listen_given) state_save();
    snprintf(app_path, sizeof(app_path), "%s.app", C.state_path);
    app_load();
    if (!bridge_ch && !pair) { fprintf(stderr, "no bridge registered; pair with --pair (right next to the bridge)\n"); return 1; }

    int e = seqmidi_open(&SEQ, "mimuz-link", "mimuz-link port");
    if (e) { fprintf(stderr, "cannot open the ALSA sequencer (%s)\n", strerror(-e)); return 1; }
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    o.channel = bridge_ch ? bridge_ch : 1;
    cfg.cb.on_recv = on_recv;
    cfg.cb.on_result = on_result;
    cfg.cb.on_event = on_event;
    e = tl_linux_init(&o, &cfg);
    if (e) { fprintf(stderr, "cannot start ta-link (%s)\n", strerror(-e)); seqmidi_close(&SEQ); return 1; }
    tl_set_tack(cfg.tack_us, true);

    /* Device name: prefix + "-" + 11 characters made from the IF's MAC (the same conversion as enm_make_uid on ESP32) */
    uint8_t mac[6] = {0};
    FILE *f;
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/address", C.ifname);
    if ((f = fopen(path, "r"))) {
        unsigned v[6];
        if (fscanf(f, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
            for (int i = 0; i < 6; i++) mac[i] = (uint8_t)v[i];
        fclose(f);
    }
    char uid[12];
    enm_uid_from_mac(mac, uid);
    snprintf(dev_name, sizeof(dev_name), "%.19s-%.11s", C.prefix, uid);  /* 19 + 1 + 11 = ENM_DEVNAME_MAX */
    logf_("mimuz-link %s (ENM_VERSION %d) port, Linux version, radio talink (ta-link %s, spec %s). device name %s, ALSA %d:%d", MIMUZ_LINK_VERSION, ENM_VERSION, TL_LIB_VERSION, TL_SPEC_VERSION, dev_name, SEQ.client,
          SEQ.port);

    int rc = 0;
    if (pair && !pair_scan()) { rc = 1; goto out; }
    tl_peer_add(bridge);
    while (!stop_) {
        int r = bridge_connect();
        if (r == 1) break;
        if (r == -ENM_REJECT_UNREGISTERED) {
            logf_("not registered with the bridge -> registration removed (pair again with --pair)");
            bridge_ch = 0;
            state_save();
            rc = 1;
            goto out;
        }
        logf_(r == 0 ? "bridge not found; searching again in 1 second" : "rejected by the bridge (no free port); trying again in 1 second");
        sleep(1);
    }
    if (ping > 0 && !stop_) ping_test(ping);

    uint64_t last_stat = now_ms();
    struct pollfd pf[2] = {{.fd = SEQ.fd, .events = POLLIN}, {.fd = wake_fd, .events = POLLIN}};
    while (!stop_) {
        int pr = poll(pf, 2, 5);
        if (pr < 0 && errno != EINTR) break;
        if (pf[1].revents & POLLIN) {
            uint64_t x;
            if (read(wake_fd, &x, sizeof(x)) < 0) { /* just woken up */ }
        }
        if (pf[0].revents & POLLIN) seqmidi_read(&SEQ, on_seq_midi, NULL);
        tx_pump();
        periodic();
        tx_pump();
        if (unpair_req) {  /* "unpair": the reply has been sent; forget the bridge and stop (pair again with --pair) */
            usleep(200000);
            logf_("unpaired by a config command -> registration removed (pair again with --pair)");
            bridge_ch = 0;
            state_save();
            rc = 1;
            goto out;
        }
        if (C.verbose && now_ms() - last_stat >= 10000) {
            last_stat = now_ms();
            print_stats();
        }
    }
out:
    print_stats();
    tl_linux_deinit();
    seqmidi_close(&SEQ);
    return rc;
}
