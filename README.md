# clarion-cd-changer-pico

A Raspberry Pi Pico (RP2040) or Pico 2 (RP2350) that pretends to be the USB CD changer of the Clarion AutoPC 310C and Clarion Joyride. Their stock `atapiusb.dll` should take it as a 6-slot changer holding discs stored in flash. By default:

- Slots 1, 2 and 4 hold audio discs whose tracks say which disc and track they are ("Hello, I am disc 2"). Disc 1 has two tracks.
- Slot 5 holds a data disc: an ISO 9660 image with one MP3, `DISC5.MP3` ("This is MP3 audio from virtual disc 5").
- Slots 3 and 6 are empty.

The Joyride only reads a data disc from the changer in its data mode, which its own software keeps for navigation discs; its CD Player plays MP3s from the in-dash drive only. autopc-sdk's `changerplay` switches the changer to data mode and plays the MP3s on the disc.

The protocol below comes from reverse engineering the 310C's driver; the Joyride's is a rewrite with the same transport. A Joyride detects it on its changer port. Playback, and the 310C, are untested.

## What it implements

- **Device:** VID 0x0508, PID 0x9871, full speed. Interface 0 (vendor class) has three IN endpoints, in this order:
  - bulk 0x81, 64 bytes, for command replies;
  - interrupt 0x82, 8 bytes, for status;
  - isochronous 0x83, 392 bytes, for audio.
- **Commands:** 12-byte ATAPI packets arrive in a class request (bmRequestType 0x20, bRequest 0xF1, wValue 0x00F0, wLength 12).
- **Status packet:** ATA status (0x50 ready, 0x58 data waiting, 0x51 error), error register, 0x5A (complete), a reserved byte, then the current LBA, big-endian.
  - A packet stays armed for the host's next poll. When something changes while one is armed, a fresh one replaces it as soon as the old one is read.
- **Supported commands:**
  - TEST UNIT READY
  - MECHANISM STATUS: 6 slots and which hold discs. While a disc loads, the changer state is "load in progress".
  - READ TOC: the loaded disc's tracks, plus the lead-out
  - LOAD/UNLOAD: load the disc in the slot in byte 8 (0 for slot 1). It's busy (status 0x80) for 1.5 seconds, then ready, as a mechanism would be; every command but MECHANISM STATUS gets busy until then. An empty slot is refused (0x51, error 0x24) and the loaded disc stays.
  - READ CD: play a range of an audio disc
  - READ(10): up to 16 2048-byte sectors of a data disc, sent at once over bulk, as the Joyride's driver reads them
  - PREVENT/ALLOW MEDIUM REMOVAL: accepted
  - STOP, and the vendor reset 0xFF 0x08
- **TOC:** audio tracks have control byte 0x10. A data disc's track has 0x41: the Joyride's driver takes bit 6 of the first track's byte to mean data.
- **Audio:**
  - CD-DA: 44.1 kHz, 16-bit, stereo, little-endian.
  - Each 2352-byte sector goes out as six 392-byte isochronous packets then an empty one, matching the driver's 7-frame windows.
  - Paced by start-of-frame to 75 sectors a second.
  - The clips are mono and are duplicated to both channels. Each track ends with a second of silence.

## Diagnostic LED

The onboard LED is solid while audio is streaming. Otherwise it repeats a count of short blinks, then a pause, showing the furthest stage the host has reached since power-up:

| Blinks | Stage |
|---|---|
| 1 | Powered, no USB activity |
| 2 | Bus reset seen |
| 3 | Start-of-frame packets arriving: the port is enabled |
| 4 | Setup packet received |
| 5 | Device descriptor requested |
| 6 | Configuration descriptor requested |
| 7 | Configured |
| 8 | First ATAPI command received |
| 9 | First bulk reply read (mechanism status or TOC) |
| 10 | Play started |

On a Pico W or Pico 2 W the LED is driven through the wireless chip, so build with `PICO_BOARD=pico_w` or `pico2_w`. A plain `pico` build leaves it dark.

## Downloads

Each [release](https://github.com/Gadgetoid/clarion-cd-changer-pico/releases) has a `.uf2` for the Pico, Pico 2, Pico W and Pico 2 W. Every push's builds are in its Actions run, named with the commit.

## Building

```sh
cmake -S . -B build-pico -DPICO_SDK_PATH=/path/to/pico-sdk -DPICO_BOARD=pico
cmake --build build-pico
```

`PICO_BOARD` can be `pico`, `pico2`, `pico_w` or `pico2_w`.

`-DCHANGER_USB_LOG=ON` prints TinyUSB's device log (bus resets, setup requests, transfers) each ATAPI packet with the status it produced, and each slot load on UART0: GPIO0 TX, 115200 baud. RP2040 builds enable the SDK's workaround for erratum RP2040-E5 (missed end of bus reset behind a hub). It only acts on B0/B1 silicon and uses GPIO15 briefly after each reset.

Pico SDK 2.3.0 or later, with TinyUSB 0.21.0 or later in its `lib/tinyusb`. SDK 2.3.0 pins TinyUSB 0.18.0, so check out the newer one first: `git -C /path/to/pico-sdk/lib/tinyusb checkout 0.21.0`. Copy `clarion-cd-changer-pico.uf2` to the board in BOOTSEL mode.

`-DCHANGER_DISCS=...` sets the discs, slots 1-6, with paths relative to the source folder:

- `SLOT:TRACK[,TRACK...]`: an audio disc of up to 8 tracks, each a 16-bit little-endian mono 44.1 kHz raw file.
- `SLOT:data:FILE[,FILE...]`: a data disc. `tools/mkiso.py` builds an ISO 9660 image with the files in its root directory, with 8.3 names.

The default is

```
1:audio/disc1-track1.raw,audio/disc1-track2.raw;2:audio/disc2.raw;4:audio/disc4.raw;5:data:audio/disc5.mp3
```

`tools/make-test-audio.sh TEXT OUTPUT.raw` makes a clip with macOS `say` and `afconvert`, and `tools/make-test-mp3.sh TEXT OUTPUT.mp3` an MP3 with `lame` as well.

## Testing from a desktop

`tools/host_check.c` drives the changer over libusb as `atapiusb.dll` does. It plays an audio disc and saves what it streamed as a WAV, or reads a data disc with READ(10), lists its root directory and saves it as an ISO:

```sh
cc -o host_check tools/host_check.c $(pkg-config --cflags --libs libusb-1.0)
./host_check disc2.wav 2
```

The second argument loads a slot first and reports how long it took, so `./host_check disc5.iso 5` reads the data disc.

## Connecting

The AutoPC's 8-pin changer connector carries 12 V as well as USB's 5 V. Use an adapter that only brings out 5 V, ground, D+ and D−, check it with a meter before the first connection, and never let the 12 V pin reach the Pico.
