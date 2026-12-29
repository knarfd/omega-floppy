// What the LED of the board shows. No hardware here: test/led_test.cpp prints it on a PC.
// Every state also differs in how it blinks, for whoever cannot tell red from green.
#pragma once
#include <stdint.h>

namespace Led {
struct State { bool wifi, online, refused, ejected, reading, writing, updating; };       // refused: wrong password, or no folder
struct Color { uint8_t r, g, b; bool operator==(const Color &o) const { return r == o.r && g == o.g && b == o.b; } };
static constexpr Color OFF{0, 0, 0}, RED{255, 0, 0}, GREEN{0, 255, 0}, BLUE{0, 0, 255}, YELLOW{255, 150, 0}, WHITE{160, 160, 160};
static inline Color color(const State &s, uint32_t ms) {
  if (s.updating) return WHITE;                                  // stands still: the board is busy with nothing else
  if (s.writing) return ms / 100 % 2 ? RED : OFF;                // quick: do not switch off now
  if (!s.wifi) return ms / 700 % 2 ? BLUE : OFF;                 // slow
  if (!s.online) return s.refused && ms / 250 % 2 ? OFF : YELLOW;
  if (s.ejected) return ms % 3000 < 80 ? GREEN : OFF;            // a flash now and then
  if (s.reading) return ms / 60 % 2 ? GREEN : OFF;
  return GREEN;
}
// level: 0 off, 1 dim, 2 bright
static inline Color dimmed(Color c, uint8_t level) {
  const int d = level == 1 ? 24 : 4;
  return level ? Color{(uint8_t)(c.r / d), (uint8_t)(c.g / d), (uint8_t)(c.b / d)} : OFF;
}
}
