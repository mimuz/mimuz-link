/*

 mimuz_link_tl experimental radio backend: run mimuz-link over the open 802.11 transport (provisional name ta-link)

 ©2026 by D.F.Mac.@TripArts Music
 Programmed by Claude Code

 ver. history

 - 2026/12/20 : Start Writing (experiment for comparing ESP-NOW and the open transport in long runs; not for release)
 - 2026/12/23 : Hot path in IRAM; trial encryption with Ascon-AEAD128 (MLTL_CRYPT, MLTL_CRYPT_ACK)
 - 2026/12/23 : MLTL_CRYPT uses the SEC of the ta-link core (spec 0.1.5) instead of its own framing; MLTL_CRYPT_ACK removed
 - 2026/12/24 : ta-link 0.1.1 (spec 0.1.8, wire version 1); no change in this file but comments

*/
// Selected at build time with MIMUZ_LINK_TRANSPORT_TALINK (with arduino-cli:
// --build-property "compiler.cpp.extra_flags=-DMIMUZ_LINK_TRANSPORT_TALINK" and --libraries <the ta_link Arduino library>).
// Without it this file does nothing and mimuz-link uses ESP-NOW as before.
//
// How it works: the ESP-NOW calls the library makes (esp_now_init/send/add_peer/...) are replaced by macros with the
// functions below, which keep the ESP-NOW behaviour the library relies on:
//   - unicast sends ask for an acknowledgement; the send-complete callback reports SUCCESS when it arrives and FAIL when
//     the transport gave up (MLTL_RETRIES resends, MLTL_TACK_US apart). Broadcast sends report SUCCESS once handed over.
//   - a send that is not accepted returns an error and gets no callback (TL_ERR_FULL / the driver refusing -> NO_MEM).
//   - the callback's info->data points at the packet itself (not at an 802.11 frame), see ENM_CB_OFF.
// Differences, by design of this experiment:
//   - the PHY rate is the same for every peer (11g 6M, the library's default); esp_now_set_peer_rate_config is ignored.
//   - the radio never sleeps: esp_now_set_wake_window is ignored (the transport has no sleep yet).
//   - the radio retry limit (enm_retry_set) does not apply: the transport sends broadcast frames and retries in software.
//   - promiscuous mode belongs to the transport while it runs; the channel survey gets every frame through a hook.
#pragma once
#if defined(MIMUZ_LINK_TRANSPORT_TALINK)
#include <esp_wifi.h>
#include <esp_now.h>
#include <ta_link.h>
#include <ta_link_esp32.h>

#ifndef MLTL_RETRIES
#define MLTL_RETRIES 3        // software resends per unicast packet
#endif
#ifndef MLTL_HW_ACK
#define MLTL_HW_ACK 1  // trial: confirm unicast data with the hardware ACK (TL_F_HA) and a batched ta-link ACK; all devices must run the same build
#endif
#ifndef MLTL_TL_EXP
#define MLTL_TL_EXP 32  // ta-link backend: 32 = receive through the net80211 category-127 hook (ESP32 HAL only). The frame format is that of the ta-link library (TL_VERSION); all devices must have the same wire version
#endif
#ifndef MLTL_TACK_ADAPTIVE
#define MLTL_TACK_ADAPTIVE 1  // learn the wait from the measured round trip per peer (an S3 answers more slowly than a C6)
#endif
#ifndef MLTL_TACK_US
#define MLTL_TACK_US 800      // time to wait for the acknowledgement
#endif
#define MLTL_NET_ID 0x4D4C    // network ID of mimuz-link on the transport
#define MLTL_RING 32          // packets remembered for the send-complete callback (more than TL_MAX_INFLIGHT)
#define MLTL_PEERS 24

static esp_now_send_cb_t mltlSendCb = nullptr;
static esp_now_recv_cb_t mltlRecvCb = nullptr;
static volatile bool mltlStarted = false, mltlUp = false;
static uint8_t mltlMac[6];
static uint8_t mltlPeer[MLTL_PEERS][6];
static bool mltlPeerUsed[MLTL_PEERS];
struct mltl_slot_t {
  uint8_t mac[6];
  volatile bool sync;  // inside tl_send(): a TX_FAIL now is reported by the return value, not by the callback
  uint8_t len;
  uint8_t data[ESP_NOW_MAX_DATA_LEN];
};
static mltl_slot_t mltlSlot[MLTL_RING];
static std::atomic<uint32_t> mltlTag{0};
static wifi_promiscuous_cb_t mltlSniffCb = nullptr;
static uint32_t mltlSniffMask = 0;
// Counters for the experiment (printed by mltl_print_stats)
static volatile uint32_t mltlStall = 0, mltlClockBack = 0, mltlUnresp = 0, mltlResp = 0, mltlRejFull = 0, mltlRejTx = 0;
static volatile uint32_t mltlRefused = 0, mltlPeerRestart = 0, mltlPeerBusy = 0;
static const uint8_t MLTL_BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
// The functions on every send and receive are placed in IRAM, like MLINK_HOT in the bridge and the client
// (MLINK_HOT is not defined yet when this file is included by the client). Flash code on this path cost the S3
// about 30 us per round trip in the measurement firmware (reports/survey/ascon_meas_01.md, 2026-12-23).
#ifndef MIMUZ_LINK_NO_IRAM
#define MLTL_HOT IRAM_ATTR
#else
#define MLTL_HOT
#endif

// ---- Trial: ta-link SEC (spec 0.1.5, section 10) with Ascon-AEAD128 (MLTL_CRYPT=1) ----
// Every individually added peer requires protection (tl_peer_set_sec). The core sets up a session with a handshake,
// then protects DATA and the T-ACKs (counter, replay protection, rekeying are done by the core). Broadcast frames
// stay unprotected (the spec has no group keys); they reach mimuz-link as before.
// Until the session is set up (about one round trip after the peer is added), a unicast send is refused with
// TL_ERR_NOSESSION. Within MLTL_SEC_WAIT_MS of adding the peer it is reported as NO_MEM, so that the library hands
// the packet over again 1 ms later; after that (a peer without SEC or out of reach) as an error, so that the packet
// is dropped and the radio is not restarted (the library restarts it after 1 s of NO_MEM). The core tries a new
// handshake at most once a second while sends are refused.
// The key is a fixed test key shared by every device (MLTL_CRYPT_KEY); key distribution is outside ta-link.
// The initialization (p12) for the next frames is computed in advance by a low-priority task (tl_sec_idle).
// All devices must run a build with the same setting.
#ifndef MLTL_CRYPT
#define MLTL_CRYPT 0
#endif
#ifndef MLTL_CRYPT_TAG
#define MLTL_CRYPT_TAG 8  // 8 = suite 0x01 (64-bit tag), 16 = suite 0x02
#endif
#ifndef MLTL_CRYPT_KEY
#define MLTL_CRYPT_KEY {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}
#endif
#ifndef MLTL_CRYPT_KEY_ID
#define MLTL_CRYPT_KEY_ID 1
#endif
#ifndef MLTL_SEC_WAIT_MS
#define MLTL_SEC_WAIT_MS 100  // more than the handshake's own limit (4 tries 10 ms apart)
#endif
#if MLTL_CRYPT
#if !TL_SEC
#error "MLTL_CRYPT needs the ta-link core built with TL_SEC"
#endif
static const uint8_t mltlKey[16] = MLTL_CRYPT_KEY;
static TaskHandle_t mltlPreTask = nullptr;
static volatile uint32_t mltlNoSess = 0, mltlNoSessDrop = 0, mltlSecUp = 0, mltlSecFail = 0;
static uint32_t mltlSecT[MLTL_PEERS];  // millis() when protection was set for the peer
static void mltl_pre_task(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    tl_sec_idle();
  }
}
static void MLTL_HOT mltl_pre_kick() {
  if (mltlPreTask) xTaskNotifyGive(mltlPreTask);
}
static tl_err_t mltl_sec_on(const uint8_t *mac) {
  tl_sec_opt_t o;
  memset(&o, 0, sizeof(o));
  o.required = true;
  o.suite = MLTL_CRYPT_TAG == 16 ? TL_SEC_SUITE_ASCON_T128 : TL_SEC_SUITE_ASCON_T64;
  o.key_id = MLTL_CRYPT_KEY_ID;
  memcpy(o.key, mltlKey, 16);
  return tl_peer_set_sec(mac, &o);
}
#endif  // MLTL_CRYPT

static int MLTL_HOT mltl_peer_find(const uint8_t *mac) {
  for (int i = 0; i < MLTL_PEERS; i++)
    if (mltlPeerUsed[i] && memcmp(mltlPeer[i], mac, 6) == 0) return i;
  return -1;
}

static void MLTL_HOT mltl_on_recv(const uint8_t src[6], const uint8_t *d, size_t n, const tl_rx_info_t *info, void *) {
  esp_now_recv_cb_t cb = mltlRecvCb;
  if (!mltlUp || !cb) return;
  wifi_pkt_rx_ctrl_t rc;
  memset(&rc, 0, sizeof(rc));
  rc.rssi = info->rssi;
  uint8_t s[6], t[6];
  memcpy(s, src, 6);
  memcpy(t, info->to_me ? mltlMac : MLTL_BCAST, 6);
  esp_now_recv_info_t ri = {s, t, &rc};
  cb(&ri, d, (int)n);
#if MLTL_CRYPT
  if (info->sec) mltl_pre_kick();
#endif
}

static void MLTL_HOT mltl_on_result(uint32_t tag, tl_result_t r, const tl_tx_info_t *, void *) {
  mltl_slot_t &sl = mltlSlot[tag % MLTL_RING];
  if (r == TL_R_TX_FAIL && sl.sync) return;
  esp_now_send_cb_t cb = mltlSendCb;
  if (!cb) return;
  bool ok = r == TL_R_DELIVERED || r == TL_R_SENT;
  esp_now_send_info_t si;
  memset(&si, 0, sizeof(si));
  si.des_addr = sl.mac;
  si.src_addr = mltlMac;
  si.ifidx = WIFI_IF_STA;
  si.data = sl.data;
  si.data_len = sl.len;
  si.rate = WIFI_PHY_RATE_6M;
  si.tx_status = ok ? WIFI_SEND_SUCCESS : WIFI_SEND_FAIL;
  cb(&si, ok ? ESP_NOW_SEND_SUCCESS : ESP_NOW_SEND_FAIL);
}

static void mltl_on_event(tl_event_t ev, const void *, void *) {
  switch (ev) {
    case TL_EV_STALL_SUSPECTED: mltlStall++; break;
    case TL_EV_CLOCK_BACK: mltlClockBack++; break;
    case TL_EV_PEER_UNRESPONSIVE: mltlUnresp++; break;
    case TL_EV_PEER_RESPONSIVE: mltlResp++; break;
    case TL_EV_TX_REFUSED: mltlRefused++; break;  // mimuz-link restarts the radio itself on NO_MEM lasting 1 s
    case TL_EV_PEER_RESTARTED: mltlPeerRestart++; break;
    case TL_EV_PEER_BUSY: mltlPeerBusy++; break;
#if MLTL_CRYPT
    case TL_EV_SEC_ESTABLISHED: mltlSecUp++; mltl_pre_kick(); break;
    case TL_EV_SEC_FAILED: mltlSecFail++; break;
#endif
    default: break;
  }
}

static esp_err_t mltl_init() {
  if (!mltlStarted) {
    tl_esp32_opt_t o;
    memset(&o, 0, sizeof(o));
    uint8_t ch = 0;
    wifi_second_chan_t sc;
    esp_wifi_get_channel(&ch, &sc);
    o.channel = (ch >= 1 && ch <= 13) ? ch : 1;
    o.phymode = WIFI_PHY_MODE_11G;
    o.rate = WIFI_PHY_RATE_6M;
    o.exp = MLTL_TL_EXP;
    tl_config_t c;
    memset(&c, 0, sizeof(c));
    c.net_id = MLTL_NET_ID;
    c.tack_us = MLTL_TACK_US;
    c.tack_adaptive = MLTL_TACK_ADAPTIVE;
    c.hw_ack = MLTL_HW_ACK;
    c.unresp_after = 8;  // only counted for the statistics; mimuz-link keeps its own policy
    c.cb.on_recv = mltl_on_recv;
    c.cb.on_result = mltl_on_result;
    c.cb.on_event = mltl_on_event;
    if (tl_esp32_start(&o, &c) != ESP_OK) return ESP_ERR_ESPNOW_INTERNAL;
    esp_wifi_get_mac(WIFI_IF_STA, mltlMac);
#if MLTL_CRYPT
    if (!mltlPreTask) xTaskCreate(mltl_pre_task, "ascon_pre", 3072, nullptr, 2, &mltlPreTask);
#endif
    mltlStarted = true;
  } else if (tl_esp32_rearm() != ESP_OK) {  // after the Wi-Fi driver was restarted
    return ESP_ERR_ESPNOW_INTERNAL;
  }
  mltlUp = true;
  return ESP_OK;
}

// ESP-NOW forgets its peers when it stops; the library adds them again after starting
static esp_err_t mltl_deinit() {
  mltlUp = false;
  if (mltlStarted) tl_esp32_pause(true);  // no transmission while the library restarts Wi-Fi (mltl_init resumes)
  for (int i = 0; i < MLTL_PEERS; i++) {
    if (!mltlPeerUsed[i]) continue;
    if (memcmp(mltlPeer[i], MLTL_BCAST, 6) != 0) tl_peer_del(mltlPeer[i]);
    mltlPeerUsed[i] = false;
  }
  return ESP_OK;
}

static esp_err_t mltl_register_send_cb(esp_now_send_cb_t cb) { mltlSendCb = cb; return ESP_OK; }
static esp_err_t mltl_register_recv_cb(esp_now_recv_cb_t cb) { mltlRecvCb = cb; return ESP_OK; }
static esp_err_t mltl_set_wake_window(uint16_t) { return ESP_OK; }
static esp_err_t mltl_set_peer_rate_config(const uint8_t *, esp_now_rate_config_t *) { return ESP_OK; }
static bool mltl_is_peer_exist(const uint8_t *mac) { return mac && mltl_peer_find(mac) >= 0; }

static esp_err_t mltl_add_peer(const esp_now_peer_info_t *pi) {
  if (!mltlUp) return ESP_ERR_ESPNOW_NOT_INIT;
  if (!pi) return ESP_ERR_ESPNOW_ARG;
  if (mltl_peer_find(pi->peer_addr) >= 0) return ESP_ERR_ESPNOW_EXIST;
  for (int i = 0; i < MLTL_PEERS; i++) {
    if (mltlPeerUsed[i]) continue;
    if (memcmp(pi->peer_addr, MLTL_BCAST, 6) != 0) {
      if (tl_peer_add(pi->peer_addr) != TL_OK) return ESP_ERR_ESPNOW_FULL;
#if MLTL_CRYPT
      mltlSecT[i] = millis();
      // starts the handshake. Never fall back to unprotected frames: more peers than TL_SEC_MAX_PEERS are refused
      if (mltl_sec_on(pi->peer_addr) != TL_OK) {
        tl_peer_del(pi->peer_addr);
        return ESP_ERR_ESPNOW_FULL;
      }
#endif
    }
    memcpy(mltlPeer[i], pi->peer_addr, 6);
    mltlPeerUsed[i] = true;
    return ESP_OK;
  }
  return ESP_ERR_ESPNOW_FULL;
}

static esp_err_t mltl_del_peer(const uint8_t *mac) {
  int i = mac ? mltl_peer_find(mac) : -1;
  if (i < 0) return ESP_ERR_ESPNOW_NOT_FOUND;
  if (memcmp(mac, MLTL_BCAST, 6) != 0) tl_peer_del(mac);
  mltlPeerUsed[i] = false;
  return ESP_OK;
}

static esp_err_t MLTL_HOT mltl_send(const uint8_t *mac, const uint8_t *d, size_t n) {
  if (!mltlUp) return ESP_ERR_ESPNOW_NOT_INIT;
  if (!d || n == 0 || n > ESP_NOW_MAX_DATA_LEN) return ESP_ERR_ESPNOW_ARG;
  bool bc = !mac || memcmp(mac, MLTL_BCAST, 6) == 0;
  if (!bc && mltl_peer_find(mac) < 0) return ESP_ERR_ESPNOW_NOT_FOUND;
  uint32_t tag = mltlTag++;
  mltl_slot_t &sl = mltlSlot[tag % MLTL_RING];
  memcpy(sl.mac, bc ? MLTL_BCAST : mac, 6);
  memcpy(sl.data, d, n);
  sl.len = (uint8_t)n;
  sl.sync = true;
  tl_send_opt_t o = {!bc, MLTL_RETRIES, 0, tag, false};
  tl_err_t e = tl_send(bc ? nullptr : mac, d, n, &o);
  sl.sync = false;
#if MLTL_CRYPT
  if (!bc) mltl_pre_kick();
#endif
  switch (e) {
    case TL_OK: return ESP_OK;
#if MLTL_CRYPT
    case TL_ERR_NOSESSION: {
      int i = mltl_peer_find(mac);
      if (i >= 0 && millis() - mltlSecT[i] < MLTL_SEC_WAIT_MS) { mltlNoSess++; return ESP_ERR_ESPNOW_NO_MEM; }
      mltlNoSessDrop++;
      return ESP_ERR_ESPNOW_INTERNAL;
    }
#endif
    case TL_ERR_FULL: mltlRejFull++; return ESP_ERR_ESPNOW_NO_MEM;
    case TL_ERR_TX: mltlRejTx++; return ESP_ERR_ESPNOW_NO_MEM;
    case TL_ERR_SIZE: case TL_ERR_ARG: return ESP_ERR_ESPNOW_ARG;
    default: return ESP_ERR_ESPNOW_INTERNAL;
  }
}

// Promiscuous mode is the transport's own receiver while it runs; the channel survey sees every frame through a hook
static esp_err_t mltl_set_promiscuous_rx_cb(wifi_promiscuous_cb_t cb) {
  if (!mltlStarted) return esp_wifi_set_promiscuous_rx_cb(cb);
  mltlSniffCb = cb;
  return ESP_OK;
}
static esp_err_t mltl_set_promiscuous_filter(const wifi_promiscuous_filter_t *f) {
  if (!mltlStarted) return esp_wifi_set_promiscuous_filter(f);
  mltlSniffMask = f ? f->filter_mask : 0;
  return ESP_OK;
}
static esp_err_t mltl_set_promiscuous(bool en) {
  if (!mltlStarted) return esp_wifi_set_promiscuous(en);
  return tl_esp32_set_sniffer(en ? mltlSniffCb : nullptr, mltlSniffMask);
}

// Statistics of one peer in one line (since connected; "L" = since the transport first saw the peer).
// Kept under the 250-byte limit of a relayed reply.
static void mltl_peer_fields(Print &o, const uint8_t *mac) {
  tl_peer_stats_t l, c;
  if (tl_peer_stats(mac, &l, &c) != TL_OK) {
    o.print(" peer=none");
    return;
  }
  tl_peer_info_t pi;
  memset(&pi, 0, sizeof(pi));
  tl_peer_info(mac, &pi);
  uint32_t h4 = 0;
  for (int k = 3; k < TL_HIST_N; k++) h4 += c.hist[k];
  o.printf(" mac=%02X:%02X sent=%lu ok1=%lu deliv=%lu noack=%lu exp=%lu txf=%lu h=%lu/%lu/%lu/%lu rx=%lu dup=%lu rssi=%d/%d/%d"
           " unresp=%u rst=%u Lsent=%lu Lok1=%lu Lnoack=%lu Lunresp=%u Lrst=%u tack=%lu sec=%u/%02X",
           mac[4], mac[5], (unsigned long)c.sent, (unsigned long)c.first_ok, (unsigned long)c.deliv, (unsigned long)c.noack,
           (unsigned long)c.expired, (unsigned long)c.txfail, (unsigned long)c.hist[0], (unsigned long)c.hist[1],
           (unsigned long)c.hist[2], (unsigned long)h4, (unsigned long)c.rx_data, (unsigned long)c.rx_dup, c.rssi_min,
           c.rssi_avg, c.rssi_max, c.unresp_count, c.restarts, (unsigned long)l.sent, (unsigned long)l.first_ok,
           (unsigned long)l.noack, l.unresp_count, l.restarts, (unsigned long)pi.tack_us, (unsigned)pi.sec_state, pi.sec_session);
}

// The first registered peer (for a client: the bridge). nullptr if none
static const uint8_t *mltl_first_peer() {
  for (int i = 0; i < MLTL_PEERS; i++)
    if (mltlPeerUsed[i] && memcmp(mltlPeer[i], MLTL_BCAST, 6) != 0) return mltlPeer[i];
  return nullptr;
}

// The newest events in one line: "n=<total> <t_s>:<event>:<value> ..." (event numbers: tl_event_t)
static void mltl_print_events(Print &o, size_t max) {
  tl_log_entry_t lg[TL_LOG_N];
  uint32_t total = 0;
  size_t n = tl_event_log(lg, max < TL_LOG_N ? max : TL_LOG_N, &total);
  o.printf(" n=%lu", (unsigned long)total);
  for (size_t i = 0; i < n; i++)
    o.printf(" %lu.%lu:%u:%lu", (unsigned long)(lg[i].t_us / 1000000u), (unsigned long)((lg[i].t_us / 100000u) % 10u),
             lg[i].ev, (unsigned long)lg[i].val);
}

// One line of transport statistics (appended to the statistics output of the bridge and the client),
// then one line per peer ("tlp:")
static void mltl_print_stats(Print &o) {
  tl_stats_t s;
  tl_get_stats(&s);
  tl_esp32_stats_t h;
  tl_esp32_get_stats(&h);
  o.printf("tl: tx=%lu retry=%lu acks=%lu rx=%lu dup=%lu deliv=%lu noack=%lu txfail=%lu full=%lu/%lu rej=%lu/%lu "
           "drv_api_err=%lu drv_fail=%lu stall=%lu clock_back=%lu/%lu unresp=%lu/%lu\n",
           (unsigned long)s.tx_data, (unsigned long)s.tx_retry, (unsigned long)s.tx_ack, (unsigned long)s.rx_data,
           (unsigned long)s.rx_dup, (unsigned long)s.res_delivered, (unsigned long)s.res_no_ack,
           (unsigned long)s.res_tx_fail, (unsigned long)s.full_window, (unsigned long)s.full_pool,
           (unsigned long)mltlRejFull, (unsigned long)mltlRejTx, (unsigned long)h.tx_api_err, (unsigned long)h.tx_fail,
           (unsigned long)mltlStall, (unsigned long)s.clock_back, (unsigned long)h.clock_back, (unsigned long)mltlUnresp,
           (unsigned long)mltlResp);
  o.printf("tl2: refused=%lu peer_restart=%lu peer_busy=%lu busy_defer=%lu drv_restarts=%lu heap=%lu/%lu events=",
           (unsigned long)mltlRefused, (unsigned long)mltlPeerRestart, (unsigned long)mltlPeerBusy, (unsigned long)s.busy_defer,
           (unsigned long)h.restarts, (unsigned long)h.heap_before, (unsigned long)h.heap_after);
  mltl_print_events(o, 6);
  o.print("\n");
#if MLTL_CRYPT
  o.printf("tlsec: tag=%d tx=%lu rx=%lu auth_fail=%lu replay=%lu unprot_drop=%lu no_session=%lu/%lu/%lu hs=%lu/%lu/%lu resp=%lu"
           " up=%lu fail=%lu pre=%lu/%lu\n",
           MLTL_CRYPT_TAG, (unsigned long)s.sec_tx, (unsigned long)s.sec_rx, (unsigned long)s.sec_auth_fail,
           (unsigned long)s.sec_replay, (unsigned long)s.sec_unprot_drop, (unsigned long)s.sec_no_session,
           (unsigned long)mltlNoSess, (unsigned long)mltlNoSessDrop, (unsigned long)s.sec_hs_start, (unsigned long)s.sec_hs_ok, (unsigned long)s.sec_hs_fail,
           (unsigned long)s.sec_resp_ok, (unsigned long)mltlSecUp, (unsigned long)mltlSecFail, (unsigned long)s.sec_pre_hit,
           (unsigned long)s.sec_pre_miss);
#endif
  o.printf("tldbg: rx_ack=%lu nomatch=%lu nonode=%lu lagmax=%lu late_age=%lu noack_dt=%lu hw_ack=%lu/%lu hw_false=%lu late_loss=%lu ack_agg=%lu/%lu pa=%lu roc=%lu/%lu/%lu/%lu/%lu\n", (unsigned long)s.rx_ack,
           (unsigned long)s.rx_ack_nomatch, (unsigned long)s.rx_ack_nonode, (unsigned long)s.dbg_lag_max,
           (unsigned long)s.dbg_late_age, (unsigned long)s.dbg_noack_dt, (unsigned long)s.hw_ack_ok,
           (unsigned long)s.hw_ack_fail, (unsigned long)s.hw_false_ok, (unsigned long)s.hw_late_loss,
           (unsigned long)s.ack_agg_tx, (unsigned long)s.ack_agg_seqs, (unsigned long)s.ack_pa,
           (unsigned long)h.roc_rx, (unsigned long)h.roc_rx_all, (unsigned long)h.roc_done, (unsigned long)h.roc_err, (unsigned long)h.roc_seen_promisc);
  for (int i = 0; i < MLTL_PEERS; i++) {
    if (!mltlPeerUsed[i] || memcmp(mltlPeer[i], MLTL_BCAST, 6) == 0) continue;
    o.print("tlp:");
    mltl_peer_fields(o, mltlPeer[i]);
    o.print("\n");
  }
}

#define esp_now_init mltl_init
#define esp_now_deinit mltl_deinit
#define esp_now_register_send_cb mltl_register_send_cb
#define esp_now_register_recv_cb mltl_register_recv_cb
#define esp_now_set_wake_window mltl_set_wake_window
#define esp_now_set_peer_rate_config mltl_set_peer_rate_config
#define esp_now_is_peer_exist mltl_is_peer_exist
#define esp_now_add_peer mltl_add_peer
#define esp_now_del_peer mltl_del_peer
#define esp_now_send mltl_send
#define esp_wifi_set_promiscuous_rx_cb mltl_set_promiscuous_rx_cb
#define esp_wifi_set_promiscuous_filter mltl_set_promiscuous_filter
#define esp_wifi_set_promiscuous mltl_set_promiscuous
#if MLTL_CRYPT
#define MLINK_TRANSPORT_NAME "ta-link+sec"
#else
#define MLINK_TRANSPORT_NAME "ta-link"
#endif
#else
#define MLINK_TRANSPORT_NAME "esp-now"
#endif
