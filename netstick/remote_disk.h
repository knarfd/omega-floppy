// The disk of server/omega_stick_server.py over the network, with a memory for what was read and is about to be.
// No hardware here: test/nbd_bridge.cpp runs this very file on a PC, with a real Linux using the disk.
//
// Requests go out without waiting for the answers of the ones before; the answers come in the same order. So the
// network is busy all the time, and reading ahead costs no extra time.
//   host's task   read(), write(): wait for what they need, send requests
//   net's task    run(): connects, receives
#pragma once
#include <stdint.h>
#include <string.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <chrono>

struct Link {                        // a TCP connection; sends come from another task than receives, and close() waits for them
  virtual bool open() = 0;
  virtual bool send(const void *p, size_t n) = 0;                // all of it, or false
  virtual bool receive(void *p, size_t n, uint32_t ms) = 0;       // all of it within this time
  virtual int wait(uint32_t ms) = 0;                             // 1: something has come, 0: not yet, -1: broken
  virtual void shut() = 0;                                       // from any task: makes the others fail
  virtual void close() = 0;
  virtual void hmac(const uint8_t *nonce, uint8_t out[32]) = 0;  // SHA-256 with the password
};

class RemoteDisk {
public:
  static constexpr uint32_t SECTOR = 512, PER = 64, BLOCK = SECTOR * PER;
  static constexpr int MOST = 60, AHEAD = 8, QUEUE = 16;
  enum Error : uint8_t { NONE, NO_SERVER, WRONG_KEY, NO_FOLDER, LOST };
  struct Stats { volatile uint32_t blocks = 0, hits = 0, written = 0, reconnects = 0, failures = 0, slowest = 0, bytes = 0; } stats;

  volatile bool online = false;      // connected, and it is the disk that the host knows
  volatile uint32_t sectors = 0, files = 0;
  volatile bool readonly = false;
  volatile Error error = NONE;
  std::function<void()> ready;       // a new disk is there: the host may see it

  explicit RemoteDisk(Link &l) : link(l) {}
  bool add(uint8_t *mem) { if (count == MOST) return false; piece[count++].mem = mem; return true; }     // a block of memory
  int memory() const { return count; }

  // Forget this disk and get a new one: the server looks at its folder again. The host must not be using it.
  void renew(const uint8_t id[8]) {
    std::lock_guard<std::mutex> l(m);
    memcpy(session, id, 8);
    begun = false; online = false; wanted = true;
    link.shut();
    clear();
    change.notify_all();
  }

  bool read(uint32_t lba, uint32_t n, uint8_t *to) {
    if (lba >= sectors || n > sectors - lba) return false;
    while (n) {
      const uint32_t k = lba % PER, part = n < PER - k ? n : PER - k;
      if (!copy(lba / PER, k, part, to)) { stats.failures = stats.failures + 1; return false; }
      lba += part; n -= part; to += part * SECTOR;
    }
    return true;
  }

  // One request of up to 256 sectors. True: the server has it.
  bool write(uint32_t lba, uint32_t n, const uint8_t *from) {
    if (readonly || !n || n > 256 || lba >= sectors || n > sectors - lba) return false;
    const auto end = Clock::now() + std::chrono::seconds(20);
    std::unique_lock<std::mutex> l(m);
    for (;;) {
      // a block on its way was read before this, but would arrive after it
      if (!change.wait_until(l, end, [&] { return !begun || (online && queued < QUEUE && !coming(lba, n)); })) break;
      if (!begun) break;
      const uint32_t mine = epoch;
      const Head h = {'W', 0, (uint16_t)n, lba, n * SECTOR};
      push({'W', -1, Clock::now()});
      const uint32_t number = sent;
      for (uint32_t i = 0; i < n; i++) if (Piece *p = find((lba + i) / PER)) memcpy(p->mem + (lba + i) % PER * SECTOR, from + i * SECTOR, SECTOR);
      // Not under the lock: the server may be waiting for us to take an answer before it takes this.
      // Only the host's task sends, so nothing can come in between.
      l.unlock();
      const bool out = link.send(&h, sizeof h) && link.send(from, n * SECTOR);
      l.lock();
      if (!out && epoch == mine) link.shut();
      if (!change.wait_until(l, end, [&] { return epoch != mine || (int32_t)(done - number) >= 0; })) { link.shut(); break; }
      if (epoch != mine) continue;   // the connection broke: writing it twice does no harm
      if (lastStatus) break;
      stats.written = stats.written + n;
      return true;
    }
    for (uint32_t b = lba / PER; b <= (lba + n - 1) / PER; b++) if (Piece *p = find(b)) if (p->state == READY) p->state = FREE;      // they hold what the server has not
    stats.failures = stats.failures + 1;
    return false;
  }

  // For the net's task, for ever. up: there is a network.
  template <class Up, class Sleep> void run(Up up, Sleep sleep) {
    for (;;) {
      if (!up() || !wanted) { sleep(100); continue; }
      if (!connect()) { sleep(1000); continue; }
      receive();
      broken();
      link.close();
      if (wanted && begun) error = LOST;
    }
  }

private:
  using Clock = std::chrono::steady_clock;
  struct Head { uint8_t what, status; uint16_t count; uint32_t lba, size; };
  static_assert(sizeof(Head) == 12, "as it goes over the network");
  enum State : uint8_t { FREE, COMING, READY };
  struct Piece { State state = FREE; uint32_t block = 0, used = 0; uint8_t *mem = nullptr; } piece[MOST];
  struct Request { char what; int piece; Clock::time_point at; } queue[QUEUE];

  Link &link;
  std::mutex m; std::condition_variable change;
  int count = 0;
  uint32_t turn = 0, epoch = 0, sent = 0, done = 0;
  int first = 0, queued = 0;
  uint8_t session[8] = {}, lastStatus = 0;
  volatile bool wanted = false, begun = false;           // begun: the host may have seen this disk
  uint32_t expected = 0, ahead = 1;                       // the block that comes next when the host reads on

  Piece *find(uint32_t b) { for (int i = 0; i < count; i++) if (piece[i].state != FREE && piece[i].block == b) return &piece[i]; return nullptr; }
  bool coming(uint32_t lba, uint32_t n) {
    for (uint32_t b = lba / PER; b <= (lba + n - 1) / PER; b++) if (Piece *p = find(b)) if (p->state == COMING) return true;
    return false;
  }
  void push(Request r) { queue[(first + queued) % QUEUE] = r; queued++; sent++; }
  void clear() { for (int i = 0; i < count; i++) piece[i].state = FREE; first = queued = 0; done = sent; epoch++; expected = 0; ahead = 1; }

  // Have this block come, if it is not here. Nothing happens when there is no room. The lock is held.
  void want(uint32_t b, uint32_t keep) {
    if (find(b) || !online || queued >= QUEUE - 1 || b >= (sectors + PER - 1) / PER) return;
    int k = -1;
    for (int i = 0; i < count; i++) {
      if (piece[i].state == FREE) { k = i; break; }
      if (piece[i].state == READY && piece[i].block != keep && (k < 0 || (int32_t)(piece[i].used - piece[k].used) < 0)) k = i;
    }
    if (k < 0) return;
    const uint32_t lba = b * PER, left = sectors - lba;
    const Head h = {'R', 0, (uint16_t)(left < PER ? left : PER), lba, 0};
    piece[k].state = COMING; piece[k].block = b; piece[k].used = ++turn;
    push({'R', k, Clock::now()});
    if (!link.send(&h, sizeof h)) link.shut();
  }
  bool copy(uint32_t b, uint32_t from, uint32_t n, uint8_t *to) {
    const auto start = Clock::now(), end = start + std::chrono::seconds(20);      // Linux gives us 30 s
    std::unique_lock<std::mutex> l(m);
    if (b == expected) ahead = ahead * 2 < AHEAD ? ahead * 2 : AHEAD;             // reads on: look further ahead
    else if (b + 1 != expected) ahead = 1;                                        // somewhere else
    expected = b + 1;
    bool waited = false;
    for (;;) {
      Piece *p = find(b);
      if (p && p->state == READY) {
        p->used = ++turn;
        memcpy(to, p->mem + from * SECTOR, n * SECTOR);
        if (!waited) stats.hits = stats.hits + 1;
        for (uint32_t i = 1; i <= ahead; i++) want(b + i, b);
        break;
      }
      waited = true;
      if (!p) { want(b, b); for (uint32_t i = 1; i <= ahead; i++) want(b + i, b); }
      if (!begun || Clock::now() >= end) return false;
      change.wait_for(l, std::chrono::milliseconds(200));
    }
    const uint32_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    if (ms > stats.slowest) stats.slowest = ms;
    return true;
  }

  bool connect() {
    uint8_t mine[8];
    { std::lock_guard<std::mutex> l(m); memcpy(mine, session, 8); }
    if (!link.open()) { link.close(); if (!begun) error = NO_SERVER; return false; }
    uint8_t hello[20], answer[40];
    struct { uint8_t status, flags; uint16_t none; uint32_t sectors, files; } a;
    static_assert(sizeof a == 12, "as it goes over the network");
    bool ok = link.receive(hello, sizeof hello, 5000) && !memcmp(hello, "OMS1", 4);
    if (ok) { link.hmac(hello + 4, answer); memcpy(answer + 32, mine, 8); ok = link.send(answer, sizeof answer) && link.receive(&a, sizeof a, 180000); }
    if (!ok || a.status) {
      link.close();
      if (!begun || a.status) error = !ok ? NO_SERVER : a.status == 1 ? WRONG_KEY : NO_FOLDER;
      return false;
    }
    bool fresh;
    {
      std::lock_guard<std::mutex> l(m);
      if (memcmp(mine, session, 8)) { link.close(); return false; }               // renewed in the meantime
      if (begun && (a.flags & 2 || a.sectors != sectors)) {                       // the server was started anew: another disk
        begun = false; again = true; wanted = false; online = false;
        link.close(); clear(); change.notify_all();
        return false;
      }
      fresh = !begun;
      sectors = a.sectors; files = a.files; readonly = a.flags & 1;
      begun = online = true; error = NONE;
      if (!fresh) stats.reconnects = stats.reconnects + 1;
      change.notify_all();
    }
    if (fresh && ready) ready();
    return true;
  }
  void receive() {
    for (;;) {
      Head h;
      const int w = link.wait(500);
      if (w < 0) return;
      if (!w) {                      // nothing for a long time, though we have asked: the connection is dead
        std::lock_guard<std::mutex> l(m);
        if (queued && Clock::now() - queue[first].at > std::chrono::seconds(8)) return;
        continue;
      }
      if (!link.receive(&h, sizeof h, 8000)) return;
      Request r;
      {
        std::lock_guard<std::mutex> l(m);
        if (!queued) return;
        r = queue[first];
      }
      if (h.what != (uint8_t)r.what || (r.what == 'R' ? h.size > BLOCK || h.lba != piece[r.piece].block * PER || h.status : h.size != 0)) return;
      if (r.what == 'R') {
        uint8_t *to = piece[r.piece].mem;                // nobody else touches it while it is coming
        if (h.size && !link.receive(to, h.size, 15000)) return;
        memset(to + h.size, 0, BLOCK - h.size);
      }
      std::lock_guard<std::mutex> l(m);
      if (!queued) return;
      first = (first + 1) % QUEUE; queued--; done++;
      if (r.what == 'R') { piece[r.piece].state = READY; stats.blocks = stats.blocks + 1; stats.bytes = stats.bytes + h.size; }
      else lastStatus = h.status;
      change.notify_all();
    }
  }
  void broken() {                    // what was on its way does not come; whoever waits for it asks again
    std::lock_guard<std::mutex> l(m);
    online = false;
    for (int i = 0; i < count; i++) if (piece[i].state == COMING) piece[i].state = FREE;
    first = queued = 0; done = sent; epoch++;
    change.notify_all();
  }
public:
  volatile bool again = false;       // the host has to be told that this is another disk: disconnect, then renew()
};
