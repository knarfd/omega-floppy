// g++ -std=c++17 -Wall -o /tmp/led netstick/test/led_test.cpp && /tmp/led     one line for each state, 50 ms for each letter
#include <cstdio>
#include "../led.h"
int main() {
  using namespace Led;
  const struct { const char *name; State s; } all[] = {
    {"no Wi-Fi", {0, 0, 0, 0, 0, 0, 0}}, {"no server", {1, 0, 0, 0, 0, 0, 0}}, {"wrong password", {1, 0, 1, 0, 0, 0, 0}}, {"ready", {1, 1, 0, 0, 0, 0, 0}},
    {"reading", {1, 1, 0, 0, 1, 0, 0}}, {"writing", {1, 1, 0, 0, 1, 1, 0}}, {"writing, server lost", {1, 0, 0, 0, 0, 1, 0}}, {"ejected", {1, 1, 0, 1, 0, 0, 0}}, {"update", {1, 1, 0, 0, 0, 0, 1}}};
  for (auto &a : all) {
    printf("%-22s", a.name);
    for (uint32_t t = 0; t < 3500; t += 50) { const Color c = dimmed(color(a.s, t), 1); putchar(c == OFF ? '.' : c.r && c.g && c.b ? 'W' : c.r && c.g ? 'Y' : c.r ? 'R' : c.g ? 'G' : 'B'); }
    puts("");
  }
}
