# OMEGA-Stick

The same ESP32-S3 board as a USB stick for TheA1200 that can be **written to**, with a folder of your own server.
A small program on the server turns the folder into a disk; the board only passes the sectors on. So settings (`.cfg`)
and saved games end up as ordinary files next to your games, and reading keeps the network busy all the time instead of
asking for one piece after another.

No floppy drive, no Bluetooth mouse: this firmware does one thing. OMEGA-Floppy can be put back at any time by an update.

**State:** runs on a real TheA1200 with an ESP32-S3-Zero copy (4 MB flash, 2 MB PSRAM). Tested on a PC as well, with a
real Linux using the disk through the very code of the board (`remote_disk.h`) and hundreds of broken connections. The
USB side is that of OMEGA-Floppy's NAS disk plus writing. Still young: keep a copy of your games folder.

The firmware files are under [Releases](https://github.com/knarfd/omega-floppy/releases).

## 1. The server

In Portainer: *Stacks > Add stack > Repository*

| Field | Value |
|---|---|
| Repository URL | `https://github.com/knarfd/omega-floppy` |
| Repository reference | `refs/tags/stick-v1.1` (stays as it is), or `refs/heads/netstick` (the newest) |
| Compose path | `netstick/server/compose.yaml` |
| Environment variables | `SPIELE`: the folder on the server; `STICK_PASS`: a password |

Or by hand: `cd netstick/server && SPIELE=/path/to/games STICK_PASS=secret docker compose up -d --build`.
Without Docker: `PASSWORT=secret python3 omega_stick_server.py /path/to/games`.

Port 8086. The password is not sent over the network, but the files are not encrypted: for use at home only.

The folder needs `THEA1200` from Retro Games' WHDLoad package next to the games, as on any stick.

## 2. The board

- Coming from OMEGA-Floppy: *More > System > Update firmware*, choose `omega-stick-app.bin`. Wi-Fi, server address and
  password are taken over (the password of WebDAV; choose the same for `STICK_PASS`, or enter the other one on the page).
- A new board: `esptool --chip esp32s3 write-flash 0x0 omega-stick.merged.bin`, then Wi-Fi as with OMEGA-Floppy.

The page is at http://omega-floppy.local. The transmit power starts at 8.5 dBm, because ESP32-S3-Zero boards often
cannot connect at full power; try more when the signal is weak.

## The light

On the ESP32-S3-Zero (GPIO21). Brightness is set on the page. **Steady red means that your copy of the board
has red and green the other way round**: tick *Red and green are swapped* there, or the warning while writing is green.

| Light | Meaning |
|---|---|
| Blue, blinks slowly | looks for the Wi-Fi, or waits to be set up |
| Yellow | the server does not answer; blinking: wrong password, or no folder |
| Green | ready; flickers while reading; a flash now and then: ejected |
| Red, blinks quickly | written to within the last 3 seconds: do not switch off |
| White | update |

## What to know

- New files show up when TheA1200 is switched off and on, or with *Read the folder again now* on the page.
- About two seconds after the last write the files are on the server. Do not switch off right after saving.
- A file that TheA1200 changes is first copied to `.omega-sicherung` (once, up to 64 MB), one that it deletes goes to
  `.omega-papierkorb`. Neither is visible on the stick. Empty them when you like.
- More than 150 folders in one place are shown in folders `A` to `Z`, because the file browser of TheA1200 stops
  somewhere after 180. On the server nothing changes. `SCHUBLADEN=0` switches that off.
- Up to 32 GB. Do not change a file on the server while TheA1200 has it open.
- USB of this chip is Full Speed: 1 MB/s is the end, whatever the network does.

## For developers

`python -m platformio run -e netstick`. The test on a PC: `test/nbd_bridge.cpp` gives the disk to QEMU over NBD, with
`-device usb-storage`; mount it in a Linux there.

## Thanks and licence

OMEGA-Stick stands on [OMEGA-Floppy](https://github.com/dimitrihilverda/omega-floppy) by Dimitri Hilverda: the USB driver,
the Wi-Fi and the page for setting it up are from there. MIT, see [LICENSE](../LICENSE).
