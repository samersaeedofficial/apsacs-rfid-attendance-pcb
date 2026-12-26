#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <SPIFFS.h>
#include <esp_system.h>
#include <time.h>

#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <Adafruit_NeoPixel.h>
#include <Adafruit_PN532.h>
#include <Adafruit_Fingerprint.h>
#include <Ethernet.h>

// ============================================================================
// APSACS CONNECT - SMART ATTENDANCE TERMINAL FIRMWARE (v2.0)
// Hardware Target : APSACS 4-Layer Custom PCB (ESP32-WROOM-32E)
// Build Modes     :
//   - PRODUCTION_PCB_V2 (default): Physical PN532 SPI + R503Pro UART + W5500 + RTC + LCD
//   - VIRTUAL_SIM_MODE (-DVIRTUAL_SIM_MODE=1): Interactive simulation via Serial & Wokwi
// ============================================================================

#ifndef VIRTUAL_SIM_MODE
#define VIRTUAL_SIM_MODE 0
#endif

// ============================================================================
// 1. DEFAULT WI-FI, SUPABASE CLOUD & DEVICE SECURITY CONFIGURATION
// ============================================================================
const char* DEFAULT_WIFI_SSID = "Tenda_977B00";
const char* DEFAULT_WIFI_PASS = "APSISNMC123";

const char* AP_HOTSPOT_SSID = "APSACS-Attendance-WiFi";
const char* AP_HOTSPOT_PASS = "APSISNMC11";

const char* SUPABASE_URL      = "https://mhxryyinndhqxltrqshz.supabase.co";
const char* SUPABASE_ANON_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6Im1oeHJ5eWlubmRocXhsdHJxc2h6Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3OTY2NDk3NzAsImV4cCI6MjExMjIyNTc3MH0.16VsTJqko4sgBE0FFlWwhbKKBfk9zfPV_G_rv5NLwAs";
const char* DEVICE_API_KEY    = "APSACS-RFID-2026-HW9X7K";

// ============================================================================
// 2. EXACT PCB v2 PIN MAPPING (Verified from apsacs-rfid-attendance.kicad_pcb)
// ============================================================================
#define PIN_BAT_ADC    34   // IO34: 100k/100k divider from /VBAT (Vbat = 2 * Vadc)
#define PIN_CHG_PG     35   // IO35: 100k/150k divider from /VBUS_5V (HIGH = USB plugged)
#define PIN_ETH_CS     32   // IO32: J6 W5500 Ethernet CS
#define PIN_BTN_SETUP  33   // IO33: SW3 Wi-Fi Setup Button (active LOW to GND)
#define PIN_BUZZ_PWM   25   // IO25: Q4 2N7002 MOSFET -> BZ1 5V Buzzer (active HIGH)
#define PIN_LED_DATA   26   // IO26: R18 (330R) -> D6 WS2812B RGB LED
#define PIN_RFID_RST   27   // IO27: J4 RFID Reset
#define PIN_EXT_RED    14   // IO14: J9 Pin 3 via R25 (Common Anode +3V3 -> LOW = ON)
#define PIN_EXT_GREEN  13   // IO13: J9 Pin 2 via R24 (Common Anode +3V3 -> LOW = ON)
#define PIN_BOOT_BTN    0   // IO0 : Backup BOOT button for Hotspot trigger

#define PIN_FP_RX      16   // IO16: J7 Pin 3 (/FP_TX -> ESP32 Serial2 RX)
#define PIN_FP_TX      17   // IO17: J7 Pin 4 (/FP_RX -> ESP32 Serial2 TX)
#define FP_BAUD        57600

#define PIN_RFID_CS     5   // IO5 : J4 Pin 4 PN532 / RC522 SPI SS
#define PIN_SPI_SCK    18   // IO18: Shared VSPI SCK  (PN532 + W5500)
#define PIN_SPI_MISO   19   // IO19: Shared VSPI MISO (PN532 + W5500)
#define PIN_SPI_MOSI   23   // IO23: Shared VSPI MOSI (PN532 + W5500)

#define PIN_I2C_SDA    21   // IO21: J5 LCD + U6 DS3231M SDA
#define PIN_I2C_SCL    22   // IO22: J5 LCD + U6 DS3231M SCL

// Common-anode external LEDs on J9 (Pin 1 = +3V3)
#define EXT_LED_ON   LOW
#define EXT_LED_OFF  HIGH

// Timing & Storage Limits
#define MAX_CARDS             600
#define MAX_FP_ROSTER         1500
#define MAX_PENDING_TAPS      250
#define ROSTER_FILE_PATH      "/rfid_roster.txt"
#define FP_ROSTER_FILE_PATH   "/fp_roster.txt"
#define PENDING_FILE_PATH     "/pending_taps.txt"

const unsigned long BOOT_WIFI_TIMEOUT_MS   = 9000;
const unsigned long PORTAL_WIFI_TIMEOUT_MS = 15000;
const unsigned long MIDDAY_WIFI_RETRY_MS   = 90000;
const unsigned long HEARTBEAT_INTERVAL_MS  = 5000;
const unsigned long FP_POLL_INTERVAL_MS    = 1200;
const unsigned long CORE0_HANG_TIMEOUT_MS  = 60000;
const unsigned long TAP_COOLDOWN_MS        = 2500;

// ============================================================================
// 3. PERIPHERAL OBJECTS & GLOBAL STATE
// ============================================================================
Preferences prefs;
WebServer setupServer(80);
DNSServer dnsServer;
SemaphoreHandle_t spiMutex    = NULL;
SemaphoreHandle_t spiffsMutex = NULL;
SemaphoreHandle_t lcdMutex    = NULL;

LiquidCrystal_I2C* lcd = NULL;
RTC_DS3231 rtc;
Adafruit_NeoPixel statusPixel(1, PIN_LED_DATA, NEO_GRB + NEO_KHZ800);
Adafruit_PN532 nfc(PIN_RFID_CS, &SPI);
Adafruit_Fingerprint finger(&Serial2);

bool lcdReady    = false;
bool rtcReady    = false;
bool nfcReady    = false;
bool fingerReady = false;
bool ethReady    = false;
bool spiffsReady = false;

String wifiSsid = "";
String wifiPass = "";

volatile bool isSetupPortalActive  = false;
volatile bool isConnectingWifi     = false;
volatile bool hasEverConnectedWifi = false;
volatile bool cloudDateVerified    = false;
volatile bool cloudOnline          = false;
volatile bool batteryCriticalLock  = false;
volatile bool syncRosterRequested  = true;
volatile bool forceHotspotRequest  = false;
volatile unsigned long lastCore0BeatMs = 0;

// Battery telemetry (updated continuously from ADC/digital pin or SIM overrides)
volatile int  currentBatteryPct   = 100;
volatile float currentBatteryVolt = 4.15f;
volatile bool currentUsbCharging  = true;
#if VIRTUAL_SIM_MODE
float simBatteryVolts = 4.12f;
bool  simUsbCharging  = true;
bool  simOfflineFlag  = false;
bool  simTouchTrigger = false;
bool  simLiftTrigger  = false;
#endif

// Portal & button state
bool setupRoutesRegistered = false;
bool pendingWifiConnect    = false;
unsigned long pendingWifiConnectAtMs  = 0;
String cachedNetworksHtml             = "";
String lastSetupError                 = "";
unsigned long wifiDisconnectedSinceMs = 0;
unsigned long wifiStableSinceMs       = 0;
unsigned long lastWifiCheckMs         = 0;
unsigned long forceBtnPressStartMs    = 0;
bool brownoutCountCleared             = false;

// UI Feedback non-blocking timers
String lcdCurLine0 = "";
String lcdCurLine1 = "";
bool feedbackActive = false;
unsigned long feedbackUntilMs = 0;
unsigned long lastIdleLcdRefreshMs = 0;

// Duplicate tap debounce
String lastTapKey = "";
unsigned long lastTapMs = 0;

// Persistent Keep-Alive TLS Client
WiFiClientSecure cloudClient;
HTTPClient cloudHttps;

// Software + DS3231 Clock
volatile bool hasServerTime = false;
uint32_t serverEpochBase    = 0;
unsigned long serverEpochSyncMs = 0;
portMUX_TYPE timeMux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// 4. ROSTER & QUEUE DATA STRUCTURES
// ============================================================================
struct CardEntry {
  char uid[17];
  char name[17];
  uint8_t markedToday;
};

struct FpEntry {
  uint16_t slotId;
  char name[17];
  uint8_t markedToday;
};

enum TapKind : uint8_t {
  TAP_RFID = 1,
  TAP_FP   = 2
};

struct PendingTap {
  TapKind kind;
  char uid[17];
  uint16_t slotId;
  char date[11];
  uint32_t epoch;
  uint8_t wasKnownInRam;
};

// Fingerprint Cloud Enrollment Command State
struct EnrollCommand {
  bool active;
  uint16_t slotId;
  char fingerLabel[24];
  char staffName[24];
  char staffId[40];
};

CardEntry rfidRoster[MAX_CARDS];
int rfidRosterCount = 0;

FpEntry fpRoster[MAX_FP_ROSTER];
int fpRosterCount = 0;

String currentRosterDate = "";
String lastRosterHash    = "";
volatile bool isWeekendOff      = false;
volatile bool pairingModeActive = false;
portMUX_TYPE rosterMux = portMUX_INITIALIZER_UNLOCKED;

PendingTap pendingTaps[MAX_PENDING_TAPS];
volatile int  pendingTapCount = 0;
volatile bool pendingDirty    = false;
portMUX_TYPE queueMux = portMUX_INITIALIZER_UNLOCKED;

EnrollCommand activeEnroll = { false, 0, "", "", "" };
volatile bool enrollInProgress = false;
portMUX_TYPE enrollMux = portMUX_INITIALIZER_UNLOCKED;

// Forward declarations
void startSetupHotspot();
void stopSetupHotspot();
bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs = false);
void savePendingTapsToSpiffs();
void showIdleLcd();

// ============================================================================
// 5. HARDWARE HELPERS: LCD, LEDs, BUZZER, BATTERY & RTC
// ============================================================================
void safeCopyStr(char* dest, size_t maxLen, const String& src) {
  size_t n = src.length();
  if (n >= maxLen) n = maxLen - 1;
  memcpy(dest, src.c_str(), n);
  dest[n] = '\0';
}

String padLcdLine(const String& s) {
  String out = s.substring(0, 16);
  while (out.length() < 16) out += ' ';
  return out;
}

void setLcdText(const String& line0, const String& line1) {
  String l0 = padLcdLine(line0);
  String l1 = padLcdLine(line1);
  if (l0 == lcdCurLine0 && l1 == lcdCurLine1) return;
  lcdCurLine0 = l0;
  lcdCurLine1 = l1;

  if (lcdReady && lcd != NULL && lcdMutex != NULL) {
    if (xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      lcd->setCursor(0, 0);
      lcd->print(l0);
      lcd->setCursor(0, 1);
      lcd->print(l1);
      xSemaphoreGive(lcdMutex);
    }
  }
  Serial.println("[LCD] " + line0 + " | " + line1);
}

void setRgbLed(uint8_t r, uint8_t g, uint8_t b) {
  statusPixel.setPixelColor(0, statusPixel.Color(r, g, b));
  statusPixel.show();
}

void setPanelLeds(bool greenOn, bool redOn) {
  digitalWrite(PIN_EXT_GREEN, greenOn ? EXT_LED_ON : EXT_LED_OFF);
  digitalWrite(PIN_EXT_RED,   redOn   ? EXT_LED_ON : EXT_LED_OFF);
}

void setFingerRing(uint8_t mode, uint8_t speed, uint8_t color, uint8_t cycles) {
  if (fingerReady) {
    finger.LEDcontrol(mode, speed, color, cycles);
  }
}

void playTonePattern(int kind) {
  // 1=Success, 2=Dup/Info, 3=Error, 4=Enroll Step
  if (kind == 1) {
    tone(PIN_BUZZ_PWM, 2200, 90); delay(100);
    tone(PIN_BUZZ_PWM, 2800, 130);
  } else if (kind == 2) {
    tone(PIN_BUZZ_PWM, 1600, 90);
  } else if (kind == 3) {
    tone(PIN_BUZZ_PWM, 600, 140); delay(160);
    tone(PIN_BUZZ_PWM, 450, 220);
  } else {
    tone(PIN_BUZZ_PWM, 1900, 60);
  }
}

void showFeedback(const String& line0, const String& line1, bool greenOk, bool redErr, int toneKind, unsigned long holdMs = 2200) {
  setLcdText(line0, line1);
  setPanelLeds(greenOk, redErr);
  if (greenOk && !redErr) {
    setRgbLed(0, 180, 40);
    setFingerRing(FINGERPRINT_LED_ON, 0, FINGERPRINT_LED_BLUE, 0);
  } else if (redErr) {
    setRgbLed(200, 0, 0);
    setFingerRing(FINGERPRINT_LED_FLASHING, 25, FINGERPRINT_LED_RED, 3);
  } else {
    setRgbLed(200, 130, 0);
    setFingerRing(FINGERPRINT_LED_ON, 0, FINGERPRINT_LED_PURPLE, 0);
  }
  playTonePattern(toneKind);
  feedbackActive = true;
  feedbackUntilMs = millis() + holdMs;
}

void sampleBatteryTelemetry() {
#if VIRTUAL_SIM_MODE
  currentBatteryVolt = simBatteryVolts;
  currentUsbCharging = simUsbCharging;
#else
  uint32_t mvSum = 0;
  for (int i = 0; i < 8; i++) {
    mvSum += analogReadMilliVolts(PIN_BAT_ADC);
  }
  float adcVolts = (mvSum / 8.0f) / 1000.0f;
  currentBatteryVolt = adcVolts * 2.0f; // R13=100k, R11=100k divider
  currentUsbCharging = (digitalRead(PIN_CHG_PG) == HIGH);
#endif
  int pct = (int)((currentBatteryVolt - 3.30f) / (4.20f - 3.30f) * 100.0f);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  currentBatteryPct = pct;
}

// ============================================================================
// 6. TIME & RTC (DS3231M + SUPABASE EPOCH SYNC)
// ============================================================================
void updateServerClock(uint32_t epochSec) {
  if (epochSec < 1700000000UL) return;
  portENTER_CRITICAL(&timeMux);
  serverEpochBase = epochSec;
  serverEpochSyncMs = millis();
  hasServerTime = true;
  portEXIT_CRITICAL(&timeMux);

  if (rtcReady && lcdMutex != NULL) {
    if (xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      uint32_t rtcEp = rtc.now().unixtime();
      if (abs((long)rtcEp - (long)epochSec) > 5) {
        rtc.adjust(DateTime(epochSec));
      }
      xSemaphoreGive(lcdMutex);
    }
  }
}

uint32_t getCurrentEpoch() {
  uint32_t base = 0;
  unsigned long syncMs = 0;
  bool valid = false;
  portENTER_CRITICAL(&timeMux);
  valid = hasServerTime;
  base = serverEpochBase;
  syncMs = serverEpochSyncMs;
  portEXIT_CRITICAL(&timeMux);
  if (valid) {
    return base + (uint32_t)((millis() - syncMs) / 1000UL);
  }
  if (rtcReady && lcdMutex != NULL && xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    uint32_t ep = rtc.now().unixtime();
    xSemaphoreGive(lcdMutex);
    if (ep >= 1700000000UL) return ep;
  }
  return 0;
}

bool getTodayPktDate(String& outDate, bool& outIsWeekend) {
  uint32_t ep = getCurrentEpoch();
  if (ep < 1700000000UL) return false;
  time_t pktTime = (time_t)(ep + 18000UL); // Asia/Karachi UTC+5
  struct tm tmBuf;
  gmtime_r(&pktTime, &tmBuf);
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday);
  outDate = String(buf);
  outIsWeekend = (tmBuf.tm_wday == 0 || tmBuf.tm_wday == 6);
  return true;
}

String getClockHHMM() {
  uint32_t ep = getCurrentEpoch();
  if (ep < 1700000000UL) return "--:--";
  time_t pktTime = (time_t)(ep + 18000UL);
  struct tm tmBuf;
  gmtime_r(&pktTime, &tmBuf);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min);
  return String(buf);
}

void checkMidnightRollover() {
  String todayStr = "";
  bool weekendNow = false;
  if (!getTodayPktDate(todayStr, weekendNow)) return;

  bool rolled = false;
  portENTER_CRITICAL(&rosterMux);
  if (currentRosterDate.length() > 0 && todayStr != currentRosterDate) {
    currentRosterDate = todayStr;
    isWeekendOff = weekendNow;
    for (int i = 0; i < rfidRosterCount; i++) rfidRoster[i].markedToday = false;
    for (int i = 0; i < fpRosterCount; i++)   fpRoster[i].markedToday = false;
    rolled = true;
  }
  portEXIT_CRITICAL(&rosterMux);

  if (rolled) {
    Serial.println("[Clock] Midnight rollover -> reset daily marks for " + todayStr);
    syncRosterRequested = true;
  }
}

void enterCriticalBatteryLock() {
  if (batteryCriticalLock) return;
  batteryCriticalLock = true;
  if (pendingDirty) savePendingTapsToSpiffs();
  stopSetupHotspot();
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  setPanelLeds(false, true);
  setRgbLed(180, 0, 0);
  setLcdText("LOW BATTERY!", "Charge & Restart");
  Serial.println("[Power] Critical Low Battery -> Wi-Fi OFF to protect cells & Flash!");
}

// ============================================================================
// 7. PERSISTENT SPIFFS STORAGE (ROSTERS + PENDING OFFLINE TAPS)
// ============================================================================
void savePendingTapsToSpiffs() {
  if (!spiffsReady || spiffsMutex == NULL) return;
  portENTER_CRITICAL(&queueMux);
  pendingDirty = false;
  portEXIT_CRITICAL(&queueMux);

  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(PENDING_FILE_PATH, FILE_WRITE);
  if (f) {
    for (int i = 0; i < MAX_PENDING_TAPS; i++) {
      PendingTap item;
      bool valid = false;
      portENTER_CRITICAL(&queueMux);
      if (i < pendingTapCount) {
        item = pendingTaps[i];
        valid = true;
      }
      portEXIT_CRITICAL(&queueMux);
      if (!valid) break;

      f.print(item.kind == TAP_FP ? "FP," : "RFID,");
      if (item.kind == TAP_FP) f.print(item.slotId);
      else f.print(item.uid);
      f.print(',');
      f.print(item.date);
      f.print(',');
      f.print(item.epoch);
      f.print(',');
      f.println(item.wasKnownInRam ? '1' : '0');
    }
    f.close();
  }
  xSemaphoreGive(spiffsMutex);
}

void loadPendingTapsFromSpiffs() {
  if (!spiffsReady || spiffsMutex == NULL) return;
  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(PENDING_FILE_PATH, FILE_READ);
  if (!f) { xSemaphoreGive(spiffsMutex); return; }

  int loaded = 0;
  while (f.available() && loaded < MAX_PENDING_TAPS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    TapKind kind = TAP_RFID;
    String rest = line;
    if (line.startsWith("FP,")) {
      kind = TAP_FP;
      rest = line.substring(3);
    } else if (line.startsWith("RFID,")) {
      kind = TAP_RFID;
      rest = line.substring(5);
    }

    int c1 = rest.indexOf(',');
    int c2 = rest.indexOf(',', c1 + 1);
    int c3 = rest.indexOf(',', c2 + 1);
    if (c1 == -1 || c2 == -1) continue;

    String idPart = rest.substring(0, c1);
    String d      = rest.substring(c1 + 1, c2);
    String epStr  = (c3 == -1) ? rest.substring(c2 + 1) : rest.substring(c2 + 1, c3);
    bool known    = (c3 == -1) ? true : (rest.substring(c3 + 1).toInt() == 1);
    idPart.trim();
    d.trim();
    if (idPart.length() == 0 || d.length() != 10) continue;

    portENTER_CRITICAL(&queueMux);
    if (pendingTapCount < MAX_PENDING_TAPS) {
      PendingTap& t = pendingTaps[pendingTapCount];
      t.kind = kind;
      if (kind == TAP_FP) {
        t.slotId = (uint16_t)idPart.toInt();
        t.uid[0] = '\0';
      } else {
        idPart.toUpperCase();
        safeCopyStr(t.uid, sizeof(t.uid), idPart);
        t.slotId = 0;
      }
      safeCopyStr(t.date, sizeof(t.date), d);
      t.epoch = (uint32_t)strtoul(epStr.c_str(), NULL, 10);
      t.wasKnownInRam = known;
      pendingTapCount++;
      loaded++;
    }
    portEXIT_CRITICAL(&queueMux);
  }
  f.close();
  xSemaphoreGive(spiffsMutex);
  if (loaded > 0) Serial.printf("[SPIFFS] Restored %d unsynced tap(s)\n", loaded);
}

void saveFileToSpiffs(const char* path, const String& payload) {
  if (!spiffsReady || spiffsMutex == NULL) return;
  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(path, FILE_WRITE);
  if (f) { f.print(payload); f.close(); }
  xSemaphoreGive(spiffsMutex);
}

String loadFileFromSpiffs(const char* path) {
  if (!spiffsReady || spiffsMutex == NULL) return "";
  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(path, FILE_READ);
  String content = f ? f.readString() : "";
  if (f) f.close();
  xSemaphoreGive(spiffsMutex);
  return content;
}

bool enqueuePendingTap(TapKind kind, const String& uid, uint16_t slotId, const String& dateStr, uint32_t epoch, bool wasKnown) {
  bool added = false;
  portENTER_CRITICAL(&queueMux);
  bool exists = false;
  for (int i = 0; i < pendingTapCount; i++) {
    if (pendingTaps[i].kind == kind && strcmp(pendingTaps[i].date, dateStr.c_str()) == 0) {
      if ((kind == TAP_RFID && strcmp(pendingTaps[i].uid, uid.c_str()) == 0) ||
          (kind == TAP_FP   && pendingTaps[i].slotId == slotId)) {
        exists = true;
        break;
      }
    }
  }
  if (!exists && pendingTapCount < MAX_PENDING_TAPS) {
    PendingTap& t = pendingTaps[pendingTapCount];
    t.kind = kind;
    t.slotId = slotId;
    safeCopyStr(t.uid, sizeof(t.uid), uid);
    safeCopyStr(t.date, sizeof(t.date), dateStr);
    t.epoch = epoch;
    t.wasKnownInRam = wasKnown;
    pendingTapCount++;
    pendingDirty = true;
    added = true;
  }
  portEXIT_CRITICAL(&queueMux);
  return added;
}

bool peekOldestPendingTap(PendingTap& outItem) {
  bool has = false;
  portENTER_CRITICAL(&queueMux);
  if (pendingTapCount > 0) { outItem = pendingTaps[0]; has = true; }
  portEXIT_CRITICAL(&queueMux);
  return has;
}

void popOldestPendingTap() {
  portENTER_CRITICAL(&queueMux);
  if (pendingTapCount > 0) {
    for (int i = 1; i < pendingTapCount; i++) pendingTaps[i - 1] = pendingTaps[i];
    pendingTapCount--;
    pendingDirty = true;
  }
  portEXIT_CRITICAL(&queueMux);
}

bool hasPendingFor(TapKind kind, const char* uid, uint16_t slotId, const String& dateStr) {
  bool found = false;
  portENTER_CRITICAL(&queueMux);
  for (int i = 0; i < pendingTapCount; i++) {
    if (pendingTaps[i].kind == kind && strcmp(pendingTaps[i].date, dateStr.c_str()) == 0) {
      if ((kind == TAP_RFID && strcmp(pendingTaps[i].uid, uid) == 0) ||
          (kind == TAP_FP && pendingTaps[i].slotId == slotId)) {
        found = true;
        break;
      }
    }
  }
  portEXIT_CRITICAL(&queueMux);
  return found;
}

// ============================================================================
// 8. RAM ROSTER LOOKUP & PARSING (RFID + FINGERPRINT)
// ============================================================================
int checkAndMarkRfidLocal(const String& uid, String& outName) {
  int res = 0;
  portENTER_CRITICAL(&rosterMux);
  if (isWeekendOff) {
    res = -1;
  } else {
    for (int i = 0; i < rfidRosterCount; i++) {
      if (uid.equalsIgnoreCase(rfidRoster[i].uid)) {
        outName = String(rfidRoster[i].name);
        if (rfidRoster[i].markedToday) res = 2;
        else { rfidRoster[i].markedToday = true; res = 1; }
        break;
      }
    }
  }
  portEXIT_CRITICAL(&rosterMux);
  return res;
}

int checkAndMarkFpLocal(uint16_t slotId, String& outName) {
  int res = 0;
  portENTER_CRITICAL(&rosterMux);
  if (isWeekendOff) {
    res = -1;
  } else {
    for (int i = 0; i < fpRosterCount; i++) {
      if (fpRoster[i].slotId == slotId) {
        outName = String(fpRoster[i].name);
        if (fpRoster[i].markedToday) res = 2;
        else { fpRoster[i].markedToday = true; res = 1; }
        break;
      }
    }
  }
  portEXIT_CRITICAL(&rosterMux);
  return res;
}

void upsertRfidRam(const String& rawUid, const String& rawName, bool isMarked) {
  String uid = rawUid; uid.trim(); uid.toUpperCase();
  if (uid.length() == 0) return;
  String nm = rawName; nm.trim();
  if (nm.length() == 0) nm = "Student";
  if (nm.length() > 16) nm = nm.substring(0, 16);

  portENTER_CRITICAL(&rosterMux);
  int idx = -1;
  for (int i = 0; i < rfidRosterCount; i++) {
    if (uid.equalsIgnoreCase(rfidRoster[i].uid)) { idx = i; break; }
  }
  if (idx != -1) {
    safeCopyStr(rfidRoster[idx].name, sizeof(rfidRoster[idx].name), nm);
    rfidRoster[idx].markedToday = isMarked;
  } else if (rfidRosterCount < MAX_CARDS) {
    safeCopyStr(rfidRoster[rfidRosterCount].uid, sizeof(rfidRoster[rfidRosterCount].uid), uid);
    safeCopyStr(rfidRoster[rfidRosterCount].name, sizeof(rfidRoster[rfidRosterCount].name), nm);
    rfidRoster[rfidRosterCount].markedToday = isMarked;
    rfidRosterCount++;
  }
  portEXIT_CRITICAL(&rosterMux);
}

void upsertFpRam(uint16_t slotId, const String& rawName, bool isMarked) {
  if (slotId == 0 || slotId > MAX_FP_ROSTER) return;
  String nm = rawName; nm.trim();
  if (nm.length() == 0) nm = "Staff";
  if (nm.length() > 16) nm = nm.substring(0, 16);

  portENTER_CRITICAL(&rosterMux);
  int idx = -1;
  for (int i = 0; i < fpRosterCount; i++) {
    if (fpRoster[i].slotId == slotId) { idx = i; break; }
  }
  if (idx != -1) {
    safeCopyStr(fpRoster[idx].name, sizeof(fpRoster[idx].name), nm);
    fpRoster[idx].markedToday = isMarked;
  } else if (fpRosterCount < MAX_FP_ROSTER) {
    fpRoster[fpRosterCount].slotId = slotId;
    safeCopyStr(fpRoster[fpRosterCount].name, sizeof(fpRoster[fpRosterCount].name), nm);
    fpRoster[fpRosterCount].markedToday = isMarked;
    fpRosterCount++;
  }
  portEXIT_CRITICAL(&rosterMux);
}

String unquotePayload(String payload) {
  payload.trim();
  if (payload.startsWith("\"") && payload.endsWith("\"") && payload.length() >= 2) {
    payload = payload.substring(1, payload.length() - 1);
  }
  payload.replace("\\n", "\n");
  payload.replace("\\r", "");
  return payload;
}

bool parseAndApplyRfidRoster(String payload, bool fromCloud) {
  payload = unquotePayload(payload);
  if (!payload.startsWith("DATE:")) return false;

  String parsedDate = "", parsedHash = "";
  bool parsedWeekend = false, parsedPairing = false;
  uint32_t parsedEpoch = 0;

  CardEntry* staging = (CardEntry*)malloc(MAX_CARDS * sizeof(CardEntry));
  if (!staging) return false;
  int stagingCount = 0;

  int startIdx = 0;
  while (startIdx < (int)payload.length()) {
    int nlIdx = payload.indexOf('\n', startIdx);
    String line = (nlIdx == -1) ? payload.substring(startIdx) : payload.substring(startIdx, nlIdx);
    startIdx = (nlIdx == -1) ? payload.length() : (nlIdx + 1);
    line.trim();
    if (line.length() == 0) continue;

    if (line.startsWith("DATE:")) {
      int c1 = line.indexOf(':'), c2 = line.indexOf(':', c1 + 1), c3 = line.indexOf(':', c2 + 1),
          c4 = line.indexOf(':', c3 + 1), c5 = line.indexOf(':', c4 + 1);
      if (c2 != -1) {
        parsedDate = line.substring(c1 + 1, c2);
        if (c3 != -1) parsedWeekend = (line.substring(c2 + 1, c3).toInt() == 1);
        if (c4 != -1) parsedPairing = (line.substring(c3 + 1, c4).toInt() == 1);
        if (c5 != -1) {
          parsedEpoch = (uint32_t)strtoul(line.substring(c4 + 1, c5).c_str(), NULL, 10);
          parsedHash = line.substring(c5 + 1); parsedHash.trim();
        }
      }
    } else if (line.startsWith("CARD:") && stagingCount < MAX_CARDS) {
      int c1 = line.indexOf(':'), c2 = line.indexOf(':', c1 + 1), c3 = line.indexOf(':', c2 + 1);
      if (c2 != -1 && c3 != -1) {
        String u = line.substring(c1 + 1, c2); u.trim(); u.toUpperCase();
        bool marked = fromCloud ? (line.substring(c2 + 1, c3).toInt() == 1) : false;
        String nm = line.substring(c3 + 1); nm.trim();
        if (nm.length() == 0) nm = "Student";
        if (nm.length() > 16) nm = nm.substring(0, 16);
        if (u.length() > 0) {
          safeCopyStr(staging[stagingCount].uid, sizeof(staging[stagingCount].uid), u);
          safeCopyStr(staging[stagingCount].name, sizeof(staging[stagingCount].name), nm);
          staging[stagingCount].markedToday = marked;
          stagingCount++;
        }
      }
    }
  }

  if (parsedDate.length() != 10) { free(staging); return false; }
  if (fromCloud && parsedEpoch > 1700000000UL) updateServerClock(parsedEpoch);
  if (fromCloud) {
    for (int i = 0; i < stagingCount; i++) {
      if (!staging[i].markedToday && hasPendingFor(TAP_RFID, staging[i].uid, 0, parsedDate)) {
        staging[i].markedToday = true;
      }
    }
  }

  portENTER_CRITICAL(&rosterMux);
  if (fromCloud) {
    currentRosterDate = parsedDate;
    isWeekendOff = parsedWeekend;
    pairingModeActive = parsedPairing;
    if (parsedHash.length() > 0) lastRosterHash = parsedHash;
  }
  memcpy(rfidRoster, staging, stagingCount * sizeof(CardEntry));
  rfidRosterCount = stagingCount;
  portEXIT_CRITICAL(&rosterMux);
  free(staging);

  if (fromCloud) {
    cloudDateVerified = true;
    cloudOnline = true;
    saveFileToSpiffs(ROSTER_FILE_PATH, payload);
    Serial.printf("[Sync] RFID Roster: %d cards | Date: %s\n", stagingCount, parsedDate.c_str());
  }
  return true;
}

bool parseAndApplyFpRoster(String payload, bool fromCloud) {
  payload = unquotePayload(payload);
  if (!payload.startsWith("DATE:")) return false;

  String parsedDate = "";
  FpEntry* staging = (FpEntry*)malloc(MAX_FP_ROSTER * sizeof(FpEntry));
  if (!staging) return false;
  int stagingCount = 0;

  int startIdx = 0;
  while (startIdx < (int)payload.length()) {
    int nlIdx = payload.indexOf('\n', startIdx);
    String line = (nlIdx == -1) ? payload.substring(startIdx) : payload.substring(startIdx, nlIdx);
    startIdx = (nlIdx == -1) ? payload.length() : (nlIdx + 1);
    line.trim();
    if (line.length() == 0) continue;

    if (line.startsWith("DATE:")) {
      int c1 = line.indexOf(':'), c2 = line.indexOf(':', c1 + 1);
      if (c2 != -1) parsedDate = line.substring(c1 + 1, c2);
    } else if (line.startsWith("FP:") && stagingCount < MAX_FP_ROSTER) {
      int c1 = line.indexOf(':'), c2 = line.indexOf(':', c1 + 1), c3 = line.indexOf(':', c2 + 1);
      if (c2 != -1 && c3 != -1) {
        uint16_t slot = (uint16_t)line.substring(c1 + 1, c2).toInt();
        bool marked = fromCloud ? (line.substring(c2 + 1, c3).toInt() == 1) : false;
        String nm = line.substring(c3 + 1); nm.trim();
        if (nm.length() == 0) nm = "Staff";
        if (nm.length() > 16) nm = nm.substring(0, 16);
        if (slot >= 1 && slot <= MAX_FP_ROSTER) {
          staging[stagingCount].slotId = slot;
          safeCopyStr(staging[stagingCount].name, sizeof(staging[stagingCount].name), nm);
          staging[stagingCount].markedToday = marked;
          stagingCount++;
        }
      }
    }
  }

  if (fromCloud && parsedDate.length() == 10) {
    for (int i = 0; i < stagingCount; i++) {
      if (!staging[i].markedToday && hasPendingFor(TAP_FP, "", staging[i].slotId, parsedDate)) {
        staging[i].markedToday = true;
      }
    }
  }

  portENTER_CRITICAL(&rosterMux);
  memcpy(fpRoster, staging, stagingCount * sizeof(FpEntry));
  fpRosterCount = stagingCount;
  portEXIT_CRITICAL(&rosterMux);
  free(staging);

  if (fromCloud) {
    saveFileToSpiffs(FP_ROSTER_FILE_PATH, payload);
    Serial.printf("[Sync] FP Roster: %d staff templates\n", stagingCount);
  }
  return true;
}

// ============================================================================
// 9. SUPABASE HTTPS RPC CLIENT & CORE 0 BACKGROUND SYNC
// ============================================================================
String jsonEscape(const String& src) {
  String out = "";
  out.reserve(src.length() + 8);
  for (size_t i = 0; i < src.length(); i++) {
    char c = src[i];
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c >= 32) out += c;
  }
  return out;
}

bool isNetworkUp() {
#if VIRTUAL_SIM_MODE
  if (simOfflineFlag) return false;
#endif
  return (WiFi.status() == WL_CONNECTED);
}

int executeKeepAlivePost(const String& url, const String& jsonBody, int timeoutMs) {
  cloudHttps.setReuse(true);
  cloudHttps.setTimeout(timeoutMs);
  if (!cloudHttps.begin(cloudClient, url)) return -1;
  cloudHttps.addHeader("apikey", SUPABASE_ANON_KEY);
  cloudHttps.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
  cloudHttps.addHeader("Content-Type", "application/json");
  return cloudHttps.POST(jsonBody);
}

String callSupabaseRpc(const char* rpcName, const String& jsonBody, int timeoutMs = 4500) {
  if (!isNetworkUp() || batteryCriticalLock) return "";
  String url = String(SUPABASE_URL) + "/rest/v1/rpc/" + String(rpcName);
  int httpCode = executeKeepAlivePost(url, jsonBody, timeoutMs);
  if (httpCode <= 0) {
    cloudHttps.end();
    cloudClient.stop();
    httpCode = executeKeepAlivePost(url, jsonBody, timeoutMs);
  }
  String response = "";
  if (httpCode >= 200 && httpCode < 300) {
    response = cloudHttps.getString();
    response.trim();
    if (response.startsWith("\"") && response.endsWith("\"") && response.length() >= 2) {
      response = response.substring(1, response.length() - 1);
    }
  } else {
    Serial.printf("[Supabase] %s HTTP %d\n", rpcName, httpCode);
    cloudClient.stop();
  }
  cloudHttps.end();
  return response;
}

bool reportEnrollStep(const char* status, const String& msg, const String& hashStr = "") {
  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\""
    ",\"p_status\":\"" + String(status) + "\""
    ",\"p_message\":\"" + jsonEscape(msg) + "\""
    ",\"p_template_hash\":" + (hashStr.length() > 0 ? ("\"" + jsonEscape(hashStr) + "\"") : "null") + "}";
  String res = callSupabaseRpc("esp32_update_fp_enroll_step", body, 4500);
  Serial.println("[Enroll RPC] " + String(status) + " -> " + res);
  return res.indexOf("\"ok\":true") != -1 || res.indexOf("\\\"ok\\\":true") != -1;
}

bool fetchAllRosters() {
  String body = "{\"p_date\":null,\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
  String rfidPayload = callSupabaseRpc("esp32_get_rfid_roster", body, 5500);
  if (!rfidPayload.startsWith("DATE:")) return false;
  parseAndApplyRfidRoster(rfidPayload, true);

  String fpPayload = callSupabaseRpc("esp32_get_fp_roster", body, 5500);
  if (fpPayload.startsWith("DATE:")) {
    parseAndApplyFpRoster(fpPayload, true);
  }
  return true;
}

bool sendCloudHeartbeat() {
  sampleBatteryTelemetry();
  String ipStr = WiFi.localIP().toString();
  String ssidEsc = jsonEscape(WiFi.SSID());
  int rssi = WiFi.RSSI();
  int cachedTotal = rfidRosterCount + fpRosterCount;

  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\""
    ",\"p_ip\":\"" + ipStr + "\""
    ",\"p_ssid\":\"" + ssidEsc + "\""
    ",\"p_rssi\":" + String(rssi) +
    ",\"p_battery_pct\":" + String(currentBatteryPct) +
    ",\"p_charging\":" + String(currentUsbCharging ? "true" : "false") +
    ",\"p_pending_taps\":" + String(pendingTapCount) +
    ",\"p_cards_cached\":" + String(cachedTotal) + "}";

  String res = callSupabaseRpc("esp32_heartbeat", body, 4000);
  if (!res.startsWith("HB:")) return false;

  int c1 = res.indexOf(':'), c2 = res.indexOf(':', c1 + 1), c3 = res.indexOf(':', c2 + 1),
      c4 = res.indexOf(':', c3 + 1), c5 = res.indexOf(':', c4 + 1);
  if (c2 == -1 || c3 == -1 || c4 == -1 || c5 == -1) return false;

  String srvDate = res.substring(c1 + 1, c2);
  bool srvWeekend = (res.substring(c2 + 1, c3).toInt() == 1);
  bool srvPairing = (res.substring(c3 + 1, c4).toInt() == 1);
  uint32_t srvEpoch = (uint32_t)strtoul(res.substring(c4 + 1, c5).c_str(), NULL, 10);
  String srvHash = res.substring(c5 + 1); srvHash.trim();

  updateServerClock(srvEpoch);

  bool needSync = false;
  portENTER_CRITICAL(&rosterMux);
  isWeekendOff = srvWeekend;
  pairingModeActive = srvPairing;
  if (!cloudDateVerified || srvDate != currentRosterDate || srvHash != lastRosterHash) {
    needSync = true;
  }
  portEXIT_CRITICAL(&rosterMux);

  cloudOnline = true;
  if (needSync) syncRosterRequested = true;
  return true;
}

void pollFingerprintEnrollCommand() {
  if (!isNetworkUp() || isSetupPortalActive || batteryCriticalLock) return;
  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
  String res = callSupabaseRpc("esp32_fp_poll_command", body, 3500);
  if (res.length() == 0) return;

  if (res == "NONE") {
    portENTER_CRITICAL(&enrollMux);
    activeEnroll.active = false;
    portEXIT_CRITICAL(&enrollMux);
    return;
  }

  if (res.startsWith("ENROLL:")) {
    // Format: ENROLL:<SLOT_ID>:<FINGER_LABEL>:<NAME>:<STAFF_ID>
    int c1 = res.indexOf(':');
    int c2 = res.indexOf(':', c1 + 1);
    int c3 = res.indexOf(':', c2 + 1);
    int c4 = res.indexOf(':', c3 + 1);
    if (c2 == -1 || c3 == -1 || c4 == -1) return;

    uint16_t slot = (uint16_t)res.substring(c1 + 1, c2).toInt();
    String lbl = res.substring(c2 + 1, c3);
    String nm  = res.substring(c3 + 1, c4);
    String sid = res.substring(c4 + 1);
    if (slot < 1 || slot > MAX_FP_ROSTER) return;

    portENTER_CRITICAL(&enrollMux);
    activeEnroll.active = true;
    activeEnroll.slotId = slot;
    safeCopyStr(activeEnroll.fingerLabel, sizeof(activeEnroll.fingerLabel), lbl);
    safeCopyStr(activeEnroll.staffName, sizeof(activeEnroll.staffName), nm);
    safeCopyStr(activeEnroll.staffId, sizeof(activeEnroll.staffId), sid);
    portEXIT_CRITICAL(&enrollMux);
  }
}

bool isValidTapRpcResponse(const String& res) {
  return res.startsWith("OK:") || res.startsWith("DUP:") ||
         res.startsWith("OFF:") || res.startsWith("NEW:") || res == "ERR:INVALID";
}

void cloudSyncTask(void* parameter) {
  unsigned long lastHeartbeatMs = 0;
  unsigned long lastFpPollMs    = 0;
  unsigned long lastRetryMs     = 0;

  for (;;) {
    lastCore0BeatMs = millis();

    if (pendingDirty) {
      savePendingTapsToSpiffs();
    }
    checkMidnightRollover();

    if (!batteryCriticalLock && !isSetupPortalActive && !isConnectingWifi && !pendingWifiConnect && isNetworkUp()) {
      // 1. Flush offline pending taps FIFO
      PendingTap tap;
      while (peekOldestPendingTap(tap)) {
        lastCore0BeatMs = millis();
        if (millis() - lastRetryMs < 2500 && !cloudOnline) break;

        String res = "";
        if (tap.kind == TAP_RFID) {
          String body = "{\"p_uid\":\"" + String(tap.uid) + "\""
            ",\"p_date\":\"" + String(tap.date) + "\""
            ",\"p_check_in_epoch\":" + String(tap.epoch) +
            ",\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
          res = callSupabaseRpc("esp32_mark_rfid_tap", body, 4500);
        } else {
          String body = "{\"p_slot_id\":" + String(tap.slotId) +
            ",\"p_date\":\"" + String(tap.date) + "\""
            ",\"p_check_in_epoch\":" + String(tap.epoch) +
            ",\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
          res = callSupabaseRpc("esp32_mark_fp_tap", body, 4500);
        }

        if (!isValidTapRpcResponse(res)) {
          lastRetryMs = millis();
          cloudOnline = false;
          break;
        }

        Serial.println("[Cloud Tap Sync] -> " + res);
        popOldestPendingTap();
        savePendingTapsToSpiffs();
        cloudOnline = true;

        if (!tap.wasKnownInRam && (res.startsWith("OK:") || res.startsWith("DUP:"))) {
          int colon = res.indexOf(':');
          String nm = res.substring(colon + 1);
          if (tap.kind == TAP_RFID && res != "OK:Card Scanned!") upsertRfidRam(String(tap.uid), nm, true);
          else if (tap.kind == TAP_FP) upsertFpRam(tap.slotId, nm, true);
          syncRosterRequested = true;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
      }

      // 2. Roster sync or 5s heartbeat
      if (syncRosterRequested || !cloudDateVerified) {
        if (millis() - lastHeartbeatMs >= 3500 || syncRosterRequested) {
          syncRosterRequested = false;
          lastHeartbeatMs = millis();
          if (!fetchAllRosters()) cloudOnline = false;
        }
      } else if (millis() - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
        lastHeartbeatMs = millis();
        if (!sendCloudHeartbeat()) cloudOnline = false;
      }

      // 3. Poll Fingerprint Enrollment queue
      if (cloudOnline && !enrollInProgress && (millis() - lastFpPollMs >= FP_POLL_INTERVAL_MS)) {
        lastFpPollMs = millis();
        pollFingerprintEnrollCommand();
      }
    } else if (!isNetworkUp()) {
      cloudOnline = false;
    }

    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

// ============================================================================
// 10. CAPTIVE WI-FI SETUP PORTAL (http://192.168.4.1)
// ============================================================================
String htmlEscape(const String& src) {
  String out = "";
  for (size_t i = 0; i < src.length(); i++) {
    char c = src[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else if (c == '\'') out += "&#39;";
    else out += c;
  }
  return out;
}

void cacheNearbyNetworks() {
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, false);
  String btns = "";
  int added = 0;
  for (int i = 0; i < n && added < 12; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;
    for (int j = 0; j < i; j++) if (WiFi.SSID(j) == s) { dup = true; break; }
    if (dup) continue;
    String safe = htmlEscape(s);
    btns += "<button type='button' class='net' data-ssid=\"" + safe + "\" onclick='pickNet(this)'><span>" + safe + "</span><small>" + String(WiFi.RSSI(i)) + " dBm</small></button>";
    added++;
  }
  WiFi.scanDelete();
  if (btns.length() == 0) btns = "<p style='color:#94a3b8;font-size:13px'>No 2.4GHz networks found.</p>";
  cachedNetworksHtml = btns;
}

void handleSetupRoot() {
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>APSACS Wi-Fi</title>"
    "<style>body{font-family:system-ui;background:#0f172a;color:#f8fafc;padding:16px}.card{max-width:400px;margin:auto;background:#1e293b;border-radius:16px;padding:20px;border:1px solid #334155}"
    "input,button{width:100%;box-sizing:border-box;padding:11px;margin-top:8px;border-radius:10px;border:1px solid #475569;background:#0f172a;color:#fff}.btn{background:#10b981;color:#022c22;font-weight:700;border:0;cursor:pointer}"
    ".net{display:flex;justify-content:space-between;background:#0f172a;margin-top:6px;cursor:pointer}.err{background:#7f1d1d;padding:10px;border-radius:8px}</style>"
    "<script>function pickNet(b){document.getElementById('s').value=b.getAttribute('data-ssid');document.getElementById('p').focus();}</script></head><body><div class='card'>"
    "<h2 style='color:#10b981;margin:0 0 8px'>APSACS Terminal Wi-Fi</h2>";
  if (lastSetupError.length() > 0) html += "<div class='err'>" + htmlEscape(lastSetupError) + "</div>";
  html += cachedNetworksHtml + "<form method='POST' action='/save'><input id='s' name='ssid' value='" + htmlEscape(wifiSsid) + "' required placeholder='Wi-Fi SSID'>"
    "<input id='p' name='pass' value='" + htmlEscape(wifiPass) + "' placeholder='Password'><button class='btn' type='submit'>Save & Connect</button></form>"
    "<form method='GET' action='/rescan'><button class='btn' style='background:#334155;color:#fff' type='submit'>Rescan</button></form></div></body></html>";
  setupServer.send(200, "text/html", html);
}

void handleCaptiveRedirect() { setupServer.sendHeader("Location", "http://192.168.4.1/", true); setupServer.send(302, "text/plain", ""); }

void handleSetupRescan() {
  WiFi.setAutoReconnect(false); WiFi.enableSTA(true); delay(100);
  cacheNearbyNetworks();
  WiFi.disconnect(false, true); WiFi.enableSTA(false);
  handleCaptiveRedirect();
}

void handleSetupSave() {
  String s = setupServer.arg("ssid"), p = setupServer.arg("pass");
  s.trim(); p.trim();
  if (s.length() == 0) { lastSetupError = "SSID required"; handleSetupRoot(); return; }
  wifiSsid = s; wifiPass = p;
  setupServer.send(200, "text/html", "<html><body style='background:#0f172a;color:#fff;font-family:sans-serif;text-align:center;padding:30px'><h2>Connecting to " + htmlEscape(wifiSsid) + "...</h2></body></html>");
  pendingWifiConnect = true;
  pendingWifiConnectAtMs = millis();
}

void startSetupHotspot() {
  if (isSetupPortalActive || batteryCriticalLock) return;
  WiFi.setAutoReconnect(false); WiFi.disconnect(false, false); delay(120);
  WiFi.mode(WIFI_STA); delay(100); cacheNearbyNetworks();
  WiFi.disconnect(true, true); delay(100); WiFi.mode(WIFI_AP); delay(150);
  WiFi.softAP(AP_HOTSPOT_SSID, AP_HOTSPOT_PASS, 1, 0, 4);
  delay(150);
  IPAddress apIp(192, 168, 4, 1);
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0));
  dnsServer.start(53, "*", WiFi.softAPIP());
  if (!setupRoutesRegistered) {
    setupRoutesRegistered = true;
    setupServer.on("/", HTTP_GET, handleSetupRoot);
    setupServer.on("/rescan", HTTP_GET, handleSetupRescan);
    setupServer.on("/save", HTTP_POST, handleSetupSave);
    setupServer.onNotFound(handleCaptiveRedirect);
  }
  setupServer.begin();
  isSetupPortalActive = true;
  cloudOnline = false;
  setRgbLed(200, 120, 0);
  setLcdText("Setup Wi-Fi AP:", "192.168.4.1");
}

void stopSetupHotspot() {
  if (!isSetupPortalActive) return;
  isSetupPortalActive = false;
  dnsServer.stop(); setupServer.stop();
  WiFi.softAPdisconnect(true);
}

bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs) {
  if (batteryCriticalLock) return false;
  stopSetupHotspot();
  isConnectingWifi = true;
  setLcdText("Connecting WiFi", wifiSsid);
  setRgbLed(0, 80, 200);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("apsacs-attendance-v2");
  WiFi.setSleep(false);
#if VIRTUAL_SIM_MODE
  WiFi.begin("Wokwi-GUEST", "", 6);
#else
  wifiPass.length() > 0 ? WiFi.begin(wifiSsid.c_str(), wifiPass.c_str()) : WiFi.begin(wifiSsid.c_str());
#endif

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) delay(150);
  isConnectingWifi = false;

  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setAutoReconnect(true);
    hasEverConnectedWifi = true;
    wifiStableSinceMs = millis();
    if (saveToPrefs) {
      prefs.putString("wifi_ssid", wifiSsid);
      prefs.putString("wifi_pass", wifiPass);
    }
    lastSetupError = "";
    wifiDisconnectedSinceMs = 0;
    setLcdText("WiFi Connected!", WiFi.localIP().toString());
    if (fetchAllRosters()) syncRosterRequested = false;
    return true;
  }

  WiFi.setAutoReconnect(false);
  if (saveToPrefs) lastSetupError = "Failed connecting to " + wifiSsid;
  startSetupHotspot();
  return false;
}

// ============================================================================
// 11. ATTENDANCE HANDLERS (UNIFIED FOR HARDWARE & VIRTUAL TEST TRIGGERS)
// ============================================================================
void handleRfidTap(String uid) {
  uid.trim(); uid.toUpperCase();
  if (uid.length() == 0) return;

  unsigned long now = millis();
  String key = "R:" + uid;
  if (key == lastTapKey && (now - lastTapMs) < TAP_COOLDOWN_MS) return;
  lastTapKey = key; lastTapMs = now;

  if (batteryCriticalLock) { showFeedback("LOW BATTERY!", "Charge Device", false, true, 3); return; }
  if (!cloudDateVerified)  { showFeedback("No Internet!", "Wait for Sync", false, true, 3); return; }

  checkMidnightRollover();
  String tapDate = currentRosterDate; bool wk = isWeekendOff;
  getTodayPktDate(tapDate, wk);
  uint32_t tapEpoch = getCurrentEpoch();

  if (pairingModeActive) {
    showFeedback("Card Paired!", uid, true, false, 1);
    if (cloudOnline) enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, false);
    return;
  }

  String studentName = "";
  int status = checkAndMarkRfidLocal(uid, studentName);
  if (status == -1) {
    showFeedback("Weekend Off", "School Closed", false, true, 2);
  } else if (status == 1) {
    showFeedback("Marked Present!", studentName, true, false, 1);
    enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, true);
  } else if (status == 2) {
    showFeedback("Already Marked!", studentName, false, false, 2);
    if (cloudOnline) enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, true);
  } else {
    showFeedback("Unknown Card!", uid, false, true, 3);
    if (cloudOnline) enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, false);
  }
}

void handleFingerprintScan(uint16_t slotId) {
  if (slotId == 0 || slotId > MAX_FP_ROSTER) return;

  unsigned long now = millis();
  String key = "F:" + String(slotId);
  if (key == lastTapKey && (now - lastTapMs) < TAP_COOLDOWN_MS) return;
  lastTapKey = key; lastTapMs = now;

  if (batteryCriticalLock) { showFeedback("LOW BATTERY!", "Charge Device", false, true, 3); return; }
  if (!cloudDateVerified)  { showFeedback("No Internet!", "Wait for Sync", false, true, 3); return; }

  checkMidnightRollover();
  String tapDate = currentRosterDate; bool wk = isWeekendOff;
  getTodayPktDate(tapDate, wk);
  uint32_t tapEpoch = getCurrentEpoch();

  String staffName = "";
  int status = checkAndMarkFpLocal(slotId, staffName);
  if (status == -1) {
    showFeedback("Weekend Off", "School Closed", false, true, 2);
  } else if (status == 1) {
    showFeedback("FP Present!", staffName, true, false, 1);
    enqueuePendingTap(TAP_FP, "", slotId, tapDate, tapEpoch, true);
  } else if (status == 2) {
    showFeedback("FP Already In!", staffName, false, false, 2);
    if (cloudOnline) enqueuePendingTap(TAP_FP, "", slotId, tapDate, tapEpoch, true);
  } else {
    showFeedback("FP Not Linked!", "Slot #" + String(slotId), false, true, 3);
    if (cloudOnline) enqueuePendingTap(TAP_FP, "", slotId, tapDate, tapEpoch, false);
  }
}

// Execute active Cloud Fingerprint Enrollment (R503Pro hardware OR Virtual Simulation)
void runActiveEnrollment() {
  EnrollCommand cmd;
  portENTER_CRITICAL(&enrollMux);
  cmd = activeEnroll;
  portEXIT_CRITICAL(&enrollMux);
  if (!cmd.active) return;

  enrollInProgress = true;
  setLcdText("Enroll #" + String(cmd.slotId), String(cmd.staffName));
  setRgbLed(0, 180, 220);
  setFingerRing(FINGERPRINT_LED_BREATHING, 40, FINGERPRINT_LED_BLUE, 0);

  unsigned long deadline = millis() + 45000UL;
  bool step1Done = false;

  // Step 1: Wait for first finger placement
  reportEnrollStep("step_1", "Place finger on sensor for Slot #" + String(cmd.slotId));
  while (millis() < deadline) {
    bool cancelled = false;
    portENTER_CRITICAL(&enrollMux); cancelled = !activeEnroll.active; portEXIT_CRITICAL(&enrollMux);
    if (cancelled) { enrollInProgress = false; return; }

#if VIRTUAL_SIM_MODE
    if (Serial.available()) { /* processed below */ }
    if (simTouchTrigger) { simTouchTrigger = false; step1Done = true; break; }
#endif
    if (fingerReady && finger.getImage() == FINGERPRINT_OK) {
      if (finger.image2Tz(1) == FINGERPRINT_OK) { step1Done = true; break; }
    }
    delay(80);
  }

  if (!step1Done) {
    reportEnrollStep("failed", "Timed out waiting for first finger touch");
    showFeedback("Enroll Timeout", "Try Again", false, true, 3);
    portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
    enrollInProgress = false;
    return;
  }

  // Step 2: Lift finger
  playTonePattern(4);
  setLcdText("Lift Finger...", String(cmd.staffName));
  setFingerRing(FINGERPRINT_LED_ON, 0, FINGERPRINT_LED_PURPLE, 0);
  reportEnrollStep("lift", "First scan OK! Lift finger then place again.");

  bool lifted = false;
  unsigned long liftStart = millis();
  while (millis() - liftStart < 10000UL) {
#if VIRTUAL_SIM_MODE
    if (simLiftTrigger) { simLiftTrigger = false; lifted = true; break; }
#endif
    if (fingerReady && finger.getImage() == FINGERPRINT_NOFINGER) { lifted = true; break; }
    delay(120);
  }
  delay(250);

  // Step 3: Second capture + createModel + storeModel
  setLcdText("Place Again...", "Slot #" + String(cmd.slotId));
  reportEnrollStep("step_2", "Place the same finger again to confirm.");
  bool step2Done = false;
  deadline = millis() + 30000UL;
  while (millis() < deadline) {
    bool cancelled = false;
    portENTER_CRITICAL(&enrollMux); cancelled = !activeEnroll.active; portEXIT_CRITICAL(&enrollMux);
    if (cancelled) { enrollInProgress = false; return; }

#if VIRTUAL_SIM_MODE
    if (simTouchTrigger) { simTouchTrigger = false; step2Done = true; break; }
#endif
    if (fingerReady && finger.getImage() == FINGERPRINT_OK) {
      if (finger.image2Tz(2) == FINGERPRINT_OK &&
          finger.createModel() == FINGERPRINT_OK &&
          finger.storeModel(cmd.slotId) == FINGERPRINT_OK) {
        step2Done = true;
        break;
      } else {
        reportEnrollStep("failed", "Prints did not match. Please try again.");
        showFeedback("No Match!", "Enroll Failed", false, true, 3);
        portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
        enrollInProgress = false;
        return;
      }
    }
    delay(80);
  }

  if (step2Done) {
    String hash = "R503PRO-SLOT-" + String(cmd.slotId);
    reportEnrollStep("completed", "Fingerprint enrolled in Slot #" + String(cmd.slotId), hash);
    upsertFpRam(cmd.slotId, String(cmd.staffName), false);
    showFeedback("FP Enrolled!", String(cmd.staffName) + " #" + String(cmd.slotId), true, false, 1, 2500);
  } else {
    reportEnrollStep("failed", "Timed out on second scan");
    showFeedback("Enroll Timeout", "Try Again", false, true, 3);
  }

  portENTER_CRITICAL(&enrollMux);
  activeEnroll.active = false;
  portEXIT_CRITICAL(&enrollMux);
  enrollInProgress = false;
}

void showIdleLcd() {
  if (isSetupPortalActive) {
    setLcdText("Setup Wi-Fi AP:", "192.168.4.1");
    setPanelLeds(false, false);
    setRgbLed(200, 120, 0);
    return;
  }
  if (batteryCriticalLock) {
    setLcdText("LOW BATTERY!", "Charge & Restart");
    return;
  }
  if (pairingModeActive) {
    setLcdText("PAIRING MODE ON", "Tap New Card...");
    setPanelLeds(true, false);
    setRgbLed(0, 180, 220);
    return;
  }
  String line0 = cloudDateVerified
    ? (isWeekendOff ? "Weekend Off" : "Tap Card / FP!")
    : "Connecting...";
  String netTag = cloudOnline ? "ON " : (cloudDateVerified ? "OFF" : "NET");
  String line1 = getClockHHMM() + " " + netTag + " B:" + String(currentBatteryPct) + "%";
  setLcdText(line0, line1);
  setPanelLeds(cloudOnline, !cloudOnline && !cloudDateVerified);
  setRgbLed(cloudOnline ? 0 : 120, cloudOnline ? 60 : 80, cloudOnline ? 160 : 0);
}

// ============================================================================
// 12. VIRTUAL SIMULATION SERIAL COMMAND BRIDGE (-DVIRTUAL_SIM_MODE=1)
// ============================================================================
void processSerialCommands() {
  static String serBuf = "";
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      serBuf.trim();
      if (serBuf.length() > 0) {
        if (serBuf.startsWith("TAP:")) {
          handleRfidTap(serBuf.substring(4));
        } else if (serBuf.startsWith("FP:")) {
          handleFingerprintScan((uint16_t)serBuf.substring(3).toInt());
        } else if (serBuf == "FP_TOUCH") {
#if VIRTUAL_SIM_MODE
          simTouchTrigger = true;
#endif
        } else if (serBuf == "FP_LIFT") {
#if VIRTUAL_SIM_MODE
          simLiftTrigger = true;
#endif
        } else if (serBuf.startsWith("BAT:")) {
#if VIRTUAL_SIM_MODE
          simBatteryVolts = serBuf.substring(4).toFloat();
          sampleBatteryTelemetry();
          Serial.printf("[SIM] Battery set %.2fV (%d%%)\n", currentBatteryVolt, currentBatteryPct);
#endif
        } else if (serBuf.startsWith("CHG:")) {
#if VIRTUAL_SIM_MODE
          simUsbCharging = (serBuf.substring(4).toInt() == 1);
          sampleBatteryTelemetry();
#endif
        } else if (serBuf.startsWith("OFFLINE:")) {
#if VIRTUAL_SIM_MODE
          simOfflineFlag = (serBuf.substring(8).toInt() == 1);
          Serial.println(simOfflineFlag ? "[SIM] Cloud Offline Simulated" : "[SIM] Cloud Online Restored");
#endif
        } else if (serBuf == "WIFI_PORTAL") {
          forceHotspotRequest = true;
        } else if (serBuf == "STATUS") {
          Serial.printf("{\"online\":%s,\"date\":\"%s\",\"rfid\":%d,\"fp\":%d,\"pending\":%d,\"bat_pct\":%d,\"chg\":%s,\"lcd0\":\"%s\",\"lcd1\":\"%s\"}\n",
            cloudOnline ? "true" : "false", currentRosterDate.c_str(), rfidRosterCount, fpRosterCount,
            pendingTapCount, currentBatteryPct, currentUsbCharging ? "true" : "false",
            lcdCurLine0.c_str(), lcdCurLine1.c_str());
        }
      }
      serBuf = "";
    } else if (serBuf.length() < 96) {
      serBuf += c;
    }
  }
}

// ============================================================================
// 13. HARDWARE INIT, SETUP & CORE 1 LOOP
// ============================================================================
bool probeI2c(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== APSACS Smart Attendance Terminal v2.0 ===");

  pinMode(PIN_EXT_RED, OUTPUT);
  pinMode(PIN_EXT_GREEN, OUTPUT);
  setPanelLeds(false, false);
  pinMode(PIN_BUZZ_PWM, OUTPUT);
  digitalWrite(PIN_BUZZ_PWM, LOW);
  pinMode(PIN_BTN_SETUP, INPUT_PULLUP);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  pinMode(PIN_CHG_PG, INPUT);

  // Pull both shared VSPI CS lines HIGH before touching SPI bus!
  pinMode(PIN_RFID_CS, OUTPUT); digitalWrite(PIN_RFID_CS, HIGH);
  pinMode(PIN_ETH_CS, OUTPUT);  digitalWrite(PIN_ETH_CS, HIGH);
  pinMode(PIN_RFID_RST, OUTPUT); digitalWrite(PIN_RFID_RST, HIGH);

  spiMutex    = xSemaphoreCreateMutex();
  spiffsMutex = xSemaphoreCreateMutex();
  lcdMutex    = xSemaphoreCreateMutex();

  statusPixel.begin();
  statusPixel.setBrightness(90);
  setRgbLed(0, 40, 150);

  // 1. I2C Peripherals: 16x2 LCD + DS3231M RTC
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  uint8_t lcdAddr = probeI2c(0x27) ? 0x27 : (probeI2c(0x3F) ? 0x3F : 0);
  if (lcdAddr != 0) {
    lcd = new LiquidCrystal_I2C(lcdAddr, 16, 2);
    lcd->init();
    lcd->backlight();
    lcdReady = true;
    Serial.printf("[LCD] Initialized at 0x%02X\n", lcdAddr);
  }
  if (probeI2c(0x68) && rtc.begin()) {
    rtcReady = true;
    Serial.println("[RTC] DS3231M Ready");
  }
  setLcdText("APSACS v2.0", "Booting...");

  // 2. Shared VSPI: PN532 + W5500
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI);
  nfc.begin();
  uint32_t pnVer = nfc.getFirmwareVersion();
  if (pnVer) {
    nfcReady = true;
    nfc.SAMConfig();
    Serial.printf("[RFID] PN532 Firmware v%d.%d\n", (pnVer >> 16) & 0xFF, (pnVer >> 8) & 0xFF);
  } else {
    Serial.println("[RFID] PN532 not detected (virtual commands still active if enabled)");
  }

  Ethernet.init(PIN_ETH_CS);
  if (Ethernet.hardwareStatus() == EthernetW5500) {
    ethReady = true;
    Serial.println("[ETH] W5500 Hardware Ready");
  }

  // 3. UART2: R503 / R503Pro Fingerprint Sensor
  Serial2.begin(FP_BAUD, SERIAL_8N1, PIN_FP_RX, PIN_FP_TX);
  finger.begin(FP_BAUD);
  if (finger.verifyPassword()) {
    fingerReady = true;
    finger.getTemplateCount();
    Serial.printf("[FP] R503/R503Pro Ready (%d stored)\n", finger.templateCount);
    setFingerRing(FINGERPRINT_LED_BREATHING, 80, FINGERPRINT_LED_BLUE, 0);
  } else {
    Serial.println("[FP] R503/R503Pro not detected on UART2");
  }

  // 4. SPIFFS Flash + Cached Rosters + Pending Queue
  spiffsReady = SPIFFS.begin(true);
  prefs.begin("rfid_cache", false);
  wifiSsid = prefs.getString("wifi_ssid", DEFAULT_WIFI_SSID);
  wifiPass = prefs.getString("wifi_pass", DEFAULT_WIFI_PASS);
  loadPendingTapsFromSpiffs();

  String cachedRfid = loadFileFromSpiffs(ROSTER_FILE_PATH);
  if (cachedRfid.length() > 0) parseAndApplyRfidRoster(cachedRfid, false);
  String cachedFp = loadFileFromSpiffs(FP_ROSTER_FILE_PATH);
  if (cachedFp.length() > 0) parseAndApplyFpRoster(cachedFp, false);

  // 5. Battery & Brownout Check
  sampleBatteryTelemetry();
  esp_reset_reason_t reason = esp_reset_reason();
  int boCount = prefs.getInt("bo_cnt", 0);
  if (reason == ESP_RST_BROWNOUT) prefs.putInt("bo_cnt", ++boCount);
  else if (boCount > 0) { boCount = 0; prefs.putInt("bo_cnt", 0); }

  if (boCount >= 2 || (!currentUsbCharging && currentBatteryVolt < 3.15f)) {
    enterCriticalBatteryLock();
  } else {
    WiFi.persistent(false);
    connectToSavedWiFi(BOOT_WIFI_TIMEOUT_MS, false);
  }

  lastCore0BeatMs = millis();
  xTaskCreatePinnedToCore(cloudSyncTask, "SupabaseSyncTask", 12288, NULL, 1, NULL, 0);
  showIdleLcd();
}

void loop() {
  processSerialCommands();

  // Handle feedback auto-restore
  if (feedbackActive && millis() >= feedbackUntilMs) {
    feedbackActive = false;
    showIdleLcd();
    setFingerRing(FINGERPRINT_LED_BREATHING, 80, FINGERPRINT_LED_BLUE, 0);
  } else if (!feedbackActive && millis() - lastIdleLcdRefreshMs >= 3000) {
    lastIdleLcdRefreshMs = millis();
    sampleBatteryTelemetry();
    showIdleLcd();
  }

  // Clear brownout counter after 30s stable run
  if (!brownoutCountCleared && hasEverConnectedWifi && WiFi.status() == WL_CONNECTED && (millis() - wifiStableSinceMs >= 30000)) {
    brownoutCountCleared = true;
    prefs.putInt("bo_cnt", 0);
  }

  // Setup button hold (3s on SW3 IO33 or BOOT IO0)
  if (!batteryCriticalLock && !isSetupPortalActive) {
    if (digitalRead(PIN_BTN_SETUP) == LOW || digitalRead(PIN_BOOT_BTN) == LOW) {
      if (forceBtnPressStartMs == 0) forceBtnPressStartMs = millis();
      else if (millis() - forceBtnPressStartMs >= 3000) { forceBtnPressStartMs = 0; forceHotspotRequest = true; }
    } else {
      forceBtnPressStartMs = 0;
    }
  }
  if (forceHotspotRequest && !batteryCriticalLock) {
    forceHotspotRequest = false;
    startSetupHotspot();
  }

  // Core 0 Hang Watchdog
  if (millis() - lastCore0BeatMs > CORE0_HANG_TIMEOUT_MS) {
    if (pendingDirty) savePendingTapsToSpiffs();
    ESP.restart();
  }

  if (batteryCriticalLock) { delay(50); return; }

  if (isSetupPortalActive) {
    dnsServer.processNextRequest();
    setupServer.handleClient();
    if (pendingWifiConnect && (millis() - pendingWifiConnectAtMs >= 800)) {
      pendingWifiConnect = false;
      connectToSavedWiFi(PORTAL_WIFI_TIMEOUT_MS, true);
    }
    return;
  }

  // Wi-Fi reconnect monitor
  if (millis() - lastWifiCheckMs > 5000) {
    lastWifiCheckMs = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (wifiDisconnectedSinceMs == 0) { wifiDisconnectedSinceMs = millis(); WiFi.reconnect(); }
      else if (millis() - wifiDisconnectedSinceMs >= MIDDAY_WIFI_RETRY_MS) { wifiDisconnectedSinceMs = 0; startSetupHotspot(); }
      else WiFi.reconnect();
    } else if (wifiDisconnectedSinceMs != 0) {
      wifiDisconnectedSinceMs = 0;
      wifiStableSinceMs = millis();
      syncRosterRequested = true;
    }
  }

  // Priority 1: Cloud Fingerprint Enrollment Mode
  bool needEnroll = false;
  portENTER_CRITICAL(&enrollMux); needEnroll = activeEnroll.active; portEXIT_CRITICAL(&enrollMux);
  if (needEnroll && !enrollInProgress) {
    runActiveEnrollment();
    return;
  }

  // Priority 2: Poll PN532 RFID Card (guarded by VSPI mutex)
  if (nfcReady && spiMutex != NULL && xSemaphoreTake(spiMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    uint8_t uidBytes[7] = {0};
    uint8_t uidLen = 0;
    bool hit = nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uidBytes, &uidLen, 35);
    xSemaphoreGive(spiMutex);
    if (hit && uidLen > 0) {
      String uidHex = "";
      for (uint8_t i = 0; i < uidLen; i++) {
        if (uidBytes[i] < 0x10) uidHex += '0';
        uidHex += String(uidBytes[i], HEX);
      }
      handleRfidTap(uidHex);
    }
  }

  // Priority 3: Poll R503Pro Fingerprint Sensor
  if (fingerReady) {
    if (finger.getImage() == FINGERPRINT_OK) {
      if (finger.image2Tz() == FINGERPRINT_OK && finger.fingerFastSearch() == FINGERPRINT_OK) {
        handleFingerprintScan(finger.fingerID);
      } else {
        showFeedback("Unknown Finger!", "Try Again", false, true, 3);
      }
    }
  }

  delay(20);
}
