// The transmit power, in quarter dBm. Boards like the ESP32-S3-Zero cannot connect above a power that differs from one
// to the next, so a new value is only kept once the Wi-Fi has come back and held with it, and the board's own network
// never uses more than SAFE: whoever sets up the board has to get in. No hardware here: see test/tx_power_test.cpp.
#pragma once
#include <stdint.h>

struct TxPower {
  static constexpr int8_t SAFE = 34;                             // 8.5 dBm
  static constexpr uint32_t HOLD = 5000, GIVE_UP = 15000;        // ms
  enum Do { NOTHING, JOIN, SAVE };                               // JOIN: leave the Wi-Fi and join it again with `now`
  int8_t saved = SAFE, now = SAFE, wanted = 0;                   // wanted: the value on trial, or 0
  bool running = false, held = false; uint32_t since = 0, heldSince = 0;

  void load(int8_t q) { saved = now = q; }
  bool trying() const { return wanted; }
  void ask(int8_t q) { wanted = q; running = false; }
  void joining(uint32_t t) { since = t; held = false; }          // the looking around is over, it joins from here on
  void ownNetwork() { if (now > SAFE) now = SAFE; }              // and stays there until the next start or a new value
  Do step(uint32_t t, bool joined) {
    if (!wanted) return NOTHING;
    if (!running) { running = true; now = wanted; joining(t); return JOIN; }
    if (!joined) held = false; else if (!held) { held = true; heldSince = t; }
    if (held && t - heldSince >= HOLD) { saved = now; wanted = 0; return SAVE; }
    if (!held && t - since >= GIVE_UP) { now = saved; wanted = 0; return JOIN; }
    // comes and goes: that is no Wi-Fi either
    if (t - since >= 2 * GIVE_UP) { now = saved; wanted = 0; return JOIN; }
    return NOTHING;
  }
};
