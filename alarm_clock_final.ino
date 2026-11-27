/*
 * ESP32 Alarm Clock  (ESP32 Dev Module / WROOM-32)  -  FINAL
 * -----------------------------------------------------------
 * ALARM button (GPIO 26) does everything:
 *   While ringing:
 *     short press ......... SNOOZE 9 minutes
 *     hold 3 seconds ...... stop the alarm for the day (rings again tomorrow)
 *   Any other time:
 *     hold 3 seconds ...... toggle alarm enabled/disabled
 *     short press ......... nothing
 *
 * 5 buttons total; GPIO 27 unused.
 *
 * Hardware:
 *   - DS3231 RTC ................ I2C bus 1 (SDA=18, SCL=19, shared with 7-segment)
 *   - SH1106 1.3" OLED .......... software I2C (SDA=21, SCL=22)
 *   - Adafruit 1.2" 7-segment ... I2C bus 1 (SDA=18, SCL=19), addr 0x70
 *   - SD card breakout .......... SPI: CS=5, SCK=13, MOSI=23, MISO=34
 *   - I2S amp (NS4168/MAX98357) . BCLK=4, LRC=16, DIN=17
 *
 * Buttons (to GND, INPUT_PULLUP, pressed = LOW):
 *   SET=32  HOUR+=33  MIN+=25  ALARM/SNOOZE=26  BRIGHT=14
 *
 * SD card: FAT32, alarm sound in root named  alarm.mp3  or  alarm.wav
 *
 * Libraries: Wire, U8g2, RTClib, Adafruit_GFX, Adafruit_LEDBackpack,
 *            Preferences, SPI, SD, ESP32-audioI2S (schreibfaul1)
 */

#include <esp_system.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <RTClib.h>
#include <Adafruit_GFX.h>
#include "Adafruit_LEDBackpack.h"
#include <Preferences.h>
#include <SPI.h>
#include <SD.h>
#include "Audio.h"          // ESP32-audioI2S by schreibfaul1

// ---------------- Pins ----------------
#define OLED_SDA   21       // OLED only (software I2C)
#define OLED_SCL   22
#define BUS1_SDA   18       // 7-segment backpack + DS3231 RTC
#define BUS1_SCL   19

#define BTN_SET    32
#define BTN_HOUR   33
#define BTN_MIN    25
#define BTN_ALARM  26       // tap = snooze (ringing), hold 3 s = alarm on/off
#define BTN_BRIGHT 14

#define SD_CS      5
#define SD_SCK     13
#define SD_MOSI    23
#define SD_MISO    34       // input-only pin, OK for MISO

#define I2S_BCLK   4
#define I2S_LRC    16
#define I2S_DOUT   17

// ---------------- Devices ----------------
TwoWire bus1 = TwoWire(1);
RTC_DS3231 rtc;
Adafruit_7segment matrix = Adafruit_7segment();
U8G2_SH1106_128X64_NONAME_F_SW_I2C oled(U8G2_R0, OLED_SCL, OLED_SDA, U8X8_PIN_NONE);
Preferences prefs;
Audio audio;

const char* daysOfWeek[] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
const char* monthNames[] = {
  "JANUARY","FEBRUARY","MARCH","APRIL","MAY","JUNE","JULY",
  "AUGUST","SEPTEMBER","OCTOBER","NOVEMBER","DECEMBER"
};

// ---------------- Buttons ----------------
enum BtnId { B_SET, B_HOUR, B_MIN, B_ALARM, B_BRIGHT, BTN_COUNT };

struct Button {
  uint8_t  pin;
  bool     useLongPress;    // true = distinguish short press vs 3 s hold
  int      lastReading;
  int      stableState;
  uint32_t lastChangeMs;
  uint32_t pressStartMs;
  bool     longFired;
  bool     shortEvent;
  bool     longEvent;
};

Button buttons[BTN_COUNT] = {
  {BTN_SET,   false},
  {BTN_HOUR,  false},
  {BTN_MIN,   false},
  {BTN_ALARM, true },       // short press vs 3-second hold
  {BTN_BRIGHT,false}
};

const char* buttonNames[BTN_COUNT] = {"SET", "HOUR", "MIN", "ALARM", "BRIGHT"};

const uint32_t DEBOUNCE_MS  = 30;
const uint32_t LONGPRESS_MS = 3000;

void updateButtons() {
  uint32_t ms = millis();
  for (int i = 0; i < BTN_COUNT; i++) {
    Button &b = buttons[i];
    int r = digitalRead(b.pin);

    if (r != b.lastReading) {
      b.lastReading = r;
      b.lastChangeMs = ms;
    }

    if ((ms - b.lastChangeMs) > DEBOUNCE_MS && r != b.stableState) {
      b.stableState = r;
      if (r == LOW) {                       // just pressed down
        b.pressStartMs = ms;
        b.longFired = false;
        Serial.printf("[BTN] %s pressed\n", buttonNames[i]);
        if (!b.useLongPress) b.shortEvent = true;   // fire immediately
      } else {                              // just released
        Serial.printf("[BTN] %s released (held %lu ms)\n", buttonNames[i], ms - b.pressStartMs);
        if (b.useLongPress && !b.longFired) b.shortEvent = true;
      }
    }

    // fire the long-press event while still held, exactly once
    if (b.useLongPress && b.stableState == LOW && !b.longFired &&
        (ms - b.pressStartMs) >= LONGPRESS_MS) {
      b.longFired = true;
      b.longEvent = true;
      Serial.printf("[BTN] %s LONG HOLD fired\n", buttonNames[i]);
    }
  }
}

bool pressed(BtnId id) {          // short press (tap)
  if (buttons[id].shortEvent) { buttons[id].shortEvent = false; return true; }
  return false;
}

bool heldLong(BtnId id) {         // 3-second hold
  if (buttons[id].longEvent) { buttons[id].longEvent = false; return true; }
  return false;
}

// ---------------- State ----------------
enum Mode { MODE_NORMAL, MODE_SET_TIME, MODE_SET_ALARM };
Mode mode = MODE_NORMAL;

bool ringing      = false;
bool alarmEnabled = false;
int  alarmHour    = 6;      // stored in 24h
int  alarmMin     = 30;

bool snoozeActive = false;
int  snoozeHour   = 0;
int  snoozeMin    = 0;
const int SNOOZE_MINUTES = 9;

int  setHour = 0, setMin = 0;         // scratch values while setting time
bool setTimeChanged = false;          // true once HOUR+/MIN+ pressed in SET TIME
uint32_t lastFiredKey = 0;            // prevents refiring in the same minute

// Brightness: index into levels table, applied to 7-segment and OLED contrast
const uint8_t brightLevels[] = {1, 4, 8, 12, 15};
const int NUM_BRIGHT = sizeof(brightLevels);
int brightIdx = NUM_BRIGHT - 1;

bool sdOk = false;
bool audioAvailable = false;   // false if Audio lib failed to init (e.g. no PSRAM)

#define MAX_SOUND_FILES 20
char soundFiles[MAX_SOUND_FILES][32];
int  soundFileCount = 0;

bool oledDirty = true;                // redraw OLED only when needed (SW I2C is slow)
int  lastDrawnDay = -1;

DateTime now;                         // cached RTC time
uint32_t lastRtcRead = 0;
uint32_t lastMatrixTick = 0;
uint32_t lastAudioRetry = 0;

// ---------------- Persistence ----------------
void loadPrefs() {
  prefs.begin("clock", false);
  alarmHour    = prefs.getInt("aH", 6);
  alarmMin     = prefs.getInt("aM", 30);
  alarmEnabled = prefs.getBool("aEn", false);
  brightIdx    = prefs.getInt("brI", NUM_BRIGHT - 1);
  if (brightIdx < 0 || brightIdx >= NUM_BRIGHT) brightIdx = NUM_BRIGHT - 1;
}

void saveAlarmPrefs() {
  prefs.putInt("aH", alarmHour);
  prefs.putInt("aM", alarmMin);
  prefs.putBool("aEn", alarmEnabled);
}

void saveBrightPref() {
  prefs.putInt("brI", brightIdx);
}

// ---------------- Helpers ----------------
int to12h(int h24) {
  int h = h24 % 12;
  return (h == 0) ? 12 : h;
}

void applyBrightness() {
  uint8_t lvl = brightLevels[brightIdx];
  matrix.setBrightness(lvl);                       // 0-15
  oled.setContrast(map(lvl, 0, 15, 20, 255));      // rough OLED match
}

void formatAlarmStatus(char *buf, size_t len) {
  if (snoozeActive) {
    snprintf(buf, len, "SNOOZE %d:%02d %s",
             to12h(snoozeHour), snoozeMin, snoozeHour < 12 ? "AM" : "PM");
  } else if (alarmEnabled) {
    snprintf(buf, len, "ALARM %d:%02d %s",
             to12h(alarmHour), alarmMin, alarmHour < 12 ? "AM" : "PM");
  } else {
    snprintf(buf, len, "ALARM OFF");
  }
}

// ---------------- OLED ----------------
void drawCentered(const char *s, int y) {
  int w = oled.getStrWidth(s);
  oled.drawStr((128 - w) / 2, y, s);
}

void drawOled() {
  oled.clearBuffer();
  char line[40];

  if (ringing) {
    oled.setFont(u8g2_font_logisoso24_tr);
    drawCentered("WAKE UP", 40);
    oled.setFont(u8g2_font_6x10_tr);
    drawCentered("TAP=SNOOZE  HOLD=OFF", 60);

  } else if (mode == MODE_SET_TIME) {
    oled.setFont(u8g2_font_logisoso22_tr);
    drawCentered("SET TIME", 30);
    char ampmLine[16];
    snprintf(ampmLine, sizeof(ampmLine), "%d:%02d %s",
             to12h(setHour), setMin, setHour < 12 ? "AM" : "PM");
    oled.setFont(u8g2_font_helvB10_tr);
    drawCentered(ampmLine, 48);
    oled.setFont(u8g2_font_6x10_tr);
    drawCentered("HOUR+/MIN+ SET=NEXT", 62);

  } else if (mode == MODE_SET_ALARM) {
    oled.setFont(u8g2_font_logisoso22_tr);
    drawCentered("SET ALARM", 30);
    char alarmLine[24];
    snprintf(alarmLine, sizeof(alarmLine), "%d:%02d %s  %s",
             to12h(alarmHour), alarmMin, alarmHour < 12 ? "AM" : "PM",
             alarmEnabled ? "ON" : "OFF");
    oled.setFont(u8g2_font_helvB10_tr);
    drawCentered(alarmLine, 48);
    oled.setFont(u8g2_font_6x10_tr);
    drawCentered("HOLD 3S = ON/OFF", 62);

  } else {  // normal clock face
    oled.setFont(u8g2_font_logisoso24_tr);
    // Guard indexes: with no/failed RTC, now.month()/dayOfTheWeek() can be
    // garbage (e.g. 165) and indexing past these arrays crashes the ESP32.
    uint8_t dow = now.dayOfTheWeek();
    uint8_t mon = now.month();
    drawCentered(dow < 7 ? daysOfWeek[dow] : "---", 26);

    if (mon >= 1 && mon <= 12) {
      snprintf(line, sizeof(line), "%s %d, %d",
               monthNames[mon - 1], now.day(), now.year());
    } else {
      snprintf(line, sizeof(line), "NO RTC");
    }
    oled.setFont(u8g2_font_helvB10_tr);
    drawCentered(line, 47);

    formatAlarmStatus(line, sizeof(line));
    oled.setFont(u8g2_font_6x10_tr);
    drawCentered(line, 62);
  }

  oled.sendBuffer();
}

// ---------------- 7-segment ----------------
void matrixShowTime(int h24, int m, bool colonOn, bool visible) {
  matrix.clear();
  if (visible) {
    int h = to12h(h24);
    if (h >= 10) matrix.writeDigitNum(0, h / 10);
    matrix.writeDigitNum(1, h % 10);
    matrix.writeDigitNum(3, m / 10);
    matrix.writeDigitNum(4, m % 10);
  }
  matrix.drawColon(colonOn);
  matrix.writeDisplay();
}

void updateMatrix() {
  bool blinkPhase = (millis() / 400) % 2 == 0;

  switch (mode) {
    case MODE_SET_TIME:
      matrixShowTime(setHour, setMin, true, blinkPhase);
      break;
    case MODE_SET_ALARM:
      matrixShowTime(alarmHour, alarmMin, true, blinkPhase);
      break;
    default:
      if (ringing) {
        matrixShowTime(now.hour(), now.minute(), blinkPhase, blinkPhase);
      } else {
        matrixShowTime(now.hour(), now.minute(), now.second() % 2 == 0, true);
      }
      break;
  }
}

// ---------------- Alarm / audio ----------------
// ESP32-audioI2S calls this with its own internal status/error strings
// (file not found, unsupported format, decoder errors, etc.) - without
// this callback those messages are silently discarded.
void audio_info(const char *info) {
  Serial.printf("[AUDIO] %s\n", info);
}

bool hasAudioExtension(const char *name) {
  size_t len = strlen(name);
  if (len < 4) return false;
  const char *ext = name + len - 4;
  return (strcasecmp(ext, ".mp3") == 0) || (strcasecmp(ext, ".wav") == 0);
}

void scanSoundFiles() {
  File dir = SD.open("/");
  while (dir && soundFileCount < MAX_SOUND_FILES) {
    File entry = dir.openNextFile();
    if (!entry) break;
    if (!entry.isDirectory() && hasAudioExtension(entry.name())) {
      const char *name = entry.name();
      if (name[0] == '/') snprintf(soundFiles[soundFileCount], sizeof(soundFiles[0]), "%s", name);
      else                snprintf(soundFiles[soundFileCount], sizeof(soundFiles[0]), "/%s", name);
      Serial.printf("[BOOT] found sound file: %s\n", soundFiles[soundFileCount]);
      soundFileCount++;
    }
    entry.close();
  }
  if (dir) dir.close();
  Serial.printf("[BOOT] %d sound file(s) found on SD\n", soundFileCount);
}

void startAudio() {
  if (audioAvailable && soundFileCount > 0) {
    int idx = random(soundFileCount);
    Serial.printf("[AUDIO] starting playback: %s\n", soundFiles[idx]);
    audio.connecttoFS(SD, soundFiles[idx]);
  } else {
    Serial.println("[AUDIO] startAudio() skipped - audio unavailable or no sound files - alarm will be silent");
  }
}

void startRinging() {
  ringing = true;
  snoozeActive = false;
  oledDirty = true;
  startAudio();
}

void stopRinging(bool snooze) {
  ringing = false;
  if (audioAvailable) audio.stopSong();

  if (snooze) {
    DateTime t = now + TimeSpan(0, 0, SNOOZE_MINUTES, 0);
    snoozeActive = true;
    snoozeHour = t.hour();
    snoozeMin  = t.minute();
  } else {
    snoozeActive = false;   // dismissed for the day; re-arms tomorrow
  }
  oledDirty = true;
}

void checkAlarm() {
  // Skip while actively on the SET ALARM screen - alarmHour/alarmMin are
  // being live-edited there, so comparing them here would false-trigger
  // the instant the in-progress value scrolls past the current time.
  if (ringing || mode == MODE_SET_ALARM) return;

  int tH, tM;
  if (snoozeActive) {
    tH = snoozeHour; tM = snoozeMin;
  } else {
    if (!alarmEnabled) return;
    tH = alarmHour; tM = alarmMin;
  }

  if (now.hour() == tH && now.minute() == tM) {
    uint32_t key = (uint32_t)now.day() * 10000UL + now.hour() * 100 + now.minute();
    if (key != lastFiredKey) {
      lastFiredKey = key;
      mode = MODE_NORMAL;   // kick out of any setup screen - the alarm always wins
      startRinging();
    }
  }
}

// ---------------- Button logic ----------------
void handleButtons() {
  // Ringing: tap ALARM = snooze, hold ALARM 3 s = off for the day
  if (ringing) {
    if (pressed(B_ALARM))  stopRinging(true);    // snooze 9 min
    if (heldLong(B_ALARM)) stopRinging(false);   // done for today
    // swallow everything else so presses don't queue up
    pressed(B_SET); pressed(B_HOUR); pressed(B_MIN); pressed(B_BRIGHT);
    return;
  }

  // BRIGHTNESS works in every non-ringing mode
  if (pressed(B_BRIGHT)) {
    brightIdx = (brightIdx + 1) % NUM_BRIGHT;
    applyBrightness();
    saveBrightPref();
  }

  // ALARM 3-second hold toggles enabled/disabled in any non-ringing mode
  if (heldLong(B_ALARM)) {
    alarmEnabled = !alarmEnabled;
    snoozeActive = false;          // cancel a pending snooze when toggling
    saveAlarmPrefs();
    oledDirty = true;
  }
  pressed(B_ALARM);   // taps of ALARM do nothing outside ringing

  switch (mode) {

    case MODE_NORMAL:
      if (pressed(B_SET)) {
        mode = MODE_SET_TIME;
        setHour = now.hour();
        setMin  = now.minute();
        setTimeChanged = false;
        oledDirty = true;
      }
      pressed(B_HOUR); pressed(B_MIN);   // ignored here
      break;

    case MODE_SET_TIME:
      if (pressed(B_HOUR)) { setHour = (setHour + 1) % 24; setTimeChanged = true; }
      if (pressed(B_MIN))  { setMin  = (setMin + 1) % 60;  setTimeChanged = true; }
      if (pressed(B_SET)) {
        // only touch the RTC if the user actually changed the time -
        // otherwise just passing through this screen would rewind the
        // clock to whatever it read when this screen was entered
        if (setTimeChanged) {
          rtc.adjust(DateTime(now.year(), now.month(), now.day(),
                              setHour, setMin, 0));
          now = rtc.now();
        }
        mode = MODE_SET_ALARM;
        oledDirty = true;
      }
      break;

    case MODE_SET_ALARM:
      if (pressed(B_HOUR)) { alarmHour = (alarmHour + 1) % 24; saveAlarmPrefs(); }
      if (pressed(B_MIN))  { alarmMin  = (alarmMin + 1) % 60;  saveAlarmPrefs(); }
      if (pressed(B_SET)) {
        mode = MODE_NORMAL;
        oledDirty = true;
      }
      break;
  }
}

// ---------------- Setup / loop ----------------
void setup() {
  Serial.begin(115200);
  delay(300);                    // give the serial monitor time to attach
  Serial.println("[BOOT] setup() started");
  Serial.printf("[BOOT] reset reason: %d\n", (int)esp_reset_reason());
  Serial.printf("[BOOT] PSRAM found=%d, size=%u bytes\n", psramFound(), ESP.getPsramSize());
  Serial.printf("[BOOT] free heap: %u bytes, largest free block: %u bytes\n",
                 ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  for (int i = 0; i < BTN_COUNT; i++) {
    pinMode(buttons[i].pin, INPUT_PULLUP);
    buttons[i].lastReading  = HIGH;
    buttons[i].stableState  = HIGH;
    buttons[i].lastChangeMs = 0;
    buttons[i].pressStartMs = 0;
    buttons[i].longFired    = false;
    buttons[i].shortEvent   = false;
    buttons[i].longEvent    = false;
  }
  Serial.println("[BOOT] buttons ok");

  // I2C bus 1 (18/19): 7-segment backpack + DS3231 RTC.
  // Pins 21/22 belong to the OLED's software I2C ALONE - do not
  // call Wire.begin() on them, it wedges U8g2 on core 3.x.
  bus1.begin(BUS1_SDA, BUS1_SCL);
  bus1.setTimeOut(50);
  Serial.println("[BOOT] bus1 (18/19) ok");

  if (!rtc.begin(&bus1)) {
    Serial.println("[BOOT] DS3231 NOT FOUND on SDA=18 / SCL=19!");
  } else {
    Serial.println("[BOOT] RTC ok");
  }
  if (rtc.lostPower()) {
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    Serial.println("[BOOT] RTC was reset to compile time");
  }

  oled.begin();
  Serial.println("[BOOT] OLED ok");

  matrix.begin(0x70, &bus1);
  Serial.println("[BOOT] 7-segment ok");

  loadPrefs();
  Serial.println("[BOOT] prefs ok");
  applyBrightness();
  Serial.println("[BOOT] brightness ok");
  Serial.printf("[BOOT] free heap: %u bytes, largest free block: %u bytes\n",
                 ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  // SD card on custom SPI pins
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  sdOk = SD.begin(SD_CS);
  if (sdOk) {
    Serial.println("[BOOT] SD card ok");
    scanSoundFiles();
  } else {
    Serial.println("[BOOT] SD card init FAILED - alarm will be silent");
  }
  Serial.printf("[BOOT] free heap: %u bytes, largest free block: %u bytes\n",
                 ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  randomSeed(esp_random());
  audio.setBufsize(16000, 0);   // no PSRAM on this board - force a small RAM-only decode buffer
  audioAvailable = audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  Serial.printf("[BOOT] audio.setPinout() returned %s\n", audioAvailable ? "true" : "false");
  Serial.printf("[BOOT] free heap: %u bytes, largest free block: %u bytes\n",
                 ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  if (audioAvailable) {
    audio.setVolume(21);   // 0-21, max
    Serial.println("[BOOT] audio ok");
  } else {
    Serial.println("[BOOT] audio unavailable - alarm will be silent, everything else still works");
  }

  now = rtc.now();
  drawOled();
  lastDrawnDay = now.day();
  Serial.println("[BOOT] setup() complete");
}

void loop() {
  if (audioAvailable) audio.loop();   // keep the audio pipeline fed - call often, never delay()
  updateButtons();

  uint32_t ms = millis();

  // Read the RTC ~10x/sec (cheap, keeps loop fast for audio)
  if (ms - lastRtcRead >= 100) {
    lastRtcRead = ms;
    now = rtc.now();
  }

  handleButtons();
  checkAlarm();

  // Loop the alarm sound while ringing
  if (ringing && audioAvailable && soundFileCount > 0 && !audio.isRunning() && ms - lastAudioRetry > 500) {
    lastAudioRetry = ms;
    startAudio();
  }

  // 7-segment refresh (fast hardware I2C, fine to tick frequently)
  if (ms - lastMatrixTick >= 100) {
    lastMatrixTick = ms;
    updateMatrix();
  }

  // OLED redraw only when content actually changes (software I2C is slow)
  if (now.day() != lastDrawnDay && mode == MODE_NORMAL && !ringing) {
    lastDrawnDay = now.day();
    oledDirty = true;
  }
  if (oledDirty) {
    oledDirty = false;
    drawOled();
  }
}
