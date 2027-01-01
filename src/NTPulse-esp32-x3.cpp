/*
NTPulse
Accurate NTP Wi-Fi clock and indoor climate monitor.
License: GNU AGPL v3.0.
Check LICENSE for details.
*/

// Library includes provide Arduino support, networking, storage, JSON,
// display control, I2C, time, and ping functionality.
#include <Arduino.h>
#include <WiFi.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>
#include <new>
#include <atomic>
#include <sys/time.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_sntp.h>
#include <ping/ping_sock.h>
#include "tzones.h"
#include "ntpservers.h"
#include "eight_bit.h"

// Board-specific defaults and application-wide limits/timing constants.
#if defined(CONFIG_IDF_TARGET_ESP32C3)
constexpr int DEFAULT_CLK = 7, DEFAULT_CS = 5, DEFAULT_DATA = 6;
constexpr int DEFAULT_SDA = 3, DEFAULT_SCL = 4;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr int DEFAULT_CLK = 1, DEFAULT_CS = 2, DEFAULT_DATA = 3;
constexpr int DEFAULT_SDA = 4, DEFAULT_SCL = 5;
#else
#error "Unsupported board"
#endif

constexpr char AP_SSID[] = "NTPulse";
constexpr char AP_PASSWORD[] = "12345678";
constexpr unsigned long WIFI_TIMEOUT = 30000;
constexpr unsigned long WIFI_RETRY = 30000;
constexpr unsigned long SENSOR_INTERVAL = 5000;
constexpr int MIN_NOTIFICATION_INTERVAL = 20;
constexpr int MAX_NOTIFICATION_INTERVAL = 600;
constexpr int DEFAULT_NOTIFICATION_INTERVAL = 30;
constexpr uint16_t SENSOR_NOTIFICATION_PAUSE = 500;
constexpr unsigned long AP_CLOCK_FLASH_INTERVAL = 500;
constexpr int WEAK_RSSI_DBM = -70;
constexpr unsigned long WIFI_FRAME_DURATION = 300;
constexpr char PING_TARGET[] = "1.1.1.1";
constexpr unsigned long PING_INTERVAL = 10000;
constexpr unsigned long OFFLINE_FRAME_DURATION = 500;
constexpr gpio_num_t LOW_POWER_BUTTON = GPIO_NUM_0;

// Persistent user settings loaded from and saved to LittleFS.
struct Settings {
  String ssid;
  String password;
  String hostname = "ntpulse";
  String timeZone = "Europe/London";
  String ntpServer1 = "pool.ntp.org";
  String ntpServer2 = "time.nist.gov";
  int brightness = 0;
  int notificationInterval = DEFAULT_NOTIFICATION_INTERVAL;
  bool flipDisplay = false;
  bool twelveHourToggle = false;
  bool colonBlinkEnabled = true;
  bool showTemperature = true;
  bool showHumidity = true;
};

// Runtime state for the countdown timer shown on the LED display.
struct CountdownTimer {
  uint32_t remainingSeconds = 0;
  uint32_t deadline = 0;
  uint32_t completedAt = 0;
  bool active = false;
  bool running = false;
  bool paused = false;
  bool visible = true;
  bool completed = false;
};

// Shared application objects and mutable runtime state.
Settings settings;
CountdownTimer countdownTimer;
AsyncWebServer server(80);
DNSServer dnsServer;
MD_Parola display(MD_MAX72XX::FC16_HW, DEFAULT_DATA, DEFAULT_CLK, DEFAULT_CS, 5);
bool fsReady = false;
bool configReadable = true;
bool apMode = false;
char ipText[16] = "";
bool ipNotificationPending = false;
esp_ping_handle_t pingSession = nullptr;
volatile bool pingFailed = false;
// Same width as the Wi-Fi icons (chars 193-195), so flashing doesn't shift them.
uint8_t blankIcon[] = {6, 0, 0, 0, 0, 0, 0};
bool mdnsRunning = false;
bool sensorAvailable = false;
float temperatureC = NAN;
float humidity = NAN;
unsigned long lastSensorRead = 0;
unsigned long lastWifiAttempt = 0;
unsigned long restartAt = 0;
bool restartPending = false;
bool lowPowerMode = false;
bool lowPowerButtonAvailable = false;
bool restoreAccessPoint = false;
bool networkWasConnected = false;
std::atomic<bool> lowPowerRequested(false);
std::atomic<unsigned long> lowPowerRequestedAt(0);

// Input validation keeps configuration values and API requests within
// the ranges accepted by the time, network, and display subsystems.
bool validTimezone(const String &zone) {
  for (size_t i = 0; i < TZ_MAPPINGS_COUNT; ++i) {
    if (zone == tz_mappings[i].iana) return true;
  }
  return false;
}

bool validNtpServer(const String &serverName) {
  if (serverName.isEmpty() || serverName.length() > 253) return false;
  for (size_t i = 0; i < serverName.length(); ++i) {
    char c = serverName[i];
    if (!isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-') return false;
  }
  return true;
}

bool validHostname(const String &hostname) {
  if (hostname.isEmpty() || hostname.length() > 63 || hostname.startsWith("-") || hostname.endsWith("-")) return false;
  for (size_t i = 0; i < hostname.length(); ++i) {
    char c = hostname[i];
    if (!isalnum(static_cast<unsigned char>(c)) && c != '-') return false;
  }
  return true;
}

bool parseNotificationInterval(const String &value, int &interval) {
  if (value.isEmpty() || value.length() > 3) return false;
  for (size_t i = 0; i < value.length(); ++i) {
    if (!isDigit(value[i])) return false;
  }
  int parsed = value.toInt();
  if (parsed < MIN_NOTIFICATION_INTERVAL || parsed > MAX_NOTIFICATION_INTERVAL) return false;
  interval = parsed;
  return true;
}

bool parseTimerPart(const String &value, uint8_t maximum, uint8_t &part) {
  if (value.isEmpty() || value.length() > 2) return false;
  for (size_t i = 0; i < value.length(); ++i) {
    if (!isDigit(value[i])) return false;
  }
  int parsed = value.toInt();
  if (parsed < 0 || parsed > maximum) return false;
  part = static_cast<uint8_t>(parsed);
  return true;
}

// Timer helpers calculate the current remaining time and report timer
// state to the web interface.
uint32_t timerRemainingSeconds() {
  if (!countdownTimer.running) return countdownTimer.remainingSeconds;
  int32_t milliseconds = static_cast<int32_t>(countdownTimer.deadline - millis());
  if (milliseconds <= 0) return 0;
  return (static_cast<uint32_t>(milliseconds) + 999) / 1000;
}

void completeTimer(uint32_t now) {
  countdownTimer.remainingSeconds = 0;
  countdownTimer.running = false;
  countdownTimer.paused = false;
  countdownTimer.completed = true;
  countdownTimer.completedAt = now;
}

void sendTimerStatus(AsyncWebServerRequest *request) {
  JsonDocument doc;
  doc["active"] = countdownTimer.active;
  doc["running"] = countdownTimer.running;
  doc["paused"] = countdownTimer.paused;
  doc["visible"] = countdownTimer.visible;
  doc["completed"] = countdownTimer.completed;
  doc["remainingSeconds"] = timerRemainingSeconds();
  String output;
  serializeJson(doc, output);
  request->send(200, "application/json", output);
}

// Configuration loading reads JSON settings and validates fields, using
// safe defaults when a value is missing, malformed, or unsupported.
bool loadSettings() {
  if (!LittleFS.exists("/config.json") && LittleFS.exists("/config.bak")) {
    if (!LittleFS.rename("/config.bak", "/config.json")) {
      Serial.println(F("[CONFIG] Cannot restore configuration backup"));
      return false;
    }
    Serial.println(F("[CONFIG] Restored configuration backup"));
  }
  if (!LittleFS.exists("/config.json")) return true;
  File file = LittleFS.open("/config.json", "r");
  if (!file) {
    Serial.println(F("[CONFIG] Cannot open configuration"));
    return false;
  }
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) {
    Serial.printf("[CONFIG] Invalid configuration: %s\n", error.c_str());
    return false;
  }
  settings.ssid = doc["ssid"] | "";
  settings.password = doc["password"] | "";
  settings.hostname = doc["hostname"] | "ntpulse";
  if (!validHostname(settings.hostname)) {
    Serial.println(F("[CONFIG] Invalid hostname; using ntpulse"));
    settings.hostname = "ntpulse";
  }
  settings.timeZone = doc["timeZone"] | "UTC";
  if (settings.timeZone == "Etc/UTC" || settings.timeZone.isEmpty()) settings.timeZone = "UTC";
  if (!validTimezone(settings.timeZone)) {
    Serial.printf("[CONFIG] Unknown timezone %s; using UTC\n", settings.timeZone.c_str());
    settings.timeZone = "UTC";
  }
  settings.ntpServer1 = doc["ntpServer1"] | "pool.ntp.org";
  settings.ntpServer2 = doc["ntpServer2"] | "time.nist.gov";
  if (!validNtpServer(settings.ntpServer1)) {
    Serial.println(F("[CONFIG] Invalid primary NTP server; using pool.ntp.org"));
    settings.ntpServer1 = "pool.ntp.org";
  }
  if (!validNtpServer(settings.ntpServer2)) {
    Serial.println(F("[CONFIG] Secondary server is not an NTP hostname; using time.nist.gov"));
    settings.ntpServer2 = "time.nist.gov";
  }
  settings.brightness = constrain(doc["brightness"] | 0, -1, 15);
  if (!doc["notificationInterval"].isUnbound()) {
    if (doc["notificationInterval"].is<int>() &&
        doc["notificationInterval"].as<int>() >= MIN_NOTIFICATION_INTERVAL &&
        doc["notificationInterval"].as<int>() <= MAX_NOTIFICATION_INTERVAL) {
      settings.notificationInterval = doc["notificationInterval"].as<int>();
    } else {
      Serial.println(F("[CONFIG] Invalid notification interval; using 30 seconds"));
    }
  }
  settings.flipDisplay = doc["flipDisplay"] | false;
  settings.twelveHourToggle = doc["twelveHourToggle"] | false;
  settings.colonBlinkEnabled = doc["colonBlinkEnabled"] | true;
  settings.showTemperature = doc["showTemperature"] | true;
  settings.showHumidity = doc["showHumidity"] | true;
  return true;
}

// Configuration saving writes through a temporary file and rotates the
// previous file into a backup before replacing the active configuration.
bool saveSettings(const Settings &next) {
  JsonDocument doc;
  doc["ssid"] = next.ssid;
  doc["password"] = next.password;
  doc["hostname"] = next.hostname;
  doc["timeZone"] = next.timeZone;
  doc["ntpServer1"] = next.ntpServer1;
  doc["ntpServer2"] = next.ntpServer2;
  doc["brightness"] = next.brightness;
  doc["notificationInterval"] = next.notificationInterval;
  doc["flipDisplay"] = next.flipDisplay;
  doc["twelveHourToggle"] = next.twelveHourToggle;
  doc["colonBlinkEnabled"] = next.colonBlinkEnabled;
  doc["showTemperature"] = next.showTemperature;
  doc["showHumidity"] = next.showHumidity;

  File file = LittleFS.open("/config.tmp", "w");
  if (!file) {
    Serial.println(F("[CONFIG] Cannot open temporary configuration"));
    return false;
  }
  size_t expected = measureJson(doc);
  size_t written = serializeJson(doc, file);
  file.close();
  if (written != expected) {
    Serial.println(F("[CONFIG] Cannot write configuration"));
    LittleFS.remove("/config.tmp");
    return false;
  }
  if (LittleFS.exists("/config.json")) {
    if (LittleFS.exists("/config.bak") && !LittleFS.remove("/config.bak")) {
      Serial.println(F("[CONFIG] Cannot replace configuration backup"));
      LittleFS.remove("/config.tmp");
      return false;
    }
    if (!LittleFS.rename("/config.json", "/config.bak")) {
      Serial.println(F("[CONFIG] Cannot back up configuration"));
      LittleFS.remove("/config.tmp");
      return false;
    }
  }
  if (!LittleFS.rename("/config.tmp", "/config.json")) {
    Serial.println(F("[CONFIG] Cannot install configuration; restoring backup"));
    if (LittleFS.exists("/config.bak") && !LittleFS.rename("/config.bak", "/config.json")) {
      Serial.println(F("[CONFIG] Backup restore failed"));
    }
    return false;
  }
  return true;
}

// Sensor helpers implement SHT31 CRC validation and convert raw readings
// into temperature and relative humidity, with two supported I2C addresses.
uint8_t sensorCrc(const uint8_t *data, size_t length) {
  uint8_t crc = 0xff;
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
    }
  }
  return crc;
}

bool readSensorAt(uint8_t address, float &temp, float &relativeHumidity) {
  Wire.beginTransmission(address);
  Wire.write(0x24);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(20);
  if (Wire.requestFrom(address, static_cast<uint8_t>(6)) != 6) {
    while (Wire.available()) Wire.read();
    return false;
  }
  uint8_t data[6];
  for (uint8_t i = 0; i < sizeof(data); ++i) data[i] = Wire.read();
  if (sensorCrc(data, 2) != data[2] || sensorCrc(data + 3, 2) != data[5]) return false;
  uint16_t rawTemp = (static_cast<uint16_t>(data[0]) << 8) | data[1];
  uint16_t rawHumidity = (static_cast<uint16_t>(data[3]) << 8) | data[4];
  temp = -45.0f + 175.0f * rawTemp / 65535.0f;
  relativeHumidity = 100.0f * rawHumidity / 65535.0f;
  return temp >= -40.0f && temp <= 125.0f &&
         relativeHumidity >= 0.0f && relativeHumidity <= 100.0f;
}

void updateSensor() {
  if (millis() - lastSensorRead < SENSOR_INTERVAL) return;
  lastSensorRead = millis();
  float nextTemp, nextHumidity;
  bool available = readSensorAt(0x44, nextTemp, nextHumidity) ||
                   readSensorAt(0x45, nextTemp, nextHumidity);
  if (available) {
    temperatureC = nextTemp;
    humidity = nextHumidity;
  }
  if (available != sensorAvailable) {
    Serial.println(available ? F("[SENSOR] SHT31 available") : F("[SENSOR] SHT31 unavailable"));
  }
  sensorAvailable = available;
}

// Wi-Fi setup starts AP mode for first-time configuration or AP+STA mode
// when saved credentials are available.
void startAccessPoint() {
  WiFi.mode(settings.ssid.isEmpty() ? WIFI_AP : WIFI_AP_STA);
  if (!WiFi.softAP(AP_SSID, AP_PASSWORD)) {
    Serial.println(F("[WIFI] Failed to start setup access point"));
    return;
  }
  apMode = true;
  dnsServer.start(53, "*", WiFi.softAPIP());
  Serial.print(F("[WIFI] Setup address: "));
  Serial.println(WiFi.softAPIP());
}

// Time setup assigns NTP servers and the selected POSIX timezone.
void startTime() {
  configTime(0, 0, settings.ntpServer1.c_str(), settings.ntpServer2.c_str());
  setenv("TZ", getPosix(settings.timeZone.c_str()), 1);
  tzset();
}

// Ping callbacks run in the ping task, so they only update shared state.
void onPingSuccess(esp_ping_handle_t, void *) {
  if (pingFailed) Serial.printf("[PING] %s is responding again\n", PING_TARGET);
  pingFailed = false;
}

void onPingTimeout(esp_ping_handle_t, void *) {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!pingFailed) Serial.printf("[PING] No response from %s\n", PING_TARGET);
  pingFailed = true;
}

// Ping setup creates an indefinite session that monitors 1.1.1.1 and
// exposes reachability failures to the display warning state.
void startPing() {
  pingFailed = false;
  if (pingSession) return;

  esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
  ipaddr_aton(PING_TARGET, &config.target_addr);
  config.count = ESP_PING_COUNT_INFINITE;
  config.interval_ms = PING_INTERVAL;
  config.task_stack_size = 4096;

  esp_ping_callbacks_t callbacks = {};
  callbacks.on_ping_success = onPingSuccess;
  callbacks.on_ping_timeout = onPingTimeout;

  if (esp_ping_new_session(&config, &callbacks, &pingSession) != ESP_OK ||
      esp_ping_start(pingSession) != ESP_OK) {
    Serial.println(F("[PING] Failed to start"));
  }
}

// Network handling detects connection changes and coordinates NTP, mDNS,
// ping, setup AP fallback, DNS, and retry behavior.
void updateNetwork() {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !networkWasConnected) {
    Serial.print(F("[WIFI] Connected: "));
    Serial.println(WiFi.localIP());
    strlcpy(ipText, WiFi.localIP().toString().c_str(), sizeof(ipText));
    ipNotificationPending = true;
    startTime();
    startPing();
    if (mdnsRunning) MDNS.end();
    mdnsRunning = MDNS.begin(settings.hostname.c_str());
    if (mdnsRunning) MDNS.addService("http", "tcp", 80);
    else Serial.println(F("[WIFI] mDNS failed to start"));
  } else if (!connected && networkWasConnected) {
    Serial.println(F("[WIFI] Disconnected"));
    if (mdnsRunning) MDNS.end();
    mdnsRunning = false;
    lastWifiAttempt = millis() - WIFI_RETRY;
  }
  networkWasConnected = connected;
  if (!connected && !settings.ssid.isEmpty()) {
    if (!apMode && millis() - lastWifiAttempt >= WIFI_TIMEOUT) startAccessPoint();
    if (apMode && millis() - lastWifiAttempt >= WIFI_RETRY) {
      Serial.println(F("[WIFI] Retrying connection"));
      WiFi.begin(settings.ssid.c_str(), settings.password.c_str());
      lastWifiAttempt = millis();
    }
  }
  if (apMode) dnsServer.processNextRequest();
}

// Diagnostic helper scans and prints nearby Wi-Fi networks over Serial.
void printNearbyAccessPoints() {
  Serial.println(F("[WIFI] Scanning nearby access points"));
  int16_t networkCount = WiFi.scanNetworks();
  if (networkCount < 0) {
    Serial.printf("[WIFI] Access point scan failed (%d)\n", networkCount);
    WiFi.scanDelete();
    return;
  }
  if (networkCount == 0) {
    Serial.println(F("[WIFI] No access points found"));
    WiFi.scanDelete();
    return;
  }

  Serial.printf("[WIFI] Found %d access point(s):\n", networkCount);
  for (int16_t i = 0; i < networkCount; ++i) {
    String ssid = WiFi.SSID(i);
    String bssid = WiFi.BSSIDstr(i);
    Serial.printf("  %s (%s): %ld dBm, channel %d\n",
                  ssid.isEmpty() ? "<hidden>" : ssid.c_str(),
                  bssid.c_str(),
                  static_cast<long>(WiFi.RSSI(i)),
                  static_cast<int>(WiFi.channel(i)));
  }
  WiFi.scanDelete();
}

// Web server setup registers routes for the UI and JSON/form APIs, including
// configuration, live timer control, settings updates, and Wi-Fi reset.
void setupWebServer() {
  // Serve the static configuration page from LittleFS.
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!fsReady || !LittleFS.exists("/index.html")) {
      request->send(500, "text/plain", "Missing index.html; upload the LittleFS data directory.");
      return;
    }
    AsyncWebServerResponse *response = request->beginResponse(LittleFS, "/index.html", "text/html");
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });
  // Return the current configuration and available timezone/NTP choices.
  server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!fsReady || !configReadable) {
      request->send(500, "text/plain", "Cannot read configuration; check serial output.");
      return;
    }
    JsonDocument doc;
    doc["ssid"] = settings.ssid;
    doc["hostname"] = settings.hostname;
    doc["hasPassword"] = !settings.password.isEmpty();
    doc["wifiConnected"] = WiFi.status() == WL_CONNECTED;
    doc["timeZone"] = settings.timeZone;
    doc["ntpServer1"] = settings.ntpServer1;
    doc["ntpServer2"] = settings.ntpServer2;
    doc["brightness"] = settings.brightness;
    doc["notificationInterval"] = settings.notificationInterval;
    doc["flipDisplay"] = settings.flipDisplay;
    doc["twelveHourToggle"] = settings.twelveHourToggle;
    doc["colonBlinkEnabled"] = settings.colonBlinkEnabled;
    doc["showTemperature"] = settings.showTemperature;
    doc["showHumidity"] = settings.showHumidity;
    JsonArray zones = doc["timeZones"].to<JsonArray>();
    for (size_t i = 0; i < TZ_MAPPINGS_COUNT; ++i) zones.add(tz_mappings[i].iana);
    JsonArray ntpServers = doc["ntpServers"].to<JsonArray>();
    for (size_t i = 0; i < NTP_SERVERS_COUNT; ++i) ntpServers.add(ntp_servers[i]);
    String output;
    serializeJson(doc, output);
    request->send(200, "application/json", output);
  });
  // Timer status and actions let the web UI control the countdown.
  server.on("/api/timer", HTTP_GET, [](AsyncWebServerRequest *request) {
    sendTimerStatus(request);
  });
  server.on("/api/timer", HTTP_POST, [](AsyncWebServerRequest *request) {
    auto value = [request](const char *key) {
      if (!request->hasParam(key, true)) return String("");
      return request->getParam(key, true)->value();
    };
    String action = value("action");
    uint32_t now = millis();

    if (action == "start") {
      uint8_t hours, minutes, seconds;
      if (!parseTimerPart(value("hours"), 9, hours) ||
          !parseTimerPart(value("minutes"), 59, minutes) ||
          !parseTimerPart(value("seconds"), 59, seconds)) {
        request->send(400, "text/plain", "Invalid timer duration");
        return;
      }
      uint32_t duration = static_cast<uint32_t>(hours) * 3600UL +
                          static_cast<uint32_t>(minutes) * 60UL + seconds;
      if (duration == 0) {
        request->send(400, "text/plain", "Timer duration must be greater than zero");
        return;
      }
      countdownTimer.remainingSeconds = duration;
      countdownTimer.deadline = now + duration * 1000UL;
      countdownTimer.active = true;
      countdownTimer.running = true;
      countdownTimer.paused = false;
      countdownTimer.completed = false;
      countdownTimer.visible = true;
    } else if (action == "pause") {
      if (!countdownTimer.active || !countdownTimer.running) {
        request->send(409, "text/plain", "Timer is not running");
        return;
      }
      uint32_t remaining = timerRemainingSeconds();
      if (remaining == 0) {
        completeTimer(now);
      } else {
        countdownTimer.remainingSeconds = remaining;
        countdownTimer.running = false;
        countdownTimer.paused = true;
      }
    } else if (action == "resume") {
      if (!countdownTimer.active || !countdownTimer.paused) {
        request->send(409, "text/plain", "Timer is not paused");
        return;
      }
      countdownTimer.deadline = now + countdownTimer.remainingSeconds * 1000UL;
      countdownTimer.running = true;
      countdownTimer.paused = false;
    } else if (action == "reset") {
      countdownTimer = CountdownTimer{};
    } else if (action == "toggle") {
      if (!countdownTimer.active) {
        request->send(409, "text/plain", "No active timer");
        return;
      }
      countdownTimer.visible = !countdownTimer.visible;
    } else {
      request->send(400, "text/plain", "Invalid timer action");
      return;
    }

    sendTimerStatus(request);
  });
  server.on("/api/low-power", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!lowPowerButtonAvailable) {
      request->send(409, "text/plain", "GPIO 0 is used by the display or sensor.");
      return;
    }
    if (digitalRead(LOW_POWER_BUTTON) == LOW) {
      request->send(409, "text/plain", "Release the GPIO 0 button before entering low-power mode.");
      return;
    }
    if (restartPending || lowPowerRequested.load()) {
      request->send(409, "text/plain", "A restart or low-power request is already pending.");
      return;
    }
    request->send(200, "text/plain", "Entering low-power mode. Press the GPIO 0 button to return.");
    lowPowerRequestedAt.store(millis());
    lowPowerRequested.store(true);
  });
  // Live display/app settings can be changed without reconnecting Wi-Fi.
  server.on("/api/apply", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!fsReady || !configReadable) {
      request->send(500, "text/plain", "Configuration unavailable; check serial output.");
      return;
    }
    auto value = [request](const char *key) { 
      if (!request->hasParam(key, true)) return String("");
      return request->getParam(key, true)->value(); 
    };

    bool hasNotificationInterval = request->hasParam("notificationInterval", true);
    int notificationInterval = settings.notificationInterval;
    if (hasNotificationInterval &&
        !parseNotificationInterval(value("notificationInterval"), notificationInterval)) {
      request->send(400, "text/plain", "Invalid notification interval");
      return;
    }

    bool changed = false;
    if (request->hasParam("timeZone", true)) {
      String tz = value("timeZone");
      if (!tz.isEmpty() && validTimezone(tz)) {
        settings.timeZone = tz;
        setenv("TZ", getPosix(tz.c_str()), 1);
        tzset();
        changed = true;
      }
    }
    if (request->hasParam("brightness", true)) {
      String brightness = value("brightness");
      if (brightness.length() > 0 && brightness.length() <= 2) {
        int b = brightness.toInt();
        if (b >= -1 && b <= 15) {
          settings.brightness = b;
          display.setIntensity(b < 0 ? 0 : b);
          display.displayShutdown(b < 0);
          changed = true;
        }
      }
    }
    if (request->hasParam("flipDisplay", true)) {
      bool flip = value("flipDisplay") == "true";
      if (flip != settings.flipDisplay) {
        settings.flipDisplay = flip;
        display.setZoneEffect(0, flip, PA_FLIP_UD);
        display.setZoneEffect(0, flip, PA_FLIP_LR);
        changed = true;
      }
    }
    if (request->hasParam("twelveHourToggle", true)) {
      settings.twelveHourToggle = value("twelveHourToggle") == "true";
      changed = true;
    }
    if (request->hasParam("colonBlinkEnabled", true)) {
      settings.colonBlinkEnabled = value("colonBlinkEnabled") == "true";
      changed = true;
    }
    if (request->hasParam("showTemperature", true)) {
      settings.showTemperature = value("showTemperature") == "true";
      changed = true;
    }
    if (request->hasParam("showHumidity", true)) {
      settings.showHumidity = value("showHumidity") == "true";
      changed = true;
    }
    
    if (changed || hasNotificationInterval) {
      Settings toSave = settings;
      toSave.notificationInterval = notificationInterval;
      if (!saveSettings(toSave)) {
        request->send(500, "text/plain", "Failed to save settings");
        return;
      }
      if (hasNotificationInterval) settings.notificationInterval = notificationInterval;
    }
    request->send(200, "text/plain", "Settings applied");
  });
  // Full settings saves update Wi-Fi, timezone, NTP, and display options,
  // then request a delayed reboot so the new credentials take effect.
  server.on("/save", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!fsReady || !configReadable) {
      request->send(500, "text/plain", "Configuration unavailable; check serial output.");
      return;
    }
    const char *required[] = {"ssid", "password", "timeZone", "ntpServer1", "ntpServer2", "brightness",
                              "flipDisplay", "twelveHourToggle", "colonBlinkEnabled", "showTemperature", "showHumidity", "clearPassword"};
    for (const char *key : required) {
      if (!request->hasParam(key, true)) {
        request->send(400, "text/plain", String("Missing setting: ") + key);
        return;
      }
    }
    auto value = [request](const char *key) { return request->getParam(key, true)->value(); };
    Settings next = settings;
    next.ssid = value("ssid");
    String suppliedPassword = value("password");
    if (value("clearPassword") == "true") next.password = "";
    else if (!suppliedPassword.isEmpty()) next.password = suppliedPassword;
    next.timeZone = value("timeZone");
    next.ntpServer1 = value("ntpServer1");
    next.ntpServer2 = value("ntpServer2");
    String brightness = value("brightness");
    if (brightness.length() > 2 || (brightness != "-1" && (brightness.isEmpty() || !isDigit(brightness[0]) ||
        (brightness.length() == 2 && !isDigit(brightness[1]))))) {
      request->send(400, "text/plain", "Invalid brightness");
      return;
    }
    next.brightness = brightness.toInt();
    if (request->hasParam("notificationInterval", true) &&
        !parseNotificationInterval(value("notificationInterval"), next.notificationInterval)) {
      request->send(400, "text/plain", "Invalid notification interval");
      return;
    }
    if (request->hasParam("hostname", true)) next.hostname = value("hostname");
    if (!validHostname(next.hostname)) {
      request->send(400, "text/plain", "Invalid hostname");
      return;
    }
    next.flipDisplay = value("flipDisplay") == "true";
    next.twelveHourToggle = value("twelveHourToggle") == "true";
    next.colonBlinkEnabled = value("colonBlinkEnabled") == "true";
    next.showTemperature = value("showTemperature") == "true";
    next.showHumidity = value("showHumidity") == "true";
    if (next.ssid.isEmpty() || next.ssid.length() > 32 || next.password.length() > 63 ||
        (!next.password.isEmpty() && next.password.length() < 8) || !validTimezone(next.timeZone) ||
        !validNtpServer(next.ntpServer1) || !validNtpServer(next.ntpServer2) ||
        next.brightness < -1 || next.brightness > 15) {
      request->send(400, "text/plain", "Invalid Wi-Fi, timezone, NTP or display setting.");
      return;
    }
    if (!saveSettings(next)) {
      request->send(500, "text/plain", "Failed to save configuration; check serial output.");
      return;
    }
    request->send(200, "text/plain", "Settings saved. Restarting.");
    restartAt = millis();
    restartPending = true;
  });
  // Clearing credentials resets the device into setup AP mode after reboot.
  server.on("/reset-wifi", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!fsReady || !configReadable) {
      request->send(500, "text/plain", "Configuration unavailable; check serial output.");
      return;
    }
    Settings next = settings;
    next.ssid = "";
    next.password = "";
    if (!saveSettings(next)) {
      request->send(500, "text/plain", "Failed to clear Wi-Fi credentials.");
      return;
    }
    if (LittleFS.exists("/config.bak") && !LittleFS.remove("/config.bak")) {
      Serial.println(F("[CONFIG] Cannot remove Wi-Fi credentials from configuration backup"));
      request->send(500, "text/plain", "Credentials cleared from active configuration, but the old backup could not be removed.");
      return;
    }
    settings = next;
    request->send(200, "text/plain", "Wi-Fi credentials cleared. Rebooting into AP mode.");
    restartAt = millis();
    restartPending = true;
  });
  server.onNotFound([](AsyncWebServerRequest *request) {
    if (apMode) request->redirect("http://192.168.4.1/");
    else request->send(404, "text/plain", "Not found");
  });
  server.begin();
}

// Display update owns the LED clock, timer, and queued notification state.
// It runs from loop() and uses MD_Parola animation callbacks for nonblocking
// scrolling and warning frames.
void updateDisplay() {
  enum class NotificationKind { Text, Sensor, Wifi, Offline };
  struct Notification {
    NotificationKind kind;
    char text[48];
    Notification *next;
  };
  // Wi-Fi and offline icons provide animated display warning frames.
  static const char *const WIFI_SIGNAL[] = {
    "\xC1", "\xC2", "\xC3", "\xC1",
    "\xC0", "\xC1", "\xC0", "\xC1", "\xC0", "\xC1", "\xC0", "\xC1", "\xC0", "\xC1"
  };
  static const char *const OFFLINE_SIGNAL[] = {
    "\xC7", "\xC0", "\xC7", "\xC0", "\xC7", "\xC0", "\xC7", "\xC0", "\xC7", "\xC0"
  };
  // Separate regular and event queues keep IP messages ahead of climate
  // notifications and periodic Wi-Fi warnings.
  static Notification *head = nullptr;
  static Notification *tail = nullptr;
  static Notification *eventHead = nullptr;
  static Notification *eventTail = nullptr;
  static Notification *active = nullptr;
  static unsigned long lastRound = millis();
  static unsigned long scheduledInterval = 0;
  static unsigned long lastClockUpdate = 0;
  static unsigned long frameStarted = 0;
  static size_t warningFrame = 0;
  static bool secondRound = false;
  static char clockText[16] = "";
  static char timerText[16] = "";
  static bool clockVisible = false;
  static bool timerDisplayActive = false;
  static bool timerNeedsRedraw = false;
  static uint32_t lastTimerSeconds = UINT32_MAX;
  static bool lastTimerInvert = false;
  static bool wasLowPower = false;

  // Queue a notification once, then place it in a normal or priority queue.
  auto enqueue = [&](NotificationKind kind, const char *text, bool event) {
    Notification *item = new (std::nothrow) Notification;
    if (!item) {
      Serial.println(F("[DISPLAY] Cannot queue notification: out of memory"));
      return false;
    }
    item->kind = kind;
    strlcpy(item->text, text, sizeof(item->text));
    item->next = nullptr;
    Notification *&queueHead = event ? eventHead : head;
    Notification *&queueTail = event ? eventTail : tail;
    if (queueTail) queueTail->next = item;
    else queueHead = item;
    queueTail = item;
    return true;
  };

  // Format the local clock or an AP-mode flashing placeholder.
  auto showClock = [&]() {
    char text[sizeof(clockText)];
    time_t now = time(nullptr);
    if (!lowPowerMode && apMode && (millis() / AP_CLOCK_FLASH_INTERVAL) % 2 != 0) {
      strlcpy(text, " ", sizeof(text));
    } else if (now < 1577836800) {
      strlcpy(text, "--:--", sizeof(text));
    } else {
      struct tm local;
      localtime_r(&now, &local);
      int hour = local.tm_hour;
      if (settings.twelveHourToggle) {
        hour %= 12;
        if (hour == 0) hour = 12;
      }
      char colon = !lowPowerMode && settings.colonBlinkEnabled && (local.tm_sec % 2) ? ' ' : ':';
      snprintf(text, sizeof(text), "%02d%c%02d", hour, colon, local.tm_min);
    }
    if (!clockVisible || strcmp(text, clockText) != 0) {
      strlcpy(clockText, text, sizeof(clockText));
      display.displayText(clockText, PA_CENTER, lowPowerMode ? 0 : 80, 0, PA_NO_EFFECT, PA_NO_EFFECT);
      clockVisible = true;
    }
  };

  if (lowPowerMode) {
    if (!wasLowPower) {
      delete active;
      active = nullptr;
      while (head) {
        Notification *next = head->next;
        delete head;
        head = next;
      }
      while (eventHead) {
        Notification *next = eventHead->next;
        delete eventHead;
        eventHead = next;
      }
      tail = eventTail = nullptr;
      ipNotificationPending = false;
      timerDisplayActive = timerNeedsRedraw = false;
      display.setInvert(false);
      display.setCharSpacing(1);
      clockVisible = false;
      wasLowPower = true;
    }
    showClock();
    while (!display.displayAnimate()) {}
    return;
  }
  if (wasLowPower) {
    wasLowPower = false;
    lastRound = millis();
    clockVisible = false;
  }

  // Show a newly assigned IP address once as a priority event.
  if (ipNotificationPending && enqueue(NotificationKind::Text, ipText, true)) {
    ipNotificationPending = false;
  }

  // Advance timer completion and automatically clear an expired timer.
  unsigned long now = millis();
  if (countdownTimer.running && timerRemainingSeconds() == 0) completeTimer(now);
  if (countdownTimer.completed && now - countdownTimer.completedAt >= 10000UL) {
    countdownTimer = CountdownTimer{};
  }

  // Periodic scheduler queues temperature, humidity, weak-Wi-Fi, and
  // offline notifications at the configured interval.
  unsigned long interval = static_cast<unsigned long>(settings.notificationInterval) * 1000UL;
  if (interval != scheduledInterval) {
    scheduledInterval = interval;
    lastRound = now;
  }
  while (now - lastRound >= interval) {
    lastRound += interval;
    secondRound = !secondRound;
    if (sensorAvailable) {
      char text[16];
      if (settings.showTemperature) {
        snprintf(text, sizeof(text), "%dC", static_cast<int>(roundf(temperatureC)));
        enqueue(NotificationKind::Sensor, text, false);
      }
      if (settings.showHumidity) {
        snprintf(text, sizeof(text), "%d%%", static_cast<int>(roundf(humidity)));
        enqueue(NotificationKind::Sensor, text, false);
      }
    }
    if (!secondRound) {
      if (WiFi.status() == WL_CONNECTED) {
        long rssi = WiFi.RSSI();
        Serial.printf("[WIFI] Connected to %s, RSSI: %ld dBm\n", WiFi.SSID().c_str(), rssi);
        if (rssi <= WEAK_RSSI_DBM) enqueue(NotificationKind::Wifi, "", false);
        if (pingFailed) enqueue(NotificationKind::Offline, "", false);
      }
    }
  }

  // Timer display takes priority over clock and notification output.
  bool showTimer = countdownTimer.active && countdownTimer.visible;
  if (showTimer) {
    if (!timerDisplayActive) {
      timerDisplayActive = true;
      timerNeedsRedraw = active != nullptr;
      display.setCharSpacing(1);
      display.setInvert(false);
      clockVisible = false;
      lastTimerSeconds = UINT32_MAX;
      lastTimerInvert = false;
    }

    uint32_t remaining = timerRemainingSeconds();
    bool invert = countdownTimer.completed && ((now - countdownTimer.completedAt) / 500UL) % 2 == 0;
    if (remaining != lastTimerSeconds || invert != lastTimerInvert) {
      uint32_t hours = remaining / 3600UL;
      uint32_t minutes = (remaining / 60UL) % 60UL;
      uint32_t seconds = remaining % 60UL;
      snprintf(timerText, sizeof(timerText), "%lu:%02lu:%02lu",
               static_cast<unsigned long>(hours),
               static_cast<unsigned long>(minutes),
               static_cast<unsigned long>(seconds));
      display.setInvert(invert);
      display.displayText(timerText, PA_CENTER, 80, 0, PA_NO_EFFECT, PA_NO_EFFECT);
      lastTimerSeconds = remaining;
      lastTimerInvert = invert;
    }
    display.displayAnimate();
    return;
  }

  if (timerDisplayActive) {
    timerDisplayActive = false;
    display.setInvert(false);
    display.setCharSpacing(1);
    display.displayClear();
    clockVisible = false;
    timerNeedsRedraw = active != nullptr;
    frameStarted = now;
  }

  // Redraw the active notification after a timer or mode transition.
  if (active && timerNeedsRedraw) {
    if (active->kind == NotificationKind::Sensor) {
      display.displayClear();
      display.displayText(active->text, PA_CENTER, 30, SENSOR_NOTIFICATION_PAUSE, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
    } else if (active->kind == NotificationKind::Text) {
      display.displayText(active->text, PA_LEFT, 30, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
    } else {
      const char *const *frames = active->kind == NotificationKind::Wifi ? WIFI_SIGNAL : OFFLINE_SIGNAL;
      display.displayText(frames[warningFrame], PA_CENTER, 80, 0, PA_NO_EFFECT, PA_NO_EFFECT);
    }
    timerNeedsRedraw = false;
  }

  // Animate the current notification and advance it when it finishes.
  if (active) {
    if (active->kind == NotificationKind::Text || active->kind == NotificationKind::Sensor) {
      if (display.displayAnimate()) {
        delete active;
        active = nullptr;
      }
    } else {
      const bool wifi = active->kind == NotificationKind::Wifi;
      const char *const *frames = wifi ? WIFI_SIGNAL : OFFLINE_SIGNAL;
      size_t count = wifi ? sizeof(WIFI_SIGNAL) / sizeof(WIFI_SIGNAL[0])
                          : sizeof(OFFLINE_SIGNAL) / sizeof(OFFLINE_SIGNAL[0]);
      unsigned long duration = wifi ? WIFI_FRAME_DURATION : OFFLINE_FRAME_DURATION;
      display.displayAnimate();
      if (now - frameStarted >= duration) {
        frameStarted = now;
        if (++warningFrame == count) {
          delete active;
          active = nullptr;
        } else {
          display.displayText(frames[warningFrame], PA_CENTER, 80, 0, PA_NO_EFFECT, PA_NO_EFFECT);
        }
      }
    }
  }

  // Dequeue the next priority/normal notification, or return to clock mode.
  if (!active && (eventHead || head)) {
    if (eventHead) {
      active = eventHead;
      eventHead = eventHead->next;
      if (!eventHead) eventTail = nullptr;
    } else {
      active = head;
      head = head->next;
      if (!head) tail = nullptr;
    }
    clockVisible = false;
    if (active->kind == NotificationKind::Sensor) {
      display.displayClear();
      display.displayText(active->text, PA_CENTER, 30, SENSOR_NOTIFICATION_PAUSE, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
    } else if (active->kind == NotificationKind::Text) {
      display.displayText(active->text, PA_LEFT, 30, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
    } else {
      warningFrame = 0;
      frameStarted = now;
      const char *frame = active->kind == NotificationKind::Wifi ? WIFI_SIGNAL[0] : OFFLINE_SIGNAL[0];
      display.displayText(frame, PA_CENTER, 80, 0, PA_NO_EFFECT, PA_NO_EFFECT);
    }
  } else if (!active && (!clockVisible || now - lastClockUpdate >= 250)) {
    lastClockUpdate = now;
    showClock();
  }
  if (!active) display.displayAnimate();
}

// Arduino setup initializes serial, storage, settings, GPIO/I2C pins,
// Wi-Fi, sensor timing, and the LED display/web server once at boot.
void setup() {
  Serial.begin(115200);
  delay(300);
  fsReady = LittleFS.begin(false);
  if (!fsReady) Serial.println(F("[FS] Mount failed; upload LittleFS without erasing settings"));
  else configReadable = loadSettings();

  Preferences pins;
  if (!pins.begin("pins", true)) Serial.println(F("[PINS] Cannot read saved pins; using defaults"));
  int clk = pins.getInt("clk", DEFAULT_CLK);
  int cs = pins.getInt("cs", DEFAULT_CS);
  int data = pins.getInt("data", DEFAULT_DATA);
  int sda = pins.getInt("sht_sda", DEFAULT_SDA);
  int scl = pins.getInt("sht_scl", DEFAULT_SCL);
  pins.end();
  if (clk < 0 || cs < 0 || data < 0 || sda < 0 || scl < 0) {
    Serial.println(F("[PINS] Invalid saved pins; using defaults"));
    clk = DEFAULT_CLK; cs = DEFAULT_CS; data = DEFAULT_DATA;
    sda = DEFAULT_SDA; scl = DEFAULT_SCL;
  }
  lowPowerButtonAvailable = clk != LOW_POWER_BUTTON && cs != LOW_POWER_BUTTON &&
                            data != LOW_POWER_BUTTON && sda != LOW_POWER_BUTTON &&
                            scl != LOW_POWER_BUTTON;
  if (lowPowerButtonAvailable) pinMode(LOW_POWER_BUTTON, INPUT_PULLUP);
  else Serial.println(F("[POWER] GPIO 0 is in use; low-power mode is unavailable"));
  Wire.begin(sda, scl);
  lastSensorRead = millis() - SENSOR_INTERVAL;
  new (&display) MD_Parola(MD_MAX72XX::FC16_HW, data, clk, cs, 5);
  display.begin();
  display.setFont(eight_bit);
  display.addChar(0xC0, blankIcon);
  display.setCharSpacing(1);
  display.setIntensity(settings.brightness < 0 ? 0 : settings.brightness);
  display.displayShutdown(settings.brightness < 0);
  display.setZoneEffect(0, settings.flipDisplay, PA_FLIP_UD);
  display.setZoneEffect(0, settings.flipDisplay, PA_FLIP_LR);

  setenv("TZ", getPosix(settings.timeZone.c_str()), 1);
  tzset();
  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.mode(WIFI_STA);
  printNearbyAccessPoints();
  if (settings.ssid.isEmpty()) {
    startAccessPoint();
  } else {
    WiFi.setHostname(settings.hostname.c_str());
    WiFi.begin(settings.ssid.c_str(), settings.password.c_str());
    lastWifiAttempt = millis();
  }
  setupWebServer();
}

void resumeNormalMode() {
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  gpio_wakeup_disable(LOW_POWER_BUTTON);
  lowPowerMode = false;
  networkWasConnected = false;
  if (!WiFi.mode(WIFI_STA)) {
    Serial.println(F("[POWER] Cannot restart Wi-Fi"));
    return;
  }
  if (restoreAccessPoint || settings.ssid.isEmpty()) {
    startAccessPoint();
  }
  if (!settings.ssid.isEmpty()) {
    WiFi.setHostname(settings.hostname.c_str());
    WiFi.begin(settings.ssid.c_str(), settings.password.c_str());
    lastWifiAttempt = millis();
  }
  lastSensorRead = millis() - SENSOR_INTERVAL;
  Serial.println(F("[POWER] Normal mode resumed"));
}

void enterLowPowerMode() {
  if (digitalRead(LOW_POWER_BUTTON) == LOW) {
    Serial.println(F("[POWER] Button pressed; low-power request cancelled"));
    return;
  }
  esp_err_t error = gpio_wakeup_enable(LOW_POWER_BUTTON, GPIO_INTR_LOW_LEVEL);
  if (error == ESP_OK) error = esp_sleep_enable_gpio_wakeup();
  if (error != ESP_OK) {
    Serial.printf("[POWER] Cannot enable GPIO wakeup: %s\n", esp_err_to_name(error));
    gpio_wakeup_disable(LOW_POWER_BUTTON);
    return;
  }
  if (pingSession) {
    esp_ping_stop(pingSession);
    esp_ping_delete_session(pingSession);
    pingSession = nullptr;
  }
  if (mdnsRunning) MDNS.end();
  mdnsRunning = false;
  restoreAccessPoint = apMode;
  if (apMode) dnsServer.stop();
  apMode = false;
  if (esp_sntp_enabled()) esp_sntp_stop();
  if (!WiFi.mode(WIFI_OFF)) {
    Serial.println(F("[POWER] Cannot turn Wi-Fi off"));
    resumeNormalMode();
    return;
  }
  networkWasConnected = false;
  countdownTimer = CountdownTimer{};
  lowPowerMode = true;
  Serial.println(F("[POWER] Low-power mode; press GPIO 0 to exit"));
}

void sleepUntilNextMinute() {
  if (digitalRead(LOW_POWER_BUTTON) == LOW) {
    resumeNormalMode();
    return;
  }
  struct timeval now;
  gettimeofday(&now, nullptr);
  uint64_t delayUs = (60 - now.tv_sec % 60) * 1000000ULL - now.tv_usec;
  if (delayUs < 20000) {
    delay((delayUs + 999) / 1000 + 1);
    return;
  }
  esp_err_t error = esp_sleep_enable_timer_wakeup(delayUs);
  if (error == ESP_OK) {
    error = esp_light_sleep_start();
  }
  if (error == ESP_ERR_SLEEP_TOO_SHORT_SLEEP_DURATION) {
    delay(20);
  } else if (error != ESP_OK && digitalRead(LOW_POWER_BUTTON) == LOW) {
    resumeNormalMode();
  } else if (error != ESP_OK) {
    Serial.printf("[POWER] Light sleep failed: %s\n", esp_err_to_name(error));
    resumeNormalMode();
  } else if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO ||
             digitalRead(LOW_POWER_BUTTON) == LOW) {
    resumeNormalMode();
  }
}

// Arduino loop handles delayed restart, network state, sensor polling,
// display updates, and a short cooperative delay.
void loop() {
  if (restartPending && millis() - restartAt >= 1500) ESP.restart();
  if (lowPowerRequested.load() && millis() - lowPowerRequestedAt.load() >= 1500) {
    lowPowerRequested.store(false);
    enterLowPowerMode();
  }
  if (lowPowerMode) {
    updateDisplay();
    sleepUntilNextMinute();
    return;
  }
  updateNetwork();
  updateSensor();
  updateDisplay();
  delay(10);
}
