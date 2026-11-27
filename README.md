# ESP32 Bedside Alarm Clock

A fully self-contained bedside alarm clock built on an ESP32, featuring a large 7-segment time display, a 1.3" OLED secondary display, a real-time clock module, and microSD audio playback over I2S — all controlled by five tactile push buttons, with alarm settings and brightness saved to flash so they survive power loss.

> **Status:** Hardware-verified and running. No simulation code. Built against real components listed below.

---

## Table of Contents

- [Features](#features)
- [Hardware List](#hardware-list)
- [Wiring and Pin Assignments](#wiring-and-pin-assignments)
- [Library Requirements](#library-requirements)
- [Build Instructions](#build-instructions)
- [Upload Instructions](#upload-instructions)
- [First-Time RTC Setup](#first-time-rtc-setup)
- [SD Card Setup](#sd-card-setup)
- [Alarm Sound Setup](#alarm-sound-setup)
- [Usage](#usage)
- [OLED Display](#oled-display)
- [Serial Debug Output](#serial-debug-output)
- [Troubleshooting](#troubleshooting)
- [Future Roadmap](#future-roadmap)
- [License](#license)

---

## Features

| Feature | Detail |
|---|---|
| Time display | 12-hour format with blinking colon on Adafruit 1.2" HT16K33 7-segment |
| Secondary display | Day of week, date, and alarm status on 1.3" SH1106 128x64 OLED |
| Real-time clock | DS3231 with battery backup — keeps time through power loss |
| Time setting | Set the RTC from the buttons — no recompile needed |
| Alarm audio | Plays a random `.mp3` or `.wav` from the root of a FAT32 microSD card (up to 20 files), at full volume, until snoozed or stopped |
| Snooze | Tap the Alarm button while ringing — 9 minutes (configurable in code) |
| One-button alarm control | Tap = snooze, **hold 3 s** = alarm on/off — single button on GPIO 26 |
| Brightness | 5 levels, cycled by button, applied to both displays |
| Persistence | Alarm time, alarm on/off state, and brightness stored in ESP32 NVS (Preferences) — survive reset and power loss |
| Retrigger prevention | Alarm will not fire again within the same minute; re-arms automatically the next day |
| Non-blocking | No `delay()` in the main loop — `millis()` timing throughout, audio pipeline serviced continuously |
| Serial debug | `[BOOT]` lines for every subsystem, the reset reason and free heap, `[BTN]` button events and `[AUDIO]` playback messages at 115200 baud |

---

## Hardware List

| Qty | Component | Notes |
|---|---|---|
| 1 | ESP32 38-pin DevKit (ESP32 Dev Module / WROOM-32) | Not a WROVER — GPIO 16/17 must be free |
| 1 | Adafruit 1.2" 4-Digit 7-Segment Display with I2C Backpack | HT16K33 driver, I2C address 0x70 |
| 1 | Hosyond 1.3" I2C 128x64 SH1106 OLED Display (white) | I2C interface, 4-pin (VCC/GND/SDA/SCL) |
| 1 | DS3231 AT24C32 IIC RTC Module | DS3231 at 0x68; AT24C32 EEPROM at 0x57 (unused) |
| 1 | Adafruit MicroSD Card Breakout Board+ [ADA254] | SPI interface |
| 1 | MicroSD card | FAT32 formatted, any size |
| 1 | NULLLAB I2S audio amplifier with speaker kit | NS4168, MAX98357A-compatible I2S Class D amp |
| 5 | Momentary push buttons (SPST NO) | Panel or breadboard mount |
| — | Jumper wires, breadboard or enclosure, power supply | |

---

## Wiring and Pin Assignments

### Complete Pin Table

| Function | Signal | GPIO | Direction |
|---|---|---|---|
| **OLED** — SH1106 (software I2C, alone on these pins) | SDA | 21 | Bidirectional |
| **OLED** — SH1106 (software I2C, alone on these pins) | SCL | 22 | Output |
| **I2C bus 1** (`TwoWire(1)`) — HT16K33 7-segment + DS3231 RTC | SDA | 18 | Bidirectional |
| **I2C bus 1** (`TwoWire(1)`) — HT16K33 7-segment + DS3231 RTC | SCL | 19 | Output |
| **Button** SET | — | 32 | Input (PULLUP) |
| **Button** Hour+ | — | 33 | Input (PULLUP) |
| **Button** Minute+ | — | 25 | Input (PULLUP) |
| **Button** Alarm / Snooze | — | 26 | Input (PULLUP) |
| **Button** Brightness | — | 14 | Input (PULLUP) |
| **SD SPI** CS | CS | 5 | Output |
| **SD SPI** Clock | SCK | 13 | Output |
| **SD SPI** MOSI | DI | 23 | Output |
| **SD SPI** MISO | DO | 34 | Input |
| **I2S** BCLK | BCLK | 4 | Output |
| **I2S** Word Select | LRC/WS | 16 | Output |
| **I2S** Data | DIN | 17 | Output |

> No reserved flash pins (GPIO 6–11) are used. GPIO 34 is input-only, which is fine for SD MISO (data flows into the ESP32).
> GPIO 27, 15, and 2 are free for future expansion.
> GPIO 14 can emit a brief pulse for a few milliseconds at power-on (debug clock strapping behaviour) — harmless for a button input.

---

### OLED — SH1106 alone (GPIO 21 / 22)

The OLED runs **software (bit-banged) I2C** via U8g2 on its own two pins. Nothing else shares them, and the sketch never calls `Wire.begin()` on 21/22: on ESP32 core 3.x a hardware `Wire` driver on the same pins wedges U8g2.

```
ESP32 GPIO 21 (SDA) ──── SH1106 SDA
ESP32 GPIO 22 (SCL) ──── SH1106 SCL
3.3 V               ──── SH1106 VCC
GND                 ──── SH1106 GND
```

### I2C Bus 1 — HT16K33 7-Segment + DS3231 RTC (GPIO 18 / 19)

Both run on the second hardware I2C peripheral (`TwoWire bus1(1)`, 50 ms timeout).

```
ESP32 GPIO 18 (SDA) ──+── HT16K33 D (SDA)
                      +── DS3231 SDA
ESP32 GPIO 19 (SCL) ──+── HT16K33 C (SCL)
                      +── DS3231 SCL
5 V (VIN)     ──── HT16K33 +
3.3 V         ──── HT16K33 VIO, DS3231 VCC
GND           ──── HT16K33 -, DS3231 GND
```

**I2C addresses — no conflicts:**

| Address | Device | Pins |
|---|---|---|
| 0x3C | SH1106 OLED (try 0x3D if init fails) | GPIO 21/22 (software I2C) |
| 0x57 | AT24C32 EEPROM on RTC module (unused) | bus 1 (GPIO 18/19) |
| 0x68 | DS3231 RTC | bus 1 (GPIO 18/19) |
| 0x70 | HT16K33 7-segment backpack | bus 1 (GPIO 18/19) |

### MicroSD Card Breakout (SPI, custom pins)

```
GPIO  5 ──────── CS
GPIO 13 ──────── CLK
GPIO 23 ──────── DI  (MOSI)
GPIO 34 ──────── DO  (MISO)
5 V     ──────── 5V   (ADA254 has an onboard regulator + level shifting)
GND     ──────── GND
```

### I2S Amplifier (NULLLAB NS4168 / MAX98357A-compatible)

```
GPIO  4 ──────── BCLK
GPIO 16 ──────── LRC   (also labelled WS on some amps)
GPIO 17 ──────── DIN
5 V     ──────── VIN
GND     ──────── GND
```

> GPIO 16/17 are only safe on WROOM-based boards. On a WROVER (PSRAM) board these pins are reserved — reassign `I2S_LRC` / `I2S_DOUT` in the sketch.

### Push Buttons

Wire one leg of each button to the GPIO pin listed below. Wire the other leg to **GND**. The sketch uses `INPUT_PULLUP`, so no external resistors are needed. Debounce (30 ms) is handled in software.

```
ESP32 GPIO 32 ──── [SET button]            ──── GND
ESP32 GPIO 33 ──── [Hour+ button]          ──── GND
ESP32 GPIO 25 ──── [Minute+ button]        ──── GND
ESP32 GPIO 26 ──── [Alarm/Snooze button]   ──── GND
ESP32 GPIO 14 ──── [Brightness button]     ──── GND
```

---

## Library Requirements

Install all libraries before opening the sketch in Arduino IDE.

| Library | Install via | Purpose |
|---|---|---|
| **RTClib** (Adafruit) | Arduino Library Manager | DS3231 real-time clock |
| **Adafruit GFX Library** | Arduino Library Manager | Required by LED Backpack |
| **Adafruit LED Backpack Library** | Arduino Library Manager | HT16K33 7-segment display |
| **U8g2** (Oliver Kraus) | Arduino Library Manager | SH1106 OLED display |
| **ESP32-audioI2S** (schreibfaul1) | GitHub ZIP — see below | WAV/MP3 playback + I2S |
| **SD / SPI / Wire / Preferences** | Built-in (ESP32 Arduino core) | MicroSD, buses, NVS storage |

### Installing ESP32-audioI2S from GitHub

This library is not in the Arduino Library Manager:

1. Open [github.com/schreibfaul1/ESP32-audioI2S](https://github.com/schreibfaul1/ESP32-audioI2S)
2. Click **Code -> Download ZIP**
3. In Arduino IDE: **Sketch -> Include Library -> Add .ZIP Library...**
4. Select the downloaded ZIP

> **Important:** if you have Arduino's official **"Audio" library** (for the SAM/Due architecture) installed in `Documents/Arduino/libraries/Audio`, **delete it**. It shadows `Audio.h` and produces `'Dacc' does not name a type` / `'Audio' does not name a type` compile errors. Only ESP32-audioI2S should provide `Audio.h`.

> Use the current master ZIP, not an old release tag — only recent versions of ESP32-audioI2S compile against ESP32 Arduino core 3.x.

---

## Build Instructions

1. **Install the ESP32 Arduino core** via Boards Manager:
   - In Arduino IDE: **File -> Preferences -> Additional boards manager URLs**
   - Add: `https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json`
   - Open **Tools -> Board -> Boards Manager**, search `esp32`, install **esp32 by Espressif Systems**

2. **Install the libraries** listed in [Library Requirements](#library-requirements)

3. **Open** `alarm_clock_final.ino` in Arduino IDE (it will offer to put it in a folder of the same name: accept)

4. **Select your board:** Tools -> Board -> **ESP32 Arduino -> ESP32 Dev Module**

5. **Board settings:**

   | Setting | Value |
   |---|---|
   | Board | ESP32 Dev Module |
   | Upload Speed | 921600 |
   | CPU Frequency | 240 MHz |
   | Flash Frequency | 80 MHz |
   | Flash Mode | QIO |
   | Flash Size | 4MB (32Mb) |
   | Partition Scheme | Default 4MB with spiffs (switch to "Huge APP" only if the sketch outgrows it) |
   | Core Debug Level | None |
   | PSRAM | Disabled |

6. **Verify (compile) first** with the checkmark button before connecting hardware. Fix any library-not-found errors before proceeding.

---

## Upload Instructions

1. Connect the ESP32 to your PC via USB
2. Select the correct **Port** under Tools -> Port (e.g. `COM3` on Windows, `/dev/ttyUSB0` on Linux, `/dev/cu.usbserial-*` on macOS)
3. Click the **Upload** button (right arrow)
4. If upload fails with "Failed to connect":
   - Hold the **BOOT** button on the ESP32 while clicking Upload
   - Release BOOT once `Connecting...` appears in the output console
5. After upload, open **Tools -> Serial Monitor** at **115200 baud** to see boot output

---

## First-Time RTC Setup

The DS3231 retains time through power loss using its coin-cell battery (typically CR2032, 5–10 year life).

**You normally don't need to touch the code:** the sketch calls `rtc.lostPower()` on boot and, if the RTC has lost its battery backup, sets it to the sketch's compile time automatically. From there, set the exact time from the buttons:

1. Press **SET** once — the 7-segment blinks and the OLED shows `SET TIME`
2. Use **Hour+** and **Minute+** to dial in the current time
3. Press **SET** — if you changed the time, the RTC is written (seconds reset to 0); either way you move on to alarm setting
4. Press **SET** again to return to the normal clock

---

## SD Card Setup

1. **Format** the microSD card as **FAT32** (not exFAT, not NTFS)
   - Windows: right-click the drive -> Format -> FAT32
   - macOS: Disk Utility -> Erase -> MS-DOS (FAT)
2. **Put one or more `.mp3` or `.wav` files at the root** of the card (not inside any folder). Any names work; the sketch reads up to 20 and plays one at random each time the alarm rings. Keep names under about 30 characters.
3. Insert the card into the breakout before powering on

The sketch reports SD status on boot via Serial:
```
[BOOT] SD card ok
[BOOT] found sound file: /birds.mp3
[BOOT] 1 sound file(s) found on SD
```
or `[BOOT] SD card init FAILED - alarm will be silent`.

---

## Alarm Sound Setup

| File | Format requirements |
|---|---|
| `*.mp3` | MP3, any standard bitrate |
| `*.wav` | PCM WAV, 8–48 kHz, mono or stereo, 16-bit |

When a file ends, another random one starts, until the alarm is snoozed or stopped. Volume is `audio.setVolume(21)`, the maximum (range 0–21). The board has no PSRAM, so the decoder runs with a small RAM-only buffer (`audio.setBufsize(16000, 0)`).

**There is no backup tone.** If the card has no `.mp3`/`.wav` files, fails to initialize, or the audio driver fails to start, the alarm still triggers — both displays flash — but silently. Check the Serial output at boot.

> At full volume the amp can draw enough to brown out a weak supply. If the ESP32 restarts when the alarm starts (the `[BOOT]` lines appear again, reset reason 9), use a 2 A USB supply or lower `setVolume()`.

---

## Usage

### Modes (SET button cycles through them)

| Press SET | Mode | 7-segment shows | OLED shows |
|---|---|---|---|
| — | Normal clock | Current time, blinking colon | Day, date, alarm status |
| 1st press | Time setting | Time being set (blinking) | `SET TIME` |
| 2nd press | Alarm setting | Alarm time (blinking) | `SET ALARM` + ON/OFF |
| 3rd press | Back to normal | Current time | Day, date, alarm status |

Leaving time-setting mode writes the new time to the DS3231 with seconds zeroed, but only if Hour+ or Minute+ was pressed: passing through the screen doesn't rewind the clock. When the alarm fires during a setting screen (other than SET ALARM), it drops back to the normal clock.

### Buttons

| Button | Normal mode | Time setting | Alarm setting | While alarm is ringing |
|---|---|---|---|---|
| **SET** (32) | Enter time setting | Save time, go to alarm setting | Return to normal | — |
| **Hour+** (33) | — | Hour +1 (wraps 23->0) | Alarm hour +1 | — |
| **Minute+** (25) | — | Minute +1 (wraps 59->0) | Alarm minute +1 | — |
| **Alarm** (26) tap | — | — | — | **Snooze 9 minutes** |
| **Alarm** (26) **hold 3 s** | Toggle alarm ON/OFF | Toggle alarm ON/OFF | Toggle alarm ON/OFF | **Stop for the day** |
| **Brightness** (14) | Cycle 5 brightness levels (both displays) | same | same | — |

- Alarm time, on/off state, and brightness are saved to flash immediately on change and restored at boot
- A snoozed alarm shows `SNOOZE h:mm AM/PM` on the OLED so you know when it's coming back
- Toggling the alarm off also cancels any pending snooze
- After being stopped for the day, the alarm re-arms automatically for the next day
- The 3-second hold registers *while you're still holding* — the OLED status updates the moment it triggers

---

## OLED Display

The Hosyond 1.3" SH1106 OLED (128x64) layout in normal clock mode:

```
+------------------------+
|          THU           |  <- Day of week (Logisoso 24 px)
|      JULY 2, 2026      |  <- Date from RTC (Helvetica bold 10)
|                        |
|     ALARM 6:30 AM      |  <- Status line (6x10): ALARM h:mm / SNOOZE h:mm / ALARM OFF
+------------------------+
```

Other screens: `SET TIME` and `SET ALARM` during setting modes (with button hints), and a flashing `WAKE UP` screen with `TAP=SNOOZE  HOLD=OFF` while the alarm rings.

The OLED redraws **only when its content changes** (date rollover, mode change, alarm state change) — software I2C is slow (~100 ms per full frame), so avoiding redundant redraws keeps the audio pipeline smooth and eliminates flicker. The 7-segment display refreshes 10x per second on its own fast hardware I2C bus.

---

## Serial Debug Output

Open the Serial Monitor at **115200 baud**. Every boot prints a `[BOOT]` line per step, so a hang shows exactly where it stopped:

```
[BOOT] setup() started
[BOOT] reset reason: 1
[BOOT] PSRAM found=0, size=0 bytes
[BOOT] buttons ok
[BOOT] bus1 (18/19) ok
[BOOT] RTC ok
[BOOT] OLED ok
[BOOT] 7-segment ok
[BOOT] SD card ok
[BOOT] 1 sound file(s) found on SD
[BOOT] audio ok
[BOOT] setup() complete
```

Problems show as `[BOOT] DS3231 NOT FOUND on SDA=18 / SCL=19!`, `[BOOT] SD card init FAILED - alarm will be silent` or `[BOOT] audio unavailable ...`. Free heap is printed after each big step. While running, `[BTN]` lines show every press, release and long hold, and `[AUDIO]` lines show which file plays plus the ESP32-audioI2S library's own messages (file not found, unsupported format, decoder errors).

---

## Troubleshooting

### Compile error: `'Audio' does not name a type` / `'Dacc' does not name a type`
- The wrong `Audio.h` is being picked up — Arduino's official Audio library for the SAM/Due architecture is installed
- Quit the IDE, delete `Documents/Arduino/libraries/Audio`, install **ESP32-audioI2S** from GitHub ZIP instead
- The warning `library Audio claims to run on sam architecture(s)` at the top of the compile log confirms this is the problem

### `SPI.h` or `SD.h` not found
- These ship inside the ESP32 core, not the Library Manager — make sure **Tools -> Board** is set to **ESP32 Dev Module**, not an Arduino AVR board
- "Multiple libraries were found for SD.h / Preferences.h" messages are informational and harmless

### OLED stays blank
- Try address 0x3D: some SH1106 modules differ — U8g2 usually auto-detects, but check the module's back for an address jumper
- Verify VCC is on 3.3 V and SDA/SCL aren't swapped

### Time shows wrong / resets to compile time
- The DS3231 coin cell is dead or missing — replace the CR2032
- Set the correct time from the buttons (SET -> Hour+/Minute+ -> SET)

### `DS3231 not found` on Serial
- Check SDA/SCL wiring to GPIO 18/19 (shared with the 7-segment) and module power
- Run an I2C scanner with `Wire.begin(18, 19)`: it should list 0x68 and 0x70 (and 0x57)

### No sound when alarm triggers
- Check Serial at boot for the SD and sound-file lines, and the `[AUDIO]` lines when it rings
- Confirm the files are at the card root and end in `.mp3` or `.wav`
- Verify amp wiring (BCLK=4, LRC=16, DIN=17) and that VIN has 5 V
- Volume is already at the maximum, `audio.setVolume(21)`

### Alarm does not trigger
- Hold the Alarm button (GPIO 26) for 3 seconds until the OLED shows `ALARM h:mm`
- Verify the alarm time in SET ALARM mode
- The alarm only fires from the normal clock screen — exit setting modes

### Buttons register twice or not at all
- Confirm each button wires GPIO -> button -> GND (no external resistors needed)
- Increase `DEBOUNCE_MS` from 30 if your buttons are especially noisy

---

## Future Roadmap

**Alarm & display:**
- [x] Persist alarm settings so they survive power loss (ESP32 NVS / Preferences)
- [x] Brightness control for both displays
- [x] Snooze
- [x] Set the clock from the buttons
- [ ] Multiple alarm slots with day-of-week scheduling
- [ ] Auto-dim at night (photoresistor or time schedule)
- [ ] Volume adjustment from the buttons
- [ ] Backup tone if no SD card / sound file is present

**OLED extra screens (requires Wi-Fi):**
- [ ] Weather information — current conditions + forecast via OpenWeatherMap API
- [ ] Wi-Fi connection status indicator
- [ ] Scrolling display when content exceeds one screen

**Connectivity:**
- [ ] Network time sync (NTP) via Wi-Fi as an RTC cross-check
- [ ] Web interface for alarm configuration via Wi-Fi Access Point
- [ ] OTA firmware updates over Wi-Fi

**Hardware:**
- [ ] 3D-printed enclosure to mount all modules
- [ ] Custom PCB to replace breadboard wiring

---

## Wiring Diagram

> *Schematic placeholder — a Fritzing or KiCad diagram will be added here.*

---

## Photos

> *Photo placeholder — photos of the assembled hardware will be added here.*

---

## License

MIT
