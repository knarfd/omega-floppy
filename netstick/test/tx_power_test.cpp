// g++ -std=c++17 -Wall -o /tmp/tx netstick/test/tx_power_test.cpp && /tmp/tx     a board that connects up to `limit`, no higher
#include <cstdio>
#include <cstdlib>
#include "../tx_power.h"
static int bad = 0;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); bad += !ok; }
struct Board {
  TxPower p; int limit; uint32_t t; bool joined = true, shaky = false; int flash; uint32_t joinAt = 0, off = 0;
  Board(int saved, int limit, uint32_t t = 100000) : limit(limit), t(t), flash(saved) { p.load(saved); joined = saved <= limit; }
  void run(uint32_t ms) {
    for (uint32_t e = t + ms; t != e; t += 2) {
      if (joinAt && t == joinAt) { joined = p.now <= limit; joinAt = 0; }
      if (shaky && p.now > p.saved) joined = t / 1500 % 2;
      const auto d = p.step(t, joined);
      if (d == TxPower::SAVE) flash = p.saved;
      if (d == TxPower::JOIN) { joined = false; t += 2500; e += 2500; p.joining(t); joinAt = t + 2000; }   // looks around, then joins
      if (!joined) off += 2;
    }
  }
};
int main() {
  { Board b(34, 52); b.p.ask(44); check(b.p.trying(), "a trial shows at once"); b.run(6000); check(b.flash == 34, "nothing is kept before it has held"); b.run(6000);
    check(b.joined && b.flash == 44 && b.p.now == 44 && !b.p.trying(), "a value that works is kept"); }
  { Board b(34, 52); b.p.ask(60); b.run(40000); check(b.joined && b.flash == 34 && b.p.now == 34 && !b.p.trying(), "one that does not goes back to the old one");
    printf("     without Wi-Fi for %u s\n", b.off / 1000); check(b.off < 25000, "and before a computer gives up on its stick (30 s)"); }
  { Board b(44, 52); b.p.ask(60); b.run(40000); check(b.joined && b.flash == 44 && b.p.now == 44, "the old one can be a raised one"); }
  { Board b(34, 80); b.shaky = true; b.p.ask(60); b.run(60000); check(b.joined && b.flash == 34 && b.p.now == 34, "a Wi-Fi that comes and goes does not count"); }
  { Board b(34, 60); b.p.ask(66); b.run(5000); b.p.ask(44); b.run(40000); check(b.joined && b.flash == 44, "a second value during a trial takes over"); }
  { Board b(78, 52); check(!b.joined, "a start with a value that is too high"); b.p.ownNetwork(); check(b.p.now == 34 && b.p.saved == 78, "the own network is at the safe value"); }
  { TxPower p; p.load(20); p.ownNetwork(); check(p.now == 20, "a lower one is left alone"); }
  { Board b(34, 52, 0xFFFFFFFFu - 4001); b.p.ask(44); b.run(20000); check(b.joined && b.flash == 44, "while the clock starts over"); }
  { Board b(34, 52, 0xFFFFFFFFu - 4001); b.p.ask(60); b.run(40000); check(b.joined && b.flash == 34, "and back, too"); }
  puts(bad ? "FAILED" : "ALL PASS"); return bad;
}
