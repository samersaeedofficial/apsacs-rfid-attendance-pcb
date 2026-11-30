#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <SPIFFS.h>
#include <esp_system.h>
#include <time.h>

// ============================================================================
// 1. DEFAULT WI-FI, SUPABASE CLOUD & DEVICE SECURITY CONFIGURATION
//    (Wi-Fi SSID & Password are saved in Flash NVS and can be changed anytime
//     from mobile browser at http://192.168.4.1 without re-uploading code!)
// ============================================================================
const char* DEFAULT_WIFI_SSID = "Tenda_977B00";
const char* DEFAULT_WIFI_PASS = "APSISNMC123";

// Setup Hotspot Credentials (Pure AP Mode -> stays locked in Hotspot!)
const char* AP_HOTSPOT_SSID = "APSACS-Attendance-WiFi";
const char* AP_HOTSPOT_PASS = "APSISNMC11";

const char* SUPABASE_URL = "https://omdjhaqocxtnixdghxur.supabase.co";
const char* SUPABASE_ANON_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6Im9tZGpoYXFvY3h0bml4ZGdoeHVyIiwicm9sZSI6ImFub24iLCJpYXQiOjE3NTUyNzQ0OTMsImV4cCI6MjA3MDg1MDQ5M30.RYb2ytzY9bJA7VMX3O-VL9Br5jETamcE_ICQI_ZILr0";
const char* DEVICE_API_KEY = "APSACS-RFID-2026-HW9X7K";

// ============================================================================
// 2. HARDWARE PINS (UART2 & BUILT-IN BOOT BUTTON — ZERO EXTRA WIRING NEEDED!)
// ============================================================================
#define RXD2 16          // Connect to Arduino Uno Pin A3 (TX)
#define TXD2 17          // Connect to Arduino Uno Pin A2 (RX)
#define ESP_LED 2        // Built-in Wi-Fi / Low-Battery Status LED
#define FORCE_AP_BTN 0   // Built-in ESP32 BOOT button (Hold 3s anytime -> Force Hotspot!)
#define UNO_BAUD 9600

// Timing Constants
const unsigned long BOOT_WIFI_TIMEOUT_MS   = 9000;
const unsigned long PORTAL_WIFI_TIMEOUT_MS = 15000;
const unsigned long MIDDAY_WIFI_RETRY_MS   = 90000; // 90s retry for router reboots mid-day
const unsigned long HEARTBEAT_INTERVAL_MS  = 5000;  // Lightweight 5s heartbeat (~50 bytes)
const unsigned long CORE0_HANG_TIMEOUT_MS  = 60000; // Auto-restart if Core 0 TLS hangs > 60s

// ============================================================================
// 3. GLOBAL OBJECTS, STATE & SYNCHRONIZATION
// ============================================================================
Preferences prefs;
WebServer setupServer(80);
DNSServer dnsServer;
SemaphoreHandle_t serial2Mutex = NULL;
SemaphoreHandle_t spiffsMutex  = NULL;

bool spiffsReady = false;
String wifiSsid = "";
String wifiPass = "";

volatile bool isSetupPortalActive  = false;
volatile bool isConnectingWifi     = false;
volatile bool hasEverConnectedWifi = false;
volatile bool cloudDateVerified    = false; // TRUE only after Supabase confirms today's date!
volatile bool cloudOnline          = false; // TRUE when recent Supabase call succeeded
volatile bool arduinoShowingOffline = false; // TRUE when Arduino idle row shows Offline count
volatile bool batteryCriticalLock  = false; // TRUE when low battery / brownout pauses Wi-Fi
volatile bool syncRosterRequested  = true;
volatile bool forceHotspotRequest  = false;
volatile unsigned long lastCore0BeatMs = 0;

bool setupRoutesRegistered = false;
bool pendingWifiConnect = false;
unsigned long pendingWifiConnectAtMs = 0;
String cachedNetworksHtml = "";
String lastSetupError = "";
unsigned long wifiDisconnectedSinceMs = 0;
unsigned long wifiStableSinceMs = 0;
unsigned long lastWifiCheckMs = 0;
unsigned long forceBtnPressStartMs = 0;
bool brownoutCountCleared = false;

String arduinoBuffer = "";

// Persistent TLS Client & HTTP Client for Keep-Alive
WiFiClientSecure cloudClient;
HTTPClient cloudHttps;

// ============================================================================
// 4. SERVER CLOCK (SOFTWARE RTC SYNCED FROM SUPABASE — NO HARDWARE RTC NEEDED)
// ============================================================================
volatile bool hasServerTime = false;
uint32_t serverEpochBase = 0;
unsigned long serverEpochSyncMs = 0;
portMUX_TYPE timeMux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// 5. SOFTWARE-ONLY LOW-BATTERY BROWNOUT GUARD (NO EXTRA WIRING NEEDED!)
// ============================================================================
unsigned long lastBrownoutLedMs = 0;
bool brownoutLedState = false;

// ============================================================================
// 6. LOCAL RAM + SPIFFS ROSTER CACHE (0ms Instant Decision, Supports 600+ Cards)
// ============================================================================
#define MAX_CARDS 600
#define ROSTER_FILE_PATH  "/roster.txt"
#define PENDING_FILE_PATH "/pending_taps.txt"

struct CardEntry {
  char uid[17];
  char name[17];
  uint8_t markedToday;
};

CardEntry roster[MAX_CARDS];
int rosterCount = 0;
String currentRosterDate = "";
String lastRosterHash = "";
volatile bool isWeekendOff = false;
volatile bool pairingModeActive = false;

portMUX_TYPE rosterMux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// 7. PERSISTENT FLASH-BACKED PENDING TAPS QUEUE (UP TO 250 TAPS, SURVIVES POWER CUTS!)
// ============================================================================
#define MAX_PENDING_TAPS 250

struct PendingTap {
  char uid[17];
  char date[11]; // YYYY-MM-DD (Asia/Karachi)
  uint32_t epoch;
  uint8_t wasKnownInRam;
};

PendingTap pendingTaps[MAX_PENDING_TAPS];
volatile int pendingTapCount = 0;
volatile bool pendingDirty = false;
portMUX_TYPE queueMux = portMUX_INITIALIZER_UNLOCKED;

// Forward Declarations
void startSetupHotspot();
void stopSetupHotspot();
bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs = false);
bool fetchAndApplyFullRoster(bool notifyArduinoStatus);
void savePendingTapsToSpiffs();
void pushCurrentStatusToArduino();

// ============================================================================
// 8. UTILITY, TIME & THREAD-SAFE UART2 HELPERS
// ============================================================================
void safeCopyStr(char* dest, size_t maxLen, const String& src) {
  size_t n = src.length();
  if (n >= maxLen) n = maxLen - 1;
  memcpy(dest, src.c_str(), n);
  dest[n] = '\0';
}

// Thread-safe reply to Arduino Uno (Mutex prevents Core 0 & Core 1 UART corruption!)
void sendReplyToArduino(const String& reply) {
  if (serial2Mutex != NULL) {
    xSemaphoreTake(serial2Mutex, pdMS_TO_TICKS(250));
  }
  delay(10); // Half-duplex turnaround delay for Arduino SoftwareSerial
  Serial2.println();
  Serial2.println(reply);
  Serial2.flush();
  Serial.println("ESP32 -> Arduino: " + reply);
  if (serial2Mutex != NULL) {
    xSemaphoreGive(serial2Mutex);
  }
}

void updateServerClock(uint32_t epochSec) {
  if (epochSec < 1700000000UL) return;
  portENTER_CRITICAL(&timeMux);
  serverEpochBase = epochSec;
  serverEpochSyncMs = millis();
  hasServerTime = true;
  portEXIT_CRITICAL(&timeMux);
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
  if (!valid) return 0;
  return base + (uint32_t)((millis() - syncMs) / 1000UL);
}

// Compute current Asia/Karachi (UTC+5) YYYY-MM-DD date + weekend flag from software clock
bool getTodayPktDate(String& outDate, bool& outIsWeekend) {
  uint32_t ep = getCurrentEpoch();
  if (ep < 1700000000UL) return false;
  time_t pktTime = (time_t)(ep + 18000UL); // UTC + 5 hours
  struct tm tmBuf;
  gmtime_r(&pktTime, &tmBuf);
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday);
  outDate = String(buf);
  outIsWeekend = (tmBuf.tm_wday == 0 || tmBuf.tm_wday == 6);
  return true;
}

// Automatically clear stale markedToday flags if clock crosses midnight while offline!
void checkMidnightRollover() {
  String todayStr = "";
  bool weekendNow = false;
  if (!getTodayPktDate(todayStr, weekendNow)) return;

  bool rolled = false;
  portENTER_CRITICAL(&rosterMux);
  if (currentRosterDate.length() > 0 && todayStr != currentRosterDate) {
    currentRosterDate = todayStr;
    isWeekendOff = weekendNow;
    for (int i = 0; i < rosterCount; i++) {
      roster[i].markedToday = false;
    }
    rolled = true;
  }
  portEXIT_CRITICAL(&rosterMux);

  if (rolled) {
    Serial.println("[Clock] Midnight rollover -> reset markedToday for " + todayStr);
    syncRosterRequested = true;
  }
}

// ============================================================================
// 9. SOFTWARE-ONLY ANTI-BROWNOUT LOW-BATTERY LOCK (STOPS RESTART LOOP!)
// ============================================================================
void enterCriticalBatteryLock() {
  if (batteryCriticalLock) return;
  batteryCriticalLock = true;

  // Flush any unsynced taps safely to Flash BEFORE turning off Wi-Fi!
  if (pendingDirty) {
    savePendingTapsToSpiffs();
  }

  stopSetupHotspot();
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  digitalWrite(ESP_LED, LOW);

  Serial.println("[Power] Repeated Brownout Resets detected (LOW BATTERY) -> Wi-Fi OFF to stop restart loop!");
  sendReplyToArduino("BAT:CRIT");
}

// ============================================================================
// 10. PERSISTENT SPIFFS STORAGE (ROSTER + PENDING OFFLINE TAPS)
// ============================================================================
void savePendingTapsToSpiffs() {
  if (!spiffsReady || spiffsMutex == NULL) return;

  portENTER_CRITICAL(&queueMux);
  pendingDirty = false;
  portEXIT_CRITICAL(&queueMux);

  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(PENDING_FILE_PATH, FILE_WRITE);
  if (f) {
    // Stream one item at a time (0 bytes static snapshot buffer -> keeps ESP32 DRAM lean!)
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

      f.print(item.uid);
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
  if (!f) {
    xSemaphoreGive(spiffsMutex);
    return;
  }

  int loaded = 0;
  while (f.available() && loaded < MAX_PENDING_TAPS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    int c1 = line.indexOf(',');
    int c2 = line.indexOf(',', c1 + 1);
    int c3 = line.indexOf(',', c2 + 1);
    if (c1 == -1 || c2 == -1) continue;

    String u = line.substring(0, c1);
    String d = line.substring(c1 + 1, c2);
    String epStr = (c3 == -1) ? line.substring(c2 + 1) : line.substring(c2 + 1, c3);
    bool known = (c3 == -1) ? true : (line.substring(c3 + 1).toInt() == 1);

    u.trim();
    u.toUpperCase();
    d.trim();
    if (u.length() == 0 || d.length() != 10) continue;

    portENTER_CRITICAL(&queueMux);
    if (pendingTapCount < MAX_PENDING_TAPS) {
      safeCopyStr(pendingTaps[pendingTapCount].uid, sizeof(pendingTaps[pendingTapCount].uid), u);
      safeCopyStr(pendingTaps[pendingTapCount].date, sizeof(pendingTaps[pendingTapCount].date), d);
      pendingTaps[pendingTapCount].epoch = (uint32_t)strtoul(epStr.c_str(), NULL, 10);
      pendingTaps[pendingTapCount].wasKnownInRam = known;
      pendingTapCount++;
      loaded++;
    }
    portEXIT_CRITICAL(&queueMux);
  }
  f.close();
  xSemaphoreGive(spiffsMutex);

  if (loaded > 0) {
    Serial.printf("[SPIFFS] Restored %d unsynced offline tap(s) from Flash!\n", loaded);
  }
}

void saveRosterToSpiffs(const String& payload) {
  if (!spiffsReady || spiffsMutex == NULL) return;
  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(ROSTER_FILE_PATH, FILE_WRITE);
  if (f) {
    f.print(payload);
    f.close();
  }
  xSemaphoreGive(spiffsMutex);
}

String loadRosterFromSpiffs() {
  if (!spiffsReady || spiffsMutex == NULL) return "";
  xSemaphoreTake(spiffsMutex, portMAX_DELAY);
  File f = SPIFFS.open(ROSTER_FILE_PATH, FILE_READ);
  String content = "";
  if (f) {
    content = f.readString();
    f.close();
  }
  xSemaphoreGive(spiffsMutex);
  return content;
}

// Add a tap to RAM + mark dirty for immediate Core 0 SPIFFS persistence (deduplicated per UID+Date!)
bool enqueuePendingTap(const String& uid, const String& dateStr, uint32_t epoch, bool wasKnownInRam) {
  bool added = false;
  portENTER_CRITICAL(&queueMux);
  // Prevent duplicate queueing of same student on same date
  bool exists = false;
  for (int i = 0; i < pendingTapCount; i++) {
    if (strcmp(pendingTaps[i].uid, uid.c_str()) == 0 && strcmp(pendingTaps[i].date, dateStr.c_str()) == 0) {
      exists = true;
      break;
    }
  }
  if (!exists && pendingTapCount < MAX_PENDING_TAPS) {
    safeCopyStr(pendingTaps[pendingTapCount].uid, sizeof(pendingTaps[pendingTapCount].uid), uid);
    safeCopyStr(pendingTaps[pendingTapCount].date, sizeof(pendingTaps[pendingTapCount].date), dateStr);
    pendingTaps[pendingTapCount].epoch = epoch;
    pendingTaps[pendingTapCount].wasKnownInRam = wasKnownInRam;
    pendingTapCount++;
    pendingDirty = true;
    added = true;
  }
  portEXIT_CRITICAL(&queueMux);
  return added;
}

bool peekOldestPendingTap(String& outUid, String& outDate, uint32_t& outEpoch, bool& outWasKnown) {
  bool hasItem = false;
  PendingTap item;
  portENTER_CRITICAL(&queueMux);
  if (pendingTapCount > 0) {
    item = pendingTaps[0];
    hasItem = true;
  }
  portEXIT_CRITICAL(&queueMux);
  if (hasItem) {
    outUid = String(item.uid);
    outDate = String(item.date);
    outEpoch = item.epoch;
    outWasKnown = (item.wasKnownInRam != 0);
  }
  return hasItem;
}

void popOldestPendingTap() {
  portENTER_CRITICAL(&queueMux);
  if (pendingTapCount > 0) {
    for (int i = 1; i < pendingTapCount; i++) {
      pendingTaps[i - 1] = pendingTaps[i];
    }
    pendingTapCount--;
    pendingDirty = true;
  }
  portEXIT_CRITICAL(&queueMux);
}

bool hasPendingTapForUidOnDate(const char* uid, const String& dateStr) {
  bool found = false;
  portENTER_CRITICAL(&queueMux);
  for (int i = 0; i < pendingTapCount; i++) {
    if (strcmp(pendingTaps[i].uid, uid) == 0 && strcmp(pendingTaps[i].date, dateStr.c_str()) == 0) {
      found = true;
      break;
    }
  }
  portEXIT_CRITICAL(&queueMux);
  return found;
}

// ============================================================================
// 11. LOCAL RAM ROSTER OPERATIONS
// ============================================================================
// Returns: -1 = Weekend Off, 0 = Unknown/New Card, 1 = Newly Marked Present, 2 = Already Marked (DUP)
int checkAndMarkLocalCache(const String& uid, String& outName) {
  int result = 0;
  portENTER_CRITICAL(&rosterMux);
  if (isWeekendOff) {
    result = -1;
  } else {
    for (int i = 0; i < rosterCount; i++) {
      if (uid.equalsIgnoreCase(roster[i].uid)) {
        outName = String(roster[i].name);
        if (roster[i].markedToday) {
          result = 2; // DUP
        } else {
          roster[i].markedToday = true;
          result = 1; // OK
        }
        break;
      }
    }
  }
  portEXIT_CRITICAL(&rosterMux);
  return result;
}

void upsertCardInRam(const String& rawUid, const String& rawName, bool isMarked) {
  String uid = rawUid;
  uid.trim();
  uid.toUpperCase();
  if (uid.length() == 0) return;

  String cleanName = rawName;
  cleanName.trim();
  if (cleanName.length() == 0) cleanName = "Student";
  if (cleanName.length() > 16) cleanName = cleanName.substring(0, 16);

  portENTER_CRITICAL(&rosterMux);
  int foundIdx = -1;
  for (int i = 0; i < rosterCount; i++) {
    if (uid.equalsIgnoreCase(roster[i].uid)) {
      foundIdx = i;
      break;
    }
  }
  if (foundIdx != -1) {
    safeCopyStr(roster[foundIdx].name, sizeof(roster[foundIdx].name), cleanName);
    roster[foundIdx].markedToday = isMarked;
  } else if (rosterCount < MAX_CARDS) {
    safeCopyStr(roster[rosterCount].uid, sizeof(roster[rosterCount].uid), uid);
    safeCopyStr(roster[rosterCount].name, sizeof(roster[rosterCount].name), cleanName);
    roster[rosterCount].markedToday = isMarked;
    rosterCount++;
  }
  portEXIT_CRITICAL(&rosterMux);
}

// Parse plain-text roster payload from Supabase or SPIFFS cache
// Header format: DATE:<YYYY-MM-DD>:<WEEKEND>:<PAIRING>:<UNIX_EPOCH>:<ROSTER_HASH>
bool parseAndApplyRosterText(String payload, bool fromCloud) {
  payload.trim();
  if (payload.startsWith("\"") && payload.endsWith("\"") && payload.length() >= 2) {
    payload = payload.substring(1, payload.length() - 1);
  }
  payload.replace("\\n", "\n");
  payload.replace("\\r", "");

  if (!payload.startsWith("DATE:")) return false;

  String parsedDate = "";
  bool parsedWeekend = false;
  bool parsedPairing = false;
  uint32_t parsedEpoch = 0;
  String parsedHash = "";

  // Dynamically allocate temporary staging buffer on heap (saves 22KB of static DRAM .bss!)
  CardEntry* staging = (CardEntry*)malloc(MAX_CARDS * sizeof(CardEntry));
  if (staging == NULL) {
    Serial.println("[Memory] Heap alloc failed for roster staging!");
    return false;
  }
  int stagingCount = 0;

  int startIdx = 0;
  while (startIdx < (int)payload.length()) {
    int nlIdx = payload.indexOf('\n', startIdx);
    String line = (nlIdx == -1)
      ? payload.substring(startIdx)
      : payload.substring(startIdx, nlIdx);
    startIdx = (nlIdx == -1) ? payload.length() : (nlIdx + 1);

    line.trim();
    if (line.length() == 0) continue;

    if (line.startsWith("DATE:")) {
      int c1 = line.indexOf(':');
      int c2 = line.indexOf(':', c1 + 1);
      int c3 = line.indexOf(':', c2 + 1);
      int c4 = line.indexOf(':', c3 + 1);
      int c5 = line.indexOf(':', c4 + 1);
      if (c2 != -1) {
        parsedDate = line.substring(c1 + 1, c2);
        if (c3 != -1) {
          parsedWeekend = (line.substring(c2 + 1, c3).toInt() == 1);
          if (c4 != -1) {
            parsedPairing = (line.substring(c3 + 1, c4).toInt() == 1);
            if (c5 != -1) {
              parsedEpoch = (uint32_t)strtoul(line.substring(c4 + 1, c5).c_str(), NULL, 10);
              parsedHash = line.substring(c5 + 1);
              parsedHash.trim();
            } else {
              parsedEpoch = (uint32_t)strtoul(line.substring(c4 + 1).c_str(), NULL, 10);
            }
          } else {
            parsedPairing = (line.substring(c3 + 1).toInt() == 1);
          }
        } else {
          parsedWeekend = (line.substring(c2 + 1).toInt() == 1);
        }
      }
    } else if (line.startsWith("CARD:") && stagingCount < MAX_CARDS) {
      int c1 = line.indexOf(':');
      int c2 = line.indexOf(':', c1 + 1);
      int c3 = line.indexOf(':', c2 + 1);
      if (c2 != -1 && c3 != -1) {
        String u = line.substring(c1 + 1, c2);
        u.trim();
        u.toUpperCase();
        // NEVER trust stale markedToday flags when restoring from SPIFFS on boot!
        bool marked = fromCloud ? (line.substring(c2 + 1, c3).toInt() == 1) : false;
        String nm = line.substring(c3 + 1);
        nm.trim();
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

  if (parsedDate.length() != 10) {
    free(staging);
    return false;
  }

  if (fromCloud && parsedEpoch > 1700000000UL) {
    updateServerClock(parsedEpoch);
  }

  // Reapply any unsynced local taps for today so cloud sync NEVER wipes out queued offline taps!
  if (fromCloud) {
    for (int i = 0; i < stagingCount; i++) {
      if (!staging[i].markedToday && hasPendingTapForUidOnDate(staging[i].uid, parsedDate)) {
        staging[i].markedToday = true;
      }
    }
  }

  portENTER_CRITICAL(&rosterMux);
  if (fromCloud) {
    currentRosterDate = parsedDate;
    isWeekendOff = parsedWeekend;
    pairingModeActive = parsedPairing;
    if (parsedHash.length() > 0) {
      lastRosterHash = parsedHash;
    }
  } else {
    // Offline SPIFFS preload only provides UID -> Name lookup until cloud verifies today's date
    isWeekendOff = false;
    pairingModeActive = false;
  }
  memcpy(roster, staging, stagingCount * sizeof(CardEntry));
  rosterCount = stagingCount;
  portEXIT_CRITICAL(&rosterMux);
  free(staging);

  if (fromCloud) {
    cloudDateVerified = true;
    cloudOnline = true;
    saveRosterToSpiffs(payload);
    Serial.printf("[Supabase Roster Sync] Cards: %d | Date: %s | Hash: %s\n",
      stagingCount, parsedDate.c_str(), parsedHash.c_str());
  } else {
    Serial.printf("[SPIFFS Cache Preload] Cards: %d (awaiting cloud date verification)\n", stagingCount);
  }
  return true;
}

// ============================================================================
// 12. PERSISTENT KEEP-ALIVE SUPABASE HTTPS CLIENT & CORE 0 CLOUD SYNC TASK
// ============================================================================
int executeKeepAlivePost(const String& url, const String& jsonBody, int timeoutMs) {
  cloudHttps.setReuse(true);
  cloudHttps.setTimeout(timeoutMs);

  if (!cloudHttps.begin(cloudClient, url)) {
    return -1;
  }

  cloudHttps.addHeader("apikey", SUPABASE_ANON_KEY);
  cloudHttps.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
  cloudHttps.addHeader("Content-Type", "application/json");

  return cloudHttps.POST(jsonBody);
}

String callSupabaseRpc(const char* rpcName, const String& jsonBody, int timeoutMs = 4500) {
  if (WiFi.status() != WL_CONNECTED || batteryCriticalLock) return "";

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
    Serial.printf("[Supabase HTTP] %s failed code=%d\n", rpcName, httpCode);
    cloudClient.stop();
  }

  cloudHttps.end();
  return response;
}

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

bool fetchAndApplyFullRoster(bool notifyArduinoStatus) {
  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";
  String payload = callSupabaseRpc("esp32_get_rfid_roster", body, 5000);
  if (payload.startsWith("DATE:")) {
    bool wasVerified = cloudDateVerified;
    bool wasOnline = cloudOnline;
    if (parseAndApplyRosterText(payload, true)) {
      if (notifyArduinoStatus || !wasVerified || !wasOnline || arduinoShowingOffline) {
        arduinoShowingOffline = false;
        sendReplyToArduino("WIFI:" + WiFi.localIP().toString());
      }
      return true;
    }
  }
  return false;
}

// Lightweight 5s heartbeat: reports real online status, IP, RSSI, Pending Taps & Cached Cards
// Reply format: HB:<YYYY-MM-DD>:<WEEKEND>:<PAIRING>:<UNIX_EPOCH>:<ROSTER_HASH>
bool sendCloudHeartbeat() {
  String ipStr = WiFi.localIP().toString();
  String ssidEsc = jsonEscape(WiFi.SSID());
  int rssi = WiFi.RSSI();
  int pend = pendingTapCount;
  int cards = rosterCount;

  String body = "{\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\""
    ",\"p_ip\":\"" + ipStr + "\""
    ",\"p_ssid\":\"" + ssidEsc + "\""
    ",\"p_rssi\":" + String(rssi) +
    ",\"p_battery_pct\":null"
    ",\"p_charging\":null"
    ",\"p_pending_taps\":" + String(pend) +
    ",\"p_cards_cached\":" + String(cards) + "}";

  String res = callSupabaseRpc("esp32_heartbeat", body, 4000);
  if (!res.startsWith("HB:")) {
    return false;
  }

  // Parse HB:<YYYY-MM-DD>:<WEEKEND>:<PAIRING>:<UNIX_EPOCH>:<ROSTER_HASH>
  int c1 = res.indexOf(':');
  int c2 = res.indexOf(':', c1 + 1);
  int c3 = res.indexOf(':', c2 + 1);
  int c4 = res.indexOf(':', c3 + 1);
  int c5 = res.indexOf(':', c4 + 1);
  if (c2 == -1 || c3 == -1 || c4 == -1 || c5 == -1) return false;

  String srvDate = res.substring(c1 + 1, c2);
  bool srvWeekend = (res.substring(c2 + 1, c3).toInt() == 1);
  bool srvPairing = (res.substring(c3 + 1, c4).toInt() == 1);
  uint32_t srvEpoch = (uint32_t)strtoul(res.substring(c4 + 1, c5).c_str(), NULL, 10);
  String srvHash = res.substring(c5 + 1);
  srvHash.trim();

  updateServerClock(srvEpoch);

  bool needFullRoster = false;
  portENTER_CRITICAL(&rosterMux);
  isWeekendOff = srvWeekend;
  pairingModeActive = srvPairing;
  if (!cloudDateVerified || srvDate != currentRosterDate || srvHash != lastRosterHash) {
    needFullRoster = true;
  }
  portEXIT_CRITICAL(&rosterMux);

  bool wasOnline = cloudOnline;
  cloudOnline = true;

  if (needFullRoster) {
    syncRosterRequested = true;
  } else if ((!wasOnline || arduinoShowingOffline) && cloudDateVerified && pendingTapCount == 0) {
    arduinoShowingOffline = false;
    sendReplyToArduino("WIFI:" + WiFi.localIP().toString());
  }
  return true;
}

// Strict validation: ONLY recognize genuine Supabase RPC answers (never captive-portal HTML!)
bool isValidTapRpcResponse(const String& res) {
  return res.startsWith("OK:") ||
         res.startsWith("DUP:") ||
         res.startsWith("OFF:") ||
         res.startsWith("NEW:") ||
         res == "ERR:INVALID";
}

void markCloudOfflineState() {
  if (cloudOnline || (!arduinoShowingOffline && cloudDateVerified)) {
    cloudOnline = false;
    if (cloudDateVerified) {
      arduinoShowingOffline = true;
      sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
    } else {
      arduinoShowingOffline = false;
      sendReplyToArduino("NO_NET");
    }
  }
}

// Core 0 Background Task: SPIFFS Persistence, Verified Tap Upload & Lightweight 5s Heartbeat
void cloudSyncTask(void* parameter) {
  unsigned long lastHeartbeatMs = 0;
  unsigned long lastRetryBackoffMs = 0;

  for (;;) {
    lastCore0BeatMs = millis();

    // 1. Always persist dirty pending taps to SPIFFS immediately (even while offline!)
    if (pendingDirty) {
      savePendingTapsToSpiffs();
      if (!cloudOnline && cloudDateVerified && !isSetupPortalActive && !batteryCriticalLock) {
        arduinoShowingOffline = true;
        sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
      }
    }

    // 2. Keep software clock aware of midnight rollover even while offline
    checkMidnightRollover();

    if (!batteryCriticalLock && !isSetupPortalActive && !isConnectingWifi && !pendingWifiConnect && WiFi.status() == WL_CONNECTED) {
      // 3. Upload every pending tap from Flash queue with exact original DATE + EPOCH
      String tapUid = "";
      String tapDate = "";
      uint32_t tapEpoch = 0;
      bool tapWasKnown = true;
      while (peekOldestPendingTap(tapUid, tapDate, tapEpoch, tapWasKnown)) {
        lastCore0BeatMs = millis();
        if (millis() - lastRetryBackoffMs < 2500 && !cloudOnline) {
          break;
        }

        String body = "{\"p_uid\":\"" + tapUid + "\""
          ",\"p_date\":\"" + tapDate + "\""
          ",\"p_check_in_epoch\":" + String(tapEpoch) +
          ",\"p_device_key\":\"" + String(DEVICE_API_KEY) + "\"}";

        String res = callSupabaseRpc("esp32_mark_rfid_tap", body, 4500);
        if (!isValidTapRpcResponse(res)) {
          // Network down or captive portal HTML -> KEEP tap safely in Flash & backoff!
          lastRetryBackoffMs = millis();
          markCloudOfflineState();
          break;
        }

        Serial.println("[Supabase Tap Sync] " + tapUid + " (" + tapDate + ") -> " + res);
        popOldestPendingTap();
        savePendingTapsToSpiffs();

        cloudOnline = true;

        // If newly-assigned card was not in RAM, update RAM & LCD cleanly
        if (!tapWasKnown && (res.startsWith("OK:") || res.startsWith("DUP:"))) {
          if (res == "OK:Card Scanned!") {
            sendReplyToArduino("SCAN:" + tapUid);
          } else {
            int colon = res.indexOf(':');
            String stName = res.substring(colon + 1);
            upsertCardInRam(tapUid, stName, true);
            sendReplyToArduino(res);
          }
          syncRosterRequested = true;
        } else if (arduinoShowingOffline && cloudDateVerified) {
          if (pendingTapCount == 0) {
            arduinoShowingOffline = false;
            sendReplyToArduino("WIFI:" + WiFi.localIP().toString());
          } else {
            sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
          }
        }

        vTaskDelay(pdMS_TO_TICKS(15));
      }

      // 4. Full Roster Sync ONLY on boot verification or when heartbeat hash changes!
      if (syncRosterRequested || !cloudDateVerified) {
        if (millis() - lastHeartbeatMs >= 4000 || syncRosterRequested) {
          syncRosterRequested = false;
          lastHeartbeatMs = millis();
          if (!fetchAndApplyFullRoster(false)) {
            markCloudOfflineState();
          }
        }
      } else if (millis() - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
        // 5. Lightweight 5-second Heartbeat (~50 bytes; saves ~97% bandwidth!)
        lastHeartbeatMs = millis();
        if (!sendCloudHeartbeat()) {
          markCloudOfflineState();
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

// ============================================================================
// 13. SMART WI-FI SETUP HOTSPOT & CAPTIVE PORTAL (http://192.168.4.1)
// ============================================================================
String htmlEscape(const String& src) {
  String out = "";
  out.reserve(src.length() + 16);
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
  String netButtons = "";
  int added = 0;

  if (n > 0) {
    for (int i = 0; i < n && added < 12; i++) {
      String s = WiFi.SSID(i);
      if (s.length() == 0) continue;

      bool duplicate = false;
      for (int j = 0; j < i; j++) {
        if (WiFi.SSID(j) == s) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) continue;

      String safeSsid = htmlEscape(s);
      netButtons += "<button type='button' class='net' data-ssid=\"" + safeSsid + "\" onclick='pickNet(this)'>";
      netButtons += "<span>" + safeSsid + "</span><small>" + String(WiFi.RSSI(i)) + " dBm</small></button>";
      added++;
    }
  }
  WiFi.scanDelete();

  if (netButtons.length() == 0) {
    netButtons = "<p style='color:#94a3b8;font-size:13px;'>No 2.4GHz networks found. Tap Rescan or type Wi-Fi name below.</p>";
  }
  cachedNetworksHtml = netButtons;
}

void handleSetupRoot() {
  String safeSsid = htmlEscape(wifiSsid);
  String safePass = htmlEscape(wifiPass);

  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>APSACS Wi-Fi Setup</title>"
    "<style>"
    "body{font-family:system-ui,sans-serif;background:#0f172a;color:#f8fafc;margin:0;padding:16px;display:flex;justify-content:center}"
    ".card{max-width:400px;width:100%;background:#1e293b;border:1px solid #334155;border-radius:18px;padding:20px;box-shadow:0 10px 25px rgba(0,0,0,0.4)}"
    "h2{margin:0 0 6px;color:#10b981;font-size:20px}"
    "p{margin:0 0 14px;color:#94a3b8;font-size:13px}"
    ".err{background:#7f1d1d;color:#fecaca;padding:10px;border-radius:10px;font-size:13px;margin-bottom:12px}"
    "label{display:block;font-size:12px;font-weight:700;color:#cbd5e1;margin:12px 0 5px;text-transform:uppercase}"
    "input{width:100%;box-sizing:border-box;padding:11px 12px;border-radius:10px;border:1px solid #475569;background:#0f172a;color:#fff;font-size:15px}"
    ".btn{width:100%;margin-top:16px;padding:12px;border:0;border-radius:12px;background:#10b981;color:#022c22;font-weight:800;font-size:15px;cursor:pointer}"
    ".net{width:100%;display:flex;justify-content:space-between;align-items:center;padding:9px 12px;margin-bottom:6px;background:#0f172a;border:1px solid #334155;border-radius:10px;color:#e2e8f0;font-size:14px;cursor:pointer;text-align:left}"
    ".net small{color:#38bdf8}"
    ".note{margin-top:12px;font-size:12px;color:#94a3b8;text-align:center}"
    "</style>"
    "<script>function pickNet(b){document.getElementById('s').value=b.getAttribute('data-ssid');document.getElementById('p').focus();}</script>"
    "</head><body><div class='card'>"
    "<h2>APSACS Attendance Wi-Fi</h2>"
    "<p>Select your 2.4GHz Wi-Fi network or type its name and password below. It will be saved permanently in Flash memory.</p>";

  if (lastSetupError.length() > 0) {
    html += "<div class='err'>" + htmlEscape(lastSetupError) + "</div>";
  }

  html += "<label>Tap a Nearby Wi-Fi Network:</label>" + cachedNetworksHtml +
    "<form method='POST' action='/save'>"
    "<label>Wi-Fi Name (SSID)</label>"
    "<input id='s' name='ssid' value='" + safeSsid + "' required placeholder='Enter Wi-Fi SSID'>"
    "<label>Wi-Fi Password</label>"
    "<input id='p' name='pass' type='text' value='" + safePass + "' placeholder='Enter Wi-Fi Password'>"
    "<button class='btn' type='submit'>Save & Connect Wi-Fi</button>"
    "</form>"
    "<form method='GET' action='/rescan'><button class='btn' style='background:#334155;color:#e2e8f0;margin-top:8px' type='submit'>Rescan Wi-Fi List</button></form>"
    "<div class='note'>Note: ESP32 supports 2.4GHz Wi-Fi / Mobile Hotspot only.</div>"
    "</div></body></html>";

  setupServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  setupServer.send(200, "text/html", html);
}

void handleCaptiveRedirect() {
  setupServer.sendHeader("Location", "http://192.168.4.1/", true);
  setupServer.send(302, "text/plain", "");
}

void handleFavicon() {
  setupServer.send(204, "text/plain", "");
}

void handleSetupRescan() {
  // Briefly enable STA (auto-reconnect OFF, never connects) ONLY to refresh Wi-Fi list
  WiFi.setAutoReconnect(false);
  WiFi.enableSTA(true);
  WiFi.disconnect(false, true);
  delay(100);
  cacheNearbyNetworks();
  WiFi.disconnect(false, true);
  WiFi.enableSTA(false);
  delay(50);

  setupServer.sendHeader("Location", "http://192.168.4.1/", true);
  setupServer.send(302, "text/plain", "");
}

void handleSetupSave() {
  String newSsid = setupServer.arg("ssid");
  String newPass = setupServer.arg("pass");
  newSsid.trim();
  newPass.trim();

  if (newSsid.length() == 0) {
    lastSetupError = "Wi-Fi Name (SSID) cannot be empty!";
    handleSetupRoot();
    return;
  }

  wifiSsid = newSsid;
  wifiPass = newPass;

  setupServer.sendHeader("Connection", "close");
  setupServer.send(
    200,
    "text/html",
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>body{font-family:sans-serif;background:#0f172a;color:#fff;padding:24px;text-align:center}"
    ".box{max-width:360px;margin:40px auto;background:#1e293b;padding:24px;border-radius:16px;border:1px solid #10b981}</style></head>"
    "<body><div class='box'><h2 style='color:#10b981'>Connecting to " + htmlEscape(wifiSsid) + "...</h2>"
    "<p style='color:#cbd5e1;font-size:14px'>Check the Attendance Hardware LCD screen! Once Wi-Fi &amp; Internet are verified, LCD will show <b>WiFi Connected!</b> and then <b>Tap your Card!!!</b></p></div></body></html>"
  );

  pendingWifiConnect = true;
  pendingWifiConnectAtMs = millis();
}

void startSetupHotspot() {
  if (isSetupPortalActive || batteryCriticalLock) return;

  // 1. Stop STA auto-reconnect completely
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  delay(150);

  // 2. Scan nearby 2.4GHz routers ONCE before entering Pure AP mode
  WiFi.mode(WIFI_STA);
  delay(100);
  cacheNearbyNetworks();

  // 3. Erase SDK STA credentials & switch to PURE WIFI_AP (stays locked in Hotspot permanently!)
  WiFi.disconnect(true, true);
  delay(100);
  WiFi.mode(WIFI_AP);
  delay(150);

  bool apOk = WiFi.softAP(AP_HOTSPOT_SSID, AP_HOTSPOT_PASS, 1, 0, 4);
  delay(200);
  IPAddress apIp(192, 168, 4, 1);
  IPAddress apSubnet(255, 255, 255, 0);
  WiFi.softAPConfig(apIp, apIp, apSubnet);
  WiFi.setSleep(false);
  delay(100);

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", WiFi.softAPIP());

  if (!setupRoutesRegistered) {
    setupRoutesRegistered = true;
    setupServer.on("/", HTTP_GET, handleSetupRoot);
    setupServer.on("/rescan", HTTP_GET, handleSetupRescan);
    setupServer.on("/save", HTTP_POST, handleSetupSave);
    setupServer.on("/favicon.ico", HTTP_GET, handleFavicon);
    setupServer.on("/generate_204", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/gen_204", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/library/test/success.html", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/ncsi.txt", HTTP_GET, handleCaptiveRedirect);
    setupServer.on("/redirect", HTTP_GET, handleCaptiveRedirect);
    setupServer.onNotFound(handleCaptiveRedirect);
  }
  setupServer.begin();

  isSetupPortalActive = true;
  cloudOnline = false;
  arduinoShowingOffline = false;

  Serial.println("=========================================");
  Serial.println(apOk ? "WIFI SETUP HOTSPOT ACTIVE (PURE AP)!" : "WARNING: SoftAP start failed!");
  Serial.print("Connect to Wi-Fi : ");
  Serial.println(AP_HOTSPOT_SSID);
  Serial.print("Password         : ");
  Serial.println(AP_HOTSPOT_PASS);
  Serial.print("Open in Browser  : http://");
  Serial.println(WiFi.softAPIP());
  Serial.println("=========================================");

  while (Serial2.available() > 0) {
    Serial2.read();
  }
  arduinoBuffer = "";

  sendReplyToArduino("SETUP:192.168.4.1");
}

void stopSetupHotspot() {
  if (!isSetupPortalActive) return;
  isSetupPortalActive = false;
  dnsServer.stop();
  setupServer.stop();
  WiFi.softAPdisconnect(true);
  delay(100);
}

bool connectToSavedWiFi(unsigned long timeoutMs, bool saveToPrefs) {
  if (batteryCriticalLock) return false;

  stopSetupHotspot();

  isConnectingWifi = true;
  sendReplyToArduino("CONNECTING");

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  delay(150);

  WiFi.setHostname("esp32-attendance");
  WiFi.setSleep(false);

  if (wifiPass.length() > 0) {
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  } else {
    WiFi.begin(wifiSsid.c_str());
  }
  Serial.print("Connecting to Saved Wi-Fi: ");
  Serial.println(wifiSsid);

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < timeoutMs) {
    digitalWrite(ESP_LED, !digitalRead(ESP_LED));
    while (Serial2.available() > 0) {
      Serial2.read();
    }
    delay(150);
  }
  arduinoBuffer = "";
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

    digitalWrite(ESP_LED, HIGH);
    String ipStr = WiFi.localIP().toString();
    Serial.println("WIFI LINK UP: " + ipStr + " -> Verifying Internet & Supabase...");

    // CRITICAL: Verify real Internet & today's date from Supabase BEFORE unlocking Tap Card!
    if (fetchAndApplyFullRoster(true)) {
      syncRosterRequested = false;
      return true;
    }

    // Fake Wi-Fi (connected to router, NO real Internet):
    // Keep retrying Supabase in Core 0 and block card tapping until verified!
    cloudOnline = false;
    syncRosterRequested = true;
    if (cloudDateVerified) {
      arduinoShowingOffline = true;
      sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
    } else {
      arduinoShowingOffline = false;
      Serial.println("[Internet Check] Wi-Fi connected, but NO Internet / Supabase unreachable!");
      sendReplyToArduino("NO_NET");
    }
    return true;
  }

  // Wi-Fi link failed -> Stop STA completely and stay locked in pure AP Setup Hotspot!
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  digitalWrite(ESP_LED, LOW);
  if (saveToPrefs) {
    lastSetupError = "Could not connect to \"" + wifiSsid + "\". Check password and ensure Wi-Fi is 2.4GHz.";
  }
  Serial.println("Saved Wi-Fi not reachable -> Starting Setup Hotspot (192.168.4.1)...");
  startSetupHotspot();
  return false;
}

// ============================================================================
// 14. CORE 1: ARDUINO SERIAL2 HANDLER (STATUS?, FORCE_AP, UID:<HEX>)
// ============================================================================
void pushCurrentStatusToArduino() {
  if (batteryCriticalLock) {
    sendReplyToArduino("BAT:CRIT");
  } else if (isSetupPortalActive) {
    sendReplyToArduino("SETUP:192.168.4.1");
  } else if (isConnectingWifi) {
    sendReplyToArduino("CONNECTING");
  } else if (cloudDateVerified) {
    if (cloudOnline && WiFi.status() == WL_CONNECTED) {
      sendReplyToArduino("WIFI:" + WiFi.localIP().toString());
    } else {
      sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
    }
  } else if (WiFi.status() == WL_CONNECTED) {
    sendReplyToArduino("NO_NET");
  } else {
    sendReplyToArduino("CONNECTING");
  }
}

void processArduinoLine(String line) {
  line.trim();
  if (line.length() == 0) return;

  Serial.println("Arduino -> " + line);

  if (line == "STATUS?") {
    pushCurrentStatusToArduino();
    return;
  }

  if (line == "FORCE_AP") {
    forceHotspotRequest = true;
    return;
  }

  if (line.startsWith("UID:")) {
    // Reject taps if today's date has never been verified from Supabase or battery is critically low
    if (batteryCriticalLock) {
      sendReplyToArduino("BAT:CRIT");
      return;
    }
    if (!cloudDateVerified) {
      sendReplyToArduino("NO_NET");
      return;
    }

    String uid = line.substring(4);
    uid.trim();
    uid.toUpperCase();
    if (uid.length() == 0) return;

    checkMidnightRollover();

    String tapDate = currentRosterDate;
    bool todayWeekend = isWeekendOff;
    getTodayPktDate(tapDate, todayWeekend);
    uint32_t tapEpoch = getCurrentEpoch();

    // 1. Pairing Mode (Assign Card screen open in web app)
    if (pairingModeActive) {
      sendReplyToArduino("SCAN:" + uid);
      if (cloudOnline) {
        enqueuePendingTap(uid, tapDate, tapEpoch, true);
      }
      return;
    }

    // 2. Instant <0.1ms lookup in ESP32 RAM Roster
    String studentName = "";
    int status = checkAndMarkLocalCache(uid, studentName);

    if (status == -1) {
      // Proper Weekend / School Closed reply (NEVER "Not Assigned!!"!)
      sendReplyToArduino("OFF:Weekend Off");
      return;
    }

    if (status == 1) {
      sendReplyToArduino("OK:" + studentName.substring(0, 16));
      enqueuePendingTap(uid, tapDate, tapEpoch, true);
      return;
    }

    if (status == 2) {
      sendReplyToArduino("DUP:" + studentName.substring(0, 16));
      // Only push DUP tap when online (for live monitor); NEVER flood offline Flash queue!
      if (cloudOnline) {
        enqueuePendingTap(uid, tapDate, tapEpoch, true);
      }
      return;
    }

    // Unknown card locally: reply NEW and check cloud if online
    sendReplyToArduino("NEW:" + uid);
    if (cloudOnline) {
      enqueuePendingTap(uid, tapDate, tapEpoch, false);
    }
  }
}

// ============================================================================
// 15. SETUP & MAIN LOOP (CORE 1)
// ============================================================================
void setup() {
  pinMode(ESP_LED, OUTPUT);
  pinMode(FORCE_AP_BTN, INPUT_PULLUP);
  digitalWrite(ESP_LED, LOW);

  Serial.begin(115200);
  Serial2.begin(UNO_BAUD, SERIAL_8N1, RXD2, TXD2);

  serial2Mutex = xSemaphoreCreateMutex();
  spiffsMutex  = xSemaphoreCreateMutex();

  // 1. Mount SPIFFS Flash storage (supports 600+ cards & 500+ persistent offline taps!)
  spiffsReady = SPIFFS.begin(true);
  Serial.println(spiffsReady ? "[SPIFFS] Mounted OK" : "[SPIFFS] Mount FAILED");

  // 2. Load saved Wi-Fi credentials & brownout counter from NVS Flash
  prefs.begin("rfid_cache", false);
  wifiSsid = prefs.getString("wifi_ssid", DEFAULT_WIFI_SSID);
  wifiPass = prefs.getString("wifi_pass", DEFAULT_WIFI_PASS);
  if (wifiSsid.length() == 0) {
    wifiSsid = DEFAULT_WIFI_SSID;
    wifiPass = DEFAULT_WIFI_PASS;
  }

  // 3. Load any unsynced offline taps & cached card names from SPIFFS
  loadPendingTapsFromSpiffs();
  String cachedRoster = loadRosterFromSpiffs();
  if (cachedRoster.length() > 0) {
    parseAndApplyRosterText(cachedRoster, false); // Preload names only (markedToday cleared!)
  }

  // 4. Software-Only Low-Battery Brownout Loop Detector (ZERO extra hardware needed!)
  //    - If ESP32 suffers 2 consecutive hardware brownout resets (ESP_RST_BROWNOUT),
  //      Wi-Fi stays OFF & LCD shows "LOW BATTERY! / Charge & Restart" instead of looping!
  //    - When user charges battery and restarts power (ESP_RST_POWERON / manual reset),
  //      counter clears automatically so device boots normally!
  esp_reset_reason_t reason = esp_reset_reason();
  int boCount = prefs.getInt("bo_cnt", 0);
  if (reason == ESP_RST_BROWNOUT) {
    boCount++;
    prefs.putInt("bo_cnt", boCount);
    Serial.printf("[Power] Brownout reset detected! Consecutive count = %d\n", boCount);
  } else if (boCount > 0) {
    // Normal power-on / manual reset after charging -> clear old brownout lock
    boCount = 0;
    prefs.putInt("bo_cnt", 0);
  }

  if (boCount >= 2) {
    enterCriticalBatteryLock();
  } else {
    WiFi.persistent(false);
    connectToSavedWiFi(BOOT_WIFI_TIMEOUT_MS, false);
  }

  // 5. Start Core 0 Background Task (SPIFFS Persistence + Supabase Sync + 5s Heartbeat)
  lastCore0BeatMs = millis();
  xTaskCreatePinnedToCore(
    cloudSyncTask,
    "SupabaseCloudTask",
    12288,
    NULL,
    1,
    NULL,
    0
  );
}

void loop() {
  // 1. Core 1 reads Arduino Serial2 and replies in < 10ms!
  while (Serial2.available() > 0) {
    char c = (char)Serial2.read();
    if (c == '\r') continue;
    if (c == '\n') {
      if (arduinoBuffer.length() > 0) {
        processArduinoLine(arduinoBuffer);
        arduinoBuffer = "";
      }
    } else if (arduinoBuffer.length() < 64) {
      arduinoBuffer += c;
    }
  }

  // 2. Clear brownout counter once ESP32 runs stably on Wi-Fi for 30 seconds
  if (!brownoutCountCleared && hasEverConnectedWifi && WiFi.status() == WL_CONNECTED && (millis() - wifiStableSinceMs >= 30000)) {
    brownoutCountCleared = true;
    if (prefs.getInt("bo_cnt", 0) != 0) {
      prefs.putInt("bo_cnt", 0);
    }
  }

  // 3. Physical Manual Hotspot Trigger: Hold ESP32 BOOT button (GPIO 0) for 3s (or Arduino A4)
  if (!batteryCriticalLock && !isSetupPortalActive) {
    if (digitalRead(FORCE_AP_BTN) == LOW) {
      if (forceBtnPressStartMs == 0) forceBtnPressStartMs = millis();
      else if (millis() - forceBtnPressStartMs >= 3000) {
        forceBtnPressStartMs = 0;
        forceHotspotRequest = true;
      }
    } else {
      forceBtnPressStartMs = 0;
    }
  }

  if (forceHotspotRequest && !batteryCriticalLock) {
    forceHotspotRequest = false;
    Serial.println("[Button] Manual Hotspot Setup requested!");
    startSetupHotspot();
  }

  // 4. Core 0 Watchdog: Auto-recover if Core 0 TLS/HTTP ever freezes > 60 seconds
  if (millis() - lastCore0BeatMs > CORE0_HANG_TIMEOUT_MS) {
    Serial.println("[Watchdog] Core 0 hung > 60s -> Flushing Flash & Restarting ESP32!");
    if (pendingDirty) savePendingTapsToSpiffs();
    delay(100);
    ESP.restart();
  }

  // If locked due to low-battery brownout: blink built-in blue LED slowly & wait for charge+restart
  if (batteryCriticalLock) {
    if (millis() - lastBrownoutLedMs >= 700) {
      lastBrownoutLedMs = millis();
      brownoutLedState = !brownoutLedState;
      digitalWrite(ESP_LED, brownoutLedState ? HIGH : LOW);
    }
    delay(20);
    return;
  }

  // 5. Handle Wi-Fi Setup Hotspot Portal (Pure WIFI_AP -> STAYS LOCKED IN HOTSPOT!)
  if (isSetupPortalActive) {
    dnsServer.processNextRequest();
    setupServer.handleClient();

    // Only attempt Wi-Fi when the user explicitly submits new credentials from http://192.168.4.1
    if (pendingWifiConnect && (millis() - pendingWifiConnectAtMs >= 800)) {
      pendingWifiConnect = false;
      connectToSavedWiFi(PORTAL_WIFI_TIMEOUT_MS, true);
    }
  } else {
    // 6. Normal Connected Mode: Monitor Wi-Fi every 5s (Mid-day 90s retry for router reboots!)
    if (millis() - lastWifiCheckMs > 5000) {
      lastWifiCheckMs = millis();
      if (WiFi.status() != WL_CONNECTED) {
        digitalWrite(ESP_LED, LOW);
        if (wifiDisconnectedSinceMs == 0) {
          wifiDisconnectedSinceMs = millis();
          cloudOnline = false;
          if (cloudDateVerified) {
            // Keep same-day Flash-backed attendance working seamlessly while router reboots!
            arduinoShowingOffline = true;
            sendReplyToArduino("OFFLINE:" + String(pendingTapCount));
          } else {
            arduinoShowingOffline = false;
            sendReplyToArduino("CONNECTING");
          }
          WiFi.reconnect();
        } else {
          unsigned long downMs = millis() - wifiDisconnectedSinceMs;
          if (downMs >= MIDDAY_WIFI_RETRY_MS) {
            // Unreachable for > 90s -> switch cleanly and permanently to Pure AP Hotspot
            wifiDisconnectedSinceMs = 0;
            startSetupHotspot();
          } else {
            WiFi.reconnect();
          }
        }
      } else {
        digitalWrite(ESP_LED, HIGH);
        if (wifiDisconnectedSinceMs != 0) {
          wifiDisconnectedSinceMs = 0;
          wifiStableSinceMs = millis();
          syncRosterRequested = true;
        }
      }
    }
  }
}
