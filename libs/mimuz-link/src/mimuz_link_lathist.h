/*

 mimuz_link_lathist mimuz-link latency histogram helper

 ©2026 by D.F.Mac.@TripArts Music
 Programmed by Claude Code

 ver. history

 - 2026/11/19 : Start Writing
 - 2026/12/23 : Coarser bins above 1 ms (8 KB -> 1 KB per histogram, to free internal RAM on the S3 bridge)

*/
// mimuz-link: latency distribution counter (for statistics and diagnostics)
#pragma once
#include <stdint.h>
#include <string.h>
#include <Print.h>

// ---- latency histogram (+overflow) ----
// Bins: 10us up to 1ms, 50us up to 5ms, 200us up to 20ms, then one overflow bin (256 bins, 1 KB).
// The fine 10us bins keep p50 as before; above 1ms the error of a percentile is at most one bin (<= 5%).
// (Before 2026-12-23 it was 2000 bins of 10us = 8 KB each; the bridge has 8 histograms and too little internal RAM.)
struct LatHist {
  static const int NB = 255;  // bins before the overflow bin
  uint32_t b[NB + 1];
  uint32_t n, mn, mx;
  uint64_t sum;
  LatHist() { reset(); }
  void reset() {
    memset(b, 0, sizeof(b));
    n = 0; mn = UINT32_MAX; mx = 0; sum = 0;
  }
  static uint32_t bin(uint32_t us) {
    if (us < 1000) return us / 10;                     // 0..99
    if (us < 5000) return 100 + (us - 1000) / 50;      // 100..179
    if (us < 20000) return 180 + (us - 5000) / 200;    // 180..254
    return NB;                                         // overflow
  }
  static uint32_t upper(uint32_t i) {  // upper edge of bin i [us]
    if (i < 100) return (i + 1) * 10;
    if (i < 180) return 1000 + (i - 99) * 50;
    return 5000 + (i - 179) * 200;
  }
  void add(uint32_t us) {
    b[bin(us)]++;
    n++; sum += us;
    if (us < mn) mn = us;
    if (us > mx) mx = us;
  }
  // p in [0,1]. returns bin upper edge [us] (conservative, never above max)
  uint32_t pct(double p) const {
    if (!n) return 0;
    uint32_t target = (uint32_t)(p * n + 0.999999);
    if (target < 1) target = 1;
    uint32_t c = 0;
    for (int i = 0; i <= NB; i++) {
      c += b[i];
      if (c >= target) {
        if (i == NB) return mx;
        uint32_t u = upper((uint32_t)i);
        return u < mx ? u : mx;
      }
    }
    return mx;
  }
  // div: 2 prints RTT/2
  void print(Print &o, const char *name, uint32_t div = 1) const {
    if (!n) { o.printf("%s: no data\n", name); return; }
    auto ms = [&](uint32_t us) { return us / 1000.0 / div; };
    o.printf("%s: n=%lu  min=%.3f  p50=%.3f  p95=%.3f  p99=%.3f  p99.9=%.3f  max=%.3f  avg=%.3f [ms]\n",
             name, (unsigned long)n, ms(mn), ms(pct(0.50)), ms(pct(0.95)), ms(pct(0.99)), ms(pct(0.999)), ms(mx),
             (double)sum / n / 1000.0 / div);
  }
};
