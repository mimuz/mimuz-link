/*

 mimuz_link_proto mimuz-link packet format and shared constants

 ©2026 by D.F.Mac.@TripArts Music
 Programmed by Claude Code

 ver. history

 - 2026/11/19 : Start Writing
 - 2026/11/21 : Hand packets to the radio under the Wi-Fi driver's global lock (enm_radio_send)
 - 2026/11/22 : Set the radio retry limit (enm_retry_set)
 - 2026/11/22 : Client label (PKT_LABEL)
 - 2026/11/23 : Stop the build on an esp32 core other than the verified one (MIMUZ_LINK_ALLOW_UNTESTED_CORE)
 - 2026/11/23 : Client model (what kind of device a client is), sent with the label
 - 2026/11/30 : Idle sleep for clients that mostly send (PKT_POWER, PKT_POWER_OK)
 - 2026/12/20 : Experimental radio backend chosen at build time (MIMUZ_LINK_TRANSPORT_TALINK, mimuz_link_tl.h)
 - 2026/12/22 : Packet format and protocol constants moved to mimuz_link_wire.h (platform-free, shared with Linux)
 - 2026/12/23 : The radio of this build (MIMUZ_LINK_RADIO) and its versions in "info" (enm_print_radio)
 - 2027/01/01 : Sending ta-lslt messages over ESP-NOW (MIMUZ_LINK_LSLT)

*/
// mimuz-link: ESP32 part of the protocol definitions (shared by client and bridge)
// The packet format and protocol constants are in mimuz_link_wire.h (the same on every platform); this file adds the
// ESP-NOW / Wi-Fi driver specific parts. Device-specific (application) logic is not included.
#pragma once
#include <stdint.h>
#include <string.h>
#include <Print.h>
#include <esp_now.h>
#include <atomic>
#include <Arduino.h>

// The library uses parts of the esp32 core and ESP-IDF that are not public API: esp_wifi_internal_set_retry_counter
// (declared here, so a changed signature would still compile and link), the Wi-Fi driver lock g_osi_funcs_p
// (esp_private/wifi_os_adapter.h), and the TinyUSB interface hooks of the Arduino core (bridge). They may change in any
// core release without notice, so the build stops on a core other than the verified one. To try another core anyway,
// define MIMUZ_LINK_ALLOW_UNTESTED_CORE (with arduino-cli:
// --build-property "compiler.cpp.extra_flags=-DMIMUZ_LINK_ALLOW_UNTESTED_CORE"); it then only warns.
#if !defined(ESP_ARDUINO_VERSION)
#error "mimuz-link: needs the esp32 Arduino core 3.3.8"
#elif ESP_ARDUINO_VERSION != ESP_ARDUINO_VERSION_VAL(3, 3, 8)
#if defined(MIMUZ_LINK_ALLOW_UNTESTED_CORE)
#warning "mimuz-link: built with an esp32 core other than the verified 3.3.8 (MIMUZ_LINK_ALLOW_UNTESTED_CORE)"
#else
#error "mimuz-link: verified only with esp32 core 3.3.8; install it (arduino-cli core install esp32:esp32@3.3.8) or define MIMUZ_LINK_ALLOW_UNTESTED_CORE"
#endif
#endif

#include <esp_private/wifi_os_adapter.h>
#include "mimuz_link_wire.h"  // packet format and protocol constants (platform-free)
#if defined(MIMUZ_LINK_LSLT)
#include "mimuz_link_lslt.h"  // optional: ta-lslt on the same radio (only with MIMUZ_LINK_LSLT)
#endif
#include "mimuz_link_tl.h"  // experimental radio backend (only with MIMUZ_LINK_TRANSPORT_TALINK)

// The radio this firmware was built for (ENM_RADIO_*). It does not change at run time: a client that fell back to
// BLE-MIDI still reports it
#if defined(MIMUZ_LINK_TRANSPORT_TALINK)
#define MIMUZ_LINK_RADIO ENM_RADIO_TALINK
#else
#define MIMUZ_LINK_RADIO ENM_RADIO_ESPNOW
#endif
// "info" fields about the radio: radio=<espnow|talink>, and with ta-link the versions of the ta-link implementation,
// of the specification it implements and of its wire format
static inline void enm_print_radio(Print &o) {
  o.printf(" radio=%s", enm_radio_name(MIMUZ_LINK_RADIO));
#if defined(MIMUZ_LINK_TRANSPORT_TALINK)
  o.printf(" talink=%s talink_spec=%s talink_wire=%d", TL_LIB_VERSION, TL_SPEC_VERSION, TL_VERSION);
#endif
}

// Trial (2026-12-23, for measuring the delay of ESP-NOW's own encryption): MLINK_ESPNOW_ENCRYPT encrypts every unicast
// peer with a fixed test key (LMK; the PMK stays the ESP-NOW default). Broadcasts cannot be encrypted in ESP-NOW and stay clear.
// ESP-NOW drops an encrypted frame from a MAC that is not an encrypted peer, so the bridge adds the clients listed in
// MLINK_ENC_PEERS at start and never removes them; pairing a new client does not work in this build. Not for release.
#if defined(MLINK_ESPNOW_ENCRYPT) && !defined(MIMUZ_LINK_TRANSPORT_TALINK)
static const uint8_t ENM_TEST_LMK[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
static inline void enm_peer_crypt(esp_now_peer_info_t &pi) {
  static const uint8_t bc[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  if (memcmp(pi.peer_addr, bc, 6) == 0) return;
  pi.encrypt = true;
  memcpy(pi.lmk, ENM_TEST_LMK, 16);
}
#ifndef MLINK_ENC_PEERS
#define MLINK_ENC_PEERS {0xCC, 0x8D, 0xA2, 0xF2, 0xC0, 0x68}
#endif
static const uint8_t ENM_ENC_PEERS[][6] = {MLINK_ENC_PEERS};
static inline bool enm_enc_keep(const uint8_t *mac) {
  for (size_t i = 0; i < sizeof(ENM_ENC_PEERS) / 6; i++)
    if (memcmp(ENM_ENC_PEERS[i], mac, 6) == 0) return true;
  return false;
}
static esp_err_t enmEncAddErr = -1;
static inline void enm_enc_add_peers() {
  for (size_t i = 0; i < sizeof(ENM_ENC_PEERS) / 6; i++) {
    if (esp_now_is_peer_exist(ENM_ENC_PEERS[i])) continue;
    esp_now_peer_info_t pi = {};
    memcpy(pi.peer_addr, ENM_ENC_PEERS[i], 6);
    pi.ifidx = WIFI_IF_STA;
    enm_peer_crypt(pi);
    enmEncAddErr = esp_now_add_peer(&pi);
  }
}
#define ENM_ENCRYPT_NAME "+ccmp"
#else
static inline void enm_peer_crypt(esp_now_peer_info_t &) {}
static inline bool enm_enc_keep(const uint8_t *) { return false; }
static inline void enm_enc_add_peers() {}
#define ENM_ENCRYPT_NAME ""
#endif

// Detecting and recovering from a stalled radio driver:
//   If the send-complete callback (which should arrive whether or not delivery succeeded) is missing ENM_STALL_TIMEOUTS times
//   in a row, ESP-NOW is restarted. If it happens again within ENM_STALL_WIFI_WINDOW_MS of that restart, Wi-Fi is restarted too.
//   Restarts are never done at intervals shorter than ENM_STALL_BACKOFF_MS.
#define ENM_STALL_TIMEOUTS 5
#define ENM_STALL_BACKOFF_MS 5000
#define ENM_STALL_WIFI_WINDOW_MS 30000
//   If the driver refuses every packet (NO_MEM) for 1 s, restarting ESP-NOW or Wi-Fi does not help, so the Wi-Fi driver is
//   torn down and initialized again right away.
//   If no send-complete callback at all arrives between restarts, the restarts escalate and are retried after
//   ENM_STALL_RETRY_MS instead of ENM_STALL_BACKOFF_MS: after ENM_STALL_REINIT_AFTER such restarts in a row the Wi-Fi driver
//   is initialized again, and after ENM_STALL_REBOOT_AFTER the device itself is restarted.
//   Initializing the driver again after a real stall loses some internal memory, so when less than ENM_STALL_HEAP_MIN bytes
//   of internal memory are free the device is restarted instead.
#define ENM_STALL_RETRY_MS 1000
#define ENM_STALL_REINIT_AFTER 1
#define ENM_STALL_REBOOT_AFTER 3
#define ENM_STALL_HEAP_MIN 24000
// Determine which packet type a send-complete callback refers to. Returns 0 if unknown.
// Only fixed positions in the sent frame are examined. An ESP-NOW frame is the 24-byte 802.11 header followed by
// 15 bytes [category 1][OUI 3][random 4][element ID 1][length 1][OUI 3][type 1][version 1], then the sent data.
// (Searching for magic and ver instead would misdetect when the 4 random bytes happen to match; about 1 in 20,000.)
// With the experimental backend (mimuz_link_tl.h) the callback's data is the packet itself.
#if defined(MIMUZ_LINK_TRANSPORT_TALINK)
#define ENM_CB_OFF 0
#define ENM_CB_MIN 3
#else
#define ENM_CB_OFF (24 + 15)
#define ENM_CB_MIN (15 + 3)
#endif
static inline uint8_t enm_cb_type(const esp_now_send_info_t *info) {
  if (!info || !info->data || info->data_len < ENM_CB_MIN) return 0;
  const uint8_t *d = info->data + ENM_CB_OFF;
  if (d[0] == ENM_MAGIC && d[1] == ENM_VERSION) return d[2];
  return 0;
}

// ---- Handing a packet to the radio ----
// esp_now_send() puts the frame on the Wi-Fi driver's transmit cache queue without holding the driver's global lock, while
// the driver task takes frames off that queue under the lock. When the two meet, the frame (and every later one) can be
// lost from the queue: no send-complete notification ever comes, the driver soon refuses everything (NO_MEM), and only
// initializing the driver again recovers it. Sending is therefore done under the same lock. The lock is recursive and is
// always taken before the ESP-NOW lock (as esp_now_send() itself does), so the order of the two locks never inverts.
// While the driver is torn down and initialized again (the lock is deleted and created again), nothing is sent:
// call enm_radio_block() before tearing down and enm_radio_unblock() after ESP-NOW is up again.
extern "C" {
extern void *g_wifi_global_lock;
extern wifi_osi_funcs_t *g_osi_funcs_p;
}
static volatile bool enmSendLock = true;  // diagnostic: false = call esp_now_send() without the lock
static std::atomic<int> enmSendUsers{0};
static std::atomic<bool> enmRadioDown{false};
static esp_err_t IRAM_ATTR enm_radio_send(const uint8_t *mac, const uint8_t *d, size_t n) {
  enmSendUsers++;
  if (enmRadioDown) {
    enmSendUsers--;
    return ESP_ERR_ESPNOW_NOT_INIT;
  }
#if defined(MIMUZ_LINK_TRANSPORT_TALINK)
  // The experimental backend does not use the ESP-NOW cache queue, and its own lock is taken before the driver's:
  // holding the driver's lock here would invert that order
  void *lk = nullptr;
#else
  void *lk = enmSendLock ? g_wifi_global_lock : nullptr;
#endif
  if (lk) g_osi_funcs_p->_mutex_lock(lk);
  esp_err_t e = esp_now_send(mac, d, n);
  if (lk) g_osi_funcs_p->_mutex_unlock(lk);
  enmSendUsers--;
  return e;
}
// Stop new sends and wait (up to 100 ms) for sends in progress to finish
static void enm_radio_block() {
  enmRadioDown = true;
  uint32_t t0 = millis();
  while (enmSendUsers.load() > 0 && millis() - t0 < 100) vTaskDelay(1);
}
static void enm_radio_unblock() { enmRadioDown = false; }

// ---- Radio retry limit ----
// The radio sends the frames handed to it one after another. While it retries a frame that is not acknowledged (a far
// peer), the frames behind it wait, so one undelivered frame can hold up every other peer for 10-20 ms.
// The Wi-Fi library keeps its retry limits in lmacConfMib (byte 21 = frames below the RTS threshold, which all ESP-NOW
// frames are; byte 20 = longer frames) and sets them with esp_wifi_internal_set_retry_counter(short, long), the same on
// the ESP32-S3 and the ESP32-C6. Neither is in the public headers. The limit is read again on every failed attempt, so
// a change applies at once. Reinitializing the Wi-Fi driver brings back the library's value (32).
extern "C" uint8_t lmacConfMib[];
extern "C" esp_err_t esp_wifi_internal_set_retry_counter(uint8_t src, uint8_t lrc);
static uint8_t enmRetryDefShort = 0, enmRetryDefLong = 0;  // the library's values, read on the first call
static inline uint8_t enm_retry_short() { return lmacConfMib[21]; }
static inline uint8_t enm_retry_long() { return lmacConfMib[20]; }
// limit = 0: the library's values. Call it first after Wi-Fi has started, before anything else changes the limits
static void enm_retry_set(uint8_t limit) {
  if (!enmRetryDefShort && !enmRetryDefLong) { enmRetryDefShort = lmacConfMib[21]; enmRetryDefLong = lmacConfMib[20]; }
  if (limit) esp_wifi_internal_set_retry_counter(limit, limit);
  else esp_wifi_internal_set_retry_counter(enmRetryDefShort, enmRetryDefLong);
}

// ---- PHY rate (esp_now_set_peer_rate_config) ----
// Index meanings and enm_rate_name() are in mimuz_link_wire.h
static inline esp_err_t enm_apply_rate(const uint8_t *mac, uint8_t i) {
  esp_now_rate_config_t c;
  memset(&c, 0, sizeof(c));
  switch (i) {
    case 1:  c.phymode = WIFI_PHY_MODE_11G; c.rate = WIFI_PHY_RATE_6M; break;
    case 2:  c.phymode = WIFI_PHY_MODE_11G; c.rate = WIFI_PHY_RATE_24M; break;
    case 3:  c.phymode = WIFI_PHY_MODE_HT20; c.rate = WIFI_PHY_RATE_MCS4_LGI; break;
    default: c.phymode = WIFI_PHY_MODE_11B; c.rate = WIFI_PHY_RATE_1M_L; break;
  }
  return esp_now_set_peer_rate_config(mac, &c);
}

#if defined(MIMUZ_LINK_LSLT) && !defined(MIMUZ_LINK_TRANSPORT_TALINK)
// ---- ta-lslt messages over ESP-NOW (mimuz_link_lslt.h) ----
// The broadcast peer is added when it is missing: restarting the radio and pairing remove it
static bool mlslt_tx(const uint8_t *b, size_t n) {
  static const uint8_t all[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  if (enmRadioDown) return false;
  if (!esp_now_is_peer_exist(all)) {
    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, all, 6);
    p.ifidx = WIFI_IF_STA;
    if (esp_now_add_peer(&p) != ESP_OK) return false;
    enm_apply_rate(all, 1);  // 11g 6M; the default of 1M takes much longer
  }
  return enm_radio_send(all, b, n) == ESP_OK;
}
// The send-complete callback also reports these frames; they must not count as a packet of mimuz-link
static inline bool mlslt_sent(const esp_now_send_info_t *info) {
  return info && info->data && info->data_len >= ENM_CB_MIN + 1 && mlslt_is(info->data + ENM_CB_OFF, 4);
}
#endif

// ---- Device-unique ID (11 characters) ----
// The conversion is enm_uid_from_id8() in mimuz_link_wire.h; here it is fed with the chip's ID.
// esp_efuse_mac_get_default() writes 8 bytes on chips with an EUI-64 (ESP32-C6), so the buffer must be 8 bytes.
#include <esp_mac.h>
static inline void enm_make_uid(char out[12]) {
  uint8_t b[8] = {0};
  esp_efuse_mac_get_default(b);  // b[0..5] = MAC; on chips with an EUI-64 also b[6..7]
  enm_uid_from_id8(b, out);
}
