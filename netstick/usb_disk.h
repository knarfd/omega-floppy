// The USB side: a USB stick on the plug, by a mass storage driver of our own. Taken from src/net_disk.h, which has
// proven itself on a real TheA1200, with writing added. Whatever waits for the network waits in our own task, never in
// TinyUSB's: the core's own mass storage would hold up everything else there.
#pragma once
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "esp32-hal-tinyusb.h"
#include "remote_disk.h"

namespace UsbDisk {
static constexpr uint8_t OUT = 0x02, IN = 0x82;
static RemoteDisk *disk;
static volatile bool present = false;                // there is a disk in it, for the host
static volatile uint32_t commands = 0, waitHost = 0, again = 0;
static volatile uint32_t read_ = 0, written = 0;     // sectors
static volatile uint32_t readAt = 0, writeAt = 0;    // when the host last did

static uint8_t first = 0xFF;
static volatile bool up = false; static volatile uint32_t life = 0;       // every start of the bus is another life
static SemaphoreHandle_t outDone, inDone; static volatile uint32_t outBytes = 0;
struct Transfer { uint8_t ep; uint8_t *p; uint16_t n; uint32_t life; };
static Transfer todo[2];
static void reset(uint8_t) { up = false; life = life + 1; }
static uint16_t open(uint8_t port, tusb_desc_interface_t const *d, uint16_t) {
  if (d->bInterfaceNumber != first || d->bInterfaceClass != TUSB_CLASS_MSC) return 0;
  const uint8_t *p = tu_desc_next(d);
  for (int i = 0; i < 2; i++, p = tu_desc_next(p)) if (!usbd_edpt_open(port, (tusb_desc_endpoint_t const *)p)) return 0;
  life = life + 1; up = true;
  return p - (const uint8_t *)d;
}
static bool control(uint8_t port, uint8_t stage, tusb_control_request_t const *r) {
  if (r->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS || r->wIndex != first) return false;
  static uint8_t none = 0;
  if (r->bRequest == 0xFE) return stage != CONTROL_STAGE_SETUP || tud_control_xfer(port, r, &none, 1);     // one disk
  if (r->bRequest == 0xFF) return stage != CONTROL_STAGE_SETUP || tud_control_status(port, r);
  return false;
}
static bool done(uint8_t, uint8_t ep, xfer_result_t, uint32_t n) {
  if (ep == OUT) { outBytes = n; xSemaphoreGive(outDone); } else if (ep == IN) xSemaphoreGive(inDone);
  return true;
}
static void nothing() {}
static usbd_class_driver_t driver() {
  usbd_class_driver_t d = {};
  d.init = nothing; d.reset = reset; d.open = open; d.control_xfer_cb = control; d.xfer_cb = done;
  return d;
}
static uint16_t descriptor(uint8_t *dst, uint8_t *itf) {
  first = *itf;
  const uint8_t d[TUD_MSC_DESC_LEN] = {TUD_MSC_DESCRIPTOR(*itf, tinyusb_add_string_descriptor("OMEGA Stick"), OUT, IN, 64)};
  *itf += 1;
  memcpy(dst, d, sizeof d);
  return sizeof d;
}
static void submit(Transfer &t) {
  usbd_defer_func([](void *a) {
    const Transfer &t = *(Transfer *)a;
    if (up && t.life == life) usbd_edpt_xfer(0, t.ep, t.p, t.n);
  }, &t, false);
}
static void start(uint8_t ep, uint8_t *p, uint16_t n) {
  Transfer &t = todo[ep == IN];
  xSemaphoreTake(ep == IN ? inDone : outDone, 0);
  t = {ep, p, n, life};
  submit(t);
}
static bool finished(uint8_t ep) {                   // false: the bus has started anew
  Transfer &t = todo[ep == IN];
  const SemaphoreHandle_t ready = ep == IN ? inDone : outDone;
  const uint32_t from = millis();
  uint32_t tried = from;
  while (!xSemaphoreTake(ready, pdMS_TO_TICKS(50))) {
    if (t.life != life) return false;
    // USB never got it: without this the host waits, and then resets the drive's port as well
    if (millis() - tried < 1000 || usbd_edpt_busy(0, ep)) continue;
    if (xSemaphoreTake(ready, pdMS_TO_TICKS(50))) break;       // it was done just now
    if (t.life == life) { again = again + 1; tried = millis(); submit(t); }
  }
  if (ep == IN && millis() - from > waitHost) waitHost = millis() - from;
  return t.life == life;
}
static bool transfer(uint8_t ep, uint8_t *p, uint16_t n) { start(ep, p, n); return finished(ep); }

// ---- the disk's commands ----------------------------------------------------------------
static constexpr uint32_t CHUNK = 4096;              // more than this in one transfer does not work on this chip
static uint8_t *buf[2], *gather;                     // gather: a block to write
static uint8_t sense[3] = {};                        // why the last command failed
static bool fail(uint8_t key, uint8_t code, uint8_t more = 0) { sense[0] = key; sense[1] = code; sense[2] = more; return false; }
static uint32_t big(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void putBig(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static bool alive;
static bool inside(uint32_t lba, uint32_t count) { return lba < disk->sectors && count <= disk->sectors - lba; }
// Read: two buffers, one on its way to the host while the other fills.
static bool read(uint32_t lba, uint32_t count, uint32_t &sent) {
  if (!inside(lba, count)) return fail(5, 0x21);
  bool busy = false, ok = true;
  for (int b = 0; count && ok; b ^= 1) {
    const uint32_t n = count < CHUNK / 512 ? count : CHUNK / 512;
    ok = present && disk->read(lba, n, buf[b]);
    if (busy && !finished(IN)) { alive = false; return false; }
    busy = false;
    if (!ok) break;
    start(IN, buf[b], n * 512); busy = true;
    sent += n * 512; lba += n; count -= n; read_ = read_ + n; readAt = millis() | 1;
  }
  if (busy && !finished(IN)) { alive = false; return false; }
  return ok || fail(3, 0x11);
}
// Write: everything the host sends has to be taken, also when it is not wanted. True only when the server has all of it.
static bool write(const uint8_t *cmd, uint32_t want, uint32_t &sent) {
  uint32_t lba = big(cmd + 2), have = 0;
  const uint32_t count = cmd[7] << 8 | cmd[8];
  bool ok = true;
  if (cmd[0] != 0x2A) ok = fail(5, 0x20);
  else if (!present) ok = fail(2, 0x3A);
  else if (disk->readonly) ok = fail(7, 0x27);
  else if (count * 512 != want) ok = fail(5, 0x24);
  else if (!inside(lba, count)) ok = fail(5, 0x21);
  for (uint32_t left = want; left;) {
    if (!transfer(OUT, buf[0], left < CHUNK ? left : CHUNK) || !outBytes) { alive = false; return false; }
    const uint32_t n = outBytes < left ? outBytes : left;
    left -= n;
    if (!ok) continue;
    writeAt = millis() | 1;
    memcpy(gather + have, buf[0], n); have += n;
    // in blocks as the server has them
    const uint32_t room = (RemoteDisk::PER - lba % RemoteDisk::PER) * 512;
    if (left && have < room && have + CHUNK <= RemoteDisk::BLOCK) continue;
    if (have % 512) { ok = fail(5, 0x24); continue; }
    if (!disk->write(lba, have / 512, gather)) ok = fail(3, 0x0C);
    writeAt = millis() | 1;
    lba += have / 512; written = written + have / 512; have = 0;
  }
  sent = want;
  return ok;
}
static bool answer(const uint8_t *cmd, uint32_t want, uint32_t &sent) {       // to a command that brings something
  uint8_t *o = buf[0]; uint32_t n = 0;
  const uint8_t locked = disk->readonly ? 0x80 : 0;
  memset(o, 0, 64);
  switch (cmd[0]) {
    case 0x12:                       // inquiry
      if (cmd[1] & 1) return fail(5, 0x24);
      o[1] = 0x80; o[2] = 4; o[3] = 2; o[4] = 31; memcpy(o + 8, "OMEGA   NAS stick       1.0 ", 28); n = 36; break;
    case 0x03: o[0] = 0x70; o[2] = sense[0]; o[7] = 10; o[12] = sense[1]; o[13] = sense[2]; n = 18; fail(0, 0); break;
    case 0x1A: o[0] = 3; o[2] = locked; n = 4; break;            // no cache of its own: what is written is with the server
    case 0x5A: o[1] = 6; o[3] = locked; n = 8; break;
    case 0x23: if (!present) return fail(2, 0x3A); o[3] = 8; putBig(o + 4, disk->sectors); o[8] = 2; o[10] = 2; n = 12; break;
    case 0x25: if (!present) return fail(2, 0x3A); putBig(o, disk->sectors - 1); putBig(o + 4, 512); n = 8; break;
    case 0x28:
      if (!present) return fail(2, 0x3A);
      if ((uint32_t)(cmd[7] << 8 | cmd[8]) * 512 != want) return fail(5, 0x24);
      return read(big(cmd + 2), cmd[7] << 8 | cmd[8], sent);
    default: return fail(5, 0x20);
  }
  sent = n < want ? n : want;
  if (sent && !transfer(IN, o, sent)) alive = false;
  return true;
}
static void task(void *) {
  static uint8_t cbw[64], csw[16];
  for (;;) {
    if (!up) { delay(5); continue; }
    if (!transfer(OUT, cbw, sizeof cbw)) continue;
    if (outBytes != 31 || memcmp(cbw, "USBC", 4)) continue;
    commands = commands + 1;
    alive = true;
    const uint8_t *cmd = cbw + 15;
    const uint32_t want = cbw[8] | cbw[9] << 8 | cbw[10] << 16 | (uint32_t)cbw[11] << 24;
    uint32_t sent = 0; bool ok;
    if (!want) switch (cmd[0]) {
      case 0x00: ok = present || fail(2, 0x3A); break;
      case 0x1B: if ((cmd[4] & 3) == 2) present = false; ok = true; break;      // ejected: until the next start
      case 0x1E: case 0x2F: case 0x35: ok = true; break;
      default: ok = fail(5, 0x20);
    }
    else if (cbw[12] & 0x80) {
      ok = answer(cmd, want, sent);
      // less than the host waits for: a packet that is not full says so
      if (alive && sent < want && sent % 64 == 0 && !transfer(IN, buf[0], 0)) alive = false;
    } else ok = write(cmd, want, sent);
    if (!alive) continue;
    memcpy(csw, "USBS", 4); memcpy(csw + 4, cbw + 4, 4);
    const uint32_t rest = want - sent; memcpy(csw + 8, &rest, 4);
    csw[12] = !ok;
    transfer(IN, csw, 13);
  }
}
static usbd_class_driver_t ours;
// The memory, before anything else takes it. False: not enough.
static bool begin(RemoteDisk &d) {
  disk = &d;
  for (auto &b : buf) if (!(b = (uint8_t *)heap_caps_malloc(CHUNK, MALLOC_CAP_INTERNAL))) return false;
  if (!(gather = (uint8_t *)ps_malloc(RemoteDisk::BLOCK))) return false;
  outDone = xSemaphoreCreateBinary(); inDone = xSemaphoreCreateBinary();
  ours = driver();
  xTaskCreatePinnedToCore(task, "disk", 6144, nullptr, 2, nullptr, 0);
  tinyusb_enable_interface(USB_INTERFACE_CUSTOM, TUD_MSC_DESC_LEN, descriptor);
  return true;
}
}
