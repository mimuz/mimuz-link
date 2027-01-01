/*

 mimuz_link_lslt ta-lslt (shared clock and timelines) next to mimuz-link on the same radio

 ©2026 by D.F.Mac.@TripArts Music
 Programmed by Claude Code

 ver. history

 - 2027/01/01 : Start Writing

*/
// Optional. Built only with MIMUZ_LINK_LSLT (for arduino-cli: --build-property "compiler.cpp.extra_flags=-DMIMUZ_LINK_LSLT" and
// --libraries <the folder of the ta_lslt Arduino library>), with ESP-NOW and with ta-link. Without it nothing changes.
//
// The devices of a group agree on a clock and on timelines (a position that runs on every device). They talk to each other
// directly with group addressed frames on the channel of mimuz-link; the bridge is a member like any other and passes nothing on.
// The messages are told apart from the packets of mimuz-link by their first 4 octets.
//
//   mlink::begin(cfg);
//   if (mlink::lsltBegin("my-show")) mlink::lsltFollow(1);   // false: the client is on BLE-MIDI, or the name is not valid
//   ...
//   mlink::lsltStart(1, 200000);                              // timeline 1 starts in 200 ms, on all devices that follow it
//   double us; if (mlink::lsltPosition(1, us)) ...            // where it is now
//
// All functions can be called from any task (not from an interrupt). The task that does the work runs below the tasks of mimuz-link,
// so MIDI goes first. It starts after the channel is known; a client follows the bridge to another channel, and so does this.
// A client that sleeps when idle (setIdleSleep) does not hear the others while it sleeps.
// Sizes: about 12.5 KB RAM and 4 KB for the task. LSLT_MAX_TIMELINES etc. (lslt.h) have to be given as a compiler flag for everything,
// not as a #define in the sketch: the library is compiled separately.
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <atomic>
#include <esp_random.h>
#include <esp_timer.h>
#include <lslt.h>

#ifndef MIMUZ_LINK_LSLT_PRIORITY
#define MIMUZ_LINK_LSLT_PRIORITY 2  // below all tasks of mimuz-link, above loop()
#endif

// Time from the send call until the frame leaves, at 6 Mbit/s: close to the shortest that occurs, which is with MIDI on the same radio.
// If it is too large, measurements are lost and joining takes long. Same values as in the links of the ta_lslt library
#if defined(CONFIG_IDF_TARGET_ESP32C6)
#define MLSLT_TX_DELAY_US 290
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
#define MLSLT_TX_DELAY_US 515
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
#define MLSLT_TX_DELAY_US 460
#else
#define MLSLT_TX_DELAY_US 0
#endif

static bool mlslt_tx(const uint8_t *b, size_t n);  // in mimuz_link_proto.h (ESP-NOW) or mimuz_link_tl.h (ta-link)

#define MLSLT_QUEUE 16  // a power of 2
static struct { int64_t t; uint16_t len; uint8_t b[LSLT_MAX_MESSAGE]; } mlsltQ[MLSLT_QUEUE];
static std::atomic<uint32_t> mlsltHead{0}, mlsltTail{0};  // the Wi-Fi task writes, the ta-lslt task reads
static volatile uint32_t mlsltLost = 0, mlsltTxErr = 0;
static TaskHandle_t mlsltTask = nullptr;

static inline bool mlslt_is(const uint8_t *d, size_t n) {
  return n >= 4 && d[0] == LSLT_ORG_0 && d[1] == LSLT_ORG_1 && d[2] == LSLT_ORG_2 && d[3] == LSLT_PROTOCOL;
}
// Called for every received packet, in the Wi-Fi task. true = it was a message of ta-lslt (also when it is not in use here)
static bool IRAM_ATTR mlslt_input(const uint8_t *d, size_t n, int64_t t) {
  if (!mlslt_is(d, n)) return false;
  if (!mlsltTask || n > LSLT_MAX_MESSAGE) return true;
  uint32_t h = mlsltHead.load(std::memory_order_relaxed);
  if (h - mlsltTail.load(std::memory_order_acquire) >= MLSLT_QUEUE) { mlsltLost++; return true; }
  auto &q = mlsltQ[h % MLSLT_QUEUE];
  q.t = t;
  q.len = (uint16_t)n;
  memcpy(q.b, d, n);
  mlsltHead.store(h + 1, std::memory_order_release);
  xTaskNotifyGive(mlsltTask);
  return true;
}

namespace mlink {

static lslt_t lsltNode;
static SemaphoreHandle_t lsltMux = nullptr;
typedef void (*LsltEventFn)(const lslt_event_t &ev);
static LsltEventFn lsltEventCb = nullptr;
struct LsltLock {  // recursive: the event handler may call the functions below
  bool ok;
  LsltLock() : ok(lsltMux != nullptr) { if (ok) xSemaphoreTakeRecursive(lsltMux, portMAX_DELAY); }
  ~LsltLock() { if (ok) xSemaphoreGiveRecursive(lsltMux); }
};
static void lsltRun(void *) {
  for (;;) {
    int64_t next;
    {
      LsltLock l;
      uint32_t t = mlsltTail.load(std::memory_order_relaxed);
      while (t != mlsltHead.load(std::memory_order_acquire)) {
        auto &q = mlsltQ[t % MLSLT_QUEUE];
        lslt_receive(&lsltNode, 0, q.b, q.len, q.t);
        mlsltTail.store(++t, std::memory_order_release);
      }
      next = lslt_poll(&lsltNode);
    }
    int64_t d = next - esp_timer_get_time();
    ulTaskNotifyTake(pdTRUE, d > 50000 ? pdMS_TO_TICKS(50) : d > 1000 ? pdMS_TO_TICKS(d / 1000) : 1);
  }
}

// Events (joined, timeline changed, ...; lslt.h). Set it before lsltBegin(). Called from the ta-lslt task or from the function that
// caused the event; do not wait in it
static void onLsltEvent(LsltEventFn cb) { lsltEventCb = cb; }

// Call once after begin(). group: 1 to 16 octets, the same on all devices that belong together
static bool lsltBegin(const char *group) {
  if (mlsltTask || WiFi.getMode() != WIFI_STA) return false;
  lslt_config_t c = {};
  c.group = group;
  c.now = [](void *) -> int64_t { return esp_timer_get_time(); };
  c.random = [](void *) -> uint64_t { return (uint64_t)esp_random() << 32 | esp_random(); };
  c.on_event = [](void *, const lslt_event_t *ev) { if (lsltEventCb) lsltEventCb(*ev); };
  if (!lslt_init(&lsltNode, &c)) return false;
  lslt_link_config_t k = {};
  k.send = [](void *, const uint8_t *b, size_t n, unsigned) -> bool { bool ok = mlslt_tx(b, n); if (!ok) mlsltTxErr++; return ok; };
  k.tx_delay_us = MLSLT_TX_DELAY_US;
  k.max_len = 250;
  if (lslt_add_link(&lsltNode, &k) < 0) return false;
  if (!lsltMux && !(lsltMux = xSemaphoreCreateRecursiveMutex())) return false;
  // On the bridge the Wi-Fi task runs on core 0 and the MIDI tasks on core 1: stay on core 0. The other chips have one core
  return xTaskCreatePinnedToCore(lsltRun, "mlink_lslt", 4096, NULL, MIMUZ_LINK_LSLT_PRIORITY, &mlsltTask, 0) == pdPASS;
}
// After a change: send it at once
static bool lsltWake(bool ok) { if (ok && mlsltTask) xTaskNotifyGive(mlsltTask); return ok; }

// Timelines have a number (1 or more). Only followed ones can be changed and read
static bool lsltFollow(uint32_t timeline) { LsltLock l; return l.ok && lslt_follow(&lsltNode, timeline); }
static void lsltUnfollow(uint32_t timeline) { LsltLock l; if (l.ok) lslt_unfollow(&lsltNode, timeline); }
static bool lsltStart(uint32_t timeline, int64_t delayUs) { LsltLock l; return l.ok && lsltWake(lslt_start(&lsltNode, timeline, delayUs)); }
static bool lsltStop(uint32_t timeline, int64_t delayUs) { LsltLock l; return l.ok && lsltWake(lslt_stop(&lsltNode, timeline, delayUs)); }
static bool lsltChange(uint32_t timeline, int64_t delayUs, uint8_t unit, int64_t position, int32_t rate, bool newRun) {
  LsltLock l;
  return l.ok && lsltWake(lslt_change(&lsltNode, timeline, delayUs, unit, position, rate, newRun));
}
static bool lsltState(uint32_t timeline, lslt_state_t &out) { LsltLock l; return l.ok && lslt_get_state(&lsltNode, timeline, &out); }
// localUs: a time of esp_timer_get_time(), also in the future; -1 = now
static bool lsltPosition(uint32_t timeline, double &out, int64_t localUs = -1) {
  LsltLock l;
  return l.ok && lslt_position(&lsltNode, timeline, localUs < 0 ? esp_timer_get_time() : localUs, &out);
}
static bool lsltJoined() { LsltLock l; return l.ok && lslt_joined(&lsltNode); }
static bool lsltStatus(lslt_status_t &out) { LsltLock l; if (!l.ok) return false; lslt_get_status(&lsltNode, &out); return true; }

// The config command "lslt"
static void lsltPrint(const char *id, Print &o) {
  lslt_status_t s;
  if (!lsltStatus(s)) { o.printf("@%s ok lslt=off\n", id); return; }
  o.printf("@%s ok lslt=on joined=%d peers=%d err_us=%.0f delay_us=%.0f since_ms=%ld rate_ppm=%.1f measured=%lu adopted=%lu rx=%lu lost=%lu tx_err=%lu stack=%u\n", id, s.joined, s.peers,
           s.last_error_us, s.last_total_us, (long)(s.since_measured < 0 ? -1 : s.since_measured / 1000), s.rate_ppm, (unsigned long)s.measured, (unsigned long)s.adopted,
           (unsigned long)mlsltHead.load(), (unsigned long)mlsltLost, (unsigned long)mlsltTxErr, mlsltTask ? (unsigned)uxTaskGetStackHighWaterMark(mlsltTask) : 0u);
}

}  // namespace mlink
