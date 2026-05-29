/*
  CastleWeatherRLCD.ino

  Standalone weather + forecast drift + evaporation logger for:
  Waveshare ESP32-S3-RLCD-4.2 / ESP32-S3-RLCD-4.2-EN
  4.2 inch black/white reflective LCD, ST7305/ST7306 class controller.

  Target site: 5707 W Castle Dr, Boise, Idaho.
  Primary forecast feed: Open-Meteo /v1/forecast, no API key.
  Storage: onboard TF/microSD card, FAT32, SDMMC 1-bit.

  Required Arduino libraries:
    - ArduinoJson by Benoit Blanchon
    - Adafruit SHTC3 Library
    - Adafruit BusIO
    - ST7305_MonoTFT_Library by FT-tele

  Arduino board settings:
    - Board: ESP32S3 Dev Module or equivalent
    - USB CDC On Boot: Enabled
    - PSRAM: OPI PSRAM / Enabled
    - Flash: 16MB if available
    - Partition: any app partition large enough for HTTPS + JSON
*/

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <SD_MMC.h>
#include <SPI.h>
#include <Wire.h>
#include <time.h>
#include <math.h>
#include <Adafruit_SHTC3.h>

#define PANEL_4P2
#include <ST7305_4p2_BW_DisplayDriver.h>
#include <U8g2_for_ST73XX.h>
#include <u8g2_fonts.h>

#ifndef CASTLE_ROTATION
// 4.2-inch RLCD native memory is 300x400. The dashboard is rendered as
// a 400x300 landscape canvas and rotated into native coordinates.
// 0 and 1 are opposite landscape orientations. Change only this flag if
// your panel is upside down.
#define CASTLE_ROTATION 1
#endif

// --------------------------- Board pins ---------------------------
// Display pins from Waveshare/ESPHome pinout for ESP32-S3-RLCD-4.2.
static constexpr int LCD_DC    = 5;
static constexpr int LCD_RST   = 41;
static constexpr int LCD_CS    = 40;
static constexpr int LCD_SCLK  = 11;
static constexpr int LCD_MOSI  = 12;

// I2C bus shared by PCF85063/SHTC3/audio devices.
static constexpr int I2C_SDA   = 13;
static constexpr int I2C_SCL   = 14;

// SDMMC 1-bit pins from Zephyr board pinctrl / Waveshare schematic.
static constexpr int SD_CMD    = 21;
static constexpr int SD_CLK    = 38;
static constexpr int SD_D0     = 39;

static constexpr int KEY_PIN   = 18;   // Active low user KEY button.
static constexpr int BAT_ADC   = 4;    // Battery divider ADC.

// --------------------------- Defaults ---------------------------
struct AppConfig {
  String wifiSsid = "NETGEAR-5G-2";    // Primary network. Leave password empty for open network.
  String wifiPassword = "";
  String fallbackWifiSsid = "riverhouse";
  String fallbackWifiPassword = "brookct2017";
  bool apEnabled = true;
  String apSsid = "CastleWeather";
  String apPassword = "castleweather"; // 8+ chars; set blank on SD for open AP.
  bool webEnabled = true;
  String webHostname = "castle-weather";
  String address  = "5707 W Castle Dr, Boise, ID 83703";
  double latitude = 43.665000;
  double longitude = -116.258000;
  String timezone = "America/Boise";
  String tzRule = "MST7MDT,M3.2.0,M11.1.0";
  uint32_t pollMinutes = 30;
  uint32_t displayMinutes = 5;
  bool gardenApiEnabled = true;
  String gardenApiBase = "https://garden-controller-896690a38ea4.herokuapp.com";
  String gardenStatePath = "/gui/state"; // GUI JSON endpoint; requires Basic Authorization on this Heroku app.
  String gardenAuthHeader = "Basic TUlDSEFFTDpTQU5DVFVBUlk="; // Full Authorization header value. Move to SD config before publishing.
  String gardenRefererPath = "/gui";
  String gardenApiToken = "";          // Optional x-api-token for /api/* endpoints. GUI state uses gardenAuthHeader.
  String gardenDeviceId = "garden-relay-6";
  uint32_t gardenPollSeconds = 60;      // Source-of-truth activity poll; do not infer runtime from schedule.
  uint32_t gardenScheduleRefreshMinutes = 30;
  float cropKc = 1.00f;                // crop coefficient for bed/garden estimate.
  float openWaterFactor = 1.05f;        // explicit estimate: open water evap = ET0 * factor.
  float irrigationEfficiency = 0.80f;   // gross water = net / efficiency.
  float displayAreaSqFt = 100.0f;       // gallons estimate basis.
};

AppConfig cfg;

static constexpr byte DNS_PORT = 53;
WebServer webServer(80);
DNSServer dnsServer;
bool apOK = false;
bool webOK = false;
bool pendingNetworkRestart = false;
uint32_t pendingNetworkRestartAt = 0;

// JSON capacity: keep enough headroom for a 7-day hourly Open-Meteo response.
// Enable PSRAM in the Arduino board menu.
static constexpr size_t JSON_CAPACITY = 380 * 1024;

SPIClass displaySPI(FSPI);
ST7305_4p2_BW_DisplayDriver lcd(LCD_DC, LCD_RST, LCD_CS, LCD_SCLK, LCD_MOSI, displaySPI);
U8G2_FOR_ST73XX u8g2;
Adafruit_SHTC3 shtc3;

bool sdOK = false;
bool shtcOK = false;
bool wifiOK = false;
String lastStatus = "booting";
String lastIssueLocal = "";
String lastRawPath = "";
uint32_t successfulFetches = 0;
uint32_t failedFetches = 0;
uint32_t lastPollMs = 0;
uint32_t lastDisplayMs = 0;
int lastClockMinuteKey = -1;

struct Summary {
  bool valid = false;
  String issueLocal;
  String currentTime;
  float tempF = NAN;
  float apparentF = NAN;
  float rh = NAN;
  float dewF = NAN;
  float windMph = NAN;
  float gustMph = NAN;
  float precipNowIn = NAN;
  int weatherCode = -1;
  float localTempF = NAN;
  float localRh = NAN;
  float batteryV = NAN;
  float et0_24_in = 0;
  float et0_72_in = 0;
  float et0_7d_in = 0;
  float openWater24_in = 0;
  float cropNeed24_in = 0;
  float precip24_in = 0;
  float precip72_in = 0;
  float netDeficit24_in = 0;
  float grossIrrigation24_in = 0;
  float gallonsPerArea24 = 0;
  String today;
  float dayHighF = NAN;
  float dayLowF = NAN;
  float dayPrecipIn = NAN;
  float dayEt0In = NAN;
  float pressureInHg = NAN;
  float visibilityMi = NAN;
  float uvIndex = NAN;
  float precipProbPct = NAN;
  String sunrise = "--:--";
  String sunset = "--:--";
};

struct DayForecast {
  String dow = "--";
  int code = -1;
  float highF = NAN;
  float lowF = NAN;
  float precipProb = NAN;
};

struct GraphModel {
  bool valid = false;
  int n = 0;
  float tempF[48];
  float precipProb[48];
  float precipIn[48];
  float windMph[48];
  float et0In[48];
  String hour[48];
};

Summary latest;
DayForecast dailyCards[5];
GraphModel graph;

static constexpr int MAX_WATER_SCHEDULES = 32;

struct WaterSchedule {
  bool valid = false;
  int id = -1;
  int channel = 0;
  String zone = "";
  bool enabled = true;
  String startTime = "--:--";
  int durationSeconds = 0;
};

struct ActiveWaterRun {
  bool active = false;
  String key = "";
  String label = "";
  int channel = 0;
  bool manual = false;
  int remainingSeconds = -1;
  int durationSeconds = 0;
  String source = "";
  String schedule = "";
};

struct WaterState {
  bool valid = false;
  bool apiOK = false;
  bool active = false;
  String lastPollLocal = "";
  String serverTime = "";
  String status = "not polled";
  String deviceId = "";
  int activeCount = 0;
  ActiveWaterRun runs[8];
  int scheduleCount = 0;
  WaterSchedule schedules[MAX_WATER_SCHEDULES];
  int consecutiveFails = 0;
};

WaterState watering;
uint32_t lastWaterPollMs = 0;
String activeWaterKeys[8];
String activeWaterLabels[8];
String activeWaterStarts[8];
String activeWaterSources[8];
uint32_t activeWaterStartMs[8];
int activeWaterCount = 0;
String lastScheduleSignature = "";
bool displayedWateringScreen = false;

// --------------------------- Utility ---------------------------
String two(int v) { return v < 10 ? "0" + String(v) : String(v); }

String nowIsoLocal() {
  struct tm t;
  if (!getLocalTime(&t, 1000)) return String("1970-01-01T00:00:00");
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &t);
  return String(buf);
}

String todayString() {
  struct tm t;
  if (!getLocalTime(&t, 1000)) return String("1970-01-01");
  char buf[16];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &t);
  return String(buf);
}

String timeForFile() {
  struct tm t;
  if (!getLocalTime(&t, 1000)) return String("000000");
  char buf[16];
  strftime(buf, sizeof(buf), "%H%M%S", &t);
  return String(buf);
}

String csvEscape(const String &s) {
  bool need = s.indexOf(',') >= 0 || s.indexOf('"') >= 0 || s.indexOf('\n') >= 0;
  if (!need) return s;
  String out = "\"";
  for (size_t i = 0; i < s.length(); i++) {
    if (s[i] == '"') out += "\"\"";
    else out += s[i];
  }
  out += "\"";
  return out;
}

String jsonEscape(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out += c;
  }
  return out;
}

String f1(float v) { return isnan(v) ? String("--") : String(v, 1); }
String f2(float v) { return isnan(v) ? String("--") : String(v, 2); }
String f3(float v) { return isnan(v) ? String("--") : String(v, 3); }
String jsonNum(float v, int decimals = 2);

float inToGal(float inches, float sqFt) {
  // 1 inch over 1 ft^2 = 0.623 gallons.
  return inches * sqFt * 0.623f;
}

float readBatteryVoltage() {
  analogReadResolution(12);
  int raw = analogRead(BAT_ADC);
  float adcV = (raw / 4095.0f) * 3.3f;
  // Schematic uses a divider; this scale is approximate. Calibrate with a meter.
  return adcV * 2.0f;
}

void setStatus(const String &s) {
  lastStatus = s;
  Serial.println("[STATUS] " + s);
}

void waterLog(const String &s) {
  Serial.println("[WATER] " + s);
}

void ensureDir(const char *path) {
  if (!sdOK) return;
  if (!SD_MMC.exists(path)) SD_MMC.mkdir(path);
}

void ensureDirs() {
  ensureDir("/weather");
  ensureDir("/weather/raw");
  ensureDir("/weather/logs");
  ensureDir("/weather/ml");
  ensureDir("/weather/obs");
  ensureDir("/weather/state");
  ensureDir("/weather/watering");
  ensureDir("/weather/watering/logs");
  ensureDir("/weather/watering/debug");
  ensureDir("/weather/web");
}

bool appendFile(const char *path, const String &data) {
  if (!sdOK) return false;
  File f = SD_MMC.open(path, FILE_APPEND);
  if (!f) return false;
  size_t n = f.print(data);
  f.close();
  return n == data.length();
}

bool writeFile(const char *path, const String &data) {
  if (!sdOK) return false;
  File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) return false;
  size_t n = f.print(data);
  f.close();
  return n == data.length();
}

String readFileString(const char *path, size_t maxBytes = 1024 * 1024) {
  if (!sdOK || !SD_MMC.exists(path)) return "";
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return "";
  String out;
  out.reserve(min((size_t)f.size(), maxBytes));
  while (f.available() && out.length() < maxBytes) out += char(f.read());
  f.close();
  return out;
}

void ensureCsvHeader(const char *path, const String &header) {
  if (!sdOK) return;
  if (!SD_MMC.exists(path)) appendFile(path, header + "\n");
}

// --------------------------- Config ---------------------------
void writeDefaultConfigIfMissing() {
  if (!sdOK || SD_MMC.exists("/weather/config.json")) return;
  String s;
  s += "{\n";
  s += "  \"wifi_ssid\": \"NETGEAR-5G-2\",\n";
  s += "  \"wifi_password\": \"\",\n";
  s += "  \"fallback_wifi_ssid\": \"riverhouse\",\n";
  s += "  \"fallback_wifi_password\": \"brookct2017\",\n";
  s += "  \"ap_enabled\": true,\n";
  s += "  \"ap_ssid\": \"CastleWeather\",\n";
  s += "  \"ap_password\": \"castleweather\",\n";
  s += "  \"web_enabled\": true,\n";
  s += "  \"web_hostname\": \"castle-weather\",\n";
  s += "  \"address\": \"5707 W Castle Dr, Boise, ID 83703\",\n";
  s += "  \"latitude\": 43.665000,\n";
  s += "  \"longitude\": -116.258000,\n";
  s += "  \"timezone\": \"America/Boise\",\n";
  s += "  \"tz_rule\": \"MST7MDT,M3.2.0,M11.1.0\",\n";
  s += "  \"poll_minutes\": 30,\n";
  s += "  \"display_minutes\": 5,\n";
  s += "  \"garden_api_enabled\": true,\n";
  s += "  \"garden_api_base\": \"https://garden-controller-896690a38ea4.herokuapp.com\",\n";
  s += "  \"garden_state_path\": \"/gui/state\",\n";
  s += "  \"garden_auth_header\": \"Basic TUlDSEFFTDpTQU5DVFVBUlk=\",\n";
  s += "  \"garden_referer_path\": \"/gui\",\n";
  s += "  \"garden_api_token\": \"\",\n";
  s += "  \"garden_device_id\": \"garden-relay-6\",\n";
  s += "  \"garden_poll_seconds\": 60,\n";
  s += "  \"garden_schedule_refresh_minutes\": 30,\n";
  s += "  \"crop_kc\": 1.0,\n";
  s += "  \"open_water_factor\": 1.05,\n";
  s += "  \"irrigation_efficiency\": 0.80,\n";
  s += "  \"display_area_sqft\": 100.0\n";
  s += "}\n";
  writeFile("/weather/config.json", s);
}

void loadConfig() {
  if (!sdOK || !SD_MMC.exists("/weather/config.json")) return;
  String body = readFileString("/weather/config.json", 4096);
  DynamicJsonDocument doc(6144);
  DeserializationError err = deserializeJson(doc, body);
  if (err) {
    setStatus("config parse failed; using defaults");
    return;
  }
  cfg.wifiSsid = doc["wifi_ssid"] | cfg.wifiSsid;
  cfg.wifiPassword = doc["wifi_password"] | cfg.wifiPassword;
  cfg.fallbackWifiSsid = doc["fallback_wifi_ssid"] | cfg.fallbackWifiSsid;
  cfg.fallbackWifiPassword = doc["fallback_wifi_password"] | cfg.fallbackWifiPassword;
  cfg.apEnabled = doc["ap_enabled"] | cfg.apEnabled;
  cfg.apSsid = doc["ap_ssid"] | cfg.apSsid;
  cfg.apPassword = doc["ap_password"] | cfg.apPassword;
  cfg.webEnabled = doc["web_enabled"] | cfg.webEnabled;
  cfg.webHostname = doc["web_hostname"] | cfg.webHostname;
  cfg.address = doc["address"] | cfg.address;
  cfg.latitude = doc["latitude"] | cfg.latitude;
  cfg.longitude = doc["longitude"] | cfg.longitude;
  cfg.timezone = doc["timezone"] | cfg.timezone;
  cfg.tzRule = doc["tz_rule"] | cfg.tzRule;
  cfg.pollMinutes = doc["poll_minutes"] | cfg.pollMinutes;
  cfg.displayMinutes = doc["display_minutes"] | cfg.displayMinutes;
  cfg.gardenApiEnabled = doc["garden_api_enabled"] | cfg.gardenApiEnabled;
  cfg.gardenApiBase = doc["garden_api_base"] | cfg.gardenApiBase;
  cfg.gardenStatePath = doc["garden_state_path"] | cfg.gardenStatePath;
  cfg.gardenAuthHeader = doc["garden_auth_header"] | cfg.gardenAuthHeader;
  cfg.gardenRefererPath = doc["garden_referer_path"] | cfg.gardenRefererPath;
  cfg.gardenApiToken = doc["garden_api_token"] | cfg.gardenApiToken;
  cfg.gardenDeviceId = doc["garden_device_id"] | cfg.gardenDeviceId;
  cfg.gardenPollSeconds = doc["garden_poll_seconds"] | cfg.gardenPollSeconds;
  cfg.gardenScheduleRefreshMinutes = doc["garden_schedule_refresh_minutes"] | cfg.gardenScheduleRefreshMinutes;
  cfg.cropKc = doc["crop_kc"] | cfg.cropKc;
  cfg.openWaterFactor = doc["open_water_factor"] | cfg.openWaterFactor;
  cfg.irrigationEfficiency = doc["irrigation_efficiency"] | cfg.irrigationEfficiency;
  cfg.displayAreaSqFt = doc["display_area_sqft"] | cfg.displayAreaSqFt;
}

// --------------------------- Display ---------------------------
static constexpr int DEV_W = 300;
static constexpr int DEV_H = 400;
static constexpr int LAND_W = 400;
static constexpr int LAND_H = 300;

static inline uint16_t FG() { return ST7305_COLOR_BLACK; }
static inline uint16_t BG() { return ST7305_COLOR_WHITE; }

static inline void land2dev(int x, int y, int &xd, int &yd) {
#if CASTLE_ROTATION == 0
  xd = y;
  yd = DEV_H - 1 - x;
#else
  xd = DEV_W - 1 - y;
  yd = x;
#endif
}

void setTextDefaults() {
  u8g2.setFontMode(1);                  // transparent: do not paint black boxes behind text.
  u8g2.setForegroundColor(FG());
  u8g2.setBackgroundColor(BG());
#if CASTLE_ROTATION == 0
  u8g2.setFontDirection(3);
#else
  u8g2.setFontDirection(1);
#endif
}

void clearWhite() {
  lcd.display_Inversion(false);
  lcd.clearDisplay();
  setTextDefaults();
}

void drawPointL(int x, int y, uint16_t col = ST7305_COLOR_BLACK) {
  if (x < 0 || y < 0 || x >= LAND_W || y >= LAND_H) return;
  int xd, yd;
  land2dev(x, y, xd, yd);
  lcd.writePoint(xd, yd, col);
}

void drawLineL(int x1, int y1, int x2, int y2, uint16_t col = ST7305_COLOR_BLACK) {
  int ax, ay, bx, by;
  land2dev(x1, y1, ax, ay);
  land2dev(x2, y2, bx, by);
  lcd.drawLine(ax, ay, bx, by, col);
}

void drawHLineL(int x, int y, int len, uint16_t col = ST7305_COLOR_BLACK) { drawLineL(x, y, x + len - 1, y, col); }
void drawVLineL(int x, int y, int len, uint16_t col = ST7305_COLOR_BLACK) { drawLineL(x, y, x, y + len - 1, col); }

void drawRectL(int x, int y, int w, int h, uint16_t col = ST7305_COLOR_BLACK) {
  drawLineL(x, y, x + w, y, col);
  drawLineL(x + w, y, x + w, y + h, col);
  drawLineL(x + w, y + h, x, y + h, col);
  drawLineL(x, y + h, x, y, col);
}

void drawTextL(int x, int y, const uint8_t *font, const String &s) {
  u8g2.setFont(font);
  setTextDefaults();
  int xd, yd;
  land2dev(x, y, xd, yd);
  u8g2.drawUTF8(xd, yd, s.c_str());
}

int textWidthL(const uint8_t *font, const String &s) {
  u8g2.setFont(font);
  return u8g2.getUTF8Width(s.c_str());
}

void drawTextRightL(int right, int y, const uint8_t *font, const String &s) {
  drawTextL(right - textWidthL(font, s), y, font, s);
}

void drawTextCenterL(int cx, int y, const uint8_t *font, const String &s) {
  drawTextL(cx - textWidthL(font, s) / 2, y, font, s);
}

void drawDottedHLineL(int x, int y, int len) {
  for (int i = 0; i < len; i += 3) drawPointL(x + i, y, FG());
}

void drawCircleL(int cx, int cy, int r, uint16_t col = ST7305_COLOR_BLACK) {
  int f = 1 - r;
  int ddF_x = 1;
  int ddF_y = -2 * r;
  int x = 0;
  int y = r;
  drawPointL(cx, cy + r, col); drawPointL(cx, cy - r, col);
  drawPointL(cx + r, cy, col); drawPointL(cx - r, cy, col);
  while (x < y) {
    if (f >= 0) { y--; ddF_y += 2; f += ddF_y; }
    x++; ddF_x += 2; f += ddF_x;
    drawPointL(cx + x, cy + y, col); drawPointL(cx - x, cy + y, col);
    drawPointL(cx + x, cy - y, col); drawPointL(cx - x, cy - y, col);
    drawPointL(cx + y, cy + x, col); drawPointL(cx - y, cy + x, col);
    drawPointL(cx + y, cy - x, col); drawPointL(cx - y, cy - x, col);
  }
}

void drawFilledCircleL(int cx, int cy, int r, uint16_t col = ST7305_COLOR_BLACK) {
  for (int yy = -r; yy <= r; yy++) {
    int ww = (int)sqrtf((float)(r * r - yy * yy));
    drawLineL(cx - ww, cy + yy, cx + ww, cy + yy, col);
  }
}

void drawSunIconL(int x, int y, int s) {
  int cx = x + s / 2, cy = y + s / 2;
  int r = max(3, s / 5);
  drawCircleL(cx, cy, r);
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4.0f;
    int x1 = cx + cosf(a) * (r + 3);
    int y1 = cy + sinf(a) * (r + 3);
    int x2 = cx + cosf(a) * (r + 8);
    int y2 = cy + sinf(a) * (r + 8);
    drawLineL(x1, y1, x2, y2);
  }
}

void drawCloudIconL(int x, int y, int s) {
  int baseY = y + s * 2 / 3;
  drawCircleL(x + s * 28 / 100, baseY - s * 18 / 100, s * 18 / 100);
  drawCircleL(x + s * 48 / 100, baseY - s * 26 / 100, s * 24 / 100);
  drawCircleL(x + s * 70 / 100, baseY - s * 15 / 100, s * 18 / 100);
  drawLineL(x + s * 18 / 100, baseY, x + s * 80 / 100, baseY);
  drawLineL(x + s * 14 / 100, baseY - 2, x + s * 18 / 100, baseY);
  drawLineL(x + s * 80 / 100, baseY, x + s * 86 / 100, baseY - 5);
}

void drawRainIconL(int x, int y, int s) {
  drawCloudIconL(x, y, s);
  int baseY = y + s * 72 / 100;
  for (int i = 0; i < 3; i++) {
    int rx = x + s * (30 + i * 18) / 100;
    drawLineL(rx + 3, baseY + 2, rx - 3, baseY + s / 4);
  }
}

void drawPartlyIconL(int x, int y, int s) {
  drawSunIconL(x + s / 2, y, s / 2);
  drawCloudIconL(x, y + s / 8, s);
}

void drawWindIconL(int x, int y) {
  drawLineL(x, y, x + 22, y);
  drawLineL(x + 19, y - 3, x + 24, y);
  drawLineL(x + 19, y + 3, x + 24, y);
  drawLineL(x + 4, y + 8, x + 26, y + 8);
}

void drawDropIconL(int x, int y) {
  drawLineL(x + 7, y, x + 14, y + 11);
  drawLineL(x + 7, y, x, y + 11);
  drawCircleL(x + 7, y + 12, 7);
}

void drawThermoIconL(int x, int y) {
  drawCircleL(x + 7, y + 18, 5);
  drawRectL(x + 5, y, 4, 17);
}

void drawWeatherIconL(int x, int y, int s, int code) {
  if (code == 0) drawSunIconL(x, y, s);
  else if (code >= 51 && code <= 82) drawRainIconL(x, y, s);
  else if (code >= 95) drawRainIconL(x, y, s);
  else if (code == 1 || code == 2) drawPartlyIconL(x, y, s);
  else drawCloudIconL(x, y, s);
}

String codeText(int code) {
  switch (code) {
    case 0: return "Clear";
    case 1: return "Mostly clear";
    case 2: return "Partly cloudy";
    case 3: return "Cloudy";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 61: case 63: case 65: return "Rain";
    case 66: case 67: return "Freezing rain";
    case 71: case 73: case 75: return "Snow";
    case 77: return "Snow grains";
    case 80: case 81: case 82: return "Showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunder";
    case 96: case 99: return "Thunder/hail";
    default: return "Code " + String(code);
  }
}

String niceDateLine() {
  struct tm t;
  if (!getLocalTime(&t, 200)) return latest.today.length() ? latest.today : String("--");
  char buf[40];
  strftime(buf, sizeof(buf), "%A, %B %d", &t);
  return String(buf);
}

String clockLine() {
  struct tm t;
  if (!getLocalTime(&t, 200)) return String("--:--");
  int hour12 = t.tm_hour % 12;
  if (hour12 == 0) hour12 = 12;
  return String(hour12) + ":" + two(t.tm_min) + String(t.tm_hour >= 12 ? " PM" : " AM");
}

int currentClockMinuteKey() {
  struct tm t;
  if (!getLocalTime(&t, 20)) return -1;
  return (t.tm_year * 366 + t.tm_yday) * 1440 + t.tm_hour * 60 + t.tm_min;
}

String dateShortLine() {
  struct tm t;
  if (!getLocalTime(&t, 200)) return latest.today.length() ? latest.today : String("--");
  char buf[18];
  strftime(buf, sizeof(buf), "%a %b %d", &t);
  return String(buf);
}

String timeOnly(const String &iso) {
  String hhmm;
  int p = iso.indexOf('T');
  if (p >= 0 && iso.length() >= p + 6) hhmm = iso.substring(p + 1, p + 6);
  else if (iso.length() >= 5) hhmm = iso.substring(0, 5);
  else return "--:--";
  int colon = hhmm.indexOf(':');
  if (colon <= 0) return hhmm;
  int hour = hhmm.substring(0, colon).toInt();
  int minute = hhmm.substring(colon + 1, colon + 3).toInt();
  int hour12 = hour % 12;
  if (hour12 == 0) hour12 = 12;
  return String(hour12) + ":" + two(minute) + String(hour >= 12 ? " PM" : " AM");
}

void drawMetricL(int x, int y, const String &label, const String &value, int iconKind) {
  // Compact, open metric cells: no boxes, no fills, and enough spacing to avoid collisions.
  if (iconKind == 0) drawSunIconL(x, y + 1, 17);
  else if (iconKind == 1) drawWindIconL(x, y + 11);
  else if (iconKind == 2) drawDropIconL(x + 2, y + 3);
  else if (iconKind == 3) drawThermoIconL(x + 2, y + 3);
  else drawCircleL(x + 9, y + 12, 7);

  String v = value;
  if (v.length() > 10) v = v.substring(0, 10);
  drawTextL(x + 24, y + 8, u8g2_font_5x8_tf, label);
  drawTextL(x + 24, y + 23, u8g2_font_6x10_tf, v);
}

void drawForecastCardL(int x, int y, const DayForecast &d) {
  // Narrow 5-day strip. Kept deliberately sparse so it does not crowd the hero area.
  drawTextCenterL(x + 16, y + 8, u8g2_font_5x8_tf, d.dow);
  drawWeatherIconL(x + 4, y + 13, 24, d.code);
  String hl = String((int)roundf(d.highF)) + "/" + String((int)roundf(d.lowF));
  drawTextCenterL(x + 16, y + 48, u8g2_font_5x8_tf, hl);
  if (!isnan(d.precipProb)) drawTextCenterL(x + 16, y + 58, u8g2_font_5x8_tf, String((int)roundf(d.precipProb)) + "%");
}

void drawGraphL(int x, int y, int w, int h) {
  drawTextL(x, y - 4, u8g2_font_5x8_tf, "48H TEMP / RAIN");
  drawRectL(x, y, w, h);
  if (!graph.valid || graph.n < 2) {
    drawTextCenterL(x + w / 2, y + h / 2, u8g2_font_6x10_tf, "waiting for hourly data");
    return;
  }

  int gx0 = x + 25;
  int gy0 = y + 10;
  int gw = w - 43;
  int gh = h - 27;
  int bottom = gy0 + gh;

  for (int i = 1; i < 4; i++) drawDottedHLineL(gx0, gy0 + (gh * i) / 4, gw);

  float tMin = 999, tMax = -999;
  for (int i = 0; i < graph.n; i++) {
    if (!isnan(graph.tempF[i])) { tMin = min(tMin, graph.tempF[i]); tMax = max(tMax, graph.tempF[i]); }
  }
  if (tMin > 900 || tMax < -900 || fabsf(tMax - tMin) < 1) { tMin = latest.dayLowF - 5; tMax = latest.dayHighF + 5; }
  tMin = floorf((tMin - 3) / 5.0f) * 5.0f;
  tMax = ceilf((tMax + 3) / 5.0f) * 5.0f;

  drawTextRightL(gx0 - 3, gy0 + 5, u8g2_font_5x8_tf, String((int)tMax));
  drawTextRightL(gx0 - 3, bottom, u8g2_font_5x8_tf, String((int)tMin));
  drawTextL(x + w - 16, gy0 + 5, u8g2_font_5x8_tf, "%");
  drawTextL(x + w - 16, bottom, u8g2_font_5x8_tf, "0");

  // Thin rain probability bars. Sparse horizontal hatching keeps the display airy.
  for (int i = 0; i < graph.n; i += 2) {
    if (isnan(graph.precipProb[i])) continue;
    int px = gx0 + (i * gw) / max(1, graph.n - 1);
    int bh = (int)(constrain(graph.precipProb[i], 0.0f, 100.0f) * gh / 100.0f);
    for (int yy = bottom - bh; yy <= bottom; yy += 4) drawLineL(px, yy, min(px + 2, gx0 + gw), yy);
  }

  int lastX = -1, lastY = -1;
  for (int i = 0; i < graph.n; i++) {
    if (isnan(graph.tempF[i])) continue;
    int px = gx0 + (i * gw) / max(1, graph.n - 1);
    int py = bottom - (int)((graph.tempF[i] - tMin) * gh / max(1.0f, tMax - tMin));
    py = constrain(py, gy0, bottom);
    if (lastX >= 0) drawLineL(lastX, lastY, px, py);
    lastX = px; lastY = py;
  }

  for (int i = 0; i < graph.n; i += 12) {
    int px = gx0 + (i * gw) / max(1, graph.n - 1);
    drawLineL(px, bottom, px, bottom + 3);
    drawTextCenterL(px, bottom + 13, u8g2_font_5x8_tf, graph.hour[i]);
  }
}

void renderBootScreen(const String &line) {
  clearWhite();
  drawTextL(10, 24, u8g2_font_9x15B_tf, "Castle Weather RLCD");
  drawTextL(10, 44, u8g2_font_6x10_tf, "4.2in reflective LCD weather station");
  drawTextL(10, 68, u8g2_font_6x10_tf, line);
  drawTextL(10, 88, u8g2_font_6x10_tf, "Primary SSID: " + cfg.wifiSsid);
  drawTextL(10, 108, u8g2_font_6x10_tf, "SD: " + String(sdOK ? "OK" : "NOT READY"));
  drawTextL(10, 128, u8g2_font_6x10_tf, "Display: white background / black ink");
  lcd.display();
}

void renderMainScreen() {
  clearWhite();

  if (!latest.valid) {
    drawWeatherIconL(24, 44, 82, 2);
    drawTextL(124, 78, u8g2_font_helvB24_te, "--");
    drawTextL(185, 55, u8g2_font_9x15_tf, "F");
    drawTextRightL(392, 22, u8g2_font_10x20_tf, clockLine());
    drawTextRightL(392, 38, u8g2_font_6x10_tf, dateShortLine());
    drawTextL(24, 140, u8g2_font_7x14_tf, "Waiting for first forecast fetch");
    drawTextL(24, 160, u8g2_font_6x10_tf, lastStatus);
    drawTextL(24, 180, u8g2_font_6x10_tf, String(wifiOK ? "WiFi OK" : "WiFi not connected") + "  " + String(sdOK ? "SD OK" : "SD not ready"));
    lcd.display();
    return;
  }

  // Top-left hero: large icon and temperature, with open whitespace around it.
  drawWeatherIconL(14, 28, 78, latest.weatherCode);
  drawTextL(104, 75, u8g2_font_helvB24_te, String((int)roundf(latest.tempF)));
  drawTextL(173, 51, u8g2_font_9x15_tf, "F");
  drawTextL(105, 94, u8g2_font_7x14_tf, "Feels " + String((int)roundf(latest.apparentF)) + "F");
  drawTextL(105, 108, u8g2_font_5x8_tf, codeText(latest.weatherCode));

  // Clock replaces the former top header/location block.
  drawTextRightL(392, 20, u8g2_font_10x20_tf, clockLine());
  drawTextRightL(392, 36, u8g2_font_6x10_tf, dateShortLine());

  // Five-day forecast strip, tucked under the clock with narrower cards.
  int startX = 216;
  for (int i = 0; i < 5; i++) drawForecastCardL(startX + i * 36, 47, dailyCards[i]);

  // Subtle divider only; no large title/header consuming space.
  drawDottedHLineL(8, 120, 384);

  // Left metric area: two columns, four rows, enough vertical pitch to prevent clipping.
  drawMetricL(8,   132, "Sunrise",  timeOnly(latest.sunrise),         0);
  drawMetricL(101, 132, "Sunset",   timeOnly(latest.sunset),          0);
  drawMetricL(8,   164, "Wind",     f1(latest.windMph) + " mph",      1);
  drawMetricL(101, 164, "Humidity", f1(latest.rh) + "%",             2);
  drawMetricL(8,   196, "UV",       f1(latest.uvIndex),               0);
  drawMetricL(101, 196, "Pressure", f2(latest.pressureInHg),          4);
  drawMetricL(8,   228, "Board T",  f1(latest.localTempF) + "F",      3);
  drawMetricL(101, 228, "Board RH", f1(latest.localRh) + "%",        2);

  // Main chart panel: wider, lower, and not competing with the top forecast strip.
  drawGraphL(196, 132, 196, 119);

  // Water/irrigation strip, separated from metric/chart content.
  drawDottedHLineL(8, 262, 384);
  drawTextL(10, 274, u8g2_font_5x8_tf, "ET0 " + jsonNum(latest.et0_24_in, 3) + "in");
  drawTextL(88, 274, u8g2_font_5x8_tf, "Rain " + jsonNum(latest.precip24_in, 3) + "in");
  drawTextL(176, 274, u8g2_font_5x8_tf, "Def " + jsonNum(latest.netDeficit24_in, 3) + "in");
  drawTextL(262, 274, u8g2_font_5x8_tf, "Irr " + jsonNum(latest.grossIrrigation24_in, 3) + "in");
  drawTextL(10, 287, u8g2_font_5x8_tf, "Area " + String((int)cfg.displayAreaSqFt) + "sf = " + f1(latest.gallonsPerArea24) + " gal");
  drawTextRightL(392, 287, u8g2_font_5x8_tf, String(wifiOK ? "WiFi" : "no WiFi") + "  " + String(sdOK ? "SD" : "no SD") + "  " + String(successfulFetches) + "/" + String(failedFetches));

  lcd.display();
}


void connectWiFi();

// --------------------------- Garden controller / watering ---------------------------
String gardenApiBase() {
  String base = cfg.gardenApiBase;
  base.trim();
  while (base.endsWith("/")) base.remove(base.length() - 1);
  return base;
}

String gardenUrl(const String &path) {
  if (path.startsWith("/")) return gardenApiBase() + path;
  return gardenApiBase() + "/" + path;
}

String normalizedGardenAuthHeader() {
  String auth = cfg.gardenAuthHeader;
  auth.trim();
  if (!auth.length()) return "";
  String lower = auth;
  lower.toLowerCase();
  if (lower.startsWith("basic ") || lower.startsWith("bearer ")) return auth;
  // Allow storing only the base64 token on the SD card.
  return "Basic " + auth;
}

String gardenStatePath() {
  String path = cfg.gardenStatePath;
  path.trim();
  if (!path.length()) path = "/gui/state";
  if (!path.startsWith("/")) path = "/" + path;
  return path;
}

String gardenRefererUrl() {
  String path = cfg.gardenRefererPath;
  path.trim();
  if (!path.length()) path = "/gui";
  if (path.startsWith("http://") || path.startsWith("https://")) return path;
  if (!path.startsWith("/")) path = "/" + path;
  return gardenUrl(path);
}

String channelKey(int channel) {
  if (channel == 6) return "spigots";
  if (channel > 0) return "zone-" + String(channel);
  return "unknown";
}

String durationText(int seconds) {
  if (seconds < 0) return "--";
  int minutes = seconds / 60;
  int sec = seconds % 60;
  if (minutes >= 60) return String(minutes / 60) + "h " + String(minutes % 60) + "m";
  return String(minutes) + ":" + two(sec);
}

String scheduleLabelForChannel(const WaterState &ws, int channel) {
  for (int i = 0; i < ws.scheduleCount; i++) {
    const WaterSchedule &sch = ws.schedules[i];
    if (sch.valid && sch.enabled && sch.channel == channel) {
      return sch.zone + " " + sch.startTime + " " + String(max(1, sch.durationSeconds / 60)) + "m";
    }
  }
  if (channel == 6) return "Spigots manual/master valve";
  if (channel > 0) return "Zone " + String(channel);
  return "No matching schedule";
}

String zoneLabelForChannel(const WaterState &ws, int channel) {
  for (int i = 0; i < ws.scheduleCount; i++) {
    const WaterSchedule &sch = ws.schedules[i];
    if (sch.valid && sch.channel == channel && sch.zone.length()) return sch.zone;
  }
  if (channel == 6) return "Spigots";
  if (channel > 0) return "Zone " + String(channel);
  return "Unknown";
}

void addActiveRun(WaterState &ws, const String &key, const String &label, int channel, bool manual, int remainingSeconds, int durationSeconds, const String &source) {
  if (!key.length()) return;
  for (int i = 0; i < ws.activeCount; i++) {
    if (ws.runs[i].key == key) {
      if (ws.runs[i].remainingSeconds < 0 && remainingSeconds >= 0) ws.runs[i].remainingSeconds = remainingSeconds;
      if (!ws.runs[i].source.length()) ws.runs[i].source = source;
      ws.runs[i].manual = ws.runs[i].manual || manual;
      return;
    }
  }
  if (ws.activeCount >= 8) return;
  ActiveWaterRun &r = ws.runs[ws.activeCount++];
  r.active = true;
  r.key = key;
  r.label = label.length() ? label : zoneLabelForChannel(ws, channel);
  r.channel = channel;
  r.manual = manual;
  r.remainingSeconds = remainingSeconds;
  r.durationSeconds = durationSeconds;
  r.source = source;
  r.schedule = scheduleLabelForChannel(ws, channel);
  ws.active = true;
}

void parseScheduleArray(JsonArray arr, WaterState &ws) {
  if (arr.isNull()) return;
  for (JsonObject schObj : arr) {
    if (ws.scheduleCount >= MAX_WATER_SCHEDULES) return;
    int channel = schObj["channel"] | 0;
    if (channel <= 0) continue;
    WaterSchedule &sch = ws.schedules[ws.scheduleCount++];
    sch.valid = true;
    sch.id = schObj["id"] | (ws.scheduleCount - 1);
    sch.channel = channel;
    sch.zone = String((const char *)(schObj["zone"] | ""));
    if (!sch.zone.length()) sch.zone = channel == 6 ? "Spigots" : "Zone " + String(channel);
    sch.enabled = schObj["enabled"] | true;
    sch.startTime = String((const char *)(schObj["startTime"] | "--:--"));
    sch.durationSeconds = schObj["durationSeconds"] | 0;
  }
}

String scheduleSignature(const WaterState &ws) {
  String sig;
  for (int i = 0; i < ws.scheduleCount; i++) {
    const WaterSchedule &sch = ws.schedules[i];
    sig += String(sch.id) + ":" + String(sch.channel) + ":" + sch.zone + ":" + String(sch.enabled ? 1 : 0) + ":" + sch.startTime + ":" + String(sch.durationSeconds) + "|";
  }
  return sig;
}

bool jsonBoolValue(JsonVariant v, bool fallback = false) {
  if (v.isNull()) return fallback;
  if (v.is<bool>()) return v.as<bool>();
  if (v.is<int>()) return v.as<int>() != 0;
  if (v.is<long>()) return v.as<long>() != 0;
  if (v.is<const char*>()) {
    String s = String(v.as<const char*>());
    s.trim();
    s.toLowerCase();
    if (s == "true" || s == "on" || s == "yes" || s == "1" || s == "active" || s == "running") return true;
    if (s == "false" || s == "off" || s == "no" || s == "0" || s == "inactive" || s == "stopped") return false;
  }
  return fallback;
}

int jsonIntValue(JsonVariant v, int fallback = 0) {
  if (v.isNull()) return fallback;
  if (v.is<int>()) return v.as<int>();
  if (v.is<long>()) return (int)v.as<long>();
  if (v.is<float>()) return (int)v.as<float>();
  if (v.is<double>()) return (int)v.as<double>();
  if (v.is<const char*>()) {
    String s = String(v.as<const char*>());
    s.trim();
    if (s.length()) return s.toInt();
  }
  return fallback;
}

String jsonStringValue(JsonVariant v, const char *fallback = "") {
  if (v.isNull()) return String(fallback);
  if (v.is<const char*>()) return String(v.as<const char*>());
  if (v.is<int>()) return String(v.as<int>());
  if (v.is<long>()) return String(v.as<long>());
  if (v.is<bool>()) return v.as<bool>() ? "true" : "false";
  return String(fallback);
}

bool relayStateIsOn(JsonObject relay) {
  String state = jsonStringValue(relay["state"], "off");
  state.trim();
  state.toLowerCase();
  if (state == "on" || state == "true" || state == "1" || state == "active" || state == "running") return true;
  if (jsonBoolValue(relay["relayOn"], false)) return true;
  if (jsonBoolValue(relay["on"], false)) return true;
  if (jsonBoolValue(relay["active"], false)) return true;
  return false;
}

int channelFromObject(JsonObject obj) {
  int channel = jsonIntValue(obj["channel"], 0);
  if (channel <= 0) channel = jsonIntValue(obj["relay"], 0);
  if (channel <= 0) channel = jsonIntValue(obj["relayChannel"], 0);
  if (channel <= 0) channel = jsonIntValue(obj["zone"], 0);
  if (channel <= 0) {
    int zoneIndex = jsonIntValue(obj["zoneIndex"], -1);
    if (zoneIndex >= 0) channel = zoneIndex + 1;
  }
  return channel;
}

String labelFromRunObject(const WaterState &ws, JsonObject obj, int channel) {
  String explicitZone = jsonStringValue(obj["zoneName"], "");
  if (!explicitZone.length()) explicitZone = jsonStringValue(obj["zoneLabel"], "");
  if (!explicitZone.length()) explicitZone = jsonStringValue(obj["zone"], "");
  explicitZone.trim();
  if (explicitZone.length() && explicitZone != "0" && explicitZone != String(channel)) return explicitZone;
  return zoneLabelForChannel(ws, channel);
}

void parseRelayArray(JsonArray arr, WaterState &ws, const String &source) {
  if (arr.isNull()) return;
  for (JsonObject relay : arr) {
    if (!relayStateIsOn(relay)) continue;
    int channel = channelFromObject(relay);
    if (channel <= 0) continue;
    String key = channelKey(channel);
    String label = labelFromRunObject(ws, relay, channel);
    bool manual = source.indexOf("desired") < 0 && source.indexOf("reported") >= 0;
    addActiveRun(ws, key, label, channel, manual, -1, 0, source);
  }
}

void parseZoneRunArray(JsonArray arr, WaterState &ws, const String &source) {
  if (arr.isNull()) return;
  for (JsonObject run : arr) {
    bool active = jsonBoolValue(run["active"], false) || jsonBoolValue(run["relayOn"], false) || relayStateIsOn(run);
    if (!active) continue;
    int channel = channelFromObject(run);
    if (channel <= 0) continue;
    int remaining = jsonIntValue(run["remainingSeconds"], -1);
    int duration = jsonIntValue(run["durationSeconds"], 0);
    if (duration <= 0) duration = jsonIntValue(run["durationMs"], 0) / 1000;
    bool manual = jsonBoolValue(run["manual"], false) || jsonBoolValue(run["manualRun"], false) || jsonStringValue(run["source"], "").indexOf("manual") >= 0;
    addActiveRun(ws, channelKey(channel), labelFromRunObject(ws, run, channel), channel, manual, remaining, duration, manual ? "manual " + source : source);
  }
}

void parseSpigotObject(JsonObject spigot, WaterState &ws, const String &source) {
  if (spigot.isNull()) return;
  bool active = jsonBoolValue(spigot["active"], false) || jsonBoolValue(spigot["relayOn"], false) || relayStateIsOn(spigot);
  if (!active) return;
  int channel = channelFromObject(spigot);
  if (channel <= 0) channel = jsonIntValue(spigot["masterValveChannel"], 6);
  int remaining = jsonIntValue(spigot["remainingSeconds"], -1);
  int duration = jsonIntValue(spigot["durationSeconds"], 0);
  addActiveRun(ws, channelKey(channel), channel == 6 ? "Spigots / master valve" : zoneLabelForChannel(ws, channel), channel, true, remaining, duration, source);
}

bool parseCurrentRunSignal(JsonObject currentRun, WaterState &ws, const String &source, bool addGenericIfNeeded) {
  if (currentRun.isNull()) return false;
  bool active = jsonBoolValue(currentRun["active"], false) || jsonBoolValue(currentRun["relayOn"], false) || relayStateIsOn(currentRun) || jsonIntValue(currentRun["activeZoneCount"], 0) > 0;
  if (!active) return false;

  int before = ws.activeCount;
  int channel = channelFromObject(currentRun);
  int remaining = jsonIntValue(currentRun["remainingSeconds"], -1);
  int duration = jsonIntValue(currentRun["durationSeconds"], 0);
  if (duration <= 0) duration = jsonIntValue(currentRun["durationMs"], 0) / 1000;
  bool manual = jsonBoolValue(currentRun["manual"], false) || jsonBoolValue(currentRun["manualRun"], false) || jsonStringValue(currentRun["source"], "").indexOf("manual") >= 0;

  if (channel > 0) {
    addActiveRun(ws, channelKey(channel), labelFromRunObject(ws, currentRun, channel), channel, manual, remaining, duration, manual ? "manual " + source : source);
  }

  if (addGenericIfNeeded && before == ws.activeCount) {
    int count = jsonIntValue(currentRun["activeZoneCount"], 0);
    String label = count > 0 ? String(count) + " zone" + String(count == 1 ? "" : "s") + " active" : "Controller says watering active";
    addActiveRun(ws, "controller-active", label, 0, manual, remaining, duration, source + " active signal");
  }
  return true;
}

void parseWaterState(JsonDocument &doc, WaterState &ws) {
  ws = WaterState();
  ws.valid = true;
  ws.apiOK = true;
  ws.consecutiveFails = 0;
  ws.lastPollLocal = nowIsoLocal();
  ws.serverTime = jsonStringValue(doc["serverTime"], "");

  JsonObject telemetry = doc["deviceTelemetry"].as<JsonObject>();
  ws.deviceId = jsonStringValue(telemetry["deviceId"], cfg.gardenDeviceId.c_str());

  parseScheduleArray(doc["schedules"].as<JsonArray>(), ws);
  if (ws.scheduleCount == 0) parseScheduleArray(telemetry["schedules"].as<JsonArray>(), ws);

  // Source-of-truth signals. Do not infer active watering from schedules.
  // Use every hardware/runtime field exposed by /api/state because manual runs may
  // show up as relay state, zoneRuns.relayOn, masterValveOn, or currentRun.active.
  parseRelayArray(doc["reportedRelays"].as<JsonArray>(), ws, "reportedRelays");
  parseRelayArray(telemetry["relays"].as<JsonArray>(), ws, "deviceTelemetry.relays");
  parseZoneRunArray(doc["zoneRuns"].as<JsonArray>(), ws, "zoneRuns");
  parseZoneRunArray(telemetry["zoneRuns"].as<JsonArray>(), ws, "deviceTelemetry.zoneRuns");

  parseSpigotObject(doc["spigotRun"].as<JsonObject>(), ws, "spigotRun");
  parseSpigotObject(telemetry["spigotRun"].as<JsonObject>(), ws, "deviceTelemetry.spigotRun");
  parseSpigotObject(doc["masterValveState"].as<JsonObject>(), ws, "masterValveState");
  if (jsonBoolValue(telemetry["masterValveOn"], false)) {
    addActiveRun(ws, "spigots", "Spigots / master valve", 6, true, -1, 0, "deviceTelemetry.masterValveOn");
  }

  bool rootCurrentSignal = parseCurrentRunSignal(doc["currentRun"].as<JsonObject>(), ws, "currentRun", false);
  bool telemetryCurrentSignal = parseCurrentRunSignal(telemetry["currentRun"].as<JsonObject>(), ws, "deviceTelemetry.currentRun", false);
  if ((rootCurrentSignal || telemetryCurrentSignal) && ws.activeCount == 0) {
    JsonObject currentRun = rootCurrentSignal ? doc["currentRun"].as<JsonObject>() : telemetry["currentRun"].as<JsonObject>();
    parseCurrentRunSignal(currentRun, ws, rootCurrentSignal ? "currentRun" : "deviceTelemetry.currentRun", true);
  }

  ws.status = ws.active ? "watering active" : "watering off";
  waterLog("signals: root reportedRelays=" + String(doc["reportedRelays"].is<JsonArray>() ? doc["reportedRelays"].as<JsonArray>().size() : 0) +
           ", telemetry relays=" + String(telemetry["relays"].is<JsonArray>() ? telemetry["relays"].as<JsonArray>().size() : 0) +
           ", root zoneRuns=" + String(doc["zoneRuns"].is<JsonArray>() ? doc["zoneRuns"].as<JsonArray>().size() : 0) +
           ", telemetry zoneRuns=" + String(telemetry["zoneRuns"].is<JsonArray>() ? telemetry["zoneRuns"].as<JsonArray>().size() : 0) +
           ", currentRun.active=" + String(jsonBoolValue(telemetry["currentRun"]["active"], false) ? "true" : "false") +
           ", activeZoneCount=" + String(jsonIntValue(telemetry["currentRun"]["activeZoneCount"], 0)) +
           ", masterValveOn=" + String(jsonBoolValue(telemetry["masterValveOn"], false) ? "true" : "false"));
}

bool fetchGardenStateJson(DynamicJsonDocument &doc) {
  waterLog("poll requested; enabled=" + String(cfg.gardenApiEnabled ? "true" : "false") + ", base=" + gardenApiBase() + ", interval=" + String(cfg.gardenPollSeconds) + "s");
  if (!cfg.gardenApiEnabled) {
    watering.status = "garden API disabled";
    waterLog(watering.status);
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    wifiOK = false;
    connectWiFi();
    if (!wifiOK) {
      watering.apiOK = false;
      watering.status = "garden poll skipped: no WiFi";
      watering.consecutiveFails++;
      waterLog(watering.status);
      return false;
    }
  }

  DynamicJsonDocument filter(12288);
  JsonObject root = filter.to<JsonObject>();
  root["serverTime"] = true;

  JsonArray scheds = root.createNestedArray("schedules");
  JsonObject sch = scheds.createNestedObject();
  sch["id"] = true; sch["channel"] = true; sch["zone"] = true; sch["enabled"] = true; sch["startTime"] = true; sch["durationSeconds"] = true;

  JsonArray relays = root.createNestedArray("reportedRelays");
  JsonObject relay = relays.createNestedObject();
  relay["channel"] = true; relay["state"] = true; relay["role"] = true; relay["zone"] = true; relay["relayOn"] = true; relay["active"] = true; relay["on"] = true;

  JsonObject masterRoot = root.createNestedObject("masterValveState");
  masterRoot["channel"] = true; masterRoot["state"] = true; masterRoot["role"] = true; masterRoot["zone"] = true; masterRoot["relayOn"] = true; masterRoot["active"] = true; masterRoot["on"] = true;

  JsonObject rootCurrentRun = root.createNestedObject("currentRun");
  rootCurrentRun["active"] = true; rootCurrentRun["activeZoneCount"] = true; rootCurrentRun["zoneIndex"] = true; rootCurrentRun["zone"] = true; rootCurrentRun["channel"] = true; rootCurrentRun["manual"] = true; rootCurrentRun["manualRun"] = true; rootCurrentRun["relayOn"] = true; rootCurrentRun["source"] = true; rootCurrentRun["remainingSeconds"] = true; rootCurrentRun["durationSeconds"] = true; rootCurrentRun["durationMs"] = true;

  JsonArray rootZoneRuns = root.createNestedArray("zoneRuns");
  JsonObject rzr = rootZoneRuns.createNestedObject();
  rzr["active"] = true; rzr["relayOn"] = true; rzr["zoneIndex"] = true; rzr["zone"] = true; rzr["channel"] = true; rzr["manual"] = true; rzr["manualRun"] = true; rzr["source"] = true; rzr["remainingSeconds"] = true; rzr["durationSeconds"] = true; rzr["durationMs"] = true; rzr["state"] = true;

  JsonObject spigotRoot = root.createNestedObject("spigotRun");
  spigotRoot["active"] = true; spigotRoot["masterValveChannel"] = true; spigotRoot["channel"] = true; spigotRoot["state"] = true; spigotRoot["relayOn"] = true; spigotRoot["remainingSeconds"] = true; spigotRoot["updatedAt"] = true; spigotRoot["durationSeconds"] = true;

  JsonObject tel = root.createNestedObject("deviceTelemetry");
  tel["deviceId"] = true; tel["lastSeenAt"] = true; tel["localTime"] = true; tel["localDate"] = true; tel["masterValveOn"] = true;

  JsonArray telRelays = tel.createNestedArray("relays");
  JsonObject trelay = telRelays.createNestedObject();
  trelay["channel"] = true; trelay["state"] = true; trelay["role"] = true; trelay["zone"] = true; trelay["relayOn"] = true; trelay["active"] = true; trelay["on"] = true;

  JsonObject currentRun = tel.createNestedObject("currentRun");
  currentRun["active"] = true; currentRun["activeZoneCount"] = true; currentRun["zoneIndex"] = true; currentRun["zone"] = true; currentRun["channel"] = true; currentRun["manual"] = true; currentRun["manualRun"] = true; currentRun["relayOn"] = true; currentRun["source"] = true; currentRun["remainingSeconds"] = true; currentRun["durationSeconds"] = true; currentRun["durationMs"] = true;

  JsonArray zoneRuns = tel.createNestedArray("zoneRuns");
  JsonObject zr = zoneRuns.createNestedObject();
  zr["active"] = true; zr["relayOn"] = true; zr["zoneIndex"] = true; zr["zone"] = true; zr["channel"] = true; zr["manual"] = true; zr["manualRun"] = true; zr["source"] = true; zr["remainingSeconds"] = true; zr["durationSeconds"] = true; zr["durationMs"] = true; zr["state"] = true;

  JsonObject spigotTel = tel.createNestedObject("spigotRun");
  spigotTel["active"] = true; spigotTel["masterValveChannel"] = true; spigotTel["channel"] = true; spigotTel["state"] = true; spigotTel["relayOn"] = true; spigotTel["remainingSeconds"] = true; spigotTel["updatedAt"] = true; spigotTel["durationSeconds"] = true;

  JsonArray telScheds = tel.createNestedArray("schedules");
  JsonObject tsch = telScheds.createNestedObject();
  tsch["id"] = true; tsch["channel"] = true; tsch["zone"] = true; tsch["enabled"] = true; tsch["startTime"] = true; tsch["durationSeconds"] = true;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(20000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  String statePath = gardenStatePath();
  String url = gardenUrl(statePath);
  String auth = normalizedGardenAuthHeader();
  String authMode = auth.length() ? "basic" : (cfg.gardenApiToken.length() ? "x-api-token" : "none");
  waterLog("GET " + url + " auth=" + authMode);
  if (!http.begin(client, url)) {
    watering.apiOK = false;
    watering.status = "garden http.begin failed";
    watering.consecutiveFails++;
    waterLog(watering.status);
    return false;
  }
  http.addHeader("User-Agent", "CastleWeatherRLCD/1.2");
  http.addHeader("Accept", "*/*");
  http.addHeader("Cache-Control", "no-cache");
  http.addHeader("Pragma", "no-cache");
  http.addHeader("Referer", gardenRefererUrl());
  if (auth.length()) {
    http.addHeader("Authorization", auth);
  } else if (cfg.gardenApiToken.length()) {
    http.addHeader("x-api-token", cfg.gardenApiToken);
  }

  int code = http.GET();
  const int contentLength = http.getSize();
  waterLog("HTTP " + String(code) + " from " + statePath + "; contentLength=" + String(contentLength));
  if (code != HTTP_CODE_OK) {
    watering.apiOK = false;
    watering.status = "garden HTTP " + String(code);
    if (code == 401) {
      if (statePath.startsWith("/gui")) watering.status += " - set garden_auth_header in /weather/config.json";
      else watering.status += " - set garden_api_token in /weather/config.json";
    }
    watering.consecutiveFails++;
    waterLog("poll failed: " + watering.status);
    http.end();
    return false;
  }

  // Do not deserialize directly from HTTPClient::getStream() here.  The Heroku GUI
  // endpoint is served over TLS and can arrive chunked/connection-delimited; on this
  // ESP32 stack ArduinoJson can see the stream before all bytes have been made
  // available and report IncompleteInput even though the endpoint is valid.  Buffer
  // the response String first, then parse the complete body.
  String body = http.getString();
  http.end();
  body.trim();
  waterLog("body bytes=" + String(body.length()) + "; first=" + String(body.length() ? body[0] : '?') + "; last=" + String(body.length() ? body[body.length() - 1] : '?'));
  if (sdOK) {
    writeFile("/weather/watering/debug/last_gui_state_body.json", body);
  }
  if (body.length() < 2 || body[0] != '{') {
    watering.apiOK = false;
    watering.status = "garden JSON body invalid/empty";
    watering.consecutiveFails++;
    waterLog(watering.status + "; wrote /weather/watering/debug/last_gui_state_body.json");
    return false;
  }

  doc.clear();
  DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  if (err) {
    watering.apiOK = false;
    watering.status = String("garden JSON failed: ") + err.c_str();
    watering.consecutiveFails++;
    waterLog(watering.status + "; bodyBytes=" + String(body.length()) + "; wrote /weather/watering/debug/last_gui_state_body.json");
    return false;
  }
  int relayCount = doc["reportedRelays"].is<JsonArray>() ? doc["reportedRelays"].as<JsonArray>().size() : 0;
  int scheduleCount = doc["schedules"].is<JsonArray>() ? doc["schedules"].as<JsonArray>().size() : 0;
  bool hasTelemetry = !doc["deviceTelemetry"].isNull();
  waterLog("JSON parsed from " + statePath + "; reportedRelays=" + String(relayCount) + ", schedules=" + String(scheduleCount) + ", telemetry=" + String(hasTelemetry ? "yes" : "no"));
  return true;
}

int activeKeyIndex(const String keys[], int count, const String &key) {
  for (int i = 0; i < count; i++) if (keys[i] == key) return i;
  return -1;
}

int waterRunIndex(const WaterState &ws, const String &key) {
  for (int i = 0; i < ws.activeCount; i++) if (ws.runs[i].key == key) return i;
  return -1;
}

void ensureWateringHeaders() {
  ensureCsvHeader("/weather/watering/logs/runs.csv", "event,time,key,label,source,observed_start,duration_observed_seconds,remaining_seconds,schedule");
}

void logWaterEvent(const String &event, const String &key, const String &label, const String &source, const String &observedStart, int observedDuration, int remainingSeconds, const String &schedule) {
  if (!sdOK) return;
  ensureWateringHeaders();
  String t = nowIsoLocal();
  String json = "{";
  json += "\"event\":\"" + jsonEscape(event) + "\"";
  json += ",\"time\":\"" + jsonEscape(t) + "\"";
  json += ",\"key\":\"" + jsonEscape(key) + "\"";
  json += ",\"label\":\"" + jsonEscape(label) + "\"";
  json += ",\"source\":\"" + jsonEscape(source) + "\"";
  json += ",\"observed_start\":\"" + jsonEscape(observedStart) + "\"";
  json += ",\"duration_observed_seconds\":" + String(observedDuration);
  json += ",\"remaining_seconds\":" + String(remainingSeconds);
  json += ",\"schedule\":\"" + jsonEscape(schedule) + "\"";
  json += "}\n";
  appendFile("/weather/watering/logs/runs.jsonl", json);

  String csv = csvEscape(event) + "," + csvEscape(t) + "," + csvEscape(key) + "," + csvEscape(label) + "," + csvEscape(source) + "," + csvEscape(observedStart) + "," + String(observedDuration) + "," + String(remainingSeconds) + "," + csvEscape(schedule) + "\n";
  appendFile("/weather/watering/logs/runs.csv", csv);
}

void logWaterPoll(const WaterState &ws) {
  if (!sdOK) return;
  String line = "{";
  line += "\"time\":\"" + jsonEscape(ws.lastPollLocal.length() ? ws.lastPollLocal : nowIsoLocal()) + "\"";
  line += ",\"api_ok\":" + String(ws.apiOK ? "true" : "false");
  line += ",\"active\":" + String(ws.active ? "true" : "false");
  line += ",\"active_count\":" + String(ws.activeCount);
  line += ",\"status\":\"" + jsonEscape(ws.status) + "\"";
  line += ",\"server_time\":\"" + jsonEscape(ws.serverTime) + "\"";
  line += ",\"runs\":[";
  for (int i = 0; i < ws.activeCount; i++) {
    const ActiveWaterRun &r = ws.runs[i];
    if (i) line += ",";
    line += "{\"key\":\"" + jsonEscape(r.key) + "\",\"label\":\"" + jsonEscape(r.label) + "\",\"channel\":" + String(r.channel) + ",\"source\":\"" + jsonEscape(r.source) + "\",\"remaining_seconds\":" + String(r.remainingSeconds) + "}";
  }
  line += "]}\n";
  appendFile("/weather/watering/logs/state_polls.jsonl", line);
}

void logScheduleSnapshotIfChanged(const WaterState &ws) {
  if (!sdOK || !ws.apiOK) return;
  String sig = scheduleSignature(ws);
  if (sig == lastScheduleSignature) return;
  lastScheduleSignature = sig;
  String line = "{\"time\":\"" + jsonEscape(nowIsoLocal()) + "\",\"schedule_count\":" + String(ws.scheduleCount) + ",\"schedules\":[";
  for (int i = 0; i < ws.scheduleCount; i++) {
    const WaterSchedule &sch = ws.schedules[i];
    if (i) line += ",";
    line += "{\"id\":" + String(sch.id) + ",\"channel\":" + String(sch.channel) + ",\"zone\":\"" + jsonEscape(sch.zone) + "\",\"enabled\":" + String(sch.enabled ? "true" : "false") + ",\"start_time\":\"" + jsonEscape(sch.startTime) + "\",\"duration_seconds\":" + String(sch.durationSeconds) + "}";
  }
  line += "]}\n";
  appendFile("/weather/watering/logs/schedule_snapshots.jsonl", line);
}

void reconcileWaterEvents(const WaterState &ws) {
  String nextKeys[8];
  String nextLabels[8];
  String nextStarts[8];
  String nextSources[8];
  uint32_t nextStartMs[8];
  int nextCount = 0;

  for (int i = 0; i < activeWaterCount; i++) {
    if (waterRunIndex(ws, activeWaterKeys[i]) < 0) {
      int observedDuration = activeWaterStartMs[i] == 0 ? 0 : (int)((millis() - activeWaterStartMs[i]) / 1000UL);
      logWaterEvent("stop", activeWaterKeys[i], activeWaterLabels[i], activeWaterSources[i], activeWaterStarts[i], observedDuration, 0, "");
    }
  }

  for (int i = 0; i < ws.activeCount; i++) {
    const ActiveWaterRun &r = ws.runs[i];
    int oldIdx = activeKeyIndex(activeWaterKeys, activeWaterCount, r.key);
    if (oldIdx < 0) {
      String start = nowIsoLocal();
      logWaterEvent("start", r.key, r.label, r.source, start, 0, r.remainingSeconds, r.schedule);
      nextKeys[nextCount] = r.key;
      nextLabels[nextCount] = r.label;
      nextStarts[nextCount] = start;
      nextSources[nextCount] = r.source;
      nextStartMs[nextCount] = millis();
    } else {
      nextKeys[nextCount] = activeWaterKeys[oldIdx];
      nextLabels[nextCount] = activeWaterLabels[oldIdx];
      nextStarts[nextCount] = activeWaterStarts[oldIdx];
      nextSources[nextCount] = activeWaterSources[oldIdx];
      nextStartMs[nextCount] = activeWaterStartMs[oldIdx];
    }
    nextCount++;
  }

  activeWaterCount = nextCount;
  for (int i = 0; i < nextCount; i++) {
    activeWaterKeys[i] = nextKeys[i];
    activeWaterLabels[i] = nextLabels[i];
    activeWaterStarts[i] = nextStarts[i];
    activeWaterSources[i] = nextSources[i];
    activeWaterStartMs[i] = nextStartMs[i];
  }
}

bool pollGardenState() {
  if (!cfg.gardenApiEnabled) {
    waterLog("poll skipped because garden API is disabled");
    return false;
  }
  DynamicJsonDocument doc(98304);
  bool ok = fetchGardenStateJson(doc);
  if (!ok) {
    watering.valid = true;
    watering.apiOK = false;
    watering.lastPollLocal = nowIsoLocal();
    logWaterPoll(watering);
    waterLog("poll logged as failure; status=" + watering.status + "; SD=" + String(sdOK ? "ok" : "not mounted"));
    return false;
  }
  WaterState next;
  parseWaterState(doc, next);
  watering = next;
  waterLog("state: " + watering.status + "; active=" + String(watering.active ? "yes" : "no") + "; activeCount=" + String(watering.activeCount) + "; schedules=" + String(watering.scheduleCount));
  for (int i = 0; i < watering.activeCount; i++) {
    const ActiveWaterRun &r = watering.runs[i];
    waterLog("active[" + String(i) + "] " + r.label + " ch=" + String(r.channel) + " source=" + r.source + " remaining=" + String(r.remainingSeconds));
  }
  reconcileWaterEvents(watering);
  logWaterPoll(watering);
  logScheduleSnapshotIfChanged(watering);
  waterLog("poll written to /weather/watering/logs/state_polls.jsonl");
  return true;
}

void drawWateringIconL(int x, int y, int s) {
  drawDropIconL(x + s / 4, y);
  drawLineL(x, y + s - 10, x + s, y + s - 10);
  drawLineL(x + 8, y + s - 18, x + s - 8, y + s - 18);
  drawLineL(x + s / 2, y + s - 18, x + s / 2, y + s + 6);
  drawCircleL(x + s / 2, y + s + 10, 5);
}

void drawWaterRunRow(int x, int y, const ActiveWaterRun &r) {
  drawRectL(x, y, 185, 33);
  drawTextL(x + 6, y + 12, u8g2_font_7x14B_tf, r.label);
  String right = r.remainingSeconds >= 0 ? durationText(r.remainingSeconds) : "ON";
  drawTextRightL(x + 178, y + 12, u8g2_font_7x14B_tf, right);
  String detail = "ch " + String(r.channel) + "  " + r.source;
  if (r.manual) detail += "  manual";
  drawTextL(x + 6, y + 27, u8g2_font_5x8_tf, detail);
}

void drawWaterScheduleContext(int x, int y, int w, int h) {
  drawTextL(x, y - 4, u8g2_font_5x8_tf, "SCHEDULE CONTEXT");
  drawRectL(x, y, w, h);
  int rowY = y + 13;
  int shown = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < watering.scheduleCount && shown < 5; i++) {
      const WaterSchedule &sch = watering.schedules[i];
      bool matches = false;
      for (int r = 0; r < watering.activeCount; r++) if (watering.runs[r].channel == sch.channel) matches = true;
      if ((pass == 0 && !matches) || (pass == 1 && matches)) continue;
      String line = String(sch.enabled ? "" : "OFF ") + sch.startTime + "  " + sch.zone + "  " + String(max(1, sch.durationSeconds / 60)) + "m";
      if (line.length() > 31) line = line.substring(0, 31);
      drawTextL(x + 5, rowY, matches ? u8g2_font_6x10_tf : u8g2_font_5x8_tf, line);
      rowY += 14;
      shown++;
    }
  }
  if (shown == 0) drawTextL(x + 8, y + 24, u8g2_font_6x10_tf, "No schedules from API");
}

void renderWateringScreen() {
  clearWhite();
  drawWateringIconL(14, 34, 58);
  drawTextL(84, 37, u8g2_font_10x20_tf, "WATERING");
  drawTextL(86, 56, u8g2_font_6x10_tf, "source of truth: reported run state");
  drawTextL(86, 74, u8g2_font_7x14_tf, String(watering.activeCount) + " active run" + String(watering.activeCount == 1 ? "" : "s"));
  drawTextRightL(392, 22, u8g2_font_10x20_tf, clockLine());
  drawTextRightL(392, 38, u8g2_font_6x10_tf, dateShortLine());

  drawDottedHLineL(8, 93, 384);
  if (watering.activeCount == 0) {
    drawTextCenterL(200, 132, u8g2_font_9x15B_tf, "Watering is off");
    drawTextCenterL(200, 152, u8g2_font_6x10_tf, watering.status);
  } else {
    for (int i = 0; i < watering.activeCount && i < 4; i++) {
      int col = i % 2;
      int row = i / 2;
      drawWaterRunRow(8 + col * 198, 106 + row * 42, watering.runs[i]);
    }
  }

  drawWaterScheduleContext(8, 202, 384, 58);
  drawDottedHLineL(8, 268, 384);
  drawTextL(10, 280, u8g2_font_5x8_tf, "API " + String(watering.apiOK ? "OK" : "FAIL") + "  " + watering.status);
  drawTextL(10, 292, u8g2_font_5x8_tf, "Last " + watering.lastPollLocal + "  poll " + String(cfg.gardenPollSeconds) + "s");
  drawTextRightL(392, 292, u8g2_font_5x8_tf, "log /weather/watering");
  lcd.display();
  displayedWateringScreen = true;
}

void renderCurrentScreen() {
  if (watering.active) renderWateringScreen();
  else {
    renderMainScreen();
    displayedWateringScreen = false;
  }
  int minuteKey = currentClockMinuteKey();
  if (minuteKey >= 0) lastClockMinuteKey = minuteKey;
}

// --------------------------- Local AP + web dashboard ---------------------------
String boolJson(bool v) { return v ? "true" : "false"; }
String jsonNum(float v, int decimals) { return isnan(v) ? String("null") : String(v, decimals); }

String htmlEscape(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '\"') out += "&quot;";
    else out += c;
  }
  return out;
}

String httpArg(const char *name, const String &fallback = "") {
  return webServer.hasArg(name) ? webServer.arg(name) : fallback;
}

uint32_t argU32(const char *name, uint32_t fallback, uint32_t lo, uint32_t hi) {
  if (!webServer.hasArg(name)) return fallback;
  long parsed = webServer.arg(name).toInt();
  if (parsed < 0) parsed = 0;
  uint32_t v = static_cast<uint32_t>(parsed);
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

float argFloat(const char *name, float fallback, float lo, float hi) {
  if (!webServer.hasArg(name)) return fallback;
  float v = webServer.arg(name).toFloat();
  if (!isfinite(v)) return fallback;
  return min(max(v, lo), hi);
}

String configToJson(bool includeSecrets) {
  String s = "{";
  s += "\"wifi_ssid\":\"" + jsonEscape(cfg.wifiSsid) + "\"";
  s += ",\"wifi_password\":\"" + (includeSecrets ? jsonEscape(cfg.wifiPassword) : String("")) + "\"";
  s += ",\"fallback_wifi_ssid\":\"" + jsonEscape(cfg.fallbackWifiSsid) + "\"";
  s += ",\"fallback_wifi_password\":\"" + (includeSecrets ? jsonEscape(cfg.fallbackWifiPassword) : String("")) + "\"";
  s += ",\"ap_enabled\":" + boolJson(cfg.apEnabled);
  s += ",\"ap_ssid\":\"" + jsonEscape(cfg.apSsid) + "\"";
  s += ",\"ap_password\":\"" + (includeSecrets ? jsonEscape(cfg.apPassword) : String("")) + "\"";
  s += ",\"web_enabled\":" + boolJson(cfg.webEnabled);
  s += ",\"web_hostname\":\"" + jsonEscape(cfg.webHostname) + "\"";
  s += ",\"address\":\"" + jsonEscape(cfg.address) + "\"";
  s += ",\"latitude\":" + String(cfg.latitude, 6);
  s += ",\"longitude\":" + String(cfg.longitude, 6);
  s += ",\"timezone\":\"" + jsonEscape(cfg.timezone) + "\"";
  s += ",\"tz_rule\":\"" + jsonEscape(cfg.tzRule) + "\"";
  s += ",\"poll_minutes\":" + String(cfg.pollMinutes);
  s += ",\"display_minutes\":" + String(cfg.displayMinutes);
  s += ",\"garden_api_enabled\":" + boolJson(cfg.gardenApiEnabled);
  s += ",\"garden_api_base\":\"" + jsonEscape(cfg.gardenApiBase) + "\"";
  s += ",\"garden_state_path\":\"" + jsonEscape(cfg.gardenStatePath) + "\"";
  s += ",\"garden_auth_header\":\"" + (includeSecrets ? jsonEscape(cfg.gardenAuthHeader) : String("")) + "\"";
  s += ",\"garden_referer_path\":\"" + jsonEscape(cfg.gardenRefererPath) + "\"";
  s += ",\"garden_api_token\":\"" + (includeSecrets ? jsonEscape(cfg.gardenApiToken) : String("")) + "\"";
  s += ",\"garden_device_id\":\"" + jsonEscape(cfg.gardenDeviceId) + "\"";
  s += ",\"garden_poll_seconds\":" + String(cfg.gardenPollSeconds);
  s += ",\"garden_schedule_refresh_minutes\":" + String(cfg.gardenScheduleRefreshMinutes);
  s += ",\"crop_kc\":" + String(cfg.cropKc, 3);
  s += ",\"open_water_factor\":" + String(cfg.openWaterFactor, 3);
  s += ",\"irrigation_efficiency\":" + String(cfg.irrigationEfficiency, 3);
  s += ",\"display_area_sqft\":" + String(cfg.displayAreaSqFt, 1);
  s += "}";
  return s;
}

bool saveConfigToSd() {
  if (!sdOK) return false;
  String body = configToJson(true);
  body.replace(",\"", ",\n  \"");
  body.replace("{\"", "{\n  \"");
  body.replace("}", "\n}\n");
  return writeFile("/weather/config.json", body);
}

String readFirstLine(const char *path) {
  if (!sdOK || !SD_MMC.exists(path)) return "";
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return "";
  String line;
  while (f.available()) {
    char c = (char)f.read();
    if (c == '\n' || c == '\r') break;
    line += c;
    if (line.length() > 2048) break;
  }
  f.close();
  return line;
}

String tailFile(const char *path, size_t maxBytes) {
  if (!sdOK || !SD_MMC.exists(path)) return "";
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return "";
  size_t size = f.size();
  size_t start = size > maxBytes ? size - maxBytes : 0;
  if (start > 0) f.seek(start);
  if (start > 0) {
    while (f.available()) {
      char c = (char)f.read();
      if (c == '\n') break;
    }
  }
  String out;
  out.reserve(min(maxBytes, (size_t)65536));
  while (f.available()) out += (char)f.read();
  f.close();
  return out;
}

int requestLimit(int fallback, int lo, int hi) {
  int n = fallback;
  if (webServer.hasArg("limit")) n = webServer.arg("limit").toInt();
  return min(max(n, lo), hi);
}

String jsonlTailArray(const char *path, int maxLines, size_t maxBytes = 98304) {
  String tail = tailFile(path, maxBytes);
  if (!tail.length()) return "[]";
  int lineCount = 0;
  int start = 0;
  for (int i = tail.length() - 1; i >= 0; i--) {
    if (tail[i] == '\n') {
      lineCount++;
      if (lineCount > maxLines) { start = i + 1; break; }
    }
  }
  String out = "[";
  bool first = true;
  int lineStart = start;
  for (int i = start; i <= (int)tail.length(); i++) {
    if (i == (int)tail.length() || tail[i] == '\n') {
      String line = tail.substring(lineStart, i);
      line.trim();
      if (line.length() && line[0] == '{') {
        if (!first) out += ",";
        out += line;
        first = false;
      }
      lineStart = i + 1;
    }
  }
  out += "]";
  return out;
}

String latestJson() {
  String s = "{";
  s += "\"device_time\":\"" + jsonEscape(nowIsoLocal()) + "\"";
  s += ",\"status\":\"" + jsonEscape(lastStatus) + "\"";
  s += ",\"wifi_ok\":" + boolJson(wifiOK);
  s += ",\"station_ip\":\"" + jsonEscape(WiFi.localIP().toString()) + "\"";
  s += ",\"ap_ok\":" + boolJson(apOK);
  s += ",\"ap_ip\":\"" + jsonEscape(WiFi.softAPIP().toString()) + "\"";
  s += ",\"sd_ok\":" + boolJson(sdOK);
  s += ",\"successful_fetches\":" + String(successfulFetches);
  s += ",\"failed_fetches\":" + String(failedFetches);
  s += ",\"weather\":{";
  s += "\"valid\":" + boolJson(latest.valid);
  s += ",\"issue_local\":\"" + jsonEscape(latest.issueLocal) + "\"";
  s += ",\"temp_f\":" + jsonNum(latest.tempF, 2);
  s += ",\"apparent_f\":" + jsonNum(latest.apparentF, 2);
  s += ",\"rh_pct\":" + jsonNum(latest.rh, 2);
  s += ",\"wind_mph\":" + jsonNum(latest.windMph, 2);
  s += ",\"gust_mph\":" + jsonNum(latest.gustMph, 2);
  s += ",\"weather_code\":" + String(latest.weatherCode);
  s += ",\"et0_24_in\":" + jsonNum(latest.et0_24_in, 3);
  s += ",\"et0_72_in\":" + jsonNum(latest.et0_72_in, 3);
  s += ",\"et0_7d_in\":" + jsonNum(latest.et0_7d_in, 3);
  s += ",\"open_water_24_in\":" + jsonNum(latest.openWater24_in, 3);
  s += ",\"crop_need_24_in\":" + jsonNum(latest.cropNeed24_in, 3);
  s += ",\"precip_24_in\":" + jsonNum(latest.precip24_in, 3);
  s += ",\"net_deficit_24_in\":" + jsonNum(latest.netDeficit24_in, 3);
  s += ",\"gross_irrigation_24_in\":" + jsonNum(latest.grossIrrigation24_in, 3);
  s += ",\"gallons_per_area_24\":" + jsonNum(latest.gallonsPerArea24, 2);
  s += "}";
  s += ",\"watering\":{";
  s += "\"valid\":" + boolJson(watering.valid);
  s += ",\"api_ok\":" + boolJson(watering.apiOK);
  s += ",\"active\":" + boolJson(watering.active);
  s += ",\"status\":\"" + jsonEscape(watering.status) + "\"";
  s += ",\"last_poll_local\":\"" + jsonEscape(watering.lastPollLocal) + "\"";
  s += ",\"server_time\":\"" + jsonEscape(watering.serverTime) + "\"";
  s += ",\"active_count\":" + String(watering.activeCount);
  s += ",\"runs\":[";
  for (int i = 0; i < watering.activeCount; i++) {
    if (i) s += ",";
    const ActiveWaterRun &r = watering.runs[i];
    s += "{\"key\":\"" + jsonEscape(r.key) + "\",\"label\":\"" + jsonEscape(r.label) + "\",\"channel\":" + String(r.channel) + ",\"remaining_seconds\":" + String(r.remainingSeconds) + ",\"source\":\"" + jsonEscape(r.source) + "\"}";
  }
  s += "]";
  s += ",\"schedule_count\":" + String(watering.scheduleCount);
  s += "}}";
  return s;
}

const char DASHBOARD_HTML[] PROGMEM = R"rawliteral(
<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Castle Weather Device</title>
<style>:root{--bg:#0e1116;--panel:#161b22;--panel2:#1d2430;--text:#eef4ff;--muted:#9fb0c5;--line:#2a3444;--accent:#78b7ff;--good:#7ee787;--warn:#ffd166;--bad:#ff7b72;--mono:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;--sans:Inter,system-ui,-apple-system,Segoe UI,Roboto,sans-serif}*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font-family:var(--sans)}header{position:sticky;top:0;z-index:2;padding:14px 16px;background:rgba(14,17,22,.94);border-bottom:1px solid var(--line);backdrop-filter:blur(8px)}h1{font-size:20px;margin:0}.sub{color:var(--muted);font-size:13px;margin-top:4px}main{max-width:1500px;margin:auto;padding:16px}.grid{display:grid;gap:14px}.cols4{grid-template-columns:repeat(4,minmax(0,1fr))}.cols2{grid-template-columns:repeat(2,minmax(0,1fr))}.card{background:linear-gradient(180deg,var(--panel),#121720);border:1px solid var(--line);border-radius:16px;overflow:hidden;box-shadow:0 10px 28px rgba(0,0,0,.28)}.hd{padding:12px 14px;border-bottom:1px solid var(--line);display:flex;justify-content:space-between;align-items:center;gap:10px}.bd{padding:14px}.metric{padding:14px;min-height:108px}.label{color:var(--muted);font-size:12px;text-transform:uppercase;letter-spacing:.08em}.value{font-size:28px;font-weight:800;margin:8px 0 4px}.note{color:var(--muted);font-size:13px}.pill{display:inline-flex;border:1px solid var(--line);border-radius:999px;padding:5px 9px;background:var(--panel2);color:var(--muted);font-size:12px;white-space:nowrap}.good{color:var(--good)}.warn{color:var(--warn)}.bad{color:var(--bad)}a{color:var(--accent)}button,select{font:inherit;border-radius:10px;border:1px solid var(--line);background:#0f141c;color:var(--text);padding:8px 10px}canvas{width:100%;height:300px;display:block;background:#0b1017;border:1px solid var(--line);border-radius:12px}.kv{display:grid;grid-template-columns:1fr auto;gap:8px 12px;font-size:13px}.kv div:nth-child(odd){color:var(--muted)}.tablewrap{overflow:auto;max-height:420px;border:1px solid var(--line);border-radius:12px}table{width:100%;border-collapse:collapse;font-size:13px;min-width:760px}th,td{border-bottom:1px solid var(--line);padding:8px 9px;text-align:right;white-space:nowrap}th:first-child,td:first-child{text-align:left}th{position:sticky;top:0;background:#141b25}.tabs{display:flex;gap:8px;flex-wrap:wrap;margin:16px 0 12px}.tab{cursor:pointer}.tab.active{border-color:var(--accent);background:#16263a}.view{display:none}.view.active{display:block}.mono{font-family:var(--mono)}@media(max-width:900px){.cols4,.cols2{grid-template-columns:1fr}header{position:static}}</style></head>
<body><header><div style="display:flex;justify-content:space-between;gap:12px;align-items:center"><div><h1>Castle Weather Device</h1><div class="sub">Device-hosted dashboard. Data comes from SD history on the ESP32, not browser local storage.</div></div><div style="text-align:right"><a href="/settings">Settings</a><div class="sub" id="clock">--</div></div></div></header><main>
<section class="grid cols4"><div class="card metric"><div class="label">Current temp</div><div class="value" id="mTemp">--</div><div class="note" id="mTempNote">--</div></div><div class="card metric"><div class="label">Next 24h ET0</div><div class="value" id="mEt0">--</div><div class="note" id="mEt0Note">--</div></div><div class="card metric"><div class="label">Water deficit</div><div class="value" id="mDef">--</div><div class="note" id="mDefNote">--</div></div><div class="card metric"><div class="label">Watering</div><div class="value" id="mWatering">--</div><div class="note" id="mWateringNote">--</div></div></section>
<nav class="tabs"><button class="tab active" data-v="dash">Dashboard</button><button class="tab" data-v="history">Forecast History</button><button class="tab" data-v="watering">Watering Logs</button><button class="tab" data-v="raw">Device</button></nav>
<section id="dash" class="view active"><div class="grid cols2"><div class="card"><div class="hd"><h2>Hourly chart</h2><select id="chartVar"><option value="temp_f">Temp</option><option value="rh_pct">Humidity</option><option value="precip_probability_pct">Rain %</option><option value="precip_in">Precip</option><option value="et0_in">ET0</option><option value="wind_mph">Wind</option><option value="shortwave_wm2">Solar</option></select></div><div class="bd"><canvas id="chart" width="1200" height="360"></canvas></div></div><div class="card"><div class="hd"><h2>Water / device summary</h2><span class="pill" id="ipPill">--</span></div><div class="bd"><div class="kv" id="summaryKv"></div></div></div></div></section>
<section id="history" class="view"><div class="card"><div class="hd"><h2>Stored forecast snapshots</h2><span class="pill" id="snapCount">--</span></div><div class="bd"><div class="tablewrap"><table id="snapTable"></table></div></div></div></section>
<section id="watering" class="view"><div class="grid cols2"><div class="card"><div class="hd"><h2>Watering run events</h2><span class="pill">start/stop</span></div><div class="bd"><div class="tablewrap"><table id="runTable"></table></div></div></div><div class="card"><div class="hd"><h2>Watering polls</h2><span class="pill">60 sec</span></div><div class="bd"><div class="tablewrap"><table id="pollTable"></table></div></div></div></div></section>
<section id="raw" class="view"><div class="card"><div class="hd"><h2>Raw latest JSON</h2><button onclick="loadAll()">Refresh</button></div><div class="bd"><pre class="mono" id="rawJson" style="white-space:pre-wrap;color:#9fb0c5"></pre></div></div></section>
</main><script>
let latest={}, hourly=[], snapshots=[], runs=[], polls=[]; const $=id=>document.getElementById(id); const fmt=(v,d=1)=>Number.isFinite(Number(v))?Number(v).toFixed(d):'--';
function esc(s){return String(s??'').replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',"'":'&#39;'}[c]))}
function csvRows(t){let lines=t.trim().split(/\r?\n/); if(lines.length<2)return[]; let h=splitCsv(lines[0]); return lines.slice(1).map(l=>{let v=splitCsv(l),o={};h.forEach((k,i)=>o[k]=v[i]);return o})}
function splitCsv(line){let out=[],cur='',q=false;for(let i=0;i<line.length;i++){let c=line[i];if(c==='\"'){if(q&&line[i+1]==='\"'){cur+='\"';i++}else q=!q}else if(c===','&&!q){out.push(cur);cur=''}else cur+=c}out.push(cur);return out}
async function j(url){let r=await fetch(url,{cache:'no-store'}); if(!r.ok)throw new Error(url+' '+r.status); return r.json()}
async function txt(url){let r=await fetch(url,{cache:'no-store'}); if(!r.ok)throw new Error(url+' '+r.status); return r.text()}
async function loadAll(){latest=await j('/api/latest'); hourly=csvRows(await txt('/api/history/hourly.csv?limit=700')); snapshots=await j('/api/history/snapshots?limit=80'); runs=await j('/api/history/watering/runs?limit=80'); polls=await j('/api/history/watering/polls?limit=120'); render()}
function webClock(){return new Date().toLocaleString([], {hour:'numeric', minute:'2-digit', hour12:true, month:'short', day:'numeric'});}function render(){let w=latest.weather||{}, water=latest.watering||{}; $('clock').textContent=webClock(); $('mTemp').textContent=fmt(w.temp_f,1)+'°F'; $('mTempNote').textContent='RH '+fmt(w.rh_pct,0)+'% · wind '+fmt(w.wind_mph,1)+' mph'; $('mEt0').textContent=fmt(w.et0_24_in,3)+' in'; $('mEt0Note').textContent='72h '+fmt(w.et0_72_in,3)+' · 7d '+fmt(w.et0_7d_in,3); $('mDef').textContent=fmt(w.net_deficit_24_in,3)+' in'; $('mDefNote').textContent='gross irrigation '+fmt(w.gross_irrigation_24_in,3)+' in · '+fmt(w.gallons_per_area_24,1)+' gal'; $('mWatering').textContent=water.active?'ON':'OFF'; $('mWatering').className='value '+(water.active?'warn':'good'); $('mWateringNote').textContent=(water.status||'--')+' · last '+(water.last_poll_local||'--'); $('ipPill').textContent='AP '+(latest.ap_ip||'--')+' · STA '+(latest.station_ip||'--'); $('summaryKv').innerHTML=kv([['Status',latest.status],['Weather issue',w.issue_local],['Open-water 24h',fmt(w.open_water_24_in,3)+' in'],['Crop need 24h',fmt(w.crop_need_24_in,3)+' in'],['Rain 24h',fmt(w.precip_24_in,3)+' in'],['Watering API',water.api_ok?'OK':'FAIL'],['Active runs',water.active_count||0],['Schedule count',water.schedule_count||0]]); $('rawJson').textContent=JSON.stringify(latest,null,2); table('snapTable',snapshots,['issue_time','temp_f','rh_pct','wind_mph','et0_24_in','precip_24_in','net_deficit_24_in','raw_path']); table('runTable',runs,['event','time','key','label','source','duration_observed_seconds','remaining_seconds','schedule']); table('pollTable',polls,['time','api_ok','active','active_count','status','server_time']); $('snapCount').textContent=snapshots.length+' snapshots'; drawChart()}
function kv(rows){return rows.map(([a,b])=>'<div>'+esc(a)+'</div><div class="mono">'+esc(b)+'</div>').join('')}
function table(id,rows,cols){$(id).innerHTML='<thead><tr>'+cols.map(c=>'<th>'+esc(c)+'</th>').join('')+'</tr></thead><tbody>'+rows.map(r=>'<tr>'+cols.map(c=>'<td>'+esc(r[c]??'')+'</td>').join('')+'</tr>').join('')+'</tbody>'}
function drawChart(){let c=$('chart'),ctx=c.getContext('2d'),key=$('chartVar').value;ctx.clearRect(0,0,c.width,c.height);let rows=hourly.slice(-240),vals=rows.map(r=>Number(r[key])).filter(Number.isFinite);if(!vals.length){ctx.fillStyle='#9fb0c5';ctx.font='22px sans-serif';ctx.fillText('No '+key+' data yet',40,80);return}let min=Math.min(...vals),max=Math.max(...vals);if(min===max){min-=1;max+=1}let pad={l:58,r:22,t:22,b:52},x=i=>pad.l+i/Math.max(1,rows.length-1)*(c.width-pad.l-pad.r),y=v=>c.height-pad.b-(v-min)/(max-min)*(c.height-pad.t-pad.b);ctx.strokeStyle='#2a3444';ctx.fillStyle='#9fb0c5';ctx.font='15px sans-serif';for(let i=0;i<=4;i++){let yy=pad.t+i*(c.height-pad.t-pad.b)/4;ctx.beginPath();ctx.moveTo(pad.l,yy);ctx.lineTo(c.width-pad.r,yy);ctx.stroke();ctx.fillText(fmt(max-i*(max-min)/4,2),8,yy+5)}ctx.strokeStyle='#78b7ff';ctx.lineWidth=3;ctx.beginPath();let first=true;rows.forEach((r,i)=>{let v=Number(r[key]);if(!Number.isFinite(v))return;if(first){ctx.moveTo(x(i),y(v));first=false}else ctx.lineTo(x(i),y(v))});ctx.stroke();ctx.fillStyle='#95e8b0';rows.forEach((r,i)=>{let v=Number(r[key]);if(Number.isFinite(v)){ctx.beginPath();ctx.arc(x(i),y(v),3,0,7);ctx.fill()}})}
document.querySelectorAll('.tab').forEach(b=>b.onclick=()=>{document.querySelectorAll('.tab').forEach(x=>x.classList.remove('active'));document.querySelectorAll('.view').forEach(x=>x.classList.remove('active'));b.classList.add('active');$(b.dataset.v).classList.add('active')}); $('chartVar').onchange=drawChart; loadAll().catch(e=>{$('rawJson').textContent=e.stack||e}); setInterval(()=>loadAll().catch(console.warn),15000); setInterval(()=>{$('clock').textContent=webClock()},60000);
</script></body></html>
)rawliteral";

String settingsPageHtml() {
  String checkedAp = cfg.apEnabled ? " checked" : "";
  String checkedWeb = cfg.webEnabled ? " checked" : "";
  String checkedGarden = cfg.gardenApiEnabled ? " checked" : "";
  String html;
  html.reserve(14000);
  html += "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Castle Weather Settings</title>";
  html += "<style>body{font-family:system-ui;background:#0e1116;color:#eef4ff;margin:0}main{max-width:980px;margin:auto;padding:18px}.card{border:1px solid #2a3444;background:#161b22;border-radius:16px;padding:16px;margin:12px 0}label{display:block;color:#9fb0c5;font-size:13px;margin:10px 0 4px}input{width:100%;box-sizing:border-box;border:1px solid #2a3444;background:#0f141c;color:#eef4ff;border-radius:10px;padding:9px}button{border:1px solid #2a83e6;background:#185da9;color:white;border-radius:10px;padding:10px 14px}.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px}.span{grid-column:1/-1}a{color:#78b7ff}@media(max-width:800px){.grid{grid-template-columns:1fr}}</style></head><body><main><h1>Castle Weather Settings</h1><p><a href='/dashboard'>Dashboard</a> · <a href='/api/latest'>Latest JSON</a></p>";
  html += String("<form method='post' action='/settings'><div class='card'><h2>Wi-Fi + local access point</h2><div class='grid'>");
  html += String("<div><label>Wi-Fi SSID</label><input name='wifi_ssid' value='") + htmlEscape(cfg.wifiSsid) + "'></div>";
  html += String("<div><label>Wi-Fi password</label><input name='wifi_password' value='") + htmlEscape(cfg.wifiPassword) + "'></div>";
  html += String("<div><label>Fallback Wi-Fi SSID</label><input name='fallback_wifi_ssid' value='") + htmlEscape(cfg.fallbackWifiSsid) + "'></div>";
  html += String("<div><label>Fallback Wi-Fi password</label><input name='fallback_wifi_password' value='") + htmlEscape(cfg.fallbackWifiPassword) + "'></div>";
  html += String("<div><label><input type='checkbox' name='ap_enabled' value='1'") + checkedAp + "> Host local AP</label><input name='ap_ssid' value='" + htmlEscape(cfg.apSsid) + "'></div>";
  html += String("<div><label>AP password (blank = open, otherwise 8+ chars)</label><input name='ap_password' value='") + htmlEscape(cfg.apPassword) + "'></div>";
  html += String("<div><label><input type='checkbox' name='web_enabled' value='1'") + checkedWeb + "> Enable web server</label><input name='web_hostname' value='" + htmlEscape(cfg.webHostname) + "'></div>";
  html += String("<div><label>Current IPs</label><input readonly value='AP ") + WiFi.softAPIP().toString() + " · STA " + WiFi.localIP().toString() + "'></div>";
  html += String("</div></div><div class='card'><h2>Weather + garden</h2><div class='grid'>");
  html += String("<div class='span'><label>Address label</label><input name='address' value='") + htmlEscape(cfg.address) + "'></div>";
  html += String("<div><label>Latitude</label><input name='latitude' value='") + String(cfg.latitude, 6) + "'></div><div><label>Longitude</label><input name='longitude' value='" + String(cfg.longitude, 6) + "'></div>";
  html += String("<div><label>Timezone</label><input name='timezone' value='") + htmlEscape(cfg.timezone) + "'></div><div><label>TZ rule</label><input name='tz_rule' value='" + htmlEscape(cfg.tzRule) + "'></div>";
  html += String("<div><label>Weather poll minutes</label><input name='poll_minutes' value='") + String(cfg.pollMinutes) + "'></div><div><label>Display refresh minutes</label><input name='display_minutes' value='" + String(cfg.displayMinutes) + "'></div>";
  html += String("<div class='span'><label><input type='checkbox' name='garden_api_enabled' value='1'") + checkedGarden + "> Garden API enabled</label></div>";
  html += String("<div><label>Garden base URL</label><input name='garden_api_base' value='") + htmlEscape(cfg.gardenApiBase) + "'></div><div><label>State path</label><input name='garden_state_path' value='" + htmlEscape(cfg.gardenStatePath) + "'></div>";
  html += String("<div><label>Authorization header</label><input name='garden_auth_header' value='") + htmlEscape(cfg.gardenAuthHeader) + "'></div><div><label>Referer path</label><input name='garden_referer_path' value='" + htmlEscape(cfg.gardenRefererPath) + "'></div>";
  html += String("<div><label>API token</label><input name='garden_api_token' value='") + htmlEscape(cfg.gardenApiToken) + "'></div><div><label>Garden poll seconds</label><input name='garden_poll_seconds' value='" + String(cfg.gardenPollSeconds) + "'></div>";
  html += "</div></div><div class='card'><h2>Water model</h2><div class='grid'>";
  html += String("<div><label>Crop Kc</label><input name='crop_kc' value='") + String(cfg.cropKc, 3) + "'></div><div><label>Open-water factor</label><input name='open_water_factor' value='" + String(cfg.openWaterFactor, 3) + "'></div>";
  html += String("<div><label>Irrigation efficiency</label><input name='irrigation_efficiency' value='") + String(cfg.irrigationEfficiency, 3) + "'></div><div><label>Display area sq ft</label><input name='display_area_sqft' value='" + String(cfg.displayAreaSqFt, 1) + "'></div>";
  html += "</div></div><button type='submit'>Save settings to SD</button></form></main></body></html>";
  return html;
}

void handleDashboardPage() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send_P(200, "text/html", DASHBOARD_HTML);
}

void handleSettingsGet() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "text/html", settingsPageHtml());
}

void applySettingsFromForm() {
  cfg.wifiSsid = httpArg("wifi_ssid", cfg.wifiSsid);
  cfg.wifiPassword = httpArg("wifi_password", cfg.wifiPassword);
  cfg.fallbackWifiSsid = httpArg("fallback_wifi_ssid", cfg.fallbackWifiSsid);
  cfg.fallbackWifiPassword = httpArg("fallback_wifi_password", cfg.fallbackWifiPassword);
  cfg.apEnabled = webServer.hasArg("ap_enabled");
  cfg.apSsid = httpArg("ap_ssid", cfg.apSsid);
  cfg.apPassword = httpArg("ap_password", cfg.apPassword);
  cfg.webEnabled = webServer.hasArg("web_enabled");
  cfg.webHostname = httpArg("web_hostname", cfg.webHostname);
  cfg.address = httpArg("address", cfg.address);
  cfg.latitude = argFloat("latitude", cfg.latitude, -90.0, 90.0);
  cfg.longitude = argFloat("longitude", cfg.longitude, -180.0, 180.0);
  cfg.timezone = httpArg("timezone", cfg.timezone);
  cfg.tzRule = httpArg("tz_rule", cfg.tzRule);
  cfg.pollMinutes = argU32("poll_minutes", cfg.pollMinutes, 1, 1440);
  cfg.displayMinutes = argU32("display_minutes", cfg.displayMinutes, 1, 1440);
  cfg.gardenApiEnabled = webServer.hasArg("garden_api_enabled");
  cfg.gardenApiBase = httpArg("garden_api_base", cfg.gardenApiBase);
  cfg.gardenStatePath = httpArg("garden_state_path", cfg.gardenStatePath);
  cfg.gardenAuthHeader = httpArg("garden_auth_header", cfg.gardenAuthHeader);
  cfg.gardenRefererPath = httpArg("garden_referer_path", cfg.gardenRefererPath);
  cfg.gardenApiToken = httpArg("garden_api_token", cfg.gardenApiToken);
  cfg.gardenPollSeconds = argU32("garden_poll_seconds", cfg.gardenPollSeconds, 10, 3600);
  cfg.cropKc = argFloat("crop_kc", cfg.cropKc, 0.05, 2.0);
  cfg.openWaterFactor = argFloat("open_water_factor", cfg.openWaterFactor, 0.1, 3.0);
  cfg.irrigationEfficiency = argFloat("irrigation_efficiency", cfg.irrigationEfficiency, 0.1, 1.0);
  cfg.displayAreaSqFt = argFloat("display_area_sqft", cfg.displayAreaSqFt, 1.0, 100000.0);
}

void handleSettingsPost() {
  applySettingsFromForm();
  bool saved = saveConfigToSd();
  pendingNetworkRestart = true;
  pendingNetworkRestartAt = millis() + 1000;
  webServer.send(200, "text/html", String("<!doctype html><html><body style='font-family:system-ui;background:#0e1116;color:#eef4ff'><h1>Settings ") + (saved ? "saved" : "not saved") + "</h1><p>The device will restart AP/Wi-Fi with the new settings. If you changed AP settings, reconnect to the new network.</p><p><a href='/dashboard'>Dashboard</a> · <a href='/settings'>Settings</a></p></body></html>");
}

void handleApiLatest() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", latestJson());
}

void handleApiSettings() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", configToJson(false));
}

void handleHistoryHourlyCsv() {
  String header = readFirstLine("/weather/ml/hourly_forecast_rows.csv");
  String tail = tailFile("/weather/ml/hourly_forecast_rows.csv", (size_t)requestLimit(700, 50, 5000) * 220);
  if (header.length() && !tail.startsWith(header)) tail = header + "\n" + tail;
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "text/csv", tail);
}

void handleHistorySnapshots() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", jsonlTailArray("/weather/logs/forecast_snapshots.jsonl", requestLimit(80, 1, 500)));
}

void handleWaterRuns() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", jsonlTailArray("/weather/watering/logs/runs.jsonl", requestLimit(80, 1, 500)));
}

void handleWaterPolls() {
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json", jsonlTailArray("/weather/watering/logs/state_polls.jsonl", requestLimit(120, 1, 800)));
}

void handleNotFound() {
  webServer.sendHeader("Location", "/dashboard", true);
  webServer.send(302, "text/plain", "redirect");
}

void startLocalNetwork() {
  if (!cfg.apEnabled) {
    apOK = false;
    return;
  }
  WiFi.mode(WIFI_AP_STA);
  bool openAp = cfg.apPassword.length() == 0;
  bool validPass = cfg.apPassword.length() >= 8;
  if (!openAp && !validPass) {
    Serial.println("[AP] password shorter than 8 characters; hosting open AP");
    openAp = true;
  }
  apOK = openAp ? WiFi.softAP(cfg.apSsid.c_str()) : WiFi.softAP(cfg.apSsid.c_str(), cfg.apPassword.c_str());
  delay(100);
  if (apOK) {
    Serial.println("[AP] SSID " + cfg.apSsid + " IP " + WiFi.softAPIP().toString());
    dnsServer.stop();
    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
  } else {
    Serial.println("[AP] failed to start");
  }
}

void beginWebServer() {
  if (!cfg.webEnabled) return;
  webServer.on("/", HTTP_GET, handleDashboardPage);
  webServer.on("/dashboard", HTTP_GET, handleDashboardPage);
  webServer.on("/index.html", HTTP_GET, handleDashboardPage);
  webServer.on("/settings", HTTP_GET, handleSettingsGet);
  webServer.on("/settings", HTTP_POST, handleSettingsPost);
  webServer.on("/api/latest", HTTP_GET, handleApiLatest);
  webServer.on("/api/settings", HTTP_GET, handleApiSettings);
  webServer.on("/api/history/hourly.csv", HTTP_GET, handleHistoryHourlyCsv);
  webServer.on("/api/history/snapshots", HTTP_GET, handleHistorySnapshots);
  webServer.on("/api/history/watering/runs", HTTP_GET, handleWaterRuns);
  webServer.on("/api/history/watering/polls", HTTP_GET, handleWaterPolls);
  webServer.onNotFound(handleNotFound);
  webServer.begin();
  webOK = true;
  Serial.println("[WEB] server ready: http://" + WiFi.softAPIP().toString() + "/dashboard");
}

void handleWebClients() {
  if (apOK) dnsServer.processNextRequest();
  if (webOK) webServer.handleClient();
}

void applyPendingNetworkRestartIfDue() {
  if (!pendingNetworkRestart || millis() < pendingNetworkRestartAt) return;
  pendingNetworkRestart = false;
  setStatus("applying network settings");
  startLocalNetwork();
  connectWiFi();
}

// --------------------------- WiFi / Time ---------------------------
bool tryWiFi(const String &ssid, const String &password, uint32_t timeoutMs) {
  if (!ssid.length()) return false;
  WiFi.disconnect(false, false);
  delay(200);
  WiFi.mode(cfg.apEnabled ? WIFI_AP_STA : WIFI_STA);
  WiFi.setSleep(false);
  if (password.length() == 0) {
    setStatus("connecting open WiFi " + ssid);
    WiFi.begin(ssid.c_str());
  } else {
    setStatus("connecting secured WiFi " + ssid);
    WiFi.begin(ssid.c_str(), password.c_str());
  }
  renderBootScreen(lastStatus);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    if (apOK) dnsServer.processNextRequest();
    if (webOK) webServer.handleClient();
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

void connectWiFi() {
  wifiOK = tryWiFi(cfg.wifiSsid, cfg.wifiPassword, 18000);
  if (!wifiOK && cfg.fallbackWifiSsid.length()) {
    wifiOK = tryWiFi(cfg.fallbackWifiSsid, cfg.fallbackWifiPassword, 22000);
  }
  if (wifiOK) setStatus("WiFi OK IP " + WiFi.localIP().toString());
  else setStatus("WiFi failed on primary and fallback");
}

void syncTime() {
  if (!wifiOK) return;
  configTzTime(cfg.tzRule.c_str(), "pool.ntp.org", "time.nist.gov", "time.google.com");
  struct tm t;
  uint32_t start = millis();
  while (!getLocalTime(&t, 1000) && millis() - start < 20000) delay(250);
  if (getLocalTime(&t, 1000)) setStatus("time synced " + nowIsoLocal());
  else setStatus("time sync failed");
}

// --------------------------- Weather fetch ---------------------------
String makeForecastUrl() {
  String url = "https://api.open-meteo.com/v1/forecast?";
  url += "latitude=" + String(cfg.latitude, 6);
  url += "&longitude=" + String(cfg.longitude, 6);
  url += "&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,rain,showers,weather_code,cloud_cover,pressure_msl,wind_speed_10m,wind_direction_10m,wind_gusts_10m";
  url += "&hourly=temperature_2m,relative_humidity_2m,dew_point_2m,apparent_temperature,precipitation_probability,precipitation,rain,showers,weather_code,cloud_cover,pressure_msl,visibility,wind_speed_10m,wind_gusts_10m,wind_direction_10m,shortwave_radiation,evapotranspiration,et0_fao_evapotranspiration,vapour_pressure_deficit,soil_temperature_0cm,soil_temperature_6cm,soil_temperature_18cm,soil_moisture_0_to_1cm,soil_moisture_1_to_3cm,soil_moisture_3_to_9cm";
  url += "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,precipitation_sum,wind_speed_10m_max,wind_gusts_10m_max,shortwave_radiation_sum,et0_fao_evapotranspiration,uv_index_max,sunrise,sunset";
  url += "&temperature_unit=fahrenheit&wind_speed_unit=mph&precipitation_unit=inch";
  url += "&timezone=America%2FBoise&forecast_days=7";
  return url;
}

bool httpsGet(const String &url, String &body) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(25000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    setStatus("http.begin failed");
    return false;
  }
  http.addHeader("User-Agent", "CastleWeatherRLCD/1.0");
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    setStatus("HTTP " + String(code));
    http.end();
    return false;
  }
  body = http.getString();
  http.end();
  return body.length() > 100;
}

float arrFloat(JsonObject obj, const char *key, int idx) {
  JsonArray a = obj[key].as<JsonArray>();
  if (a.isNull() || idx < 0 || idx >= (int)a.size() || a[idx].isNull()) return NAN;
  return a[idx].as<float>();
}

String arrString(JsonObject obj, const char *key, int idx) {
  JsonArray a = obj[key].as<JsonArray>();
  if (a.isNull() || idx < 0 || idx >= (int)a.size() || a[idx].isNull()) return "";
  return String(a[idx].as<const char *>());
}

int findTimeIndex(JsonObject hourly, const String &t) {
  JsonArray times = hourly["time"].as<JsonArray>();
  if (times.isNull()) return 0;
  for (int i = 0; i < (int)times.size(); i++) {
    String ht = times[i].as<const char *>();
    if (ht >= t) return i;
  }
  return 0;
}

float sumHourly(JsonObject hourly, const char *key, int start, int count) {
  JsonArray arr = hourly[key].as<JsonArray>();
  if (arr.isNull()) return 0;
  float sum = 0;
  int end = min((int)arr.size(), start + count);
  for (int i = start; i < end; i++) {
    if (!arr[i].isNull()) sum += arr[i].as<float>();
  }
  return sum;
}

int findExactTime(JsonObject hourly, const String &target) {
  JsonArray times = hourly["time"].as<JsonArray>();
  if (times.isNull()) return -1;
  for (int i = 0; i < (int)times.size(); i++) {
    const char *s = times[i] | "";
    if (target == s) return i;
  }
  return -1;
}

void updateLocalSensors(Summary &s) {
  if (shtcOK) {
    sensors_event_t humidity, temp;
    if (shtc3.getEvent(&humidity, &temp)) {
      s.localTempF = temp.temperature * 9.0f / 5.0f + 32.0f;
      s.localRh = humidity.relative_humidity;
    }
  }
  s.batteryV = readBatteryVoltage();
}


String weekdayShortFromDate(const String &ymd) {
  if (ymd.length() < 10) return "--";
  struct tm t = {};
  t.tm_year = ymd.substring(0, 4).toInt() - 1900;
  t.tm_mon = ymd.substring(5, 7).toInt() - 1;
  t.tm_mday = ymd.substring(8, 10).toInt();
  t.tm_hour = 12;
  mktime(&t);
  char buf[8];
  strftime(buf, sizeof(buf), "%a", &t);
  return String(buf);
}

void populateGraph(JsonObject hourly, int start) {
  graph = GraphModel();
  JsonArray times = hourly["time"].as<JsonArray>();
  if (times.isNull()) return;
  int end = min((int)times.size(), start + 48);
  for (int i = start; i < end; i++) {
    int gi = i - start;
    graph.tempF[gi] = arrFloat(hourly, "temperature_2m", i);
    graph.precipProb[gi] = arrFloat(hourly, "precipitation_probability", i);
    graph.precipIn[gi] = arrFloat(hourly, "precipitation", i);
    graph.windMph[gi] = arrFloat(hourly, "wind_speed_10m", i);
    graph.et0In[gi] = arrFloat(hourly, "et0_fao_evapotranspiration", i);
    String ts = times[i].as<const char *>();
    graph.hour[gi] = ts.length() >= 13 ? ts.substring(11, 13) : String(gi);
    graph.n++;
  }
  graph.valid = graph.n >= 2;
}

void populateDailyCards(JsonObject daily) {
  for (int i = 0; i < 5; i++) dailyCards[i] = DayForecast();
  JsonArray times = daily["time"].as<JsonArray>();
  if (times.isNull()) return;
  int n = min(5, (int)times.size());
  for (int i = 0; i < n; i++) {
    String d = arrString(daily, "time", i);
    dailyCards[i].dow = weekdayShortFromDate(d);
    dailyCards[i].code = (int)arrFloat(daily, "weather_code", i);
    dailyCards[i].highF = arrFloat(daily, "temperature_2m_max", i);
    dailyCards[i].lowF = arrFloat(daily, "temperature_2m_min", i);
    dailyCards[i].precipProb = arrFloat(daily, "precipitation_probability_max", i);
  }
}

void computeSummary(JsonDocument &doc, Summary &s) {
  s = Summary();
  s.valid = true;
  s.issueLocal = nowIsoLocal();
  JsonObject current = doc["current"].as<JsonObject>();
  JsonObject hourly = doc["hourly"].as<JsonObject>();
  JsonObject daily = doc["daily"].as<JsonObject>();

  s.currentTime = current["time"] | "";
  s.tempF = current["temperature_2m"] | NAN;
  s.apparentF = current["apparent_temperature"] | NAN;
  s.rh = current["relative_humidity_2m"] | NAN;
  s.windMph = current["wind_speed_10m"] | NAN;
  s.gustMph = current["wind_gusts_10m"] | NAN;
  s.precipNowIn = current["precipitation"] | NAN;
  s.weatherCode = current["weather_code"] | -1;

  int start = findTimeIndex(hourly, s.currentTime);
  s.pressureInHg = (current["pressure_msl"] | arrFloat(hourly, "pressure_msl", start)) * 0.029529983f;
  float visMeters = arrFloat(hourly, "visibility", start);
  s.visibilityMi = isnan(visMeters) ? NAN : visMeters * 0.000621371f;
  s.precipProbPct = arrFloat(hourly, "precipitation_probability", start);
  s.et0_24_in = sumHourly(hourly, "et0_fao_evapotranspiration", start, 24);
  s.et0_72_in = sumHourly(hourly, "et0_fao_evapotranspiration", start, 72);
  s.et0_7d_in = sumHourly(hourly, "et0_fao_evapotranspiration", start, 168);
  s.precip24_in = sumHourly(hourly, "precipitation", start, 24);
  s.precip72_in = sumHourly(hourly, "precipitation", start, 72);
  s.openWater24_in = s.et0_24_in * cfg.openWaterFactor;
  s.cropNeed24_in = s.et0_24_in * cfg.cropKc;
  s.netDeficit24_in = max(0.0f, s.cropNeed24_in - s.precip24_in);
  s.grossIrrigation24_in = s.netDeficit24_in / max(0.01f, cfg.irrigationEfficiency);
  s.gallonsPerArea24 = inToGal(s.grossIrrigation24_in, cfg.displayAreaSqFt);

  s.today = arrString(daily, "time", 0);
  s.dayHighF = arrFloat(daily, "temperature_2m_max", 0);
  s.dayLowF = arrFloat(daily, "temperature_2m_min", 0);
  s.dayPrecipIn = arrFloat(daily, "precipitation_sum", 0);
  s.dayEt0In = arrFloat(daily, "et0_fao_evapotranspiration", 0);
  s.uvIndex = arrFloat(daily, "uv_index_max", 0);
  s.sunrise = arrString(daily, "sunrise", 0);
  s.sunset = arrString(daily, "sunset", 0);
  populateDailyCards(daily);
  populateGraph(hourly, start);
  updateLocalSensors(s);
}

void logManualLocalObservation(const Summary &s) {
  if (!sdOK) return;
  String line = "{";
  line += "\"time\":\"" + nowIsoLocal() + "\"";
  line += ",\"address\":\"" + cfg.address + "\"";
  line += ",\"local_temp_f\":" + f2(s.localTempF);
  line += ",\"local_rh_pct\":" + f2(s.localRh);
  line += ",\"battery_v\":" + f2(s.batteryV);
  line += ",\"forecast_temp_f\":" + f2(s.tempF);
  line += ",\"forecast_rh_pct\":" + f2(s.rh);
  line += "}\n";
  appendFile("/weather/obs/local_obs.jsonl", line);
}

void logSnapshotLine(const Summary &s, const String &rawPath) {
  if (!sdOK) return;
  String line = "{";
  line += "\"issue_time\":\"" + s.issueLocal + "\"";
  line += ",\"address\":\"" + cfg.address + "\"";
  line += ",\"lat\":" + String(cfg.latitude, 6);
  line += ",\"lon\":" + String(cfg.longitude, 6);
  line += ",\"raw_path\":\"" + rawPath + "\"";
  line += ",\"temp_f\":" + f2(s.tempF);
  line += ",\"rh_pct\":" + f2(s.rh);
  line += ",\"wind_mph\":" + f2(s.windMph);
  line += ",\"et0_24_in\":" + f3(s.et0_24_in);
  line += ",\"precip_24_in\":" + f3(s.precip24_in);
  line += ",\"net_deficit_24_in\":" + f3(s.netDeficit24_in);
  line += ",\"gross_irrigation_24_in\":" + f3(s.grossIrrigation24_in);
  line += ",\"gallons_per_area_24\":" + f2(s.gallonsPerArea24);
  line += "}\n";
  appendFile("/weather/logs/forecast_snapshots.jsonl", line);
}

void logHourlyRows(JsonDocument &doc, const String &issue) {
  if (!sdOK) return;
  const char *path = "/weather/ml/hourly_forecast_rows.csv";
  ensureCsvHeader(path, "issue_time,target_time,lead_hours,temp_f,rh_pct,dew_f,apparent_f,precip_probability_pct,precip_in,rain_in,showers_in,weather_code,cloud_cover_pct,pressure_msl_hpa,visibility_m,wind_mph,gust_mph,wind_dir_deg,shortwave_wm2,actual_evap_in,et0_in,vpd_kpa,soil_temp_0cm_f,soil_temp_6cm_f,soil_temp_18cm_f,soil_moisture_0_1cm,soil_moisture_1_3cm,soil_moisture_3_9cm");

  JsonObject current = doc["current"].as<JsonObject>();
  JsonObject hourly = doc["hourly"].as<JsonObject>();
  String currentTime = current["time"] | "";
  int start = findTimeIndex(hourly, currentTime);
  JsonArray times = hourly["time"].as<JsonArray>();
  if (times.isNull()) return;

  File f = SD_MMC.open(path, FILE_APPEND);
  if (!f) return;
  int end = min((int)times.size(), start + 168);
  for (int i = start; i < end; i++) {
    String target = times[i].as<const char *>();
    int lead = i - start;
    f.print(csvEscape(issue)); f.print(',');
    f.print(csvEscape(target)); f.print(',');
    f.print(lead); f.print(',');
    const char *cols[] = {"temperature_2m","relative_humidity_2m","dew_point_2m","apparent_temperature","precipitation_probability","precipitation","rain","showers","weather_code","cloud_cover","pressure_msl","visibility","wind_speed_10m","wind_gusts_10m","wind_direction_10m","shortwave_radiation","evapotranspiration","et0_fao_evapotranspiration","vapour_pressure_deficit","soil_temperature_0cm","soil_temperature_6cm","soil_temperature_18cm","soil_moisture_0_to_1cm","soil_moisture_1_to_3cm","soil_moisture_3_to_9cm"};
    for (size_t c = 0; c < sizeof(cols) / sizeof(cols[0]); c++) {
      float v = arrFloat(hourly, cols[c], i);
      f.print(isnan(v) ? "" : String(v, 4));
      if (c < sizeof(cols) / sizeof(cols[0]) - 1) f.print(',');
    }
    f.print('\n');
  }
  f.close();
}

void readLastMeta(String &issue, String &path) {
  issue = "";
  path = "";
  if (!sdOK || !SD_MMC.exists("/weather/state/last_meta.json")) return;
  String body = readFileString("/weather/state/last_meta.json", 2048);
  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, body)) return;
  issue = doc["issue_time"] | "";
  path = doc["raw_path"] | "";
}

void writeLastMeta(const String &issue, const String &path) {
  String body = "{\"issue_time\":\"" + issue + "\",\"raw_path\":\"" + path + "\"}\n";
  writeFile("/weather/state/last_meta.json", body);
}

void logForecastDeltas(JsonDocument &prev, const String &prevIssue, JsonDocument &curr, const String &currIssue) {
  if (!sdOK) return;
  const char *path = "/weather/ml/forecast_deltas.csv";
  ensureCsvHeader(path, "previous_issue_time,current_issue_time,target_time,lead_hours,temp_delta_f,precip_probability_delta_pct,precip_delta_in,et0_delta_in,wind_delta_mph,gust_delta_mph,rh_delta_pct");

  JsonObject pc = prev["current"].as<JsonObject>();
  JsonObject ph = prev["hourly"].as<JsonObject>();
  JsonObject cc = curr["current"].as<JsonObject>();
  JsonObject ch = curr["hourly"].as<JsonObject>();
  int start = findTimeIndex(ch, String(cc["time"] | ""));
  JsonArray ctimes = ch["time"].as<JsonArray>();
  if (ctimes.isNull()) return;

  File f = SD_MMC.open(path, FILE_APPEND);
  if (!f) return;
  int end = min((int)ctimes.size(), start + 96);
  for (int ci = start; ci < end; ci++) {
    String target = ctimes[ci].as<const char *>();
    int pi = findExactTime(ph, target);
    if (pi < 0) continue;
    int lead = ci - start;
    auto delta = [](float a, float b) -> String {
      if (isnan(a) || isnan(b)) return "";
      return String(a - b, 4);
    };
    f.print(csvEscape(prevIssue)); f.print(',');
    f.print(csvEscape(currIssue)); f.print(',');
    f.print(csvEscape(target)); f.print(',');
    f.print(lead); f.print(',');
    f.print(delta(arrFloat(ch, "temperature_2m", ci), arrFloat(ph, "temperature_2m", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "precipitation_probability", ci), arrFloat(ph, "precipitation_probability", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "precipitation", ci), arrFloat(ph, "precipitation", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "et0_fao_evapotranspiration", ci), arrFloat(ph, "et0_fao_evapotranspiration", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "wind_speed_10m", ci), arrFloat(ph, "wind_speed_10m", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "wind_gusts_10m", ci), arrFloat(ph, "wind_gusts_10m", pi))); f.print(',');
    f.print(delta(arrFloat(ch, "relative_humidity_2m", ci), arrFloat(ph, "relative_humidity_2m", pi)));
    f.print('\n');
  }
  f.close();
}

String saveRawForecast(const String &body) {
  String day = todayString();
  String dir = "/weather/raw/" + day;
  ensureDir(dir.c_str());
  String path = dir + "/forecast_" + timeForFile() + ".json";
  if (writeFile(path.c_str(), body)) return path;
  return "";
}

bool fetchAndLogForecast() {
  if (WiFi.status() != WL_CONNECTED) {
    wifiOK = false;
    connectWiFi();
    if (!wifiOK) return false;
  }

  String url = makeForecastUrl();
  String body;
  setStatus("fetching Open-Meteo");
  if (!httpsGet(url, body)) {
    failedFetches++;
    return false;
  }

  DynamicJsonDocument doc(JSON_CAPACITY);
  DeserializationError err = deserializeJson(doc, body);
  if (err) {
    setStatus(String("JSON parse failed: ") + err.c_str());
    failedFetches++;
    return false;
  }

  String prevIssue, prevPath;
  readLastMeta(prevIssue, prevPath);

  Summary s;
  computeSummary(doc, s);
  String rawPath = saveRawForecast(body);
  if (rawPath.length() == 0) setStatus("forecast fetched but raw save failed");

  logSnapshotLine(s, rawPath);
  logHourlyRows(doc, s.issueLocal);
  logManualLocalObservation(s);

  if (prevPath.length() && SD_MMC.exists(prevPath.c_str())) {
    String prevBody = readFileString(prevPath.c_str(), 1024 * 1024);
    DynamicJsonDocument prevDoc(JSON_CAPACITY);
    if (!deserializeJson(prevDoc, prevBody)) {
      logForecastDeltas(prevDoc, prevIssue, doc, s.issueLocal);
    }
  }

  writeLastMeta(s.issueLocal, rawPath);
  latest = s;
  lastIssueLocal = s.issueLocal;
  lastRawPath = rawPath;
  successfulFetches++;
  setStatus("updated " + s.issueLocal);
  return true;
}

// --------------------------- Setup / loop ---------------------------
void initSD() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);
#endif
  sdOK = SD_MMC.begin("/sdcard", true, false, 40000); // 1-bit mode
  if (!sdOK) {
    Serial.println("[SD] mount failed. Confirm FAT32 card and SDMMC pins/core support.");
    return;
  }
  uint8_t cardType = SD_MMC.cardType();
  if (cardType == CARD_NONE) {
    sdOK = false;
    Serial.println("[SD] no card detected");
    return;
  }
  Serial.printf("[SD] OK size=%llu MB\n", SD_MMC.cardSize() / (1024ULL * 1024ULL));
  ensureDirs();
  writeDefaultConfigIfMissing();
  loadConfig();
}

void initDisplay() {
  Serial.println("[DISPLAY] init");
  lcd.initialize();
  lcd.High_Power_Mode();
  lcd.display_Inversion(false);
  lcd.clearDisplay();
  u8g2.begin(lcd);
  setTextDefaults();
}

void initSensors() {
  Wire.begin(I2C_SDA, I2C_SCL);
  shtcOK = shtc3.begin(&Wire);
  Serial.printf("[SHTC3] %s\n", shtcOK ? "OK" : "not found");
  pinMode(KEY_PIN, INPUT_PULLUP);
}

void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\nCastle Weather RLCD Logger boot");
  initSD();
  initDisplay();
  initSensors();
  renderBootScreen("Boot complete");
  startLocalNetwork();
  beginWebServer();
  connectWiFi();
  renderBootScreen(lastStatus);
  syncTime();
  fetchAndLogForecast();
  setStatus("fetching garden controller");
  bool gardenBootOK = pollGardenState();
  setStatus(gardenBootOK ? "garden controller OK" : "garden controller poll failed");
  renderCurrentScreen();
  lastPollMs = millis();
  lastWaterPollMs = millis();
  lastDisplayMs = millis();
}

void loop() {
  handleWebClients();
  applyPendingNetworkRestartIfDue();
  uint32_t now = millis();

  // Press KEY to force immediate fetch and redraw.
  static bool keyWasDown = false;
  bool keyDown = digitalRead(KEY_PIN) == LOW;
  if (keyDown && !keyWasDown) {
    setStatus("manual refresh");
    fetchAndLogForecast();
    setStatus("manual garden poll");
    pollGardenState();
    renderCurrentScreen();
    lastPollMs = now;
    lastWaterPollMs = now;
    lastDisplayMs = now;
  }
  keyWasDown = keyDown;

  int minuteKey = currentClockMinuteKey();
  if (minuteKey >= 0 && minuteKey != lastClockMinuteKey) {
    if (latest.valid) updateLocalSensors(latest);
    renderCurrentScreen();
    lastDisplayMs = now;
  }

  if (cfg.gardenApiEnabled && now - lastWaterPollMs > max(10UL, cfg.gardenPollSeconds) * 1000UL) {
    bool wasActive = watering.active;
    pollGardenState();
    if (watering.active || wasActive || displayedWateringScreen) {
      renderCurrentScreen();
      lastDisplayMs = now;
    }
    lastWaterPollMs = now;
  }

  if (now - lastDisplayMs > cfg.displayMinutes * 60UL * 1000UL) {
    if (latest.valid) updateLocalSensors(latest);
    renderCurrentScreen();
    lastDisplayMs = now;
  }

  if (now - lastPollMs > cfg.pollMinutes * 60UL * 1000UL) {
    fetchAndLogForecast();
    renderCurrentScreen();
    lastPollMs = now;
    lastDisplayMs = now;
  }

  delay(50);
}
