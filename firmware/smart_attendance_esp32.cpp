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
#include <esp_sleep.h>
#include <time.h>

#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <Adafruit_NeoPixel.h>
#include <Adafruit_PN532.h>
#include <Adafruit_Fingerprint.h>
#include <Ethernet.h>

// ============================================================================
// APSACS CONNECT - SMART ATTENDANCE TERMINAL FIRMWARE (v2.1)
// Hardware Target : APSACS 4-Layer Custom PCB (ESP32-WROOM-32E)
// Features        :
//   - PN532 SPI RFID + R503Pro UART2 Fingerprint (1..1500 slots) + W5500 ETH
//   - Line-1 Smooth Marquee LCD Display ("Scan Card or Finger", "26 Dec| 08:15 AM")
//   - Check-In ("Hi, <Name>" / "IN: HH:MM AM [OK]")
//   - Already Marked < 10:00 AM ("<Name>" / "Already Marked!!")
//   - Short-Leave Check-Out >= 10:00 AM ("Bye, <Name>" / "OUT: HH:MM PM")
//   - Denied Checkout without DB Short Leave ("<Name>" / "No Short Leave!")
//   - Unregistered Card/Finger ("Unknown User!" / "Contact Admin")
//   - Charging/Discharged Transition Popup + <=15% Dead Idle + <=6% 5s Shutdown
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

#define EXT_LED_ON   LOW
#define EXT_LED_OFF  HIGH

// Limits & Storage
#define MAX_CARDS             450
#define MAX_FP_ROSTER         300
#define MAX_PENDING_TAPS      150
#define MAX_NAME_LEN          41   // 40 chars + null terminator for smooth Line-1 slide
#define ROSTER_FILE_PATH      "/rfid_roster.txt"
#define FP_ROSTER_FILE_PATH   "/fp_roster.txt"
#define PENDING_FILE_PATH     "/pending_taps.txt"

// Battery Thresholds
#define BAT_LOW_WARN_PCT      15
#define BAT_CRITICAL_PCT       6

// Timing Constants
const unsigned long BOOT_WIFI_TIMEOUT_MS    = 9000;
const unsigned long PORTAL_WIFI_TIMEOUT_MS  = 15000;
const unsigned long MIDDAY_WIFI_RETRY_MS    = 90000;
const unsigned long HEARTBEAT_INTERVAL_MS   = 5000;
const unsigned long FP_POLL_INTERVAL_MS     = 1200;
const unsigned long CORE0_HANG_TIMEOUT_MS   = 60000;
const unsigned long TAP_COOLDOWN_MS         = 2500;
const unsigned long MARQUEE_PAUSE_START_MS  = 1000;
const unsigned long MARQUEE_STEP_MS         = 340;
const unsigned long MARQUEE_PAUSE_END_MS    = 750;

// ============================================================================
// 3. PERIPHERALS & GLOBAL STATE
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
volatile bool syncRosterRequested  = true;
volatile bool forceHotspotRequest  = false;
volatile unsigned long lastCore0BeatMs = 0;

// Battery & Charging Telemetry
volatile int   currentBatteryPct   = 100;
volatile float currentBatteryVolt  = 4.15f;
volatile bool  currentUsbCharging  = true;
bool           prevUsbChargingInit = false;
bool           prevUsbChargingVal  = true;
bool           shutdownCountdownActive = false;
unsigned long  shutdownStartMs         = 0;
int            lastCountdownShownSec   = -1;

#if VIRTUAL_SIM_MODE
float simBatteryVolts = 4.15f;
bool  simUsbCharging  = true;
bool  simOfflineFlag  = false;
bool  simTouchTrigger = false;
bool  simLiftTrigger  = false;
uint32_t simTimeOffsetSec = 0;
#endif

// Portal & Button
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

// LCD Marquee (Line-1-only smooth slide; Line 2 stays fixed)
String lcdFullLine0   = "";
String lcdFullLine1   = "";
String lcdDrawnLine0  = "";
String lcdDrawnLine1  = "";
int    marqueeIndex   = 0;
unsigned long marqueeNextTickMs = 0;
bool   marqueeAtEnd   = false;
bool   feedbackActive = false;
unsigned long feedbackUntilMs      = 0;
unsigned long lastIdleLcdRefreshMs = 0;

// Duplicate debounce
String lastTapKey = "";
unsigned long lastTapMs = 0;

WiFiClientSecure cloudClient;
HTTPClient cloudHttps;

volatile bool hasServerTime = false;
uint32_t serverEpochBase    = 0;
unsigned long serverEpochSyncMs = 0;
portMUX_TYPE timeMux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// 4. ROSTER & QUEUE STRUCTURES
// ============================================================================
struct CardEntry {
  char uid[17];
  char name[MAX_NAME_LEN];
  uint8_t stateToday;     // 0 = none, 1 = checked_in, 2 = checked_out
  uint8_t hasShortLeave;  // 0 = no, 1 = approved short leave
};

struct FpEntry {
  uint16_t slotId;
  char name[MAX_NAME_LEN];
  uint8_t stateToday;
  uint8_t hasShortLeave;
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

struct EnrollCommand {
  bool active;
  uint16_t slotId;
  char fingerLabel[24];
  char staffName[MAX_NAME_LEN];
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

void startSetupHotspot();
void stopSetupHotspot();
bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs = false);
void savePendingTapsToSpiffs();
void showIdleLcd();

// ============================================================================
// 5. LCD MARQUEE (LINE 1 SLIDE ONLY), LEDS, BUZZER & BATTERY
// ============================================================================
void safeCopyStr(char* dest, size_t maxLen, const String& src) {
  size_t n = src.length();
  if (n >= maxLen) n = maxLen - 1;
  memcpy(dest, src.c_str(), n);
  dest[n] = '\0';
}

String pad16(const String& s) {
  String out = s.substring(0, 16);
  while (out.length() < 16) out += ' ';
  return out;
}

void writeLcdLines(const String& row0, const String& row1) {
  String p0 = pad16(row0);
  String p1 = pad16(row1);
  if (p0 == lcdDrawnLine0 && p1 == lcdDrawnLine1) return;

  if (lcdReady && lcd != NULL && lcdMutex != NULL && xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
    if (p0 != lcdDrawnLine0) {
      lcd->setCursor(0, 0);
      lcd->print(p0);
    }
    if (p1 != lcdDrawnLine1) {
      lcd->setCursor(0, 1);
      lcd->print(p1);
    }
    xSemaphoreGive(lcdMutex);
  }
  if (p0 != lcdDrawnLine0 || p1 != lcdDrawnLine1) {
    Serial.println("[LCD] " + p0 + " | " + p1);
  }
  lcdDrawnLine0 = p0;
  lcdDrawnLine1 = p1;
}

void setLcdText(const String& line0, const String& line1) {
  if (line0 == lcdFullLine0 && line1 == lcdFullLine1) return;
  lcdFullLine0 = line0;
  lcdFullLine1 = line1;
  marqueeIndex = 0;
  marqueeAtEnd = false;
  marqueeNextTickMs = millis() + MARQUEE_PAUSE_START_MS;
  writeLcdLines(lcdFullLine0.substring(0, 16), lcdFullLine1);
}

void updateLcdMarquee() {
  if (lcdFullLine0.length() <= 16) return;
  unsigned long now = millis();
  if (now < marqueeNextTickMs) return;

  int maxOffset = (int)lcdFullLine0.length() - 16;
  if (marqueeAtEnd) {
    marqueeIndex = 0;
    marqueeAtEnd = false;
    marqueeNextTickMs = now + MARQUEE_PAUSE_START_MS;
  } else if (marqueeIndex < maxOffset) {
    marqueeIndex++;
    marqueeNextTickMs = now + ((marqueeIndex == maxOffset) ? MARQUEE_PAUSE_END_MS : MARQUEE_STEP_MS);
    if (marqueeIndex == maxOffset) marqueeAtEnd = true;
  } else {
    marqueeIndex = 0;
    marqueeNextTickMs = now + MARQUEE_PAUSE_START_MS;
  }
  writeLcdLines(lcdFullLine0.substring(marqueeIndex, marqueeIndex + 16), lcdFullLine1);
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
  if (kind == 1) {
    tone(PIN_BUZZ_PWM, 2200, 90); delay(95);
    tone(PIN_BUZZ_PWM, 2800, 120);
  } else if (kind == 2) {
    tone(PIN_BUZZ_PWM, 1600, 90);
  } else if (kind == 3) {
    tone(PIN_BUZZ_PWM, 600, 130); delay(145);
    tone(PIN_BUZZ_PWM, 450, 200);
  } else {
    tone(PIN_BUZZ_PWM, 1900, 60);
  }
}

void showFeedback(const String& line0, const String& line1, bool greenOk, bool redErr, int toneKind, unsigned long holdMs = 3400) {
  // Extend hold cleanly if Line 1 needs time to scroll long names
  if (line0.length() > 16) {
    unsigned long needed = MARQUEE_PAUSE_START_MS + (line0.length() - 16) * MARQUEE_STEP_MS + MARQUEE_PAUSE_END_MS + 600;
    if (needed > holdMs) holdMs = needed;
  }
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
  currentBatteryVolt = ((mvSum / 8.0f) / 1000.0f) * 2.0f; // R13=100k, R11=100k
  currentUsbCharging = (digitalRead(PIN_CHG_PG) == HIGH);
#endif
  int pct = (int)roundf((currentBatteryVolt - 3.30f) / (4.20f - 3.30f) * 100.0f);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  currentBatteryPct = pct;
}

void powerOffDevice() {
  Serial.println("[Power] Battery <= 6% countdown finished -> Saving Flash & Deep Sleeping!");
  if (pendingDirty) savePendingTapsToSpiffs();
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  setPanelLeds(false, false);
  setRgbLed(0, 0, 0);
  setFingerRing(FINGERPRINT_LED_OFF, 0, FINGERPRINT_LED_RED, 0);
  if (lcdReady && lcd != NULL) {
    lcd->clear();
    lcd->noBacklight();
    lcd->noDisplay();
  }
  delay(100);
  // Wake only via external reset or USB 5V plug-in on CHG_PG (IO35 HIGH)
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_CHG_PG, 1);
  esp_deep_sleep_start();
}

void handleBatteryStateAndEvents() {
  sampleBatteryTelemetry();

  if (!prevUsbChargingInit) {
    prevUsbChargingInit = true;
    prevUsbChargingVal = currentUsbCharging;
  } else if (currentUsbCharging != prevUsbChargingVal) {
    prevUsbChargingVal = currentUsbCharging;
    if (shutdownCountdownActive && currentUsbCharging) {
      shutdownCountdownActive = false;
      lastCountdownShownSec = -1;
    }
    String msg0 = currentUsbCharging ? "Battery is Charging" : "Battery is Discharged";
    String msg1 = "Percentage: " + String(currentBatteryPct) + "%";
    showFeedback(msg0, msg1, currentUsbCharging, !currentUsbCharging && currentBatteryPct <= BAT_LOW_WARN_PCT, 4, 3000);
    return;
  }

  // <= 6% and NOT charging -> 5-second countdown then Deep Sleep!
  if (!currentUsbCharging && currentBatteryPct <= BAT_CRITICAL_PCT) {
    if (!shutdownCountdownActive) {
      shutdownCountdownActive = true;
      shutdownStartMs = millis();
      lastCountdownShownSec = -1;
    }
    unsigned long elapsed = millis() - shutdownStartMs;
    if (elapsed >= 5000UL) {
      powerOffDevice();
      return;
    }
    int rem = 5 - (int)(elapsed / 1000UL);
    if (rem != lastCountdownShownSec) {
      lastCountdownShownSec = rem;
      setLcdText("Battery is Dead", "Power Off in " + String(rem) + "s");
      setPanelLeds(false, true);
      setRgbLed(220, 0, 0);
      playTonePattern(3);
    }
  } else if (shutdownCountdownActive) {
    shutdownCountdownActive = false;
    lastCountdownShownSec = -1;
    showIdleLcd();
  }
}

// ============================================================================
// 6. TIME & RTC (ASIA/KARACHI UTC+5 FORMATTING)
// ============================================================================
void updateServerClock(uint32_t epochSec) {
  if (epochSec < 1700000000UL) return;
  portENTER_CRITICAL(&timeMux);
  serverEpochBase = epochSec;
  serverEpochSyncMs = millis();
  hasServerTime = true;
  portEXIT_CRITICAL(&timeMux);

  if (rtcReady && lcdMutex != NULL && xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    uint32_t rtcEp = rtc.now().unixtime();
    if (abs((long)rtcEp - (long)epochSec) > 5) rtc.adjust(DateTime(epochSec));
    xSemaphoreGive(lcdMutex);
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
  uint32_t ep = 0;
  if (valid) ep = base + (uint32_t)((millis() - syncMs) / 1000UL);
  else if (rtcReady && lcdMutex != NULL && xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    ep = rtc.now().unixtime();
    xSemaphoreGive(lcdMutex);
  }
#if VIRTUAL_SIM_MODE
  if (ep >= 1700000000UL) ep = (uint32_t)((int64_t)ep + (int64_t)simTimeOffsetSec);
#endif
  return (ep >= 1700000000UL) ? ep : 0;
}

void getPktTm(uint32_t epochUtc, struct tm& outTm) {
  time_t pktTime = (time_t)(epochUtc + 18000UL); // UTC+5
  gmtime_r(&pktTime, &outTm);
}

bool getTodayPktDate(String& outDate, bool& outIsWeekend) {
  uint32_t ep = getCurrentEpoch();
  if (ep < 1700000000UL) return false;
  struct tm tmBuf;
  getPktTm(ep, tmBuf);
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday);
  outDate = String(buf);
  outIsWeekend = (tmBuf.tm_wday == 0 || tmBuf.tm_wday == 6);
  return true;
}

String formatTime12h(uint32_t ep) {
  if (ep < 1700000000UL) return "--:-- --";
  struct tm tmBuf;
  getPktTm(ep, tmBuf);
  int hr12 = tmBuf.tm_hour % 12;
  if (hr12 == 0) hr12 = 12;
  const char* ap = (tmBuf.tm_hour >= 12) ? "PM" : "AM";
  char buf[12];
  snprintf(buf, sizeof(buf), "%02d:%02d %s", hr12, tmBuf.tm_min, ap);
  return String(buf);
}

String formatIdleDateTimeLine() {
  uint32_t ep = getCurrentEpoch();
  if (ep < 1700000000UL) return "Syncing Clock...";
  struct tm tmBuf;
  getPktTm(ep, tmBuf);
  static const char* MONTHS[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  int hr12 = tmBuf.tm_hour % 12;
  if (hr12 == 0) hr12 = 12;
  const char* ap = (tmBuf.tm_hour >= 12) ? "PM" : "AM";
  char buf[20];
  // Exact 16-char compact format: "26 Dec| 08:15 AM"
  snprintf(buf, sizeof(buf), "%02d %s| %02d:%02d %s",
           tmBuf.tm_mday, MONTHS[tmBuf.tm_mon % 12], hr12, tmBuf.tm_min, ap);
  return String(buf);
}

bool isCheckoutTimeWindow(uint32_t ep) {
  if (ep < 1700000000UL) return false;
  struct tm tmBuf;
  getPktTm(ep, tmBuf);
  return tmBuf.tm_hour >= 10; // >= 10:00 AM PKT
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
    for (int i = 0; i < rfidRosterCount; i++) { rfidRoster[i].stateToday = 0; rfidRoster[i].hasShortLeave = 0; }
    for (int i = 0; i < fpRosterCount; i++)   { fpRoster[i].stateToday = 0;   fpRoster[i].hasShortLeave = 0; }
    rolled = true;
  }
  portEXIT_CRITICAL(&rosterMux);

  if (rolled) {
    Serial.println("[Clock] Midnight rollover -> reset daily states for " + todayStr);
    syncRosterRequested = true;
  }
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
      if (i < pendingTapCount) { item = pendingTaps[i]; valid = true; }
      portEXIT_CRITICAL(&queueMux);
      if (!valid) break;

      f.print(item.kind == TAP_FP ? "FP," : "RFID,");
      if (item.kind == TAP_FP) f.print(item.slotId); else f.print(item.uid);
      f.print(','); f.print(item.date);
      f.print(','); f.print(item.epoch);
      f.print(','); f.println(item.wasKnownInRam ? '1' : '0');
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
    if (line.startsWith("FP,")) { kind = TAP_FP; rest = line.substring(3); }
    else if (line.startsWith("RFID,")) { kind = TAP_RFID; rest = line.substring(5); }

    int c1 = rest.indexOf(','), c2 = rest.indexOf(',', c1 + 1), c3 = rest.indexOf(',', c2 + 1);
    if (c1 == -1 || c2 == -1) continue;

    String idPart = rest.substring(0, c1);
    String d      = rest.substring(c1 + 1, c2);
    String epStr  = (c3 == -1) ? rest.substring(c2 + 1) : rest.substring(c2 + 1, c3);
    bool known    = (c3 == -1) ? true : (rest.substring(c3 + 1).toInt() == 1);
    idPart.trim(); d.trim();
    if (idPart.length() == 0 || d.length() != 10) continue;

    portENTER_CRITICAL(&queueMux);
    if (pendingTapCount < MAX_PENDING_TAPS) {
      PendingTap& t = pendingTaps[pendingTapCount];
      t.kind = kind;
      if (kind == TAP_FP) { t.slotId = (uint16_t)idPart.toInt(); t.uid[0] = '\0'; }
      else { idPart.toUpperCase(); safeCopyStr(t.uid, sizeof(t.uid), idPart); t.slotId = 0; }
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
    if (pendingTaps[i].kind == kind && strcmp(pendingTaps[i].date, dateStr.c_str()) == 0 && pendingTaps[i].epoch == epoch) {
      if ((kind == TAP_RFID && strcmp(pendingTaps[i].uid, uid.c_str()) == 0) ||
          (kind == TAP_FP && pendingTaps[i].slotId == slotId)) {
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

// ============================================================================
// 8. RAM ROSTER LOOKUP & STATE TRANSITIONS (CHECK-IN / SHORT-LEAVE CHECK-OUT)
// ============================================================================
// Return codes:
//   -1 = Weekend Off
//    0 = Unknown / Unregistered
//    1 = Checked IN
//    2 = Checked OUT (after 10:00 AM with Short Leave)
//    3 = Already Marked (< 10:00 AM or already Checked OUT)
//    4 = Checkout Denied (>= 10:00 AM without Short Leave)
int evaluateTapTransition(uint8_t& stateToday, uint8_t& hasShortLeave, bool isAfter10AM) {
  if (stateToday == 0) {
    stateToday = 1;
    return 1; // Check IN
  }
  if (stateToday >= 2) {
    return 3; // Already Checked OUT today
  }
  if (!isAfter10AM) {
    return 3; // Re-tapped before 10:00 AM -> Already Marked!!
  }
  if (hasShortLeave) {
    stateToday = 2;
    hasShortLeave = 0;
    return 2; // Check OUT approved!
  }
  return 4; // No Short Leave approved!
}

int processLocalRfidDecision(const String& uid, bool isAfter10AM, String& outName) {
  int res = 0;
  portENTER_CRITICAL(&rosterMux);
  if (isWeekendOff) {
    res = -1;
  } else {
    for (int i = 0; i < rfidRosterCount; i++) {
      if (uid.equalsIgnoreCase(rfidRoster[i].uid)) {
        outName = String(rfidRoster[i].name);
        res = evaluateTapTransition(rfidRoster[i].stateToday, rfidRoster[i].hasShortLeave, isAfter10AM);
        break;
      }
    }
  }
  portEXIT_CRITICAL(&rosterMux);
  return res;
}

int processLocalFpDecision(uint16_t slotId, bool isAfter10AM, String& outName) {
  int res = 0;
  portENTER_CRITICAL(&rosterMux);
  if (isWeekendOff) {
    res = -1;
  } else {
    for (int i = 0; i < fpRosterCount; i++) {
      if (fpRoster[i].slotId == slotId) {
        outName = String(fpRoster[i].name);
        res = evaluateTapTransition(fpRoster[i].stateToday, fpRoster[i].hasShortLeave, isAfter10AM);
        break;
      }
    }
  }
  portEXIT_CRITICAL(&rosterMux);
  return res;
}

void upsertRfidRam(const String& rawUid, const String& rawName, uint8_t stateCode, uint8_t shortLeave) {
  String uid = rawUid; uid.trim(); uid.toUpperCase();
  if (uid.length() == 0) return;
  String nm = rawName; nm.trim();
  if (nm.length() == 0) nm = "Student";
  if (nm.length() >= MAX_NAME_LEN) nm = nm.substring(0, MAX_NAME_LEN - 1);

  portENTER_CRITICAL(&rosterMux);
  int idx = -1;
  for (int i = 0; i < rfidRosterCount; i++) if (uid.equalsIgnoreCase(rfidRoster[i].uid)) { idx = i; break; }
  if (idx != -1) {
    safeCopyStr(rfidRoster[idx].name, sizeof(rfidRoster[idx].name), nm);
    rfidRoster[idx].stateToday = stateCode;
    rfidRoster[idx].hasShortLeave = shortLeave;
  } else if (rfidRosterCount < MAX_CARDS) {
    safeCopyStr(rfidRoster[rfidRosterCount].uid, sizeof(rfidRoster[rfidRosterCount].uid), uid);
    safeCopyStr(rfidRoster[rfidRosterCount].name, sizeof(rfidRoster[rfidRosterCount].name), nm);
    rfidRoster[rfidRosterCount].stateToday = stateCode;
    rfidRoster[rfidRosterCount].hasShortLeave = shortLeave;
    rfidRosterCount++;
  }
  portEXIT_CRITICAL(&rosterMux);
}

void upsertFpRam(uint16_t slotId, const String& rawName, uint8_t stateCode, uint8_t shortLeave) {
  if (slotId == 0 || slotId > MAX_FP_ROSTER) return;
  String nm = rawName; nm.trim();
  if (nm.length() == 0) nm = "Staff";
  if (nm.length() >= MAX_NAME_LEN) nm = nm.substring(0, MAX_NAME_LEN - 1);

  portENTER_CRITICAL(&rosterMux);
  int idx = -1;
  for (int i = 0; i < fpRosterCount; i++) if (fpRoster[i].slotId == slotId) { idx = i; break; }
  if (idx != -1) {
    safeCopyStr(fpRoster[idx].name, sizeof(fpRoster[idx].name), nm);
    fpRoster[idx].stateToday = stateCode;
    fpRoster[idx].hasShortLeave = shortLeave;
  } else if (fpRosterCount < MAX_FP_ROSTER) {
    fpRoster[fpRosterCount].slotId = slotId;
    safeCopyStr(fpRoster[fpRosterCount].name, sizeof(fpRoster[fpRosterCount].name), nm);
    fpRoster[fpRosterCount].stateToday = stateCode;
    fpRoster[fpRosterCount].hasShortLeave = shortLeave;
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

bool parseRosterLineFields(const String& line, String& outId, uint8_t& outState, uint8_t& outShort, String& outName) {
  // Supports both new: TAG:ID:STATE:SHORT_LEAVE:NAME and legacy: TAG:ID:MARKED:NAME
  int c1 = line.indexOf(':');
  int c2 = line.indexOf(':', c1 + 1);
  int c3 = line.indexOf(':', c2 + 1);
  if (c1 == -1 || c2 == -1 || c3 == -1) return false;

  outId = line.substring(c1 + 1, c2); outId.trim();
  String f2 = line.substring(c2 + 1, c3);
  int c4 = line.indexOf(':', c3 + 1);
  if (c4 != -1 && (line.substring(c3 + 1, c4) == "0" || line.substring(c3 + 1, c4) == "1")) {
    outState = (uint8_t)f2.toInt();
    outShort = (uint8_t)line.substring(c3 + 1, c4).toInt();
    outName  = line.substring(c4 + 1);
  } else {
    outState = (uint8_t)(f2.toInt() > 0 ? 1 : 0);
    outShort = 0;
    outName  = line.substring(c3 + 1);
  }
  outName.trim();
  if (outName.length() >= MAX_NAME_LEN) outName = outName.substring(0, MAX_NAME_LEN - 1);
  return outId.length() > 0;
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
      String uid, nm; uint8_t st = 0, sh = 0;
      if (parseRosterLineFields(line, uid, st, sh, nm)) {
        uid.toUpperCase();
        if (nm.length() == 0) nm = "Student";
        safeCopyStr(staging[stagingCount].uid, sizeof(staging[stagingCount].uid), uid);
        safeCopyStr(staging[stagingCount].name, sizeof(staging[stagingCount].name), nm);
        staging[stagingCount].stateToday    = fromCloud ? st : 0;
        staging[stagingCount].hasShortLeave = fromCloud ? sh : 0;
        stagingCount++;
      }
    }
  }

  if (parsedDate.length() != 10) { free(staging); return false; }
  if (fromCloud && parsedEpoch > 1700000000UL) updateServerClock(parsedEpoch);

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

  FpEntry* staging = (FpEntry*)malloc(MAX_FP_ROSTER * sizeof(FpEntry));
  if (!staging) return false;
  int stagingCount = 0;

  int startIdx = 0;
  while (startIdx < (int)payload.length()) {
    int nlIdx = payload.indexOf('\n', startIdx);
    String line = (nlIdx == -1) ? payload.substring(startIdx) : payload.substring(startIdx, nlIdx);
    startIdx = (nlIdx == -1) ? payload.length() : (nlIdx + 1);
    line.trim();
    if (!line.startsWith("FP:") || stagingCount >= MAX_FP_ROSTER) continue;

    String idStr, nm; uint8_t st = 0, sh = 0;
    if (parseRosterLineFields(line, idStr, st, sh, nm)) {
      uint16_t slot = (uint16_t)idStr.toInt();
      if (slot >= 1 && slot <= MAX_FP_ROSTER) {
        if (nm.length() == 0) nm = "Staff";
        staging[stagingCount].slotId = slot;
        safeCopyStr(staging[stagingCount].name, sizeof(staging[stagingCount].name), nm);
        staging[stagingCount].stateToday    = fromCloud ? st : 0;
        staging[stagingCount].hasShortLeave = fromCloud ? sh : 0;
        stagingCount++;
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
  if (!isNetworkUp() || shutdownCountdownActive) return "";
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
  String ipStr = WiFi.localIP().toString();
  String ssidEsc = jsonEscape(WiFi.SSID());
  int cachedTotal = rfidRosterCount + fpRosterCount;

  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\""
    ",\"p_ip\":\"" + ipStr + "\""
    ",\"p_ssid\":\"" + ssidEsc + "\""
    ",\"p_rssi\":" + String(WiFi.RSSI()) +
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
  if (!cloudDateVerified || srvDate != currentRosterDate || srvHash != lastRosterHash) needSync = true;
  portEXIT_CRITICAL(&rosterMux);

  cloudOnline = true;
  if (needSync) syncRosterRequested = true;
  return true;
}

void pollFingerprintEnrollCommand() {
  if (!isNetworkUp() || isSetupPortalActive || shutdownCountdownActive) return;
  String res = callSupabaseRpc("esp32_fp_poll_command", "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}", 3500);
  if (res.length() == 0) return;

  if (res == "NONE") {
    portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
    return;
  }
  if (res.startsWith("ENROLL:")) {
    int c1 = res.indexOf(':'), c2 = res.indexOf(':', c1 + 1), c3 = res.indexOf(':', c2 + 1), c4 = res.indexOf(':', c3 + 1);
    if (c2 == -1 || c3 == -1 || c4 == -1) return;
    uint16_t slot = (uint16_t)res.substring(c1 + 1, c2).toInt();
    String lbl = res.substring(c2 + 1, c3), nm = res.substring(c3 + 1, c4), sid = res.substring(c4 + 1);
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
  return res.startsWith("OK:") || res.startsWith("OUT:") || res.startsWith("DUP:") ||
         res.startsWith("NO_LEAVE:") || res.startsWith("OFF:") || res.startsWith("NEW:") || res == "ERR:INVALID";
}

void cloudSyncTask(void* parameter) {
  unsigned long lastHeartbeatMs = 0, lastFpPollMs = 0, lastRetryMs = 0;

  for (;;) {
    lastCore0BeatMs = millis();
    if (pendingDirty) savePendingTapsToSpiffs();
    checkMidnightRollover();

    if (!shutdownCountdownActive && !isSetupPortalActive && !isConnectingWifi && !pendingWifiConnect && isNetworkUp()) {
      PendingTap tap;
      while (peekOldestPendingTap(tap)) {
        lastCore0BeatMs = millis();
        if (millis() - lastRetryMs < 2500 && !cloudOnline) break;

        String res = "";
        if (tap.kind == TAP_RFID) {
          String body = "{\"p_uid\":\"" + String(tap.uid) + "\",\"p_date\":\"" + String(tap.date) +
            "\",\"p_check_in_epoch\":" + String(tap.epoch) + ",\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
          res = callSupabaseRpc("esp32_mark_rfid_tap", body, 4500);
        } else {
          String body = "{\"p_slot_id\":" + String(tap.slotId) + ",\"p_date\":\"" + String(tap.date) +
            "\",\"p_check_in_epoch\":" + String(tap.epoch) + ",\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
          res = callSupabaseRpc("esp32_mark_fp_tap", body, 4500);
        }

        if (!isValidTapRpcResponse(res)) { lastRetryMs = millis(); cloudOnline = false; break; }
        Serial.println("[Cloud Tap Sync] -> " + res);
        popOldestPendingTap();
        savePendingTapsToSpiffs();
        cloudOnline = true;
        if (!tap.wasKnownInRam && (res.startsWith("OK:") || res.startsWith("OUT:") || res.startsWith("DUP:"))) {
          syncRosterRequested = true;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
      }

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
    if (c == '&') out += "&amp;"; else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;"; else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

void cacheNearbyNetworks() {
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, false);
  String btns = "";
  for (int i = 0, added = 0; i < n && added < 12; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    String safe = htmlEscape(s);
    btns += "<button type='button' class='net' data-ssid=\"" + safe + "\" onclick='pickNet(this)'><span>" + safe + "</span><small>" + String(WiFi.RSSI(i)) + " dBm</small></button>";
    added++;
  }
  WiFi.scanDelete();
  cachedNetworksHtml = btns.length() ? btns : "<p style='color:#94a3b8;font-size:13px'>No 2.4GHz networks found.</p>";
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
void handleSetupRescan() { WiFi.enableSTA(true); delay(100); cacheNearbyNetworks(); WiFi.enableSTA(false); handleCaptiveRedirect(); }
void handleSetupSave() {
  wifiSsid = setupServer.arg("ssid"); wifiSsid.trim();
  wifiPass = setupServer.arg("pass"); wifiPass.trim();
  if (wifiSsid.length() == 0) { lastSetupError = "SSID required"; handleSetupRoot(); return; }
  setupServer.send(200, "text/html", "<html><body style='background:#0f172a;color:#fff;font-family:sans-serif;text-align:center;padding:30px'><h2>Connecting...</h2></body></html>");
  pendingWifiConnect = true; pendingWifiConnectAtMs = millis();
}

void startSetupHotspot() {
  if (isSetupPortalActive || shutdownCountdownActive) return;
  WiFi.setAutoReconnect(false); WiFi.disconnect(false, false); delay(120);
  WiFi.mode(WIFI_STA); delay(100); cacheNearbyNetworks();
  WiFi.disconnect(true, true); delay(100); WiFi.mode(WIFI_AP); delay(150);
  WiFi.softAP(AP_HOTSPOT_SSID, AP_HOTSPOT_PASS, 1, 0, 4);
  delay(150);
  WiFi.softAPConfig(IPAddress(192,168,4,1), IPAddress(192,168,4,1), IPAddress(255,255,255,0));
  dnsServer.start(53, "*", WiFi.softAPIP());
  if (!setupRoutesRegistered) {
    setupRoutesRegistered = true;
    setupServer.on("/", HTTP_GET, handleSetupRoot);
    setupServer.on("/rescan", HTTP_GET, handleSetupRescan);
    setupServer.on("/save", HTTP_POST, handleSetupSave);
    setupServer.onNotFound(handleCaptiveRedirect);
  }
  setupServer.begin();
  isSetupPortalActive = true; cloudOnline = false;
  setRgbLed(200, 120, 0);
  setLcdText("Setup Wi-Fi AP:", "192.168.4.1");
}

void stopSetupHotspot() {
  if (!isSetupPortalActive) return;
  isSetupPortalActive = false;
  dnsServer.stop(); setupServer.stop(); WiFi.softAPdisconnect(true);
}

bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs) {
  if (shutdownCountdownActive) return false;
  stopSetupHotspot();
  isConnectingWifi = true;
  setLcdText("Connecting WiFi", wifiSsid);
  setRgbLed(0, 80, 200);

  WiFi.persistent(false); WiFi.mode(WIFI_STA); WiFi.setHostname("apsacs-attendance-v2"); WiFi.setSleep(false);
#if VIRTUAL_SIM_MODE
  WiFi.begin("Wokwi-GUEST", "", 6);
#else
  wifiPass.length() > 0 ? WiFi.begin(wifiSsid.c_str(), wifiPass.c_str()) : WiFi.begin(wifiSsid.c_str());
#endif
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) delay(150);
  isConnectingWifi = false;

  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setAutoReconnect(true); hasEverConnectedWifi = true; wifiStableSinceMs = millis();
    if (saveToPrefs) { prefs.putString("wifi_ssid", wifiSsid); prefs.putString("wifi_pass", wifiPass); }
    lastSetupError = ""; wifiDisconnectedSinceMs = 0;
    if (fetchAllRosters()) syncRosterRequested = false;
    return true;
  }
  WiFi.setAutoReconnect(false);
  if (saveToPrefs) lastSetupError = "Failed connecting to " + wifiSsid;
  startSetupHotspot();
  return false;
}

// ============================================================================
// 11. UNIFIED RFID & FINGERPRINT ATTENDANCE HANDLERS
// ============================================================================
void showAttendanceOutcome(int decision, const String& userName, uint32_t tapEpoch) {
  String tStr = formatTime12h(tapEpoch);
  if (decision == -1) {
    showFeedback("Weekend Off", "School Closed", false, true, 2);
  } else if (decision == 1) {
    showFeedback("Hi, " + userName, "IN: " + tStr + " [OK]", true, false, 1);
  } else if (decision == 2) {
    showFeedback("Bye, " + userName, "OUT: " + tStr, true, false, 1);
  } else if (decision == 3) {
    showFeedback(userName, "Already Marked!!", false, false, 2);
  } else if (decision == 4) {
    showFeedback(userName, "No Short Leave!", false, true, 3);
  } else {
    showFeedback("Unknown User!", "Contact Admin", false, true, 3);
  }
}

void handleRfidTap(String uid) {
  uid.trim(); uid.toUpperCase();
  if (uid.length() == 0 || shutdownCountdownActive) return;

  unsigned long now = millis();
  String key = "R:" + uid;
  if (key == lastTapKey && (now - lastTapMs) < TAP_COOLDOWN_MS) return;
  lastTapKey = key; lastTapMs = now;

  if (!cloudDateVerified) { showFeedback("No Internet!", "Wait for Sync", false, true, 3); return; }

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
  int decision = processLocalRfidDecision(uid, isCheckoutTimeWindow(tapEpoch), studentName);
  showAttendanceOutcome(decision, studentName, tapEpoch);
  if (decision == 1 || decision == 2) {
    enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, true);
  } else if ((decision == 3 || decision == 0) && cloudOnline) {
    enqueuePendingTap(TAP_RFID, uid, 0, tapDate, tapEpoch, decision != 0);
  }
}

void handleFingerprintScan(uint16_t slotId) {
  if (slotId == 0 || slotId > MAX_FP_ROSTER || shutdownCountdownActive) return;

  unsigned long now = millis();
  String key = "F:" + String(slotId);
  if (key == lastTapKey && (now - lastTapMs) < TAP_COOLDOWN_MS) return;
  lastTapKey = key; lastTapMs = now;

  if (!cloudDateVerified) { showFeedback("No Internet!", "Wait for Sync", false, true, 3); return; }

  checkMidnightRollover();
  String tapDate = currentRosterDate; bool wk = isWeekendOff;
  getTodayPktDate(tapDate, wk);
  uint32_t tapEpoch = getCurrentEpoch();

  String staffName = "";
  int decision = processLocalFpDecision(slotId, isCheckoutTimeWindow(tapEpoch), staffName);
  showAttendanceOutcome(decision, staffName, tapEpoch);
  if (decision == 1 || decision == 2) {
    enqueuePendingTap(TAP_FP, "", slotId, tapDate, tapEpoch, true);
  } else if ((decision == 3 || decision == 0) && cloudOnline) {
    enqueuePendingTap(TAP_FP, "", slotId, tapDate, tapEpoch, decision != 0);
  }
}

void runActiveEnrollment() {
  EnrollCommand cmd;
  portENTER_CRITICAL(&enrollMux); cmd = activeEnroll; portEXIT_CRITICAL(&enrollMux);
  if (!cmd.active) return;

  enrollInProgress = true;
  setLcdText("Enroll #" + String(cmd.slotId), String(cmd.staffName));
  setRgbLed(0, 180, 220);
  setFingerRing(FINGERPRINT_LED_BREATHING, 40, FINGERPRINT_LED_BLUE, 0);

  unsigned long deadline = millis() + 45000UL;
  bool step1Done = false;
  reportEnrollStep("step_1", "Place finger on sensor for Slot #" + String(cmd.slotId));
  while (millis() < deadline) {
    bool cancelled = false;
    portENTER_CRITICAL(&enrollMux); cancelled = !activeEnroll.active; portEXIT_CRITICAL(&enrollMux);
    if (cancelled) { enrollInProgress = false; return; }
#if VIRTUAL_SIM_MODE
    if (simTouchTrigger) { simTouchTrigger = false; step1Done = true; break; }
#endif
    if (fingerReady && finger.getImage() == FINGERPRINT_OK && finger.image2Tz(1) == FINGERPRINT_OK) { step1Done = true; break; }
    delay(80);
  }

  if (!step1Done) {
    reportEnrollStep("failed", "Timed out waiting for first finger touch");
    showFeedback("Enroll Timeout", "Try Again", false, true, 3);
    portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
    enrollInProgress = false; return;
  }

  playTonePattern(4);
  setLcdText("Lift Finger...", String(cmd.staffName));
  setFingerRing(FINGERPRINT_LED_ON, 0, FINGERPRINT_LED_PURPLE, 0);
  reportEnrollStep("lift", "First scan OK! Lift finger then place again.");
  unsigned long liftStart = millis();
  while (millis() - liftStart < 10000UL) {
#if VIRTUAL_SIM_MODE
    if (simLiftTrigger) { simLiftTrigger = false; break; }
#endif
    if (fingerReady && finger.getImage() == FINGERPRINT_NOFINGER) break;
    delay(120);
  }
  delay(250);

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
      if (finger.image2Tz(2) == FINGERPRINT_OK && finger.createModel() == FINGERPRINT_OK && finger.storeModel(cmd.slotId) == FINGERPRINT_OK) {
        step2Done = true; break;
      } else {
        reportEnrollStep("failed", "Prints did not match. Please try again.");
        showFeedback("No Match!", "Enroll Failed", false, true, 3);
        portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
        enrollInProgress = false; return;
      }
    }
    delay(80);
  }

  if (step2Done) {
    reportEnrollStep("completed", "Fingerprint enrolled in Slot #" + String(cmd.slotId), "R503PRO-SLOT-" + String(cmd.slotId));
    upsertFpRam(cmd.slotId, String(cmd.staffName), 0, 0);
    showFeedback("FP Enrolled!", String(cmd.staffName), true, false, 1, 2500);
  } else {
    reportEnrollStep("failed", "Timed out on second scan");
    showFeedback("Enroll Timeout", "Try Again", false, true, 3);
  }
  portENTER_CRITICAL(&enrollMux); activeEnroll.active = false; portEXIT_CRITICAL(&enrollMux);
  enrollInProgress = false;
}

void showIdleLcd() {
  if (shutdownCountdownActive) return;
  if (isSetupPortalActive) {
    setLcdText("Setup Wi-Fi AP:", "192.168.4.1");
    setPanelLeds(false, false); setRgbLed(200, 120, 0); return;
  }
  if (!currentUsbCharging && currentBatteryPct <= BAT_LOW_WARN_PCT) {
    setLcdText("Battery is Dead", "Percentage: " + String(currentBatteryPct) + "%");
    setPanelLeds(cloudOnline, true);
    setRgbLed(200, 60, 0);
    return;
  }
  if (pairingModeActive) {
    setLcdText("PAIRING MODE ON", "Tap New Card...");
    setPanelLeds(true, false); setRgbLed(0, 180, 220); return;
  }
  if (!cloudDateVerified) {
    setLcdText("Connecting WiFi", formatIdleDateTimeLine());
    setPanelLeds(false, true); setRgbLed(0, 80, 200); return;
  }
  if (isWeekendOff) {
    setLcdText("Weekend Off", formatIdleDateTimeLine());
    setPanelLeds(false, false); setRgbLed(160, 100, 0); return;
  }
  setLcdText("Scan Card or Finger", formatIdleDateTimeLine());
  setPanelLeds(cloudOnline, !cloudOnline);
  setRgbLed(cloudOnline ? 0 : 120, cloudOnline ? 70 : 70, cloudOnline ? 180 : 0);
}

// ============================================================================
// 12. SERIAL VIRTUAL COMMAND BRIDGE (-DVIRTUAL_SIM_MODE=1)
// ============================================================================
void processSerialCommands() {
  static String serBuf = "";
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      serBuf.trim();
      if (serBuf.length() > 0) {
        if (serBuf.startsWith("TAP:")) handleRfidTap(serBuf.substring(4));
        else if (serBuf.startsWith("FP:")) handleFingerprintScan((uint16_t)serBuf.substring(3).toInt());
#if VIRTUAL_SIM_MODE
        else if (serBuf == "FP_TOUCH") simTouchTrigger = true;
        else if (serBuf == "FP_LIFT")  simLiftTrigger = true;
        else if (serBuf.startsWith("BAT:")) {
          simBatteryVolts = serBuf.substring(4).toFloat();
          handleBatteryStateAndEvents();
        } else if (serBuf.startsWith("CHG:")) {
          simUsbCharging = (serBuf.substring(4).toInt() == 1);
          handleBatteryStateAndEvents();
        } else if (serBuf.startsWith("OFFLINE:")) simOfflineFlag = (serBuf.substring(8).toInt() == 1);
#endif
        else if (serBuf == "WIFI_PORTAL") forceHotspotRequest = true;
      }
      serBuf = "";
    } else if (serBuf.length() < 96) {
      serBuf += c;
    }
  }
}

// ============================================================================
// 13. HARDWARE INIT & LOOP
// ============================================================================
bool probeI2c(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n=== APSACS Smart Attendance Terminal v2.1 ===");

  pinMode(PIN_EXT_RED, OUTPUT);
  pinMode(PIN_EXT_GREEN, OUTPUT);
  setPanelLeds(false, false);
  pinMode(PIN_BUZZ_PWM, OUTPUT);
  digitalWrite(PIN_BUZZ_PWM, LOW);
  pinMode(PIN_BTN_SETUP, INPUT_PULLUP);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  pinMode(PIN_CHG_PG, INPUT);

  pinMode(PIN_RFID_CS, OUTPUT); digitalWrite(PIN_RFID_CS, HIGH);
  pinMode(PIN_ETH_CS, OUTPUT);  digitalWrite(PIN_ETH_CS, HIGH);
  pinMode(PIN_RFID_RST, OUTPUT); digitalWrite(PIN_RFID_RST, HIGH);

  spiMutex    = xSemaphoreCreateMutex();
  spiffsMutex = xSemaphoreCreateMutex();
  lcdMutex    = xSemaphoreCreateMutex();

  statusPixel.begin();
  statusPixel.setBrightness(90);
  setRgbLed(0, 40, 150);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  uint8_t lcdAddr = probeI2c(0x27) ? 0x27 : (probeI2c(0x3F) ? 0x3F : 0);
  if (lcdAddr != 0) {
    lcd = new LiquidCrystal_I2C(lcdAddr, 16, 2);
    lcd->init(); lcd->backlight(); lcdReady = true;
  }
  if (probeI2c(0x68) && rtc.begin()) rtcReady = true;
  setLcdText("APSACS v2.1", "Booting...");

  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI);
  nfc.begin();
  if (nfc.getFirmwareVersion()) { nfcReady = true; nfc.SAMConfig(); }

  Ethernet.init(PIN_ETH_CS);
  if (Ethernet.hardwareStatus() == EthernetW5500) ethReady = true;

  Serial2.begin(FP_BAUD, SERIAL_8N1, PIN_FP_RX, PIN_FP_TX);
  finger.begin(FP_BAUD);
  if (finger.verifyPassword()) {
    fingerReady = true;
    setFingerRing(FINGERPRINT_LED_BREATHING, 80, FINGERPRINT_LED_BLUE, 0);
  }

  spiffsReady = SPIFFS.begin(true);
  prefs.begin("rfid_cache", false);
  wifiSsid = prefs.getString("wifi_ssid", DEFAULT_WIFI_SSID);
  wifiPass = prefs.getString("wifi_pass", DEFAULT_WIFI_PASS);
  loadPendingTapsFromSpiffs();

  String cachedRfid = loadFileFromSpiffs(ROSTER_FILE_PATH);
  if (cachedRfid.length() > 0) parseAndApplyRfidRoster(cachedRfid, false);
  String cachedFp = loadFileFromSpiffs(FP_ROSTER_FILE_PATH);
  if (cachedFp.length() > 0) parseAndApplyFpRoster(cachedFp, false);

  sampleBatteryTelemetry();
  prevUsbChargingInit = true;
  prevUsbChargingVal = currentUsbCharging;

  WiFi.persistent(false);
  connectToSavedWiFi(BOOT_WIFI_TIMEOUT_MS, false);

  lastCore0BeatMs = millis();
  xTaskCreatePinnedToCore(cloudSyncTask, "SupabaseSyncTask", 12288, NULL, 1, NULL, 0);
  showIdleLcd();
}

void loop() {
  processSerialCommands();
  handleBatteryStateAndEvents();
  updateLcdMarquee();

  if (shutdownCountdownActive) { delay(50); return; }

  if (feedbackActive && millis() >= feedbackUntilMs) {
    feedbackActive = false;
    showIdleLcd();
    setFingerRing(FINGERPRINT_LED_BREATHING, 80, FINGERPRINT_LED_BLUE, 0);
  } else if (!feedbackActive && millis() - lastIdleLcdRefreshMs >= 1000) {
    lastIdleLcdRefreshMs = millis();
    showIdleLcd();
  }

  if (!isSetupPortalActive) {
    if (digitalRead(PIN_BTN_SETUP) == LOW || digitalRead(PIN_BOOT_BTN) == LOW) {
      if (forceBtnPressStartMs == 0) forceBtnPressStartMs = millis();
      else if (millis() - forceBtnPressStartMs >= 3000) { forceBtnPressStartMs = 0; forceHotspotRequest = true; }
    } else forceBtnPressStartMs = 0;
  }
  if (forceHotspotRequest) { forceHotspotRequest = false; startSetupHotspot(); }

  if (millis() - lastCore0BeatMs > CORE0_HANG_TIMEOUT_MS) {
    if (pendingDirty) savePendingTapsToSpiffs();
    ESP.restart();
  }

  if (isSetupPortalActive) {
    dnsServer.processNextRequest();
    setupServer.handleClient();
    if (pendingWifiConnect && (millis() - pendingWifiConnectAtMs >= 800)) {
      pendingWifiConnect = false;
      connectToSavedWiFi(PORTAL_WIFI_TIMEOUT_MS, true);
    }
    return;
  }

  if (millis() - lastWifiCheckMs > 5000) {
    lastWifiCheckMs = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (wifiDisconnectedSinceMs == 0) { wifiDisconnectedSinceMs = millis(); WiFi.reconnect(); }
      else if (millis() - wifiDisconnectedSinceMs >= MIDDAY_WIFI_RETRY_MS) { wifiDisconnectedSinceMs = 0; startSetupHotspot(); }
      else WiFi.reconnect();
    } else if (wifiDisconnectedSinceMs != 0) {
      wifiDisconnectedSinceMs = 0; wifiStableSinceMs = millis(); syncRosterRequested = true;
    }
  }

  bool needEnroll = false;
  portENTER_CRITICAL(&enrollMux); needEnroll = activeEnroll.active; portEXIT_CRITICAL(&enrollMux);
  if (needEnroll && !enrollInProgress) { runActiveEnrollment(); return; }

  if (nfcReady && spiMutex != NULL && xSemaphoreTake(spiMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    uint8_t uidBytes[7] = {0}; uint8_t uidLen = 0;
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

  if (fingerReady && finger.getImage() == FINGERPRINT_OK) {
    if (finger.image2Tz() == FINGERPRINT_OK && finger.fingerFastSearch() == FINGERPRINT_OK) {
      handleFingerprintScan(finger.fingerID);
    } else {
      showFeedback("Unknown User!", "Contact Admin", false, true, 3);
    }
  }

  delay(20);
}
