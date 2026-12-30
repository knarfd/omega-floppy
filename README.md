# THE NAS Stick

Your games folder as a USB stick for TheA1200, over Wi-Fi, to read **and to write**.

A small ESP32-S3 board sits in a USB port of TheA1200 and looks like an ordinary stick. What is on it is a folder of
your own server: copy a game there, switch TheA1200 on, and it is in the carousel. Settings (`.cfg`) and saved games
come back as ordinary files next to your games. No swapping of sticks, no power supply for the board.

```
TheA1200  <-- USB -->  ESP32-S3  <-- Wi-Fi -->  container on your server  <-->  your games folder
```

The container works out a FAT32 disk from the folder; the board passes the sectors on and reads ahead.

**State:** runs on a real TheA1200 with a copy of the ESP32-S3-Zero. Also tested on a PC, with a real Linux using the
disk through the code of the board and hundreds of broken connections. It is still young, and it can write to your
games folder: **keep a copy of that folder.**

## What you need

- **A board with an ESP32-S3, 4 MB flash and 2 MB PSRAM** (chip ESP32-S3FH4R2), such as the Waveshare ESP32-S3-Zero, a
  copy of it, or an ESP32-S3 SuperMini. Tried so far: a copy of the Zero. An ESP32, C3 or C6 cannot be a USB stick; boards
  with 8 MB PSRAM need a build of their own.
- **A USB data cable** from USB-A to USB-C. Half a metre keeps the antenna away from the case.
- **A server that is always on**, with Docker, or with Python 3.9 or later. It has to hold the games folder itself.
- **2.4 GHz Wi-Fi.**
- **[The WHDLoad package of Retro Games](https://retrogames.biz/links/thea1200/whdload)**, unpacked in the games folder, so that `THEA1200` is next to your games.

## 1. The server

In Portainer, *Stacks > Add stack > Repository*:

| Field | Value |
|---|---|
| Repository URL | `https://github.com/knarfd/the-nas-stick` |
| Repository reference | `refs/tags/stick-v1.4` |
| Compose path | `netstick/server/compose.yaml` |

and these environment variables:

| Variable | Meaning |
|---|---|
| `SPIELE` | the games folder: its path on the server |
| `STICK_PASS` | a password of your choice, for the board |
| `SCHUBLADEN` | more folders than this in one place are shown in folders `A` to `Z`; 150 unless set, 0: never |
| `FREI_MB` | room on the stick for new files; 2048 unless set |
| `NUR_LESEN` | 1: TheA1200 can only read |

The first two are needed. The log then says `wartet auf Port 8086` (waits on port 8086).

<details><summary>Without Portainer</summary>

With Docker:

```
git clone -b stick-v1.4 https://github.com/knarfd/the-nas-stick
cd the-nas-stick/netstick/server
SPIELE=/path/to/games STICK_PASS=secret docker compose up -d --build
```

Without Docker, only the Python standard library is needed:

```
PASSWORT=secret python3 omega_stick_server.py /path/to/games
```

</details>

## 2. The board

The files are under [Releases](https://github.com/knarfd/the-nas-stick/releases).

**A new board:** hold BOOT, plug it into a PC, let go, then

```
pip install esptool
python -m esptool --chip esp32s3 write-flash 0x0 the-nas-stick.merged.bin
```

Unplug it and plug it in again without BOOT. Join the Wi-Fi `the-nas-stick` with the password `gotek1234`, open
http://192.168.4.1/wifi and choose your own network. From then on the page of the board is at
http://the-nas-stick.local; fill in the address of the server, port 8086 and the password there. The page is in English
or German, as you choose at the top.

**An update:** choose `the-nas-stick-app.bin` on that page, under *Firmware*. All settings stay. Never the `merged` file
there: that one is for the cable only, and it erases the settings. Up to version 1.1 the page is at
http://omega-floppy.local; after the update it is at the new address.

**Coming from OMEGA-Floppy:** *More > System > Update firmware*, with `the-nas-stick-app.bin`. Wi-Fi, server address and
password are taken over. The way back is the same, with the file of OMEGA-Floppy.

Then plug the board into TheA1200 and switch it off and on. The games are in the carousel under *USB Media Access*.

## A case to print

![The case from above and from below](case/case.png)

Two parts for an ESP32-S3-Zero without pin headers, about 27 x 22 x 10 mm and 5 g of filament together. The keys `B` and
`R` press BOOT and RESET, and the light shows through the slot between them.

| Part | To print | For other programs |
|---|---|---|
| Hood | [hood.3mf](case/hood.3mf) | [hood.stl](case/hood.stl), [hood.step](case/hood.step) |
| Floor | [floor.3mf](case/floor.3mf) | [floor.stl](case/floor.stl), [floor.step](case/floor.step) |

Print them as they lie in the files: PLA, 3 walls, 40 % infill. They were printed and fitted in PLA on a Bambu Lab P2S.
Put the board into the hood, with its buttons towards the keys and the socket in the opening. Then hook in the floor on
the side of `R` and press the other side in until it clicks. The copies of this board differ a little in size, so try
the fit without force first.

## The light

| Light | Meaning |
|---|---|
| Blue, blinks slowly | looks for the Wi-Fi, or waits to be set up |
| Yellow | the server does not answer; blinking: wrong password, or no folder |
| Green | ready; flickers while reading; a flash every 3 seconds: ejected |
| Red, blinks quickly | written to within the last 3 seconds: **do not switch off** |
| White | update |

**Steady red** means that your copy of the board has red and green the other way round. Tick *Red and green are
swapped* on the page, or the warning while writing is green. Brightness is there as well. The light is that of the
ESP32-S3-Zero (GPIO21); on a SuperMini it stays dark.

## Transmit power

The board starts with 8.5 dBm, because many of these small boards cannot connect at full power. If it is far from the
router, try more on the page, one step at a time. A new value is tried out first and only kept if the Wi-Fi holds with
it; otherwise the old one is used again. Quit your game before, as the stick is away for up to half a minute.

More is not always better, and a connection that holds is not always a good one. So look at the rates that your router
shows for the board. With the one board tried so far, a copy of the ESP32-S3-Zero:

| Power | Result |
|---|---|
| 13 dBm | good: mostly 65 Mbit/s both ways |
| 18 dBm | connects, but badly: from the board to the router it jumps between 5 and 30 Mbit/s |
| 20 dBm | does not connect; the board went back to the old value by itself |

## What to know

- **New games** show up when TheA1200 is switched off and on, or with *Read the folder again now* on the page. Do not
  change a file on the server while TheA1200 is using it.
- **After saving**, wait until the red light has come and gone, and a few seconds more: TheA1200 may still hold
  something back.
- **Nothing is lost at once.** A file that TheA1200 changes is copied to `.omega-sicherung` before its first change (up
  to 64 MB), one that it deletes goes to `.omega-papierkorb`. Neither is visible on the stick. Empty them when you like.
- **Many games:** the file browser of TheA1200 stops somewhere after 180 folders. So more than 150 in one place are
  shown in folders `A` to `Z`. On the server nothing changes.
- **Limits:** 32 GB in all, and at most 1 MB/s, because the USB of this chip is Full Speed.

## If it does not work

| What you see | What to do |
|---|---|
| The Wi-Fi `the-nas-stick` is there, but joining fails | Stay a metre or two away. The board already starts with low power (8.5 dBm), which these boards need; if it still fails, try another board. |
| Weak signal, slow, many interruptions | Raise the [transmit power](#transmit-power) step by step, or bring the board closer to the router. |
| *The server does not answer* | Is the container running? Are address and port 8086 right? Does a firewall block it? |
| *Wrong password* | It has to be the same as `STICK_PASS`. |
| The stick is empty | Check `SPIELE`: Docker makes an empty folder of a wrong path. |
| Games do not start | Is `THEA1200` of the WHDLoad package next to the games? |

## Security

For your home network only. The board's page has no password, so whoever is in your network can change its settings and
its firmware. The password for the server is not sent over the network, but it is kept on the board unencrypted, so use one that
you use nowhere else. The files travel unencrypted. Do not forward port 8086 or the board in your router.

## For developers

| Path | |
|---|---|
| `netstick/main.cpp` | Wi-Fi, page, settings, when the stick is plugged in |
| `netstick/usb_disk.h` | the USB side: a mass storage driver |
| `netstick/remote_disk.h` | the disk over the network, with its memory; no hardware in it |
| `netstick/tx_power.h` | trying out a transmit power, and going back; no hardware in it |
| `case/` | the case to print |
| `netstick/server/` | the server; its files and its container are still called `omega-stick`, the first name of this project |
| `netstick/test/` | the disk for QEMU over NBD, the states of the light, and trying out a transmit power |

`python -m platformio run -e netstick` builds it. Everything outside `netstick/` and `case/` is OMEGA-Floppy, which this
repository is a fork of; the page for the Wi-Fi comes from there, and its font is used here too.

## Thanks and licence

THE NAS Stick stands on [OMEGA-Floppy](https://github.com/dimitrihilverda/omega-floppy) by Dimitri Hilverda, a Wi-Fi floppy
drive for TheA1200: the USB driver, the Wi-Fi and the page for setting it up are from there. Have a look at it if you want
real disk drives, or a stick to read from without a container.

The page for the Wi-Fi uses the [Inter](https://rsms.me/inter/) font, under the [SIL Open Font License](web/OFL.txt).

The finished firmware under *Releases* also contains the [Arduino core for the ESP32](https://github.com/espressif/arduino-esp32)
(LGPL 2.1) and, through it, parts of [ESP-IDF](https://github.com/espressif/esp-idf) (Apache 2.0) with FreeRTOS and TinyUSB
(MIT), lwIP (BSD) and Mbed TLS (Apache 2.0). They are used unchanged. The whole source of this project is here, so anyone can
build the firmware again with another version of them, as shown under *For developers*.

MIT, see [LICENSE](LICENSE). This project is not affiliated with Retro Games Ltd. No games, Kickstart ROMs or Amiga
software are included.
