# HaloWatch

A watch firmware for the **Waveshare ESP32-S3-Touch-AMOLED-1.8** (368 × 448 AMOLED, touch, speaker, battery). The
look and the motion are modeled on **Wear OS**, using only open sources (see [Credits](#credits)).

It runs on **Halo**, a small UI library written from scratch for this board: its own display driver, its own touch
driver, its own drawing. No LVGL, no Arduino_GFX. Animations run at **60 fps with no dropped frames and no tearing**,
and when nothing moves, no frames are drawn at all. Left alone, it dims to an **Always On** clock and sleeps until you
touch it, press a button or pick it up.

HaloWatch started on the round ESP32-S3-Touch-AMOLED-1.75C. This version is for the rectangular 1.8 only: every
screen is laid out for 368 × 448, and what followed the round screen's edge is straight here. For the 1.75C, use
[v1.1](https://github.com/PopaSpinka/HaloWatch/releases/tag/v1.1) of the original repository (its
[video review](https://www.youtube.com/watch?v=7rBIQl6EG08) shows that version).

| Watch face | Weather | Weather, page 2 | Gallery |
| :---: | :---: | :---: | :---: |
| ![](docs/screenshots/face.png) | ![](docs/screenshots/weather.png) | ![](docs/screenshots/weather_ny.png) | ![](docs/screenshots/gallery.png) |
| **Gallery, end** | **Pages** | **Player** | **Volume** |
| ![](docs/screenshots/gallery_end.png) | ![](docs/screenshots/pages.png) | ![](docs/screenshots/player.png) | ![](docs/screenshots/volume.png) |
| **Settings** | **Display** | **Battery** | **Locked** |
| ![](docs/screenshots/settings.png) | ![](docs/screenshots/display.png) | ![](docs/screenshots/battery.png) | ![](docs/screenshots/lock.png) |
| **Always On** | | | |
| ![](docs/screenshots/aod.png) | | | |

The screenshots are taken from the board over USB (command `shot`); the Always On one shows what the panel displays
in its 8-colour idle mode, dimmed.

## What it does

- **Watch face**: digits and letters change with a rolling animation, like a mechanical counter. Tap the weather
  pill to open the weather.
- **Weather** for four cities, with page dots.
- **Gallery** of cards, as on a Pixel Watch: cards shrink and fade near the top and bottom edges, the list flies on
  with inertia and bounces back; at the end, a button at the bottom edge.
- **Transitions**: Fade between the face and the gallery, the Android 16 transition into screens, swipe back from
  the left edge that follows the finger.
- **Player** with real music (four 20-second public-domain excerpts), a wavy play button and a progress ring.
- **Settings**: a brightness slider (remembered after a restart) and a battery screen with a 24-hour chart.
- **Always On**: after 15 s without touches or motion the screen fades out and only the face's date and clock stay,
  dimmed, on black, with the panel in its low-power idle mode. The board sleeps and wakes once a minute for a moment
  to change the digits (and shift them a few pixels, so the AMOLED does not burn in). **Touch the screen, press BOOT
  or pick the watch up** — you are back where you were, at full brightness, at once; the waking touch presses
  nothing.
- **Buttons**: BOOT turns the screen fully off (the panel sleeps) and puts the board to sleep (a touch, BOOT or picking
  it up wakes it — picking up only after it has lain still, so turning it off in your hand does not wake it again);
  PWR locks the touch screen (a lock icon appears at the top), a long press unlocks. PWR works with the screen on:
  in Always On and with the screen off it does nothing (it does not wake the watch either).
- **Time**: kept by the board's real-time clock (PCF85063), which keeps going while the board is off as long as a
  battery or USB is connected. Set it from your computer with `python3 tools/halo_time.py`. Until it is set (or after
  it lost power), the watch starts at a random date and time. After every sleep the watch checks its own clock
  against it.

There is no Wi-Fi in this version. The weather and health numbers are demo data.

### Gestures

| Where | Gesture | What happens |
| --- | --- | --- |
| Watch face | swipe up | gallery |
| Watch face | tap the weather pill | weather (swipe up from the bottom edge to go back) |
| Gallery | swipe down from the top edge | watch face |
| Any screen | swipe right from the left edge | back |
| Any screen | swipe up from the bottom edge | watch face |
| Always On or dark screen | touch, BOOT or pick the watch up | back where you were, at once |

## The board

**[Waveshare ESP32-S3-Touch-AMOLED-1.8](https://www.waveshare.com/esp32-s3-touch-amoled-1.8.htm)** is a small
development board with a 1.8-inch AMOLED touch screen, sound, a motion sensor, a real-time clock and a battery
connector. Documentation — [Waveshare wiki](https://www.waveshare.com/wiki/ESP32-S3-Touch-AMOLED-1.8), examples —
[GitHub](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.8).

| Part | What it is | In HaloWatch |
| --- | --- | --- |
| Processor | ESP32-S3R8: two Xtensa LX7 cores up to 240 MHz, 512 KB SRAM, 8 MB PSRAM (octal) | both cores draw every frame; 80 MHz when nothing moves |
| Flash | 16 MB | firmware and a partition for music |
| Radio | Wi-Fi 2.4 GHz (802.11 b/g/n), Bluetooth 5 LE, onboard antenna | not used in this version |
| Screen | 1.8" AMOLED, 368 × 448, rounded corners, QSPI, TE signal: CO5300 (board V2) or SH8601 (V1) | own driver |
| Touch | capacitive: CST820 (V2) or FT3168 (V1), I2C | own driver |
| IO expander | TCA9554: panel reset and power, touch reset, the motion sensor's interrupt | set up before the display |
| Motion sensor | QMI8658, 6 axes: accelerometer and gyroscope | wakes the watch when you pick it up |
| Real-time clock | PCF85063, powered from the power chip's backup rail | keeps the time across restarts |
| Power | AXP2101 power chip, connector for a 3.7 V Li-ion battery (MX1.25), charging over USB | battery screen, PWR button |
| Sound | ES8311 codec with a speaker amplifier and a microphone | the player |
| Buttons | PWR (to the power chip) and BOOT | lock; screen off and sleep |
| USB | Type-C, the ESP32-S3's own USB: flashing and a serial port | flashing, USB commands |
| microSD | slot (1-bit SDMMC) | not used |

**Two revisions.** The board was first sold with an SH8601 display and FT3168 touch (V1); since mid-2026 it comes
with a CO5300 display and CST820 touch (V2), whose display columns start 16 pixels in. The pins are the same. The
firmware tells them apart at start by which touch address answers (0x15 — V2, 0x38 — V1) and sets the display up for
it. **Tested on V2 only**; V1 is written from Waveshare's examples and runs its display bus at their 40 MHz instead of
80.

An I2C scan of a V2 board finds `0x15` CST820, `0x18` ES8311, `0x20` TCA9554, `0x34` AXP2101, `0x51` PCF85063 and
`0x6B` QMI8658 (plus `0x7E`, an address reserved by the I2C standard, as on the 1.75C).

## How it works

- **Only what changed is drawn.** Every element knows where it was and where it is now; only those parts of the
  screen are redrawn and sent. A new minute on the face is ~5 % of the screen, ~1 ms.
- **Own display driver.** The screen is drawn in bands of 16 rows. While one band goes out over QSPI by DMA, the next
  one is already being drawn. The whole screen is ~8 ms of bus time at 80 MHz (faster than the panel's datasheet
  allows: see [Known limitations](#known-limitations)).
- **Both cores draw each band**, left and right halves, with a moving border so they finish together.
- **No tearing.** The display reports each refresh with its TE signal; a light frame is sent ahead of the refresh,
  a heavy one right behind it.
- **Own touch driver.** The touch chip raises a pin on every report; a task reads it and keeps the finger's speed,
  so lists fly on and transitions decide whether to finish.
- **Steady motion.** The animation clock is the moment the screen will show the frame (taken from the TE signal,
  like Android's Choreographer), so every frame moves by the same step; and a moving screen does not switch between
  "ahead of the refresh" and "behind it" mid-way — that used to show a frame twice or drop one.
- **The finger, resampled.** The touch chip reports ~100 times a second, out of step with the 60 Hz screen. The
  finger is taken at a fixed moment before each frame is shown, between two reports, as Android does: content under
  the finger moves by even steps.
- **Light sleep.** Memory and program stay, so waking takes ~20–35 ms to a picture — no boot. The AMOLED keeps the
  Always On picture by itself while the processor sleeps. Time in sleep is counted by the fast RC oscillator / 256:
  the default slow one ran 0.5 % fast (half a minute per hour asleep), this one 0.03–0.06 % — up to a minute a day,
  so after every sleep the clock is compared with the real-time clock and set from it when they are 2 s or more
  apart.
- **Springs, as in Wear OS.** Stiffness, damping, durations and how cards shrink at the edge come from the open
  source code of Compose for Wear OS. A spring is solved exactly, so a bounce looks the same at any frame rate.

Measured on a V2 board (the frame-rate report the firmware prints every 5 s; frame time is the average per drawn
frame, including the last band going out):

| What | Frame time | Missed frames |
| --- | --- | --- |
| Idle | no frames | — |
| New minute on the face | ~1.2 ms (max 4.4) | 0 |
| Paging | ~2.7 ms (max 4.3) | 0 |
| Scrolling the card list | ~11–12 ms (max 17, sent right behind the refresh) | 0 |
| Player, while music plays | ~6–8 ms (max 16) | 0 |
| Always On | one frame a minute, the rest asleep | — |

The frame budget is 16.7 ms.

### Power

The board cannot measure current itself: the AXP2101 power chip's ADC reads only voltages (battery, USB, system) and
its temperature, and there is no current-sense part on the board. Measured with a USB power meter instead (V2, no
battery, 5 V):

| State | USB power |
| --- | --- |
| Watch face on, nothing moving — CPU held at 240 MHz (as before the power work) | 0.25 W |
| Watch face on, nothing moving — CPU at 80 MHz (now) | 0.15 W |
| Screen off (BOOT) or Always On, staying up on USB | 0.15 W |
| Always On really asleep (light sleep; `usb on`) | reads 0 W |

What the firmware does for that:

- **The CPU drops to 80 MHz** after half a second with nothing to draw and goes back to 240 MHz before the next frame
  with something to draw. The prebuilt Arduino core has ESP-IDF's power management compiled out, so the frame engine
  does it itself.
- **Screen off puts the panel to sleep** (Sleep In), not only blank: a blank panel kept scanning at 60 Hz. Nothing
  is drawn while it is off — with music playing too, the CPU stays at 80 MHz — and switching it on redraws the
  screen.
- **Always On uses the panel's idle mode**: 15 Hz and 8 colours (`aod idle off` brings back the grey anti-aliased
  version). The frame engine follows the panel's 15 Hz there.
- **The touch chip's own low-power scan** runs while the board sleeps; awake, it scans at full rate (in low-power
  scan a light, quick swipe was sometimes missed).
- **Sound switches itself off** 3 s after it goes quiet: the codec to standby, I2S stopped and the codec's analog
  supply (ALDO1) off. The next sound — the first one after start as well — brings it back in ~60 ms, without a pop.
  Before a real sleep it is switched off at once.
- **Unused power rails off**: the AXP2101 comes up with all its converters and regulators on; only DCDC1 and ALDO1
  are wired on this board.
- **Motion polling**: the motion sensor's interrupt reaches only the IO expander, whose own interrupt goes nowhere, so
  in sleep the board wakes for a moment (~0.75 ms) 4 times a second to ask the sensor whether it has seen motion — its
  wake-on-motion flag, which it keeps until it is read (`motion poll N` changes the interval). Once a second the same
  wake-up asks the power chip whether USB has been plugged in.

The `power` command shows what the board can measure (voltages, rails, CPU clock and load, frame and refresh rate)
and switches test states for a meter: `power cpu 80|240|auto`, `power panel sleep|on`, `power white 255`,
`power touch sleep|on`, `power nap 30`, `power reset` and more (`power help`).

### Known limitations

- **The display bus runs at 80 MHz, above the CO5300's datasheet.** For pixels over 4-wire QSPI the datasheet allows
  50 MHz. 80 MHz works on the V2 board this was developed and measured on (as it did on the round 1.75C), but it is
  outside the specification. The ESP32-S3 makes 80 MHz / n, so the next step down is 40 MHz: add
  `cfg.bus_hz = 40000000;` before `halo_begin` in `setup()` (`HaloWatch.ino`; the field is `HaloConfig.bus_hz`) — the
  whole screen then takes ~16 ms of bus time instead of ~8, and heavy frames (the card list) are sent behind the
  refresh more often. V1 (SH8601) already runs at 40 MHz.
- **No low-battery switch-off.** The firmware shows the battery level but does nothing about an empty one; only the
  AXP2101's own power-off threshold protects the cell, at its default of 2.6 V.
- **The real-time clock's crystal load is not tuned.** The PCF85063's CAP_SEL bit is left as found (7 pF; the board
  adds 22 pF capacitors of its own): which setting keeps better time has not been measured.
- **Images and masks are at most 256 px wide** (a byte per column number in the assets' row tables); nothing checks
  it. The widest one here is 87 px.
- A `prof` line in the log loses its end when a part takes 10 ms or more (log lines are cut at 192 bytes).
- Swiping up to the gallery in the split second while the Weather screen (opened from the face) is still closing
  places the face for one frame as that closing transition left it.
- Comments in the code mention `docs/…`, `lib/…`, `projects/…`, `experiments/…`, `design/…` and `tools/trace.py`,
  `record.py`, `screenshot.py`: they belong to the larger project this firmware was developed in and are not part of
  this repository.

## Install

### Ready file (easiest)

Download **`HaloWatch-v2.0-full.bin`** from [Releases](../../releases) — it holds the firmware and the music. Write it
to the board at address **0x0**. It replaces everything on the flash, saved settings (brightness, lock, battery
history) included. (The `HaloWatch-v1.1-full.bin` in the original repository is for the round 1.75C.)

**In the browser** (Chrome or Edge, any OS): open [ESP Tool](https://espressif.github.io/esptool-js/), connect the
board by USB, press **Connect**, set the flash address to `0x0`, choose the file and press **Program**.

**From the command line** (macOS, Linux, Windows; needs Python 3):

```bash
pip install esptool
esptool --chip esp32s3 --after watchdog-reset write-flash 0x0 HaloWatch-v2.0-full.bin
```

esptool finds the board itself; if not, add `--port` with the board's port: `/dev/cu.usbmodem101` on macOS,
`/dev/ttyACM0` on Linux, `COM5` on Windows. On Linux you may need to add yourself to the `dialout` group first.

If the board doesn't connect: hold **BOOT**, plug in the cable, release **BOOT**, and try again. If the screen stays
black after writing, replug the cable (see below: the usual reset over USB can leave this board in download mode).

Then set the clock from your computer (with this repository checked out; needs `pyserial`, which comes with esptool):
`python3 tools/halo_time.py`. Until then the watch starts at a random time.

### From source

You need [arduino-cli](https://arduino.github.io/arduino-cli/latest/installation/) (macOS: `brew install arduino-cli`)
and the ESP32 core **3.3.11**:

```bash
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32@3.3.11
```

Build and upload (replace the port with yours: `/dev/cu.usbmodem101` on macOS, `/dev/ttyACM0` on Linux, `COM5` on
Windows):

```bash
arduino-cli compile --upload -p /dev/cu.usbmodem101 --libraries libraries --fqbn "esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,FlashMode=qio,PartitionScheme=app3M_fat9M_16MB,USBMode=hwcdc,CDCOnBoot=cdc" HaloWatch
```

**If the board stays in download mode after uploading** (a black screen; it happened on our board — the usual reset
over USB starts the ROM bootloader again), restart it with a watchdog reset, or replug the cable:

```bash
esptool --chip esp32s3 --port /dev/cu.usbmodem101 --after watchdog-reset chip-id
```

If the board doesn't connect at all: hold **BOOT**, plug in the cable, release **BOOT**, and try again.

Music for the player is written once, into its own flash partition (`ffat` at 0x610000; needs `ffmpeg` and
`esptool`):

```bash
python3 tools/halo_music.py HaloWatch --flash --port /dev/cu.usbmodem101
```

Your own music works the same way: put a file into `HaloWatch/assets/music/` (any format ffmpeg reads) and add a
line to `HaloWatch/assets/music.conf`.

Set the clock from your computer (needs `pyserial`, which comes with esptool):

```bash
python3 tools/halo_time.py --port /dev/cu.usbmodem101
```

Fonts, icons and images are already built into `HaloWatch/src/halo_assets.*`. To change them, edit
`HaloWatch/assets/halo.conf` and run `python3 tools/halo_assets.py HaloWatch` (needs `pip install numpy pillow`; the
fonts are downloaded from their original repositories into `tools/fonts/` on first run).

### USB commands

The firmware listens on the USB serial port (115200). A few commands: `face`, `face off`, `open 0`…`5`, `back`,
`tap X Y`, `swipe up|down|left|right [edge]`, `pwr`, `pwr long`, `boot`, `batdemo`, `time [YYYY-MM-DD HH:MM[:SS]]`,
`shot`, `log`, `sys`, `power`, `motion`; Always On: `sleep`, `wake`, `aod on|off`, `aod idle on|off`, `idle N`
(seconds, 0 — never).

`boot`, `tap`, `swipe` and the other synthetic input are for a watch that is awake: unlike the real BOOT button or a
real touch they do not wake it from Always On or from the dark — send `wake` first. `pwr` there does nothing, as the
button. `aod on|off` is used the next time the watch goes idle; `aod idle on|off` applies at once.

When you open the port yourself: the ESP32-S3's USB serial resets the chip if RTS is high while DTR is low. Open it
with both high, then drop RTS first and DTR second (`tools/halo_time.py` does this); many terminal programs drop DTR
first and reset the board on every connect.

On USB power the watch does not really sleep (the USB port would go quiet and the board could not be flashed): it
dims and wakes the same way, the processor just slows down. On battery it really sleeps; plugged into USB while
asleep, it notices within about a second and stays up from then on, so the port comes up (it looks between the motion
sensor's polls: a sketch that doesn't start the motion sensor, `halo_motion_begin`, sleeps on until something else
wakes it). `usb on` makes it sleep on
USB too — for measurements only: after a long real sleep our Mac dropped the board until it was replugged.

## Project layout

| Folder | What's inside |
| --- | --- |
| `HaloWatch/` | The firmware: `HaloWatch.ino` (gallery, pages, the clock), `face.h`, `weather.h`, `player.h`, `music.h`, `settings.h`, `display.h`, `battery.h`, `power.h` (Always On and sleep); `assets/` — fonts, icons and music sources |
| `libraries/Halo/` | The Halo library: display and touch drivers, the IO expander and board revision, frame engine, drawing, springs, lists, screen transitions, audio, sleep and wake-up, the real-time clock, the `power` lab |
| `tools/` | `halo_assets.py` — fonts, icons and images for Halo; `halo_music.py` — music for the player; `halo_time.py` — set the clock |

## Versions

| Version | What's new |
| --- | --- |
| [2.0](../../releases/tag/v2.0) | Port to the ESP32-S3-Touch-AMOLED-1.8 (V1 and V2): rectangular layout, the real-time clock, power work (CPU scaling, panel sleep, audio and touch power-down); fixes from a code review (frame engine, sleep and wake, power chip, clock, sound) |
| [1.1](https://github.com/PopaSpinka/HaloWatch/releases/tag/v1.1) | Always On and sleep (wake by touch, BOOT or picking the watch up), steadier motion, smoother dragging, BOOT puts the board to sleep (1.75C) |
| [1.0](https://github.com/PopaSpinka/HaloWatch/releases/tag/v1.0) | First release (1.75C) |

## Credits

**The interface is modeled on Wear OS, using only open sources.** The code is written from scratch. No firmware or
app was decompiled or reverse-engineered, and no code was taken from GPL projects. The motion numbers and ideas
come from:

| Source | License | What we used |
| --- | --- | --- |
| [androidx](https://github.com/androidx/androidx) — Compose for Wear OS | Apache 2.0 | spring stiffness and damping, durations and easing curves, how cards shrink at the edge, swipe back, indicators |
| [Horologist](https://github.com/google/horologist) | Apache 2.0 | player: sizes, the wavy button, the progress ring, icon animation timing |
| [wear-os-samples](https://github.com/android/wear-os-samples) | Apache 2.0 | how a screen is put together from components |
| [PebbleOS](https://github.com/coredevices/PebbleOS) | Apache 2.0 | screen transition techniques on a microcontroller |
| [Material Design 3](https://m3.material.io) and Wear OS design guidelines | public guidelines | overall style: colors, corner radii, sizes |

Third-party parts included in this repository:

| What | Author | License |
| --- | --- | --- |
| Google Sans Flex font (glyphs rendered into `HaloWatch/src/halo_assets.cpp`) | Google | [SIL OFL 1.1](https://openfontlicense.org) |
| Font Awesome Free icons (rendered into `HaloWatch/src/halo_assets.cpp`) | Fonticons, Inc. | icons [CC BY 4.0](https://fontawesome.com/license/free) |
| ES8311 codec register sequence (`libraries/Halo/src/halo_audio.cpp`) | based on Espressif's es8311 driver | Apache 2.0 |
| Board pins, the IO expander and display start-up sequences, board revisions | based on [Waveshare examples](https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.8) | Apache 2.0 |

Music — 20-second excerpts of [Musopen](https://musopen.org) recordings from Wikimedia Commons:

| Piece | Performer | License |
| --- | --- | --- |
| [Erik Satie — Gymnopédie No. 1](https://commons.wikimedia.org/wiki/File:Erik_Satie_-_gymnopedies_-_la_1_ere._lent_et_douloureux.ogg) | Robin Alciatore | public domain |
| [J. S. Bach — Goldberg Variations, Aria](https://commons.wikimedia.org/wiki/File:Bach,_Goldberg_Variations,_Aria_(Musopen_version).ogg) | Shelley Katz | CC0 1.0 |
| [L. van Beethoven — Sonata No. 8 "Pathétique", II. Adagio cantabile](https://commons.wikimedia.org/wiki/File:Beethoven,_Sonata_No._8_in_C_Minor_Pathetique,_Op._13_-_II._Adagio_cantabile.ogg) | Paul Pitman | CC0 1.0 |
| [F. Chopin — Nocturne Op. 15 No. 1](https://commons.wikimedia.org/wiki/File:Chopin_-_Nocturne_Op._15_no._1_in_F_major.ogg) | Luke Faulkner | CC0 1.0 |

## License

The code of this repository is under the **MIT** license ([LICENSE](LICENSE)): you may use it for anything,
including commercial projects. The third-party parts above keep their own licenses.

This is an independent project. It is not affiliated with or endorsed by Google, Espressif or Waveshare. Wear OS,
Pixel Watch, Android and Material Design are trademarks of Google LLC; ESP32 is a trademark of Espressif Systems; Waveshare is a trademark of Waveshare Electronics;
the names are used only to describe what the interface looks like and what it runs on.
