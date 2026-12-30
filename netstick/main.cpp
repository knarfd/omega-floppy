// THE NAS Stick: an ESP32-S3 with PSRAM as a USB stick that holds a folder of a server, to read and to write.
// server/omega_stick_server.py works out the disk and puts what is written back into the folder; this is the way there.
//   USB stack's task  the packets, in TinyUSB's callbacks (usb_disk.h)
//   disk              the commands of the host; waits for the server
//   link              the connection to the server (remote_disk.h)
//   net               Wi-Fi, the web page, and when the stick is plugged in for the host
// The Wi-Fi part and the settings are those of OMEGA-Floppy, so either can follow the other
// by an update over Wi-Fi. Without home Wi-Fi: network "the-nas-stick", password gotek1234, 192.168.4.1.
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include "esp_wifi.h"
#include "esp_rom_crc.h"
#include "mbedtls/md.h"
#include "USB.h"
#include "tusb.h"
#include "esp32-hal-tinyusb.h"
#include "soc/usb_struct.h"
#include <lwip/sockets.h>
#include <soc/usb_serial_jtag_reg.h>
#include "remote_disk.h"
#include "usb_disk.h"
#include "led.h"
#include "tx_power.h"

#define FW_VERSION "stick-1.4"
static const char *NAME = "the-nas-stick", *HOST = "the-nas-stick", *AP_PASS = "gotek1234";

#define FILE_IN_FLASH(sym, id) \
  extern const uint8_t id[] asm("_binary_" sym "_start"); extern const uint8_t id##End[] asm("_binary_" sym "_end");
FILE_IN_FLASH("netstick_page_html_gz", appPage)
FILE_IN_FLASH("netstick_wifi_html_gz", wifiPage)
FILE_IN_FLASH("web_inter_latin_woff2", font)

// WebServer serves one connection at a time and waits up to 5 s for a silent one (browsers open
// spare connections). Here they wait aside, and whoever has asked something is served.
class PageServer : public WebServer {
  static constexpr int N = 8;
  WiFiClient idle[N]; uint32_t since[N] = {}; bool used[N] = {};
public:
  PageServer() : WebServer(80) {}
  void serve() {
    if (WiFiClient c = _server.available()) {
      int k = 0;
      for (int i = 0; i < N; i++) { if (!used[i]) { k = i; break; } if ((int32_t)(since[i] - since[k]) < 0) k = i; }
      idle[k] = c; since[k] = millis(); used[k] = true;       // full: the oldest silent one goes
    }
    for (int i = 0; i < N; i++) {
      if (!used[i]) continue;
      const bool asks = idle[i].available() > 0;
      if (!asks && idle[i].connected() && millis() - since[i] < 20000) continue;
      WiFiClient c = idle[i];
      idle[i] = WiFiClient(); used[i] = false;
      if (!asks) continue;
      _currentClient = c; _currentStatus = HC_WAIT_READ; _statusChange = millis();
      c = WiFiClient();
      handleClient();
      return;
    }
  }
};
static PageServer web;
static DNSServer dns;
static Preferences prefs;

// ---- settings ---------------------------------------------------------------------
static String ssid, wifiPass, server, serverPass;
static uint16_t serverPort;
static uint8_t ledLevel; static bool ledSwap;
static TxPower tx;
static void readSettings() {
  prefs.begin("floppy");
  auto s = [](const char *k, const String &d = String()) { return prefs.isKey(k) ? prefs.getString(k, d) : d; };
  ssid = s("ssid"); wifiPass = s("wpass"); tx.load(prefs.getChar("txp", TxPower::SAFE));
  ledLevel = prefs.getUChar("skled", 1); ledSwap = prefs.getBool("skledx", false);
  // until they are set here: the server and the password that OMEGA-Floppy had for WebDAV
  server = s("skhost", s("dhost")); serverPass = s("skpass", s("dpass")); serverPort = prefs.getUShort("skport", 8086);
}
static bool joined() { return WiFi.status() == WL_CONNECTED; }

// ---- the connection -------------------------------------------------------------------
struct Tcp : Link {
  volatile int fd = -1; volatile bool stop = false; std::mutex tx;
  bool open() override {
    IPAddress ip;
    stop = false;
    if (!server.length() || !joined() || !(ip.fromString(server) || WiFi.hostByName(server.c_str(), ip))) return false;
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(serverPort); a.sin_addr.s_addr = (uint32_t)ip;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    int bad = ::connect(s, (sockaddr *)&a, sizeof a) && errno != EINPROGRESS;
    if (!bad) {
      fd_set w; FD_ZERO(&w); FD_SET(s, &w); timeval t{4, 0}; socklen_t l = sizeof bad;
      bad = select(s + 1, nullptr, &w, nullptr, &t) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, &bad, &l) || bad;
    }
    if (bad) { ::close(s); return false; }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);
    int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval t{8, 0}; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
    std::lock_guard<std::mutex> l(tx); fd = s;
    return !stop;
  }
  bool send(const void *p, size_t n) override {
    std::lock_guard<std::mutex> l(tx);
    for (const uint8_t *c = (const uint8_t *)p; n;) {
      if (fd < 0 || stop) return false;
      const int k = ::send(fd, c, n, 0);
      if (k <= 0) return false;
      c += k; n -= k;
    }
    return true;
  }
  int wait(uint32_t ms) override {
    const int s = fd;
    for (const uint32_t from = millis();;) {
      if (s < 0 || stop || !joined()) return -1;
      const uint32_t gone = millis() - from, left = gone < ms ? min<uint32_t>(ms - gone, 100) : 0;
      fd_set r; FD_ZERO(&r); FD_SET(s, &r); timeval t{0, (long)left * 1000};
      const int k = select(s + 1, &r, nullptr, nullptr, &t);
      if (k) return k > 0 ? 1 : -1;
      if (!left) return 0;
    }
  }
  bool receive(void *p, size_t n, uint32_t ms) override {
    const uint32_t from = millis();
    for (uint8_t *c = (uint8_t *)p; n;) {
      const uint32_t gone = millis() - from;
      if (gone >= ms || wait(ms - gone) <= 0) return false;
      const int k = recv(fd, c, n, 0);
      if (k <= 0) return false;
      c += k; n -= k;
    }
    return true;
  }
  void shut() override { stop = true; }                          // seen within 100 ms
  void close() override { stop = true; std::lock_guard<std::mutex> l(tx); if (fd >= 0) ::close(fd); fd = -1; }
  void hmac(const uint8_t *nonce, uint8_t out[32]) override {
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)serverPass.c_str(), serverPass.length(), nonce, 16, out);
  }
};
static Tcp tcp;
static RemoteDisk disk(tcp);
static bool memory = false;
static void linkTask(void *) { disk.run([] { return joined() && server.length(); }, [](uint32_t ms) { delay(ms); }); }

// ---- USB --------------------------------------------------------------------------------
extern "C" usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *count) { *count = 1; return &UsbDisk::ours; }
// The chip has 256 words of memory for all USB packets. TinyUSB's driver files the size of a sending endpoint's part
// under the number of the endpoint, but the chip looks under the number of the part (see src/main.cpp).
extern "C" bool __real_dcd_edpt_open(uint8_t, tusb_desc_endpoint_t const *);
extern "C" bool __wrap_dcd_edpt_open(uint8_t port, tusb_desc_endpoint_t const *d) {
  uint32_t parts[4]; for (int i = 0; i < 4; i++) parts[i] = USB0.dieptxf[i];
  const bool ok = __real_dcd_edpt_open(port, d);
  for (int i = 0; i < 4; i++) USB0.dieptxf[i] = parts[i];
  if (!ok) return false;
  const uint8_t ep = d->bEndpointAddress & 15;
  if (!(d->bEndpointAddress & 0x80) || !ep) return true;
  const uint32_t part = USB0.in_ep_reg[ep].diepctl >> 22 & 15;
  if (!part || part > 4) return true;
  static uint32_t next = 0;
  if (part == 1) next = (USB0.gnptxfsiz & 0xffff) + (USB0.gnptxfsiz >> 16);
  const uint32_t want = d->bmAttributes.xfer != TUSB_XFER_BULK ? 16 : 128, size = next + want <= 240 ? want : 16;
  USB0.dieptxf[part - 1] = size << 16 | next;
  next += size;
  return true;
}
// TinyUSB's task belongs on the core of its interrupt, or packets vanish (see src/main.cpp).
extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t, const char *, const uint32_t, void *const, UBaseType_t, TaskHandle_t *const, const BaseType_t);
extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t f, const char *const name, const uint32_t stack, void *const arg,
                                                     UBaseType_t prio, TaskHandle_t *const h, const BaseType_t core) {
  return __real_xTaskCreatePinnedToCore(f, name, stack, arg, prio, h, name && !strcmp(name, "usbd") ? 1 : core);
}
// The stick is only plugged in, for the host, when the server has the disk ready: Linux does not look twice at a stick
// that was empty. For a new look at the folder it is pulled out and plugged in again.
static volatile bool plugIn = false, renewNow = false;
static bool plugged = false;
static volatile bool startUsb = false, usbReady = false;          // USB is started by loop(): the interrupt belongs to the core that does it
static uint32_t pulledAt = 0;
static void renew() {
  if (usbReady && plugged) { UsbDisk::present = false; tud_disconnect(); plugged = false; pulledAt = millis(); }
  plugIn = false;
  uint8_t id[8];
  esp_fill_random(id, sizeof id);
  disk.again = false;
  disk.renew(id);
}
static void plugLoop() {
  if (!memory) return;
  static uint32_t asleepSince = 0, life = 0;
  // A host that was off, while the plug kept its power, starts: what was copied to the folder since is to be there.
  const bool asleep = plugged && tud_suspended();
  if (asleep && !asleepSince) asleepSince = millis() | 1;
  if (plugged && UsbDisk::life != life) {
    life = UsbDisk::life;
    if (UsbDisk::up && asleepSince && millis() - asleepSince > 5000) renewNow = true;
    if (UsbDisk::up) asleepSince = 0;
  } else if (!asleep && UsbDisk::up) asleepSince = 0;
  if (renewNow || disk.again) { renewNow = false; asleepSince = 0; renew(); }
  if (!plugIn || !disk.online || (pulledAt && millis() - pulledAt < 1500)) return;
  UsbDisk::present = true;
  if (!usbReady) { startUsb = true; return; }        // and once more when it runs
  plugIn = false;
  tud_connect();
  plugged = true; life = UsbDisk::life; asleepSince = 0;
}

// ---- the LED ------------------------------------------------------------------------------
static constexpr uint8_t LED_PIN = 21;      // of the ESP32-S3-Zero
static volatile bool updating = false;
static void ledLoop() {
  static Led::Color shown{1, 1, 1}; static uint32_t looked = 0;
  const uint32_t now = millis();
  if (now - looked < 20 && !updating) return;
  looked = now;
  auto lately = [now](uint32_t at, uint32_t ms) { return at && now - at < ms; };
  const Led::State s = {joined(), disk.online, disk.error == RemoteDisk::WRONG_KEY || disk.error == RemoteDisk::NO_FOLDER, plugged && !UsbDisk::present,
                        lately(UsbDisk::readAt, 250), lately(UsbDisk::writeAt, 3000), updating};      // 3 s: the host writes in bursts
  const Led::Color c = Led::dimmed(Led::color(s, now), ledLevel);
  if (c == shown) return;
  shown = c;
  // The core sends green first; the LED of this board takes red first. ledSwap: for a copy that does not.
  if (ledSwap) neopixelWrite(LED_PIN, c.r, c.g, c.b); else neopixelWrite(LED_PIN, c.g, c.r, c.b);
}

// ---- the web page ---------------------------------------------------------------------------
static String quoted(const String &t) {
  String o = "\"";
  for (const char *s = t.c_str(); *s; s++) {
    const uint8_t c = *s;
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += (char)c;
  }
  return o += '"';
}
static const char *yes(bool b) { return b ? "true" : "false"; }
static void json(const String &s, int code = 200) { web.sendHeader("Cache-Control", "no-store"); web.send(code, "application/json", s); }
static void refuse(int code, const char *err) { json("{\"ok\":false,\"error\":" + quoted(err) + "}", code); }
struct Blob { WiFiClient client; const uint8_t *p; size_t n; };
static QueueHandle_t blobs;
static void sendAll(WiFiClient &c, const uint8_t *p, size_t n) {
  while (n) { const size_t k = c.write(p, n > 4096 ? 4096 : n); if (!k) break; p += k; n -= k; }
}
static void blobTask(void *) {      // a phone that walks away holds up nobody
  for (Blob *b;;) if (xQueueReceive(blobs, &b, portMAX_DELAY)) { sendAll(b->client, b->p, b->n); b->client.stop(); delete b; }
}
static void blob(const char *type, const uint8_t *p, size_t n) {
  web.setContentLength(n);
  web.send(200, type, "");
  Blob *b = new Blob{web.client(), p, n};
  if (!xQueueSend(blobs, &b, 0)) delete b;
}
static void page(const uint8_t *p, const uint8_t *end) {
  const String tag = "\"" + String(esp_rom_crc32_le(0, p, end - p), HEX) + "\"";
  web.sendHeader("Cache-Control", "no-cache");
  web.sendHeader("ETag", tag);
  if (web.header("If-None-Match") == tag) return web.send(304, "text/html", "");
  web.sendHeader("Content-Encoding", "gzip");
  blob("text/html; charset=utf-8", p, end - p);
}
static bool apOn = false;
static volatile uint8_t wifiError = 0;      // 1 = password, 2 = network not found
static volatile uint32_t dropAt = 0; static volatile uint16_t drops = 0;
static volatile uint32_t restartAt = 0;
static String statusJson() {
  static const char *const why[] = {"", "no_server", "wrong_key", "no_folder", "lost"};
  const RemoteDisk::Stats &s = disk.stats;
  return String("{\"device\":\"THE NAS Stick\",\"fw\":\"" FW_VERSION "\",\"devname\":\"") + HOST + "\",\"ssid\":" + quoted(ssid) +
    ",\"wifi_error\":\"" + (joined() || !wifiError ? "" : wifiError == 1 ? "password" : "not_found") + "\",\"rssi\":" + (joined() ? WiFi.RSSI() : 0) +
    ",\"drops\":" + drops + ",\"txpower\":" + tx.saved + ",\"tx_now\":" + tx.now + ",\"tx_trial\":" + yes(tx.trying()) + ",\"led\":" + ledLevel + ",\"led_swap\":" + yes(ledSwap) + ",\"ip\":\"" + (joined() ? WiFi.localIP() : WiFi.softAPIP()).toString() + "\"" +
    ",\"server\":" + quoted(server) + ",\"port\":" + serverPort + ",\"pass_set\":" + yes(serverPass.length()) +
    ",\"online\":" + yes(disk.online) + ",\"error\":\"" + why[disk.error] + "\",\"files\":" + disk.files + ",\"mb\":" + disk.sectors / 2048 + ",\"readonly\":" + yes(disk.readonly) +
    ",\"memory\":" + disk.memory() * 32 + ",\"plugged\":" + yes(plugged) + ",\"host\":" + yes(UsbDisk::up && !tud_suspended()) + ",\"ejected\":" + yes(plugged && !UsbDisk::present) +
    ",\"read\":" + UsbDisk::read_ / 2 + ",\"written\":" + UsbDisk::written / 2 + ",\"stats\":{\"blocks\":" + s.blocks + ",\"hits\":" + s.hits + ",\"bytes\":" + s.bytes +
    ",\"reconnects\":" + s.reconnects + ",\"failures\":" + s.failures + ",\"slowest\":" + s.slowest + ",\"commands\":" + UsbDisk::commands + ",\"wait_host\":" + UsbDisk::waitHost +
    ",\"again\":" + UsbDisk::again + "},\"heap\":" + ESP.getFreeHeap() + ",\"reset\":" + (int)esp_reset_reason() + ",\"uptime\":" + millis() / 1000 + "}";
}
static void saveServer() {
  String h = web.arg("host"); const String p = web.arg("pass"); const int port = web.arg("port").toInt();
  h.trim();
  for (const char *x : {"http://", "https://"}) if (h.startsWith(x)) h = h.substring(strlen(x));
  if (h.indexOf('/') >= 0) h = h.substring(0, h.indexOf('/'));
  if (h.indexOf(':') >= 0) h = h.substring(0, h.indexOf(':'));
  if (!h.length() || h.length() > 64 || p.length() > 64 || port < 1 || port > 65535) return refuse(400, "bad_config");
  if (p.length()) { serverPass = p; prefs.putString("skpass", p); }
  else if (h != server) { serverPass = ""; prefs.putString("skpass", ""); }          // the kept password only goes to its own server
  server = h; serverPort = port;
  prefs.putString("skhost", server); prefs.putUShort("skport", serverPort);
  renewNow = true;
  json("{\"ok\":true}");
}

// ---- Wi-Fi: as OMEGA-Floppy does it ---------------------------------------------------------
static WiFiClient scanFor; static bool scanning = false, scanRuns = false; static uint32_t scanAt; static int scanTries = 0;
static void scanStart() {           // the radio refuses to look around while it tries to join
  if (!joined()) esp_wifi_disconnect();
  scanRuns = WiFi.scanNetworks(true, false, false, 120) != WIFI_SCAN_FAILED; scanAt = millis();
}
static void head(WiFiClient &c, int code) { c.printf("HTTP/1.1 %d OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", code); }
static void scan() {
  if (scanning) scanFor.stop();
  else { scanTries = 0; scanStart(); }
  scanning = true; scanFor = web.client();
}
static void scanDone() {
  if (!scanning) return;
  if (!scanRuns && scanTries < 10) {
    if (millis() - scanAt > 300) { scanTries++; scanStart(); }
    return;
  }
  if (scanRuns && !(WiFi.getStatusBits() & WIFI_SCAN_DONE_BIT) && millis() - scanAt < 12000) return;
  const int n = scanRuns ? WiFi.scanComplete() : -1;
  String o = "{\"networks\":[";
  for (int i = 0; i < n; i++) o += String(i ? "," : "") + "{\"ssid\":" + quoted(WiFi.SSID(i)) + ",\"rssi\":" + WiFi.RSSI(i) + "}";
  WiFi.scanDelete();
  head(scanFor, n < 0 ? 503 : 200); o += "]}"; sendAll(scanFor, (const uint8_t *)o.c_str(), o.length());
  scanFor.stop(); scanning = false;
}
static uint32_t apSince = 0, lostSince = 0; static bool joinNow = false;
static void saveWifi() {
  const String s = web.arg("ssid"), p = web.arg("pass");
  if (!s.length() || s.length() > 32 || p.length() > 63) return refuse(400, "no network chosen");
  ssid = s; wifiPass = p;
  prefs.putString("ssid", ssid); prefs.putString("wpass", wifiPass); prefs.remove("gw");
  json("{\"ok\":true}");
  joinNow = true;
}
static void startAp() {
  apOn = true; apSince = millis();
  WiFi.mode(ssid.length() ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAP(NAME, AP_PASS);
  tx.ownNetwork();
  esp_wifi_set_max_tx_power(tx.now);
  WiFi.setSleep(false);
  dns.start(53, "*", WiFi.softAPIP());
}
static bool joinStrongest() {
  const int found = WiFi.scanNetworks(false, false, false, 150);
  int best = -1;
  for (int i = 0; i < found; i++) if (WiFi.SSID(i) == ssid && (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best))) best = i;
  uint8_t to[6]; int channel = 0;
  if (best >= 0) { memcpy(to, WiFi.BSSID(best), 6); channel = WiFi.channel(best); }
  WiFi.scanDelete();
  if (best < 0) return false;
  esp_wifi_set_max_tx_power(tx.now);
  WiFi.begin(ssid.c_str(), wifiPass.c_str(), channel, to);
  return true;
}
static void join() {
  WiFi.mode(apOn ? WIFI_AP_STA : WIFI_STA);
  WiFi.setHostname(HOST);
  WiFi.setSleep(false);
  esp_wifi_set_max_tx_power(tx.now);
  if (!joinStrongest()) WiFi.begin(ssid.c_str(), wifiPass.c_str());
  lostSince = millis();
}
static void wifiLoop() {
  static bool was = false;
  static uint32_t checked = 0;
  const uint32_t now = millis();
  if (joinNow) { joinNow = false; wifiError = 0; delay(300); WiFi.disconnect(); was = false; join(); return; }
  if (tx.trying()) switch (tx.step(now, joined())) {
    case TxPower::JOIN: delay(300); WiFi.disconnect(); was = false; join(); tx.joining(millis()); return;
    case TxPower::SAVE: prefs.putChar("txp", tx.saved); break;
    default: break;
  }
  if (apOn) dns.processNextRequest();
  if (now - checked > 2000) {       // both come back by themselves with a new mode or network
    checked = now;
    wifi_ps_type_t ps; if (esp_wifi_get_ps(&ps) == ESP_OK && ps != WIFI_PS_NONE) esp_wifi_set_ps(WIFI_PS_NONE);
    int8_t q; if (esp_wifi_get_max_tx_power(&q) == ESP_OK && abs(q - tx.now) > 7) esp_wifi_set_max_tx_power(tx.now);
  }
  if (!ssid.length()) return;
  const bool is = joined();
  if (is && !was) { wifiError = 0; MDNS.end(); if (MDNS.begin(HOST)) MDNS.addService("http", "tcp", 80); apSince = now; }
  if (!is && was) lostSince = now;
  was = is;
  if (is && apOn && now - apSince > 60000) { dns.stop(); WiFi.softAPdisconnect(true); WiFi.mode(WIFI_STA); apOn = false; }
  if (!is && !apOn && !tx.trying() && now - lostSince > 20000) startAp();
  // Try again, but seldom while our own network is on: every try takes the radio away from it.
  if (!is && !scanning && dropAt && now - dropAt > (apOn ? 30000u : 2000u)) {
    dropAt = now;
    wifi_config_t c;                // the strongest access point may be one that turns us away: from here on any will do
    if (esp_wifi_get_config(WIFI_IF_STA, &c) == ESP_OK) {
      c.sta.bssid_set = false; c.sta.channel = 0;
      c.sta.scan_method = c.sta.scan_method == WIFI_FAST_SCAN ? WIFI_ALL_CHANNEL_SCAN : WIFI_FAST_SCAN;
      c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
      esp_wifi_set_config(WIFI_IF_STA, &c);
    }
    esp_wifi_connect();
  }
}
static void otaPart() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) { updating = true; ledLoop(); Update.begin(UPDATE_SIZE_UNKNOWN); }
  else if (u.status == UPLOAD_FILE_WRITE) Update.write(u.buf, u.currentSize);
  else if (u.status == UPLOAD_FILE_END) Update.end(true);
  else { Update.abort(); updating = false; }
}
static void routes() {
  static const char *keep[] = {"If-None-Match"};
  web.collectHeaders(keep, 1);
  web.on("/", HTTP_GET, [] { if (apOn && !joined()) { web.sendHeader("Location", "/wifi"); return web.send(302, "text/plain", ""); } page(appPage, appPageEnd); });
  web.on("/wifi", HTTP_GET, [] { page(wifiPage, wifiPageEnd); });
  web.on("/fonts/inter-latin.woff2", HTTP_GET, [] { web.sendHeader("Cache-Control", "max-age=604800"); blob("font/woff2", font, fontEnd - font); });
  web.on("/status", HTTP_GET, [] { json(statusJson()); });
  web.on("/scan", HTTP_GET, scan);
  web.on("/savewifi", HTTP_POST, saveWifi);
  web.on("/api/stick", HTTP_POST, saveServer);
  web.on("/api/stick/renew", HTTP_POST, [] { renewNow = true; json("{\"ok\":true}"); });
  web.on("/api/txpower", HTTP_POST, [] {
    const int q = web.arg("q").toInt();
    if (q < 8 || q > 80) return refuse(400, "q: 8 to 80 quarter dBm");
    if (!joined()) return refuse(409, "not in the Wi-Fi");
    tx.ask(q); json("{\"ok\":true}"); });    // wifiLoop tries it, and keeps it only if the Wi-Fi holds
  web.on("/api/led", HTTP_POST, [] {
    const int level = web.arg("level").toInt();
    if (level < 0 || level > 2) return refuse(400, "level: 0 to 2");
    ledLevel = level; ledSwap = web.arg("swap") == "1";
    prefs.putUChar("skled", ledLevel); prefs.putBool("skledx", ledSwap); json("{\"ok\":true}"); });
  web.on("/api/system/ota", HTTP_POST, [] {
    updating = false;
    if (Update.hasError() || !Update.isFinished()) return refuse(400, Update.errorString());
    json("{\"ok\":true}"); restartAt = millis() | 1; }, otaPart);
  web.on("/api/system/restart", HTTP_POST, [] { json("{\"ok\":true}"); restartAt = millis() | 1; });
  web.onNotFound([] {               // a phone that looks for the internet finds the Wi-Fi page
    if (apOn && !joined() && web.method() == HTTP_GET) { web.sendHeader("Location", "http://192.168.4.1/wifi"); return web.send(302, "text/plain", ""); }
    refuse(404, "not found"); });
  web.begin();
}
static void netTask(void *) {
  for (;;) {
    wifiLoop(); web.serve(); scanDone(); plugLoop(); ledLoop();
    if (restartAt && millis() - restartAt > 500) { UsbDisk::present = false; if (usbReady) tud_disconnect(); delay(300); ESP.restart(); }
    delay(2);
  }
}

void setup() {
  CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);   // the serial port of the loader: off the bus
  readSettings();
  memory = UsbDisk::begin(disk);
  while (memory && ESP.getMaxAllocPsram() > RemoteDisk::BLOCK + 96 * 1024) {        // the rest is for the network
    uint8_t *p = (uint8_t *)ps_malloc(RemoteDisk::BLOCK);
    if (!p) break;
    if (!disk.add(p)) { free(p); break; }
  }
  memory = disk.memory() > RemoteDisk::AHEAD + 2;
  disk.ready = [] { plugIn = true; };
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);     // wifiLoop does it
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t i) {
    const uint8_t r = i.wifi_sta_disconnected.reason;
    dropAt = millis() | 1; drops++;
    if (r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT || r == WIFI_REASON_AUTH_FAIL) wifiError = 1;
    else if (r == WIFI_REASON_NO_AP_FOUND) wifiError = 2;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (ssid.length()) {
    WiFi.mode(WIFI_STA);            // the web server below needs the network code running, or the board crashes
    joinNow = true;
  } else startAp();
  blobs = xQueueCreate(12, sizeof(Blob *));
  if (memory) routes();
  else { web.onNotFound([] { web.send(500, "text/plain", "no PSRAM on this board"); }); web.begin(); }
  USB.VID(0x303A); USB.PID(0x4002);                                // Espressif's own for a stick made with TinyUSB
  USB.manufacturerName("OMEGA"); USB.productName("OMEGA Stick");
  char id[16]; snprintf(id, sizeof id, "OMEGA%06X", (unsigned)(ESP.getEfuseMac() >> 24));
  USB.serialNumber(id);
  xTaskCreatePinnedToCore(blobTask, "blob", 4096, nullptr, 1, nullptr, 0);
  if (memory) { renew(); xTaskCreatePinnedToCore(linkTask, "link", 8192, nullptr, 3, nullptr, 1); }
  xTaskCreatePinnedToCore(netTask, "net", 10240, nullptr, 2, nullptr, 0);
}
// On core 1, as TinyUSB's task: with the interrupt on the other core packets vanish.
void loop() {
  if (!startUsb) return delay(10);
  USB.begin();
  usbReady = true;
  vTaskDelete(nullptr);
}
