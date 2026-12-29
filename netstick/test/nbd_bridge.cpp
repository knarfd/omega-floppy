// The disk of src/remote_disk.h for QEMU: an NBD server (old, simple greeting) on a Unix socket.
//   g++ -std=c++17 -O1 -g -Wall -fsanitize=address,undefined -pthread -o bridge test/nbd_bridge.cpp -lcrypto
//   ./bridge <host> <port> <password> <socket> [blocks of memory] [ms of delay for each KB]
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <openssl/hmac.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "../remote_disk.h"

struct Tcp : Link {
  std::string host, key; int port, fd = -1; std::mutex tx; double msPerKB = 0;
  bool open() override {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, host.c_str(), &a.sin_addr);
    if (connect(s, (sockaddr *)&a, sizeof a)) { ::close(s); return false; }
    int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    std::lock_guard<std::mutex> l(tx); fd = s; return true;
  }
  bool send(const void *p, size_t n) override {
    std::lock_guard<std::mutex> l(tx);
    for (const char *c = (const char *)p; n;) { const ssize_t k = fd < 0 ? -1 : ::send(fd, c, n, MSG_NOSIGNAL); if (k <= 0) return false; c += k; n -= k; }
    return true;
  }
  bool receive(void *p, size_t n, uint32_t ms) override {
    if (msPerKB) usleep(msPerKB * n);
    for (char *c = (char *)p; n;) {
      pollfd f{fd, POLLIN, 0};
      if (poll(&f, 1, ms) <= 0) return false;
      const ssize_t k = recv(fd, c, n, 0); if (k <= 0) return false; c += k; n -= k;
    }
    return true;
  }
  int wait(uint32_t ms) override { pollfd f{fd, POLLIN, 0}; const int k = poll(&f, 1, ms); return k > 0 ? 1 : k; }
  void shut() override { if (fd >= 0) shutdown(fd, SHUT_RDWR); }
  void close() override { shut(); std::lock_guard<std::mutex> l(tx); if (fd >= 0) ::close(fd); fd = -1; }
  void hmac(const uint8_t *nonce, uint8_t out[32]) override { unsigned n; HMAC(EVP_sha256(), key.data(), key.size(), nonce, 16, out, &n); }
};
static Tcp tcp; static RemoteDisk disk(tcp);
static bool all(int fd, void *p, size_t n) { for (char *c = (char *)p; n;) { const ssize_t k = recv(fd, c, n, 0); if (k <= 0) return false; c += k; n -= k; } return true; }
static bool put(int fd, const void *p, size_t n) { for (const char *c = (const char *)p; n;) { const ssize_t k = send(fd, c, n, MSG_NOSIGNAL); if (k <= 0) return false; c += k; n -= k; } return true; }
int main(int c, char **v) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  tcp.host = v[1]; tcp.port = atoi(v[2]); tcp.key = v[3];
  if (c > 6) tcp.msPerKB = atof(v[6]);
  for (int i = 0; i < (c > 5 ? atoi(v[5]) : 40); i++) disk.add((uint8_t *)malloc(RemoteDisk::BLOCK));
  uint8_t id[8]; std::random_device r; for (auto &b : id) b = r();
  disk.renew(id);
  std::thread([] { disk.run([] { return true; }, [](int ms) { usleep(ms * 1000); }); }).detach();
  while (!disk.online) { usleep(50000); if (disk.error == RemoteDisk::WRONG_KEY) return puts("wrong password"), 1; }
  printf("%u sectors, %u files, readonly %d\n", disk.sectors, disk.files, disk.readonly);
  unlink(v[4]);
  const int s = socket(AF_UNIX, SOCK_STREAM, 0); sockaddr_un a{}; a.sun_family = AF_UNIX; strncpy(a.sun_path, v[4], sizeof a.sun_path - 1);
  if (bind(s, (sockaddr *)&a, sizeof a) || listen(s, 1)) return perror("bind"), 1;
  signal(SIGTERM, [](int) { _exit(0); });
  for (;;) {
    const int q = accept(s, nullptr, nullptr);
    uint8_t g[152] = {}; memcpy(g, "NBDMAGIC\x00\x00\x42\x02\x81\x86\x12\x53", 16);
    const uint64_t size = __builtin_bswap64((uint64_t)disk.sectors * 512); memcpy(g + 16, &size, 8);
    const uint32_t flags = htonl(1 | (disk.readonly ? 2 : 0)); memcpy(g + 24, &flags, 4);
    put(q, g, sizeof g);
    struct __attribute__((packed)) { uint32_t magic, type; uint64_t handle, from; uint32_t len; } r;
    std::vector<uint8_t> d(1 << 22);
    while (all(q, &r, sizeof r)) {
      const uint32_t type = ntohl(r.type) & 0xFFFF, n = ntohl(r.len) / 512; const uint32_t lba = __builtin_bswap64(r.from) / 512;
      if (type == 2) break;
      bool ok = true;
      if (type == 1) { if (!all(q, d.data(), n * 512)) break; for (uint32_t i = 0; i < n && ok; i += 64) ok = disk.write(lba + i, n - i < 64 ? n - i : 64, &d[i * 512]); }     // as the board does it
      else for (uint32_t i = 0; i < n && ok; i += 8) ok = disk.read(lba + i, n - i < 8 ? n - i : 8, &d[i * 512]);
      if (!ok) printf("error: %s %u+%u\n", type ? "write" : "read", lba, n);
      struct __attribute__((packed)) { uint32_t magic, error; uint64_t handle; } w = {htonl(0x67446698), htonl(ok ? 0 : 5), r.handle};
      put(q, &w, sizeof w);
      if (ok && !type) put(q, d.data(), n * 512);
    }
    ::close(q);
    printf("blocks %u hits %u written %u reconnects %u failures %u slowest %u ms bytes %u\n", disk.stats.blocks, disk.stats.hits, disk.stats.written, disk.stats.reconnects, disk.stats.failures, disk.stats.slowest, disk.stats.bytes);
  }
}
