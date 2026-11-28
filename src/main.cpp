#include <Arduino.h>
#include "esp_system.h"
#include "esp_heap_caps.h"
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Arduino_GFX_Library.h>
#include <Wire.h>
#include <SPI.h>
#include <lvgl.h>
#include <misc/lv_timer.h>
#include <hal/lv_hal_tick.h>
#include <vector>
#include <math.h>

// ============================================================================
// HARDWARE DECLARATIONS (ESP32-8048S070 / ST7262 / GT911)
// ============================================================================
// Verified RGB pinout and timing on the Sunton ESP32-8048S070 hardware.
Arduino_ESP32RGBPanel *rgb = new Arduino_ESP32RGBPanel(
  41,40,39,42, 14,21,47,48,45, 9,46,3,8,16,1, 15,7,6,5,4,
  0,210,30,16, 0,22,13,10, 1,16000000);
Arduino_RGB_Display *gfx = new Arduino_RGB_Display(800,480,rgb,0,true);

#ifndef VENUS_TEST_STAGE
#define VENUS_TEST_STAGE 3
#endif
static_assert(VENUS_TEST_STAGE >= 0 && VENUS_TEST_STAGE <= 3, "Invalid test stage");

static bool wifiApStarted = false, wifiStaStarted = false;
static uint32_t loopStartMs = 0;

static constexpr uint16_t W = 800, H = 480;
static constexpr int BL = 2, TOUCH_SDA = 19, TOUCH_SCL = 20, TOUCH_RST = 38;
static constexpr uint32_t STALE_MS = 90000;
static constexpr uint32_t RECONNECT_MS = 5000;
static constexpr uint32_t KEEPALIVE_MS = 30000;
static constexpr uint32_t UI_MS = 500;
static constexpr uint32_t WIFI_RETRY_MS = 15000;

// Backlight LEDC PWM setup (300 Hz matches Sunton ESP32-8048S070 backlight driver)
static constexpr uint8_t BL_PWM_CHANNEL = 1;
static constexpr uint32_t BL_PWM_FREQ = 300;
static constexpr uint8_t BL_PWM_RES = 8; // 0-255
static bool blPwmAttached = false;
static uint32_t flushCount = 0;

// ============================================================================
// GLOBALS & STATE
// ============================================================================
Preferences prefs;
WebServer server(80);
WiFiClient net;
PubSubClient mqtt(net);

String wifiSsid, wifiPass, mqttHost, portalId, mqttUser, mqttPass;
uint16_t mqttPort = 1883;
String apPass = "venusdisplay";
String apSsid = "";
bool apActive = false;

uint8_t brightnessPct = 100;      // 10 - 100% (100 = steady HIGH, matches verified hardware)
uint32_t sleepTimeoutSec = 300;   // 0 = never, 60, 180, 300, 600
float configuredBatteryAh = 0.0f; // 0 = auto (use BMS InstalledCapacity / Capacity)
uint32_t lastActivityMs = 0;
bool isScreenSleeping = false;

uint32_t lastWifiTry = 0, lastMqttTry = 0, lastKeepalive = 0, lastUi = 0;
uint32_t mqttMessagesReceived = 0;
uint32_t lastMqttMsgTime = 0;
uint8_t touchAddr = 0;
int currentPage = 0;

// ============================================================================
// DATA MODEL (VICTRON D-BUS / MQTT)
// ============================================================================
struct Value {
  float n = NAN;
  uint32_t at = 0;
  bool valid(uint32_t maxAge = STALE_MS) const {
    return isfinite(n) && (millis() - at < maxAge);
  }
};

struct Data {
  // System aggregates (from system/0)
  Value systemPvPower;
  Value systemBatteryPower;
  Value systemBatterySoc;
  Value systemBatteryVoltage;
  Value systemBatteryCurrent;
  Value batteryState;        // 0=idle, 1=charging, 2=discharging
  Value timeToGo;

  // Single-device selected metrics
  Value pvPower;
  Value pvVoltage;
  Value pvCurrent;
  Value solarBatVoltage;
  Value yieldToday;
  Value yieldYesterday;
  Value maxPowerToday;
  Value chargeState;
  Value chargerError;

  // Battery metrics (from battery/<instance>)
  Value soc;
  Value voltage;
  Value current;
  Value batteryPower;
  Value batteryTemp;
  Value batteryConsumed;
  Value batteryCapacity;       // Remaining capacity (Ah) from battery/<inst>/Capacity
  Value installedCapacity;     // Nominal total capacity (Ah) from battery/<inst>/InstalledCapacity

  // AC / Inverter / Grid metrics
  Value acLoad;
  Value acLoadL1, acLoadL2, acLoadL3;
  Value acIn;
  Value acInL1, acInL2, acInL3;
  Value gridVoltage;
  Value gridFreq;
  Value acVoltage;
  Value acFreq;
  Value inverterState;
  Value inverterMode;
  Value activeInSource;     // 0=None, 1=Grid, 2=Generator, 3=Shore
  Value activeInConnected;
} d;

struct Device {
  String service;
  int instance;
  String id;
  String productName;
  String customName;
  uint32_t seen;
};

std::vector<Device> devices;
String selectedBattery = "auto", selectedSolar = "auto", selectedInverter = "auto";
String resolvedBattery = "", resolvedSolar = "", resolvedInverter = "";

// ============================================================================
// LVGL OBJECTS & UI THEME
// ============================================================================
static lv_disp_draw_buf_t drawBuf;
static lv_color_t *buf1 = nullptr, *buf2 = nullptr;
static lv_disp_drv_t dispDrv;
static lv_indev_drv_t inputDrv;

static lv_obj_t *screen = nullptr, *content = nullptr, *statusLabel = nullptr, *pageLabel = nullptr;
static lv_obj_t *navBtns[6] = {};
static lv_obj_t *metricLabels[24] = {};
static lv_obj_t *metricBars[2] = {};
static lv_obj_t *infoLabel = nullptr;

static lv_color_t color(uint32_t rgb) { return lv_color_hex(rgb); }
static const uint32_t BG = 0x071426, CARD = 0x112842, BORDER = 0x223E5E;
static const uint32_t TEXT_WHITE = 0xF0F7FF, MUTED = 0x8DA4BE;
static const uint32_t TEXT_CYAN = 0x27B7F7, TEXT_GREEN = 0x56E487;
static const uint32_t TEXT_YELLOW = 0xFFD13B, TEXT_RED = 0xFF6472;

// ============================================================================
// BACKLIGHT MANAGEMENT
// ============================================================================
static void setBacklightBrightness(uint8_t pct) {
  if (pct > 100) pct = 100;
  if (pct == 0 || pct == 100) {
    if (blPwmAttached) {
      ledcDetachPin(BL);
      blPwmAttached = false;
    }
    pinMode(BL, OUTPUT);
    digitalWrite(BL, pct == 100 ? HIGH : LOW);
  } else {
    if (!blPwmAttached) {
      ledcSetup(BL_PWM_CHANNEL, BL_PWM_FREQ, BL_PWM_RES);
      ledcAttachPin(BL, BL_PWM_CHANNEL);
      blPwmAttached = true;
    }
    uint32_t duty = (pct * 255) / 100;
    ledcWrite(BL_PWM_CHANNEL, duty);
  }
}

static void initBacklight() {
  // Keep backlight off until RGB panel is initialized and cleared
  setBacklightBrightness(0);
}

// ============================================================================
// DISPLAY & TOUCH DRIVERS
// ============================================================================
static void flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels) {
  int x = area->x1, y = area->y1, w = area->x2 - area->x1 + 1, h = area->y2 - area->y1 + 1;
  ++flushCount;
  gfx->draw16bitRGBBitmap(x, y, (uint16_t*)pixels, w, h);
  lv_disp_flush_ready(drv);
}

static bool gtRead(uint16_t reg, uint8_t *buf, size_t len) {
  if (!touchAddr) return false;
  Wire.beginTransmission(touchAddr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 255));
  if (Wire.endTransmission(false) != 0) return false;
  size_t n = Wire.requestFrom((int)touchAddr, (int)len);
  if (n != len) return false;
  for (size_t i = 0; i < len; i++) buf[i] = Wire.read();
  return true;
}

static void gtWrite(uint16_t reg, uint8_t v) {
  Wire.beginTransmission(touchAddr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 255));
  Wire.write(v);
  Wire.endTransmission();
}

static void initTouch() {
  Wire.begin(TOUCH_SDA, TOUCH_SCL, 400000);
  pinMode(TOUCH_RST, OUTPUT);
  digitalWrite(TOUCH_RST, LOW);
  delay(12);
  digitalWrite(TOUCH_RST, HIGH);
  delay(120);
  for (uint8_t a : {(uint8_t)0x5D, (uint8_t)0x14}) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { touchAddr = a; break; }
  }
  Serial.printf("GT911 touch address: 0x%02X (%s)\n", touchAddr, touchAddr ? "detected" : "not detected");
  if (touchAddr) {
    uint8_t id[4] = {0};
    if (gtRead(0x8140, id, sizeof(id)))
      Serial.printf("GT911 product ID: %c%c%c%c\n", id[0], id[1], id[2], id[3]);
    else Serial.println("GT911 product ID read failed");
  }
}

static void touchRead(lv_indev_drv_t *drv, lv_indev_data_t *out) {
  static uint16_t x = 0;
  static uint16_t y = 0;
  static bool pressed = false;
  static bool ignoreUntilRelease = false;

  out->state = pressed ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
  out->point = {(lv_coord_t)x, (lv_coord_t)y};
  if (!touchAddr) return;

  uint8_t status = 0;
  if (!gtRead(0x814E, &status, 1)) return;
  if (!(status & 0x80)) return;

  uint8_t count = status & 0x0F;
  if (count >= 1 && count <= 5) {
    uint8_t pt[8];
    if (gtRead(0x814F, pt, sizeof(pt))) {
      uint16_t tx = pt[1] | (pt[2] << 8);
      uint16_t ty = pt[3] | (pt[4] << 8);
      if (tx < W && ty < H) {
        x = tx;
        y = ty;
        lastActivityMs = millis();
        // If waking up from sleep, swallow the entire tap until finger lifts
        if (isScreenSleeping) {
          isScreenSleeping = false;
          ignoreUntilRelease = true;
          setBacklightBrightness(brightnessPct);
          pressed = false;
        } else if (!ignoreUntilRelease) {
          pressed = true;
        }
      }
    }
  } else if (count == 0) {
    pressed = false;
    ignoreUntilRelease = false;
  }

  gtWrite(0x814E, 0);
  out->state = pressed ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
  out->point = {(lv_coord_t)x, (lv_coord_t)y};
}

// ============================================================================
// DATA RESOLUTION & HELPERS
// ============================================================================
static void assign(Value &v, float n) { v.n = n; v.at = millis(); }

static float getEffectiveSolarPower() {
  if (d.systemPvPower.valid()) return d.systemPvPower.n;
  if (d.pvPower.valid()) return d.pvPower.n;
  return NAN;
}

static float getEffectiveBatterySoc() {
  if (d.soc.valid()) return d.soc.n;
  if (d.systemBatterySoc.valid()) return d.systemBatterySoc.n;
  return NAN;
}

static float getEffectiveBatteryPower() {
  if (d.batteryPower.valid()) return d.batteryPower.n;
  if (d.systemBatteryPower.valid()) return d.systemBatteryPower.n;
  if (d.voltage.valid() && d.current.valid()) return d.voltage.n * d.current.n;
  return NAN;
}

static float getEffectiveBatteryVoltage() {
  if (d.voltage.valid()) return d.voltage.n;
  if (d.systemBatteryVoltage.valid()) return d.systemBatteryVoltage.n;
  return NAN;
}

static float getEffectiveBatteryCurrent() {
  if (d.current.valid()) return d.current.n;
  if (d.systemBatteryCurrent.valid()) return d.systemBatteryCurrent.n;
  return NAN;
}

static float getEffectiveAcLoad() {
  float sum = 0.0f;
  bool hasPhase = false;
  if (d.acLoadL1.valid()) { sum += d.acLoadL1.n; hasPhase = true; }
  if (d.acLoadL2.valid()) { sum += d.acLoadL2.n; hasPhase = true; }
  if (d.acLoadL3.valid()) { sum += d.acLoadL3.n; hasPhase = true; }
  if (hasPhase) return sum;
  if (d.acLoad.valid()) return d.acLoad.n;
  return NAN;
}

static float getEffectiveGridPower() {
  float sum = 0.0f;
  bool hasPhase = false;
  if (d.acInL1.valid()) { sum += d.acInL1.n; hasPhase = true; }
  if (d.acInL2.valid()) { sum += d.acInL2.n; hasPhase = true; }
  if (d.acInL3.valid()) { sum += d.acInL3.n; hasPhase = true; }
  if (hasPhase) return sum;
  if (d.acIn.valid()) return d.acIn.n;
  return NAN;
}

static float getGridVoltage() {
  if (d.gridVoltage.valid()) return d.gridVoltage.n;
  return NAN;
}

static float getAcOutputVoltage() {
  if (d.acVoltage.valid()) return d.acVoltage.n;
  if (d.gridVoltage.valid()) return d.gridVoltage.n;
  return NAN;
}

static float getAcOutputFreq() {
  if (d.acFreq.valid()) return d.acFreq.n;
  if (d.gridFreq.valid()) return d.gridFreq.n;
  return NAN;
}

static float getSolarBatteryVoltage() {
  if (d.solarBatVoltage.valid()) return d.solarBatVoltage.n;
  return getEffectiveBatteryVoltage();
}

static float getEffectiveSolarCurrent() {
  if (d.pvCurrent.valid()) return d.pvCurrent.n;
  float pwr = (selectedSolar != "auto" && d.pvPower.valid()) ? d.pvPower.n : getEffectiveSolarPower();
  if (isfinite(pwr) && d.pvVoltage.valid()) {
    if (d.pvVoltage.n > 1.0f) {
      float curr = pwr / d.pvVoltage.n;
      return curr > 0.0f ? curr : 0.0f;
    }
    if (pwr <= 0.5f) return 0.0f;
  }
  return NAN;
}

static bool hasGridData() {
  return d.activeInConnected.valid() || isfinite(getEffectiveGridPower()) || isfinite(getGridVoltage());
}

static bool isGridActive() {
  if (d.activeInConnected.valid()) return d.activeInConnected.n > 0.5f;
  float gp = getEffectiveGridPower();
  float gv = getGridVoltage();
  return (isfinite(gp) && fabsf(gp) > 10.0f) || (isfinite(gv) && gv > 50.0f);
}

static String show(const Value &v, const char *unit, int dec = 0) {
  if (!v.valid()) return "--";
  return String(v.n, dec) + (unit[0] ? String(" ") + unit : String(""));
}

static String showFloat(float val, const char *unit, int dec = 0) {
  if (!isfinite(val)) return "--";
  return String(val, dec) + (unit[0] ? String(" ") + unit : String(""));
}

static float getEffectiveBatteryInstalledAh(float soc) {
  if (configuredBatteryAh > 0.0f) return configuredBatteryAh;
  if (isfinite(d.installedCapacity.n) && d.installedCapacity.n > 0.0f) return d.installedCapacity.n;
  if (d.batteryCapacity.valid() && d.batteryCapacity.n > 0.0f && isfinite(soc) && soc > 1.0f) {
    return d.batteryCapacity.n / (soc / 100.0f);
  }
  return NAN;
}

static float getEffectiveBatteryRemainingAh(float soc) {
  if (d.batteryCapacity.valid() && d.batteryCapacity.n >= 0.0f) return d.batteryCapacity.n;
  float totalAh = getEffectiveBatteryInstalledAh(soc);
  if (isfinite(totalAh) && isfinite(soc)) {
    return totalAh * constrain(soc, 0.0f, 100.0f) / 100.0f;
  }
  return NAN;
}

static float getEffectiveBatteryConsumedAh(float soc, bool *isEstimated = nullptr) {
  if (d.batteryConsumed.valid()) {
    if (isEstimated) *isEstimated = false;
    return d.batteryConsumed.n;
  }
  float totalAh = getEffectiveBatteryInstalledAh(soc);
  if (isfinite(totalAh) && totalAh > 0.0f) {
    float remAh = getEffectiveBatteryRemainingAh(soc);
    if (isfinite(remAh)) {
      float consumed = totalAh - remAh;
      if (consumed < 0.0f) consumed = 0.0f;
      if (isEstimated) *isEstimated = true;
      return consumed > 0.05f ? -consumed : 0.0f;
    }
  }
  if (isEstimated) *isEstimated = false;
  return NAN;
}

static String formatConsumedAh(float soc) {
  bool est = false;
  float ah = getEffectiveBatteryConsumedAh(soc, &est);
  if (!isfinite(ah)) return "--";
  return (est ? String("~") : String("")) + String(ah, 1) + " Ah";
}

static float getEffectiveTimeToGoSec(float soc, float currentVal, bool *isEstimated = nullptr) {
  if (d.timeToGo.valid() && d.timeToGo.n > 0.0f) {
    if (isEstimated) *isEstimated = false;
    return d.timeToGo.n;
  }
  if (isfinite(currentVal) && currentVal < -0.3f) {
    float remAh = getEffectiveBatteryRemainingAh(soc);
    if (isfinite(remAh) && remAh > 0.0f) {
      if (isEstimated) *isEstimated = true;
      return (remAh / fabsf(currentVal)) * 3600.0f;
    }
  }
  if (isEstimated) *isEstimated = false;
  return NAN;
}

static String formatTimeToGo(float soc, float currentVal) {
  if (isfinite(currentVal) && currentVal > 0.3f) return "Charging";
  bool est = false;
  float sec = getEffectiveTimeToGoSec(soc, currentVal, &est);
  uint32_t s = isfinite(sec) ? (uint32_t)sec : 0;
  if (!isfinite(sec) || s == 0 || s > 86400 * 30) {
    if (isfinite(currentVal) && fabsf(currentVal) <= 0.3f) {
      return (isfinite(soc) && soc >= 99.0f) ? "Full" : "Idle";
    }
    return "--";
  }
  uint32_t days = s / 86400;
  uint32_t hours = (s % 86400) / 3600;
  uint32_t mins = (s % 3600) / 60;
  String prefix = est ? "~" : "";
  if (days > 0) return prefix + String(days) + "d " + String(hours) + "h";
  if (hours > 0) return prefix + String(hours) + "h " + String(mins) + "m";
  return prefix + String(mins) + " min";
}

static String formatBatteryPower(float power, float current) {
  if (!isfinite(power)) return "--";
  if (power > 5.0f || (isfinite(current) && current > 0.1f)) {
    return "+" + String((int)power) + " W (Charging)";
  } else if (power < -5.0f || (isfinite(current) && current < -0.1f)) {
    return String((int)power) + " W (Discharging)";
  } else {
    return "0 W (Idle)";
  }
}

static String chargeStateText(const Value &v) {
  if (!v.valid()) return "--";
  int state = (int)v.n;
  switch (state) {
    case 0:   return "Off";
    case 2:   return "Fault";
    case 3:   return "Bulk";
    case 4:   return "Absorption";
    case 5:   return "Float";
    case 6:   return "Storage";
    case 7:   return "Equalize";
    case 11:  return "Other / Hub-1";
    case 245: return "Starting up";
    case 247: return "Auto equalize";
    case 252: return "External control";
    default:  return "State " + String(state);
  }
}

static String inverterStateText(const Value &v) {
  if (!v.valid()) return "--";
  int state = (int)v.n;
  switch (state) {
    case 0:  return "Off";
    case 1:  return "Low power";
    case 2:  return "Fault";
    case 3:  return "Bulk";
    case 4:  return "Absorption";
    case 5:  return "Float";
    case 6:  return "Storage";
    case 7:  return "Equalize";
    case 8:  return "Passthrough";
    case 9:  return "Inverting";
    case 10: return "Power assist";
    default: return "State " + String(state);
  }
}

static String inverterModeText(const Value &v) {
  if (!v.valid()) return "--";
  int mode = (int)v.n;
  switch (mode) {
    case 1: return "Charger only";
    case 2: return "Inverter only";
    case 3: return "On";
    case 4: return "Off";
    default: return "Mode " + String(mode);
  }
}

static String activeSourceText(const Value &v) {
  if (!v.valid()) return "--";
  int src = (int)v.n;
  switch (src) {
    case 0: return "None";
    case 1: return "Grid";
    case 2: return "Generator";
    case 3: return "Shore power";
    default: return "Source " + String(src);
  }
}

static String getDeviceDisplayName(const Device &dev) {
  if (!dev.customName.isEmpty()) return dev.customName + " (" + dev.id + ")";
  if (!dev.productName.isEmpty()) return dev.productName + " (" + dev.id + ")";
  return dev.id;
}

static Device* rememberDevice(const String &service, const String &instance) {
  int inst = instance.toInt();
  for (auto &dev : devices) {
    if (dev.service == service && dev.instance == inst) {
      dev.seen = millis();
      return &dev;
    }
  }
  if (devices.size() >= 48) return nullptr;
  String id = service + "/" + instance;
  devices.push_back({service, inst, id, "", "", millis()});
  Serial.printf("Discovered Venus service: %s\n", id.c_str());
  return &devices.back();
}

static bool serviceMatch(const String &service, const String &instance, const String &setting) {
  if (setting == "auto") return true;
  return setting == instance || setting == service + "/" + instance;
}

static String getResolvedDeviceLabel(const String &resolvedId, const String &selected) {
  if (!resolvedId.isEmpty()) {
    for (const auto &dev : devices) {
      if (dev.id == resolvedId) return getDeviceDisplayName(dev);
    }
    return resolvedId;
  }
  if (selected != "auto" && !selected.isEmpty()) return selected + " (waiting)";
  return "Auto-detecting";
}

static bool sameInstance(const String &service, const String &inst, const String &choice, String &resolved) {
  if (!serviceMatch(service, inst, choice)) return false;
  String id = service + "/" + inst;
  if (choice != "auto") {
    resolved = id;
    return true;
  }
  if (resolved.isEmpty()) resolved = id;
  return resolved == id;
}

// ============================================================================
// MQTT PROTOCOL & KEEPALIVE
// ============================================================================
static void sendKeepalive() {
  if (!mqtt.connected() || portalId.isEmpty()) return;
  lastKeepalive = millis();
  mqtt.publish(("R/" + portalId + "/keepalive").c_str(), "{}");
}

static void onMessage(char *topic, uint8_t *payload, unsigned int length) {
  if (length > 1024) return;
  mqttMessagesReceived++;
  lastMqttMsgTime = millis();

  StaticJsonDocument<1024> json;
  if (deserializeJson(json, payload, length)) return;
  if (!json.containsKey("value") || json["value"].isNull()) return;

  String t(topic);
  if (!t.startsWith("N/")) return;

  int a = t.indexOf('/', 2);
  if (a < 0) return;
  int b = t.indexOf('/', a + 1);
  if (b < 0) return;
  int c = t.indexOf('/', b + 1);
  if (c < 0) return;

  String pid = t.substring(2, a);
  String service = t.substring(a + 1, b);
  String instance = t.substring(b + 1, c);
  String path = t.substring(c + 1);

  if (!portalId.isEmpty() && pid != portalId) return;
  if (portalId.isEmpty()) {
    portalId = pid;
    prefs.putString("portal", portalId);
    Serial.println("Auto-discovered VRM portal ID: " + portalId);
    // Trigger immediate keepalive from main loop (avoid publishing inside PubSubClient callback)
    lastKeepalive = 0;
  }

  Device* dev = rememberDevice(service, instance);

  // String properties (Product / Custom names)
  if (json["value"].is<const char*>() || json["value"].is<String>()) {
    String valStr = json["value"].as<String>();
    if (path == "ProductName" && dev) dev->productName = valStr;
    else if (path == "CustomName" && dev) dev->customName = valStr;
    return;
  }

  // Numeric properties
  JsonVariant val = json["value"];
  if (!val.is<float>() && !val.is<int>() && !val.is<long>() && !val.is<double>()) return;
  float n = val.as<float>();
  if (!isfinite(n)) return;

  // SYSTEM / 0
  if (service == "system" && instance == "0") {
    if (path == "Dc/Battery/Soc") assign(d.systemBatterySoc, n);
    else if (path == "Dc/Battery/Voltage") assign(d.systemBatteryVoltage, n);
    else if (path == "Dc/Battery/Current") assign(d.systemBatteryCurrent, n);
    else if (path == "Dc/Battery/Power") assign(d.systemBatteryPower, n);
    else if (path == "Dc/Battery/State") assign(d.batteryState, n);
    else if (path == "Dc/Battery/TimeToGo") assign(d.timeToGo, n);
    else if (path == "Dc/Battery/ConsumedAmphours") assign(d.batteryConsumed, n);
    else if (path == "Dc/Battery/Capacity" && !d.batteryCapacity.valid()) assign(d.batteryCapacity, n);
    else if (path == "Dc/Battery/InstalledCapacity" && !isfinite(d.installedCapacity.n)) assign(d.installedCapacity, n);
    else if (path == "Dc/Pv/Power") assign(d.systemPvPower, n);
    else if (path == "Ac/Consumption/L1/Power") assign(d.acLoadL1, n);
    else if (path == "Ac/Consumption/L2/Power") assign(d.acLoadL2, n);
    else if (path == "Ac/Consumption/L3/Power") assign(d.acLoadL3, n);
    else if (path == "Ac/ActiveIn/L1/P") assign(d.acInL1, n);
    else if (path == "Ac/ActiveIn/L2/P") assign(d.acInL2, n);
    else if (path == "Ac/ActiveIn/L3/P") assign(d.acInL3, n);
    else if (path == "Ac/Grid/L1/Power" && !d.acInL1.valid()) assign(d.acInL1, n);
    else if (path == "Ac/Grid/L2/Power" && !d.acInL2.valid()) assign(d.acInL2, n);
    else if (path == "Ac/Grid/L3/Power" && !d.acInL3.valid()) assign(d.acInL3, n);
    else if (path == "Ac/ActiveIn/L1/V") assign(d.gridVoltage, n);
    else if (path == "Ac/ActiveIn/L1/F") assign(d.gridFreq, n);
    else if (path == "Ac/ActiveIn/Source") assign(d.activeInSource, n);
  }
  // BATTERY
  else if (service == "battery" && sameInstance(service, instance, selectedBattery, resolvedBattery)) {
    if (path == "Soc") assign(d.soc, n);
    else if (path == "Dc/0/Voltage") assign(d.voltage, n);
    else if (path == "Dc/0/Current") assign(d.current, n);
    else if (path == "Dc/0/Power") assign(d.batteryPower, n);
    else if (path == "Dc/0/Temperature") assign(d.batteryTemp, n);
    else if (path == "TimeToGo") assign(d.timeToGo, n);
    else if (path == "ConsumedAmphours") assign(d.batteryConsumed, n);
    else if (path == "Capacity") assign(d.batteryCapacity, n);
    else if (path == "InstalledCapacity") assign(d.installedCapacity, n);
  }
  // SOLAR CHARGER
  else if (service == "solarcharger" && sameInstance(service, instance, selectedSolar, resolvedSolar)) {
    if (path == "Yield/Power") assign(d.pvPower, n);
    else if (path == "Pv/0/P" && !d.pvPower.valid()) assign(d.pvPower, n);
    else if (path == "Pv/V") assign(d.pvVoltage, n);
    else if (path == "Pv/0/V" && !d.pvVoltage.valid()) assign(d.pvVoltage, n);
    else if (path == "Pv/I") assign(d.pvCurrent, n);
    else if (path == "Pv/0/I" && !d.pvCurrent.valid()) assign(d.pvCurrent, n);
    else if (path == "History/Daily/0/Yield") assign(d.yieldToday, n);
    else if (path == "History/Daily/1/Yield") assign(d.yieldYesterday, n);
    else if (path == "History/Daily/0/MaxPower") assign(d.maxPowerToday, n);
    else if (path == "State") assign(d.chargeState, n);
    else if (path == "ErrorCode") assign(d.chargerError, n);
    else if (path == "Dc/0/Voltage") {
      assign(d.solarBatVoltage, n);
      if (!d.voltage.valid()) assign(d.voltage, n);
    }
  }
  // VE.BUS / INVERTER
  else if ((service == "vebus" || service == "inverter") && sameInstance(service, instance, selectedInverter, resolvedInverter)) {
    if (path == "Ac/Out/L1/P") assign(d.acLoad, n);
    else if (path == "Ac/Out/L1/V") assign(d.acVoltage, n);
    else if (path == "Ac/Out/L1/F") assign(d.acFreq, n);
    else if (path == "Ac/ActiveIn/L1/P") assign(d.acIn, n);
    else if (path == "Ac/ActiveIn/L1/V") assign(d.gridVoltage, n);
    else if (path == "Ac/ActiveIn/L1/F") assign(d.gridFreq, n);
    else if (path == "Ac/ActiveIn/Connected") assign(d.activeInConnected, n);
    else if (path == "State") assign(d.inverterState, n);
    else if (path == "Mode") assign(d.inverterMode, n);
    else if (path == "Soc" && !d.soc.valid()) assign(d.soc, n);
  }
}

static void connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqttHost.isEmpty() || mqtt.connected()) return;
  if (millis() - lastMqttTry < RECONNECT_MS) return;
  lastMqttTry = millis();

  IPAddress ip;
  if (ip.fromString(mqttHost)) mqtt.setServer(ip, mqttPort);
  else mqtt.setServer(mqttHost.c_str(), mqttPort);

  String id = "venus-cyd-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = mqttUser.isEmpty() ? mqtt.connect(id.c_str()) : mqtt.connect(id.c_str(), mqttUser.c_str(), mqttPass.c_str());

  if (!ok) {
    Serial.printf("MQTT connect failed, rc=%d\n", mqtt.state());
    return;
  }

  Serial.println("MQTT connected to Cerbo GX!");
  if (portalId.isEmpty()) {
    mqtt.subscribe("N/#");
  } else {
    mqtt.subscribe(("N/" + portalId + "/#").c_str());
    sendKeepalive();
  }
}

// ============================================================================
// EMBEDDED WEB SERVER
// ============================================================================
static String htmlEscape(String s) {
  s.replace("&", "&amp;"); s.replace("<", "&lt;"); s.replace(">", "&gt;"); s.replace("\"", "&quot;");
  return s;
}

static String htmlPage() {
  String s = "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
  s += "<title>Venus Monitor Setup</title><style>";
  s += "body{font:15px -apple-system,BlinkMacSystemFont,Segoe UI,Roboto,sans-serif;background:#071426;color:#e8f2fc;max-width:760px;margin:20px auto;padding:16px;}";
  s += ".card{background:#112842;border:1px solid #223e5e;border-radius:12px;padding:20px;margin-bottom:20px;}";
  s += "h1{color:#27b7f7;font-size:24px;margin-top:0;}h2{font-size:18px;margin-top:0;color:#56e487;}";
  s += "label{display:block;margin:12px 0 4px;font-weight:600;font-size:13px;color:#9bb4cb;text-transform:uppercase;letter-spacing:0.5px;}";
  s += "input,select{width:100%;box-sizing:border-box;padding:11px;background:#0d1d30;color:#fff;border:1px solid #2d5177;border-radius:8px;font-size:15px;}";
  s += "button{background:#087dbb;color:#fff;border:none;border-radius:8px;padding:12px 20px;font-size:16px;font-weight:bold;cursor:pointer;margin-top:16px;}";
  s += "button:hover{background:#0a93db;}small{color:#7f9bb5;display:block;margin-top:4px;font-size:12px;}";
  s += ".stat-badge{display:inline-block;padding:4px 10px;border-radius:6px;font-size:13px;font-weight:bold;margin-right:8px;}";
  s += ".badge-ok{background:#12452b;color:#56e487;border:1px solid #228453;}.badge-bad{background:#45181b;color:#ff6472;border:1px solid #7d262d;}";
  s += ".dev-item{padding:8px 12px;border-bottom:1px solid #1c3654;font-family:monospace;font-size:13px;}";
  s += "</style></head><body>";
  
  s += "<h1>Victron Venus Monitor</h1>";

  // Status Banner Card
  s += "<div class='card'><h2>System Status</h2><p>";
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  s += "<span class='stat-badge " + String(wifiConnected ? "badge-ok'>Wi-Fi Connected" : "badge-bad'>Wi-Fi Offline") + "</span>";
  s += "<span class='stat-badge " + String(mqtt.connected() ? "badge-ok'>MQTT Online" : "badge-bad'>MQTT Offline") + "</span>";
  s += "</p><p><strong>IP Address:</strong> " + htmlEscape(WiFi.localIP().toString()) + " &nbsp;|&nbsp; <strong>AP IP:</strong> 192.168.4.1";
  s += "<br><strong>MQTT Broker:</strong> " + (mqttHost.isEmpty() ? "Not configured" : htmlEscape(mqttHost) + ":" + String(mqttPort));
  s += "<br><strong>VRM Portal ID:</strong> " + (portalId.isEmpty() ? "Auto-detecting" : htmlEscape(portalId));
  s += "<br><strong>Telemetry Messages:</strong> " + String(mqttMessagesReceived) + "</p></div>";

  // Setup Form
  s += "<div class='card'><h2>Configuration</h2><form action='/save' method='POST'>";
  s += "<label>Wi-Fi Network (SSID)</label><input name='ssid' id='ssid' value='" + htmlEscape(wifiSsid) + "' required>";
  s += "<button type='button' style='margin-top:6px;padding:6px 12px;font-size:12px;' onclick='scanWifi()'>Scan Wi-Fi Networks</button><div id='wifiList'></div>";
  s += "<label>Wi-Fi Password</label><input name='wifi' type='password' placeholder='Leave blank to keep current'>";
  
  s += "<label>Cerbo GX IP Address / Host</label><input name='host' value='" + htmlEscape(mqttHost) + "' placeholder='e.g. 192.168.1.150'>";
  s += "<small>Ensure 'MQTT on LAN' is enabled in Cerbo GX (Settings &rarr; Services).</small>";
  
  s += "<label>MQTT Port</label><input name='port' type='number' value='" + String(mqttPort) + "'>";
  s += "<label>VRM Portal ID</label><input name='portal' value='" + htmlEscape(portalId) + "' placeholder='e.g. b827eb123456 (or leave blank to auto-detect)'>";
  s += "<small>Found on Cerbo GX: Settings &rarr; VRM online portal &rarr; VRM Portal ID.</small>";

  s += "<label>MQTT Username (Optional)</label><input name='user' value='" + htmlEscape(mqttUser) + "'>";
  s += "<label>MQTT Password (Optional)</label><input name='pass' type='password' placeholder='Leave blank to keep current'>";

  // Device dropdowns (preserve previously saved selection even if offline)
  auto renderSelect = [&](const char *name, const char *title, const String &current, const char *filter1, const char *filter2 = nullptr) {
    s += "<label>" + String(title) + "</label><select name='" + String(name) + "'>";
    s += "<option value='auto'" + String(current == "auto" ? " selected" : "") + ">Automatic (first observed)</option>";
    bool matched = (current == "auto" || current.isEmpty());
    for (const auto &dev : devices) {
      if (dev.service == filter1 || (filter2 && dev.service == filter2)) {
        String optVal = dev.id;
        bool sel = (current == optVal || current == String(dev.instance));
        if (sel) matched = true;
        s += "<option value='" + htmlEscape(optVal) + "'" + String(sel ? " selected" : "") + ">" + htmlEscape(getDeviceDisplayName(dev)) + "</option>";
      }
    }
    if (!matched) {
      s += "<option value='" + htmlEscape(current) + "' selected>" + htmlEscape(current) + " (saved)</option>";
    }
    s += "</select>";
  };

  renderSelect("battery", "Battery Device", selectedBattery, "battery");
  s += "<label>Battery Capacity Override (Ah, Optional)</label><input name='bat_ah' type='number' step='0.1' min='0' max='100000' value='" + (configuredBatteryAh > 0.0f ? String(configuredBatteryAh, 1) : String("")) + "' placeholder='Auto (from BMS InstalledCapacity / Capacity)'>";
  s += "<small>Leave blank or 0 to use BMS capacity automatically. Used to estimate Consumed Ah &amp; Time Left when BMS omits them.</small>";
  renderSelect("solar", "Solar Charger (MPPT)", selectedSolar, "solarcharger");
  renderSelect("inverter", "VE.Bus / Inverter / MultiPlus", selectedInverter, "vebus", "inverter");

  // Display Settings
  s += "<label>Screen Brightness (%)</label><input name='bright' type='number' min='10' max='100' value='" + String(brightnessPct) + "'>";
  s += "<label>Auto-Sleep / Dimming Timer</label><select name='sleep'>";
  s += "<option value='0'" + String(sleepTimeoutSec == 0 ? " selected" : "") + ">Never (Always on)</option>";
  s += "<option value='60'" + String(sleepTimeoutSec == 60 ? " selected" : "") + ">1 minute</option>";
  s += "<option value='180'" + String(sleepTimeoutSec == 180 ? " selected" : "") + ">3 minutes</option>";
  s += "<option value='300'" + String(sleepTimeoutSec == 300 ? " selected" : "") + ">5 minutes</option>";
  s += "<option value='600'" + String(sleepTimeoutSec == 600 ? " selected" : "") + ">10 minutes</option>";
  s += "</select>";

  s += "<button type='submit' style='width:100%;padding:14px;font-size:17px;margin-top:24px;'>Save &amp; Reboot Monitor</button></form></div>";

  // Discovered Devices List
  s += "<div class='card'><h2>Discovered Victron D-Bus Services</h2>";
  if (devices.empty()) {
    s += "<p><small>No devices observed yet. Once connected to Cerbo GX MQTT, all detected devices appear here.</small></p>";
  } else {
    for (const auto &dev : devices) {
      s += "<div class='dev-item'><strong>" + htmlEscape(dev.service) + "/" + String(dev.instance) + "</strong> &mdash; ";
      s += htmlEscape(getDeviceDisplayName(dev)) + " <span style='color:#7f9bb5;'>(" + String((millis() - dev.seen) / 1000) + "s ago)</span></div>";
    }
  }
  s += "</div>";

  // JavaScript for WiFi Scanner (safe DOM creation, handles special chars in SSIDs)
  s += "<script>";
  s += "function scanWifi(){";
  s += "  var d=document.getElementById('wifiList');d.innerHTML='<small style=\"color:#27b7f7;\">Scanning networks...</small>';";
  s += "  fetch('/scan').then(r=>r.json()).then(data=>{";
  s += "    d.innerHTML='';";
  s += "    if(!data.length){d.innerHTML='<small>No networks found.</small>';return;}";
  s += "    var box=document.createElement('div');";
  s += "    box.style.cssText='margin:8px 0;max-height:160px;overflow-y:auto;border:1px solid #223e5e;border-radius:6px;';";
  s += "    data.forEach(n=>{";
  s += "      var row=document.createElement('div');";
  s += "      row.style.cssText='padding:6px 10px;cursor:pointer;border-bottom:1px solid #162c46;display:flex;justify-content:space-between;';";
  s += "      var name=document.createElement('span');name.textContent=n.ssid;";
  s += "      var rssi=document.createElement('span');rssi.style.color='#7f9bb5';rssi.textContent=n.rssi+' dBm';";
  s += "      row.appendChild(name);row.appendChild(rssi);";
  s += "      row.addEventListener('click',function(){document.getElementById('ssid').value=n.ssid;});";
  s += "      box.appendChild(row);";
  s += "    });";
  s += "    d.appendChild(box);";
  s += "  }).catch(e=>{d.innerHTML='<small style=\"color:#ff6472;\">Scan failed.</small>';});";
  s += "}";
  s += "</script></body></html>";
  return s;
}

static void setupWeb() {
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", htmlPage());
  });

  server.on("/scan", HTTP_GET, []() {
    int n = WiFi.scanNetworks(false, false);
    DynamicJsonDocument doc(2048);
    JsonArray arr = doc.to<JsonArray>();
    for (int i = 0; i < n && arr.size() < 25; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.isEmpty()) continue;
      JsonObject obj = arr.createNestedObject();
      obj["ssid"] = ssid;
      obj["rssi"] = WiFi.RSSI(i);
    }
    WiFi.scanDelete();
    String json;
    serializeJson(doc, json);
    server.send(200, "application/json", json);
  });

  server.on("/api/status", HTTP_GET, []() {
    StaticJsonDocument<1024> doc;
    doc["wifi_rssi"] = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
    doc["ip"] = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : "";
    doc["mqtt_connected"] = mqtt.connected();
    doc["mqtt_messages"] = mqttMessagesReceived;
    doc["portal_id"] = portalId;
    doc["solar_power"] = getEffectiveSolarPower();
    doc["solar_yield_today"] = d.yieldToday.valid() ? d.yieldToday.n : -1;
    float apiBatSoc = getEffectiveBatterySoc();
    float apiBatCurr = getEffectiveBatteryCurrent();
    bool consumedEst = false, ttgEst = false;
    float apiConsumedAh = getEffectiveBatteryConsumedAh(apiBatSoc, &consumedEst);
    float apiTtgSec = getEffectiveTimeToGoSec(apiBatSoc, apiBatCurr, &ttgEst);
    doc["battery_soc"] = apiBatSoc;
    doc["battery_power"] = getEffectiveBatteryPower();
    doc["battery_voltage"] = getEffectiveBatteryVoltage();
    doc["battery_current"] = apiBatCurr;
    doc["battery_installed_ah"] = getEffectiveBatteryInstalledAh(apiBatSoc);
    doc["battery_remaining_ah"] = getEffectiveBatteryRemainingAh(apiBatSoc);
    doc["battery_consumed_ah"] = apiConsumedAh;
    doc["battery_consumed_estimated"] = consumedEst;
    doc["battery_time_to_go_sec"] = apiTtgSec;
    doc["battery_time_to_go_estimated"] = ttgEst;
    doc["ac_load"] = getEffectiveAcLoad();
    doc["grid_power"] = getEffectiveGridPower();
    doc["grid_voltage"] = getGridVoltage();
    doc["brightness"] = brightnessPct;
    doc["sleep_timeout"] = sleepTimeoutSec;
    doc["uptime_sec"] = millis() / 1000;
    doc["free_heap"] = ESP.getFreeHeap();
    doc["free_psram"] = ESP.getFreePsram();

    String res;
    serializeJson(doc, res);
    server.send(200, "application/json", res);
  });

  server.on("/save", HTTP_POST, []() {
    if (server.hasArg("ssid")) prefs.putString("ssid", server.arg("ssid"));
    if (server.hasArg("wifi") && !server.arg("wifi").isEmpty()) prefs.putString("wifi", server.arg("wifi"));
    if (server.hasArg("host")) prefs.putString("host", server.arg("host"));
    if (server.hasArg("port")) {
      int p = server.arg("port").toInt();
      if (p > 0 && p <= 65535) prefs.putUShort("port", p);
    }
    if (server.hasArg("portal")) prefs.putString("portal", server.arg("portal"));
    if (server.hasArg("user")) prefs.putString("user", server.arg("user"));
    if (server.hasArg("pass") && !server.arg("pass").isEmpty()) prefs.putString("pass", server.arg("pass"));
    if (server.hasArg("battery")) prefs.putString("battery", server.arg("battery"));
    if (server.hasArg("bat_ah")) {
      String rawAh = server.arg("bat_ah");
      rawAh.trim();
      float ah = rawAh.isEmpty() ? 0.0f : rawAh.toFloat();
      if (!isfinite(ah) || ah < 0.0f) ah = 0.0f;
      if (ah > 100000.0f) ah = 100000.0f;
      configuredBatteryAh = ah;
      prefs.putFloat("bat_ah", configuredBatteryAh);
    }
    if (server.hasArg("solar")) prefs.putString("solar", server.arg("solar"));
    if (server.hasArg("inverter")) prefs.putString("inverter", server.arg("inverter"));
    if (server.hasArg("bright")) {
      int b = server.arg("bright").toInt();
      if (b >= 10 && b <= 100) { brightnessPct = b; prefs.putUChar("bright", brightnessPct); }
    }
    if (server.hasArg("sleep")) {
      uint32_t sl = (uint32_t)server.arg("sleep").toInt();
      sleepTimeoutSec = sl;
      prefs.putUInt("sleep", sleepTimeoutSec);
    }
    server.send(200, "text/html", "<h2 style='font-family:sans-serif;color:#56e487;'>Settings saved! Restarting monitor...</h2>");
    delay(400);
    ESP.restart();
  });

  server.on("/reboot", HTTP_POST, []() {
    server.send(200, "text/html", "<h2>Rebooting...</h2>");
    delay(300);
    ESP.restart();
  });

  server.begin();
}

// ============================================================================
// WIFI MANAGEMENT
// ============================================================================
static void setupWiFi() {
  Serial.println("[WiFi] Starting AP+STA initialization");
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);

  uint64_t chip = ESP.getEfuseMac();
  apSsid = "VenusDisplay-" + String((uint32_t)(chip & 0xFFFFFF), HEX);

  bool apOK = WiFi.softAP(apSsid.c_str(), apPass.c_str());
  if (apOK) {
    apActive = true;
    Serial.printf("[WiFi] SoftAP started: %s (IP: %s)\n", apSsid.c_str(), WiFi.softAPIP().toString().c_str());
  } else {
    apActive = false;
    Serial.println("[WiFi] SoftAP failed to start");
  }

  setupWeb();
  Serial.println("[WiFi] Web configuration server running");
}

// ============================================================================
// LVGL UI HELPERS & COMPONENTS
// ============================================================================
static lv_obj_t *label(lv_obj_t *parent, const String &text, int x, int y, int width,
                       const lv_font_t *font = &lv_font_montserrat_16, uint32_t fg = TEXT_WHITE) {
  lv_obj_t *o = lv_label_create(parent);
  lv_label_set_text(o, text.c_str());
  lv_obj_set_pos(o, x, y);
  lv_obj_set_width(o, width);
  lv_label_set_long_mode(o, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_font(o, font, 0);
  lv_obj_set_style_text_color(o, color(fg), 0);
  return o;
}

static lv_obj_t *panel(lv_obj_t *parent, int x, int y, int w, int h, uint32_t accent = TEXT_CYAN) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_radius(o, 12, 0);
  lv_obj_set_style_bg_color(o, color(CARD), 0);
  lv_obj_set_style_border_color(o, color(accent), 0);
  lv_obj_set_style_border_width(o, 1, 0);
  lv_obj_set_style_pad_all(o, 0, 0);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  return o;
}

static void setLabelIfChanged(lv_obj_t *obj, const String &value) {
  if (!obj) return;
  if (strcmp(lv_label_get_text(obj), value.c_str()) != 0) {
    lv_label_set_text(obj, value.c_str());
  }
}

static void put(int i, const String &s) {
  if (i >= 0 && i < 24) setLabelIfChanged(metricLabels[i], s);
}

// Button callbacks for Page 5 (Settings on touchscreen)
static void brightnessClick(lv_event_t *e) {
  int delta = (int)(intptr_t)lv_event_get_user_data(e);
  if (delta == 25 || delta == 50 || delta == 75 || delta == 100) {
    brightnessPct = delta;
  } else {
    int b = (int)brightnessPct + delta;
    if (b < 10) b = 10;
    if (b > 100) b = 100;
    brightnessPct = (uint8_t)b;
  }
  setBacklightBrightness(brightnessPct);
  prefs.putUChar("bright", brightnessPct);
  lastUi = 0;
}

static void timeoutClick(lv_event_t *e) {
  uint32_t t = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
  sleepTimeoutSec = t;
  prefs.putUInt("sleep", sleepTimeoutSec);
  lastUi = 0;
}

static void rebootClick(lv_event_t *e) {
  Serial.println("Reboot requested from touchscreen");
  delay(300);
  ESP.restart();
}

static lv_obj_t *actionBtn(lv_obj_t *parent, const char *text, int x, int y, int w, int h, lv_event_cb_t cb, void *user_data, uint32_t bg = 0x163452) {
  lv_obj_t *b = lv_btn_create(parent);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_bg_color(b, color(bg), 0);
  lv_obj_set_style_border_color(b, color(BORDER), 0);
  lv_obj_set_style_border_width(b, 1, 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user_data);
  lv_obj_t *lbl = lv_label_create(b);
  lv_label_set_text(lbl, text);
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
  lv_obj_center(lbl);
  return b;
}

// Navigation Bar
static void navClick(lv_event_t *e) {
  currentPage = (int)(intptr_t)lv_event_get_user_data(e);
  lv_obj_clean(content);
  for (auto &p : metricLabels) p = nullptr;
  for (auto &p : metricBars) p = nullptr;
  infoLabel = nullptr;
  extern void buildPage();
  buildPage();
  lastUi = 0;
}

static void makeNavigation() {
  static const char *names[] = {"Overview", "Battery", "Solar", "AC", "Devices", "Settings"};
  for (int i = 0; i < 6; i++) {
    lv_obj_t *b = lv_btn_create(screen);
    navBtns[i] = b;
    lv_obj_set_pos(b, 8 + i * 132, 421);
    lv_obj_set_size(b, 124, 51);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_bg_color(b, color(i == currentPage ? 0x087DBB : CARD), 0);
    lv_obj_set_style_border_color(b, color(i == currentPage ? TEXT_CYAN : BORDER), 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_add_event_cb(b, navClick, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    lv_obj_t *t = lv_label_create(b);
    lv_label_set_text(t, names[i]);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_16, 0);
    lv_obj_center(t);
  }
}

static void refreshNav() {
  for (int i = 0; i < 6; i++) {
    lv_obj_set_style_bg_color(navBtns[i], color(i == currentPage ? 0x087DBB : CARD), 0);
    lv_obj_set_style_border_color(navBtns[i], color(i == currentPage ? TEXT_CYAN : BORDER), 0);
  }
}

// ============================================================================
// PAGE BUILDER
// ============================================================================
void buildPage() {
  refreshNav();
  static const char *titles[] = {
    "Energy Overview", "Battery Monitor", "Solar Chargers",
    "AC Power & Inverter", "Discovered Devices", "System & Settings"
  };
  lv_label_set_text(pageLabel, titles[currentPage]);

  // --------------------------------------------------------------------------
  // PAGE 0: OVERVIEW (4-QUADRANT ENERGY DASHBOARD)
  // --------------------------------------------------------------------------
  if (currentPage == 0) {
    // Top-Left: SOLAR PV
    lv_obj_t *p0 = panel(content, 8, 6, 388, 174, TEXT_YELLOW);
    label(p0, "SOLAR PV", 16, 10, 200, &lv_font_montserrat_14, MUTED);
    metricLabels[0] = label(p0, "--", 16, 32, 350, &lv_font_montserrat_32, TEXT_WHITE);
    label(p0, "Today Yield:", 16, 84, 110, &lv_font_montserrat_14, MUTED);
    metricLabels[1] = label(p0, "--", 125, 83, 140, &lv_font_montserrat_16, TEXT_YELLOW);
    label(p0, "State:", 16, 112, 60, &lv_font_montserrat_14, MUTED);
    metricLabels[2] = label(p0, "--", 75, 111, 120, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Array:", 200, 112, 55, &lv_font_montserrat_14, MUTED);
    metricLabels[3] = label(p0, "--", 255, 111, 125, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Peak Today:", 16, 138, 100, &lv_font_montserrat_14, MUTED);
    metricLabels[20] = label(p0, "--", 118, 137, 130, &lv_font_montserrat_16, TEXT_WHITE);

    // Top-Right: GRID / AC INPUT
    lv_obj_t *p1 = panel(content, 404, 6, 388, 174, TEXT_RED);
    label(p1, "GRID / AC INPUT", 16, 10, 200, &lv_font_montserrat_14, MUTED);
    metricLabels[4] = label(p1, "--", 16, 32, 350, &lv_font_montserrat_32, TEXT_WHITE);
    label(p1, "Voltage:", 16, 84, 75, &lv_font_montserrat_14, MUTED);
    metricLabels[5] = label(p1, "--", 92, 83, 115, &lv_font_montserrat_16, TEXT_WHITE);
    label(p1, "Frequency:", 212, 84, 85, &lv_font_montserrat_14, MUTED);
    metricLabels[6] = label(p1, "--", 300, 83, 80, &lv_font_montserrat_16, TEXT_WHITE);
    label(p1, "Source:", 16, 112, 68, &lv_font_montserrat_14, MUTED);
    metricLabels[7] = label(p1, "--", 84, 111, 122, &lv_font_montserrat_16, TEXT_WHITE);
    label(p1, "Status:", 212, 112, 58, &lv_font_montserrat_14, MUTED);
    metricLabels[8] = label(p1, "--", 272, 111, 110, &lv_font_montserrat_16, TEXT_GREEN);

    // Bottom-Left: BATTERY SYSTEM
    lv_obj_t *p2 = panel(content, 8, 186, 388, 174, TEXT_GREEN);
    label(p2, "BATTERY", 16, 10, 100, &lv_font_montserrat_14, MUTED);
    metricLabels[9] = label(p2, "--", 16, 30, 120, &lv_font_montserrat_32, TEXT_WHITE);
    
    // SOC Bar
    lv_obj_t *bar = lv_bar_create(p2);
    metricBars[0] = bar;
    lv_obj_set_pos(bar, 142, 42);
    lv_obj_set_size(bar, 230, 18);
    lv_bar_set_range(bar, 0, 100);
    lv_obj_set_style_radius(bar, 6, 0);
    lv_obj_set_style_bg_color(bar, color(0x19334e), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, color(TEXT_GREEN), LV_PART_INDICATOR);

    label(p2, "Power:", 16, 82, 60, &lv_font_montserrat_14, MUTED);
    metricLabels[10] = label(p2, "--", 76, 81, 296, &lv_font_montserrat_16, TEXT_GREEN);
    label(p2, "Voltage:", 16, 108, 70, &lv_font_montserrat_14, MUTED);
    metricLabels[11] = label(p2, "--", 85, 107, 105, &lv_font_montserrat_16, TEXT_WHITE);
    label(p2, "Current:", 200, 108, 70, &lv_font_montserrat_14, MUTED);
    metricLabels[12] = label(p2, "--", 270, 107, 105, &lv_font_montserrat_16, TEXT_WHITE);
    label(p2, "Time left:", 16, 134, 80, &lv_font_montserrat_14, MUTED);
    metricLabels[13] = label(p2, "--", 95, 133, 115, &lv_font_montserrat_16, TEXT_WHITE);
    label(p2, "Temp:", 220, 134, 55, &lv_font_montserrat_14, MUTED);
    metricLabels[14] = label(p2, "--", 275, 133, 95, &lv_font_montserrat_16, TEXT_WHITE);

    // Bottom-Right: AC LOADS
    lv_obj_t *p3 = panel(content, 404, 186, 388, 174, TEXT_CYAN);
    label(p3, "AC LOADS", 16, 10, 200, &lv_font_montserrat_14, MUTED);
    metricLabels[15] = label(p3, "--", 16, 32, 350, &lv_font_montserrat_32, TEXT_WHITE);
    label(p3, "Out Voltage:", 16, 84, 96, &lv_font_montserrat_14, MUTED);
    metricLabels[16] = label(p3, "--", 114, 83, 96, &lv_font_montserrat_16, TEXT_WHITE);
    label(p3, "Frequency:", 212, 84, 85, &lv_font_montserrat_14, MUTED);
    metricLabels[17] = label(p3, "--", 300, 83, 80, &lv_font_montserrat_16, TEXT_WHITE);
    label(p3, "Inverter:", 16, 112, 68, &lv_font_montserrat_14, MUTED);
    metricLabels[18] = label(p3, "--", 84, 111, 132, &lv_font_montserrat_16, TEXT_CYAN);
    label(p3, "Mode:", 220, 112, 52, &lv_font_montserrat_14, MUTED);
    metricLabels[19] = label(p3, "--", 274, 111, 108, &lv_font_montserrat_16, TEXT_WHITE);
  }

  // --------------------------------------------------------------------------
  // PAGE 1: BATTERY MONITOR (DETAILED VIEW)
  // --------------------------------------------------------------------------
  else if (currentPage == 1) {
    // Left: Big SOC Gauge Card
    lv_obj_t *p0 = panel(content, 8, 8, 388, 350, TEXT_GREEN);
    label(p0, "STATE OF CHARGE", 20, 16, 300, &lv_font_montserrat_16, MUTED);
    metricLabels[0] = label(p0, "--", 20, 50, 340, &lv_font_montserrat_32, TEXT_WHITE);

    lv_obj_t *bar = lv_bar_create(p0);
    metricBars[0] = bar;
    lv_obj_set_pos(bar, 20, 105);
    lv_obj_set_size(bar, 348, 26);
    lv_bar_set_range(bar, 0, 100);
    lv_obj_set_style_radius(bar, 8, 0);
    lv_obj_set_style_bg_color(bar, color(0x19334e), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, color(TEXT_GREEN), LV_PART_INDICATOR);

    label(p0, "Status:", 20, 155, 80, &lv_font_montserrat_16, MUTED);
    metricLabels[1] = label(p0, "--", 102, 155, 270, &lv_font_montserrat_16, TEXT_GREEN);
    label(p0, "Time Left:", 20, 195, 110, &lv_font_montserrat_16, MUTED);
    metricLabels[2] = label(p0, "--", 136, 195, 236, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Consumed Ah:", 20, 235, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[3] = label(p0, "--", 162, 235, 210, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Device:", 20, 290, 70, &lv_font_montserrat_14, MUTED);
    metricLabels[4] = label(p0, "Searching...", 82, 290, 290, &lv_font_montserrat_14, TEXT_CYAN);

    // Right: Electrical Telemetry Card
    lv_obj_t *p1 = panel(content, 404, 8, 388, 350, TEXT_GREEN);
    label(p1, "BATTERY TELEMETRY", 20, 16, 300, &lv_font_montserrat_16, MUTED);

    label(p1, "Voltage", 20, 52, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[5] = label(p1, "--", 20, 74, 160, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Current", 205, 52, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[6] = label(p1, "--", 205, 74, 160, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Instant Power", 20, 140, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[7] = label(p1, "--", 20, 162, 340, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Temperature", 20, 228, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[8] = label(p1, "--", 20, 250, 160, &lv_font_montserrat_28, TEXT_WHITE);
  }

  // --------------------------------------------------------------------------
  // PAGE 2: SOLAR CHARGERS (DETAILED VIEW)
  // --------------------------------------------------------------------------
  else if (currentPage == 2) {
    lv_obj_t *p0 = panel(content, 8, 8, 388, 350, TEXT_YELLOW);
    label(p0, "CURRENT SOLAR OUTPUT", 20, 16, 300, &lv_font_montserrat_16, MUTED);
    metricLabels[0] = label(p0, "--", 20, 55, 340, &lv_font_montserrat_32, TEXT_WHITE);

    label(p0, "Charger State:", 20, 140, 132, &lv_font_montserrat_16, MUTED);
    metricLabels[1] = label(p0, "--", 156, 140, 216, &lv_font_montserrat_16, TEXT_YELLOW);
    label(p0, "Charger Error:", 20, 185, 132, &lv_font_montserrat_16, MUTED);
    metricLabels[2] = label(p0, "None (0)", 156, 185, 216, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Solar Device:", 20, 280, 120, &lv_font_montserrat_14, MUTED);
    metricLabels[3] = label(p0, "Searching...", 20, 305, 350, &lv_font_montserrat_14, TEXT_CYAN);

    lv_obj_t *p1 = panel(content, 404, 8, 388, 350, TEXT_YELLOW);
    label(p1, "YIELD & ARRAY METRICS", 20, 16, 300, &lv_font_montserrat_16, MUTED);

    label(p1, "Today Yield", 20, 52, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[4] = label(p1, "--", 20, 74, 165, &lv_font_montserrat_28, TEXT_YELLOW);

    label(p1, "Yesterday Yield", 205, 52, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[5] = label(p1, "--", 205, 74, 165, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Today Peak Power", 20, 140, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[6] = label(p1, "--", 20, 162, 165, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Array Voltage", 205, 140, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[7] = label(p1, "--", 205, 162, 165, &lv_font_montserrat_28, TEXT_WHITE);

    label(p1, "Charger Bat Voltage", 20, 230, 175, &lv_font_montserrat_14, MUTED);
    metricLabels[8] = label(p1, "--", 20, 254, 170, &lv_font_montserrat_24, TEXT_WHITE);

    label(p1, "Array Current", 205, 230, 160, &lv_font_montserrat_14, MUTED);
    metricLabels[9] = label(p1, "--", 205, 254, 165, &lv_font_montserrat_24, TEXT_WHITE);
  }

  // --------------------------------------------------------------------------
  // PAGE 3: AC POWER & INVERTER / GRID (DETAILED VIEW)
  // --------------------------------------------------------------------------
  else if (currentPage == 3) {
    lv_obj_t *p0 = panel(content, 8, 8, 388, 350, TEXT_CYAN);
    label(p0, "AC CONSUMPTION (LOADS)", 20, 16, 300, &lv_font_montserrat_16, MUTED);
    metricLabels[0] = label(p0, "--", 20, 50, 340, &lv_font_montserrat_32, TEXT_WHITE);

    label(p0, "Inverter State:", 20, 120, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[1] = label(p0, "--", 160, 120, 212, &lv_font_montserrat_16, TEXT_CYAN);
    label(p0, "Inverter Mode:", 20, 155, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[2] = label(p0, "--", 160, 155, 212, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Output Voltage:", 20, 190, 138, &lv_font_montserrat_16, MUTED);
    metricLabels[3] = label(p0, "--", 162, 190, 210, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Output Freq:", 20, 225, 138, &lv_font_montserrat_16, MUTED);
    metricLabels[4] = label(p0, "--", 162, 225, 210, &lv_font_montserrat_16, TEXT_WHITE);
    label(p0, "Inverter Device:", 20, 280, 130, &lv_font_montserrat_14, MUTED);
    metricLabels[5] = label(p0, "Searching...", 20, 305, 350, &lv_font_montserrat_14, TEXT_CYAN);

    lv_obj_t *p1 = panel(content, 404, 8, 388, 350, TEXT_RED);
    label(p1, "AC INPUT / GRID", 20, 16, 300, &lv_font_montserrat_16, MUTED);
    metricLabels[6] = label(p1, "--", 20, 50, 340, &lv_font_montserrat_32, TEXT_WHITE);

    label(p1, "Active Source:", 20, 120, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[7] = label(p1, "--", 160, 120, 212, &lv_font_montserrat_16, TEXT_WHITE);
    label(p1, "Grid Status:", 20, 155, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[8] = label(p1, "--", 160, 155, 212, &lv_font_montserrat_16, TEXT_GREEN);
    label(p1, "Grid Voltage:", 20, 190, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[9] = label(p1, "--", 160, 190, 212, &lv_font_montserrat_16, TEXT_WHITE);
    label(p1, "Grid Freq:", 20, 225, 136, &lv_font_montserrat_16, MUTED);
    metricLabels[10] = label(p1, "--", 160, 225, 212, &lv_font_montserrat_16, TEXT_WHITE);
  }

  // --------------------------------------------------------------------------
  // PAGE 4: DISCOVERED DEVICES
  // --------------------------------------------------------------------------
  else if (currentPage == 4) {
    lv_obj_t *p = panel(content, 12, 10, 775, 350, TEXT_CYAN);
    label(p, "MQTT DISCOVERED VICTRON D-BUS SERVICES", 20, 14, 700, &lv_font_montserrat_16, MUTED);
    infoLabel = label(p, "", 20, 44, 735, &lv_font_montserrat_14, TEXT_WHITE);
    lv_label_set_long_mode(infoLabel, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(infoLabel, 285);
  }

  // --------------------------------------------------------------------------
  // PAGE 5: SYSTEM & SETTINGS
  // --------------------------------------------------------------------------
  else if (currentPage == 5) {
    // Left: Display & Power Controls
    lv_obj_t *p0 = panel(content, 8, 8, 388, 350, TEXT_CYAN);
    label(p0, "DISPLAY & SCREEN SAVER", 20, 16, 300, &lv_font_montserrat_16, MUTED);

    label(p0, "Backlight Brightness:", 20, 52, 180, &lv_font_montserrat_14, MUTED);
    metricLabels[0] = label(p0, String(brightnessPct) + "%", 200, 50, 80, &lv_font_montserrat_16, TEXT_YELLOW);

    // Brightness Preset Buttons
    actionBtn(p0, "-10%", 20, 84, 70, 36, brightnessClick, (void*)(intptr_t)-10);
    actionBtn(p0, "+10%", 96, 84, 70, 36, brightnessClick, (void*)(intptr_t)10);
    actionBtn(p0, "50%", 180, 84, 55, 36, brightnessClick, (void*)(intptr_t)50);
    actionBtn(p0, "75%", 242, 84, 55, 36, brightnessClick, (void*)(intptr_t)75);
    actionBtn(p0, "100%", 304, 84, 62, 36, brightnessClick, (void*)(intptr_t)100);

    label(p0, "Auto-Sleep Screen Saver:", 20, 138, 250, &lv_font_montserrat_14, MUTED);
    metricLabels[1] = label(p0, sleepTimeoutSec == 0 ? "Off" : String(sleepTimeoutSec / 60) + " min", 220, 136, 120, &lv_font_montserrat_16, TEXT_CYAN);

    // Sleep Timeout Buttons
    actionBtn(p0, "Never", 20, 168, 65, 36, timeoutClick, (void*)(uintptr_t)0);
    actionBtn(p0, "1 min", 91, 168, 65, 36, timeoutClick, (void*)(uintptr_t)60);
    actionBtn(p0, "3 min", 162, 168, 65, 36, timeoutClick, (void*)(uintptr_t)180);
    actionBtn(p0, "5 min", 233, 168, 65, 36, timeoutClick, (void*)(uintptr_t)300);
    actionBtn(p0, "10 min", 304, 168, 65, 36, timeoutClick, (void*)(uintptr_t)600);

    label(p0, "System Maintenance:", 20, 226, 200, &lv_font_montserrat_14, MUTED);
    actionBtn(p0, "Restart Monitor", 20, 252, 170, 42, rebootClick, nullptr, 0x45181B);
    label(p0, "Tap screen anywhere to wake from sleep", 20, 312, 340, &lv_font_montserrat_12, MUTED);

    // Right: Diagnostics & Network
    lv_obj_t *p1 = panel(content, 404, 8, 388, 350, TEXT_CYAN);
    label(p1, "NETWORK & DIAGNOSTICS", 20, 16, 300, &lv_font_montserrat_16, MUTED);
    infoLabel = label(p1, "", 20, 48, 348, &lv_font_montserrat_14, TEXT_WHITE);
    lv_label_set_long_mode(infoLabel, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(infoLabel, 280);
  }
}

// ============================================================================
// UI REFRESH
// ============================================================================
static void refreshUi() {
  if (millis() - lastUi < UI_MS) return;
  lastUi = millis();

  bool wifiConnected = (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0));
  String netStatus = wifiConnected ? WiFi.localIP().toString() : "Wi-Fi offline";
  String mq = mqtt.connected() ? "MQTT online" : ("MQTT offline (" + String(mqtt.state()) + ")");
  setLabelIfChanged(statusLabel, netStatus + "  |  " + mq);

  float solPower = getEffectiveSolarPower();
  float batSoc = getEffectiveBatterySoc();
  float batPower = getEffectiveBatteryPower();
  float batVolt = getEffectiveBatteryVoltage();
  float batCurr = getEffectiveBatteryCurrent();
  float acLd = getEffectiveAcLoad();
  float gridPwr = getEffectiveGridPower();
  float gridV = getGridVoltage();
  float outV = getAcOutputVoltage();
  float outF = getAcOutputFreq();
  bool gridKnown = hasGridData();
  bool gridOn = isGridActive();
  uint32_t batPowerColor = TEXT_WHITE;
  if (isfinite(batPower)) {
    if (batPower > 5.0f || (isfinite(batCurr) && batCurr > 0.1f)) batPowerColor = TEXT_GREEN;
    else if (batPower < -5.0f || (isfinite(batCurr) && batCurr < -0.1f)) batPowerColor = TEXT_YELLOW;
    else batPowerColor = MUTED;
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 0
  // --------------------------------------------------------------------------
  if (currentPage == 0) {
    put(0, showFloat(solPower, "W"));
    put(1, show(d.yieldToday, "kWh", 2));
    put(2, chargeStateText(d.chargeState));
    put(3, show(d.pvVoltage, "V", 1));
    put(20, show(d.maxPowerToday, "W"));

    put(4, showFloat(gridPwr, "W"));
    put(5, showFloat(gridV, "V", 1));
    put(6, show(d.gridFreq, "Hz", 1));
    put(7, activeSourceText(d.activeInSource));
    put(8, !gridKnown ? "--" : (gridOn ? "Active" : "Disconnected"));
    if (metricLabels[8]) {
      lv_obj_set_style_text_color(metricLabels[8], color(!gridKnown ? MUTED : (gridOn ? TEXT_GREEN : TEXT_RED)), 0);
    }

    put(9, showFloat(batSoc, "%"));
    if (metricBars[0]) {
      int s = isfinite(batSoc) ? constrain((int)batSoc, 0, 100) : 0;
      lv_bar_set_value(metricBars[0], s, LV_ANIM_OFF);
      if (s >= 50) lv_obj_set_style_bg_color(metricBars[0], color(TEXT_GREEN), LV_PART_INDICATOR);
      else if (s >= 20) lv_obj_set_style_bg_color(metricBars[0], color(TEXT_YELLOW), LV_PART_INDICATOR);
      else lv_obj_set_style_bg_color(metricBars[0], color(TEXT_RED), LV_PART_INDICATOR);
    }
    put(10, formatBatteryPower(batPower, batCurr));
    if (metricLabels[10]) lv_obj_set_style_text_color(metricLabels[10], color(batPowerColor), 0);
    put(11, showFloat(batVolt, "V", 2));
    put(12, showFloat(batCurr, "A", 1));
    put(13, formatTimeToGo(batSoc, batCurr));
    put(14, show(d.batteryTemp, "C", 1));

    put(15, showFloat(acLd, "W"));
    put(16, showFloat(outV, "V", 1));
    put(17, showFloat(outF, "Hz", 1));
    put(18, inverterStateText(d.inverterState));
    put(19, inverterModeText(d.inverterMode));
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 1 (BATTERY)
  // --------------------------------------------------------------------------
  else if (currentPage == 1) {
    put(0, showFloat(batSoc, "%"));
    if (metricBars[0]) {
      int s = isfinite(batSoc) ? constrain((int)batSoc, 0, 100) : 0;
      lv_bar_set_value(metricBars[0], s, LV_ANIM_OFF);
      if (s >= 50) lv_obj_set_style_bg_color(metricBars[0], color(TEXT_GREEN), LV_PART_INDICATOR);
      else if (s >= 20) lv_obj_set_style_bg_color(metricBars[0], color(TEXT_YELLOW), LV_PART_INDICATOR);
      else lv_obj_set_style_bg_color(metricBars[0], color(TEXT_RED), LV_PART_INDICATOR);
    }
    put(1, formatBatteryPower(batPower, batCurr));
    if (metricLabels[1]) lv_obj_set_style_text_color(metricLabels[1], color(batPowerColor), 0);
    put(2, formatTimeToGo(batSoc, batCurr));
    put(3, formatConsumedAh(batSoc));
    put(4, getResolvedDeviceLabel(resolvedBattery, selectedBattery));

    put(5, showFloat(batVolt, "V", 2));
    put(6, showFloat(batCurr, "A", 1));
    put(7, showFloat(batPower, "W"));
    put(8, show(d.batteryTemp, "C", 1));
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 2 (SOLAR)
  // --------------------------------------------------------------------------
  else if (currentPage == 2) {
    float pageSolarPower = (selectedSolar != "auto" && d.pvPower.valid()) ? d.pvPower.n : solPower;
    put(0, showFloat(pageSolarPower, "W"));
    put(1, chargeStateText(d.chargeState));
    bool hasErr = d.chargerError.valid() && d.chargerError.n > 0;
    put(2, hasErr ? ("Error " + String((int)d.chargerError.n)) : (d.chargerError.valid() ? "None (0)" : "--"));
    if (metricLabels[2]) lv_obj_set_style_text_color(metricLabels[2], color(hasErr ? TEXT_RED : TEXT_WHITE), 0);
    put(3, getResolvedDeviceLabel(resolvedSolar, selectedSolar));

    put(4, show(d.yieldToday, "kWh", 2));
    put(5, show(d.yieldYesterday, "kWh", 2));
    put(6, show(d.maxPowerToday, "W"));
    put(7, show(d.pvVoltage, "V", 1));
    put(8, showFloat(getSolarBatteryVoltage(), "V", 2));
    put(9, showFloat(getEffectiveSolarCurrent(), "A", 1));
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 3 (AC)
  // --------------------------------------------------------------------------
  else if (currentPage == 3) {
    put(0, showFloat(acLd, "W"));
    put(1, inverterStateText(d.inverterState));
    put(2, inverterModeText(d.inverterMode));
    put(3, showFloat(outV, "V", 1));
    put(4, showFloat(outF, "Hz", 1));
    put(5, getResolvedDeviceLabel(resolvedInverter, selectedInverter));

    put(6, showFloat(gridPwr, "W"));
    put(7, activeSourceText(d.activeInSource));
    put(8, !gridKnown ? "--" : (gridOn ? "Connected" : "Disconnected"));
    if (metricLabels[8]) {
      lv_obj_set_style_text_color(metricLabels[8], color(!gridKnown ? MUTED : (gridOn ? TEXT_GREEN : TEXT_RED)), 0);
    }
    put(9, showFloat(gridV, "V", 1));
    put(10, show(d.gridFreq, "Hz", 1));
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 4 (DEVICES)
  // --------------------------------------------------------------------------
  else if (currentPage == 4 && infoLabel) {
    String s = "";
    if (devices.empty()) {
      s = "Waiting for Venus MQTT telemetry messages...\n\n";
      s += "Checklist:\n";
      s += " 1. Ensure Cerbo GX is powered and on LAN.\n";
      s += " 2. Enable 'MQTT on LAN' in Cerbo GX settings.\n";
      s += " 3. Verify VRM Portal ID on Settings tab or web page.";
    } else {
      for (size_t i = 0; i < devices.size(); i++) {
        const auto &dev = devices[i];
        s += "[" + dev.service + "] " + getDeviceDisplayName(dev) + "\n";
        s += "   Seen: " + String((millis() - dev.seen) / 1000) + "s ago\n";
        if (s.length() > 800) {
          s += "... and " + String(devices.size() - i - 1) + " more devices\n";
          break;
        }
      }
    }
    setLabelIfChanged(infoLabel, s);
  }

  // --------------------------------------------------------------------------
  // REFRESH PAGE 5 (SETTINGS & DIAGNOSTICS)
  // --------------------------------------------------------------------------
  else if (currentPage == 5) {
    put(0, String(brightnessPct) + "%");
    put(1, sleepTimeoutSec == 0 ? "Off" : String(sleepTimeoutSec / 60) + " min");

    if (infoLabel) {
      uint32_t up = millis() / 1000;
      uint32_t d_ = up / 86400, h_ = (up % 86400) / 3600, m_ = (up % 3600) / 60;
      String uptimeStr = (d_ > 0 ? String(d_) + "d " : "") + String(h_) + "h " + String(m_) + "m";

      String s = "LOCAL NETWORK:\n";
      s += " Wi-Fi: " + (wifiConnected ? (wifiSsid + " (" + String(WiFi.RSSI()) + " dBm)") : String("Disconnected")) + "\n";
      s += " IP: " + (wifiConnected ? WiFi.localIP().toString() : String("--")) + "\n";
      s += " Setup AP: " + (apActive ? (apSsid + " (192.168.4.1)") : String("Disabled")) + "\n\n";

      s += "CERBO GX MQTT:\n";
      s += " Broker: " + (mqttHost.isEmpty() ? String("Unconfigured") : (mqttHost + ":" + String(mqttPort))) + "\n";
      s += " Status: " + String(mqtt.connected() ? "Connected" : "Disconnected") + "\n";
      s += " Portal ID: " + (portalId.isEmpty() ? String("Auto-detecting") : portalId) + "\n";
      s += " Messages: " + String(mqttMessagesReceived) + "\n\n";

      s += "HARDWARE:\n";
      s += " ESP32-S3 | Uptime: " + uptimeStr + "\n";
      s += " Free Heap: " + String(ESP.getFreeHeap() / 1024) + " KB\n";
      s += " Free PSRAM: " + String(ESP.getFreePsram() / 1024) + " KB\n";
      s += " Touch: " + String(touchAddr ? "GT911 OK" : "Not found");
      setLabelIfChanged(infoLabel, s);
    }
  }
}

// ============================================================================
// DISPLAY INITIALIZATION
// ============================================================================
static void initDisplay() {
  Serial.println("Starting ST7262 RGB display...");
  initBacklight();
  if (!gfx->begin()) {
    Serial.println("Display initialization failed; halting safely");
    while (true) delay(1000);
  }
  Serial.println("RGB display initialized successfully");
  gfx->fillScreen(0);
  setBacklightBrightness(brightnessPct);

  lv_init();

  const size_t pixels = W * 20;
  const size_t bytes = pixels * sizeof(lv_color_t);
  Serial.printf("Internal DMA RAM largest free block: %u bytes\n",
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
  buf1 = (lv_color_t*)heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  buf2 = (lv_color_t*)heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  if (!buf1 || !buf2) {
    Serial.println("LVGL internal DMA buffer allocation failed!");
    while (true) delay(1000);
  }

  lv_disp_draw_buf_init(&drawBuf, buf1, buf2, pixels);
  lv_disp_drv_init(&dispDrv);
  dispDrv.hor_res = W;
  dispDrv.ver_res = H;
  dispDrv.flush_cb = flush;
  dispDrv.draw_buf = &drawBuf;
  lv_disp_drv_register(&dispDrv);

  lv_indev_drv_init(&inputDrv);
  inputDrv.type = LV_INDEV_TYPE_POINTER;
  inputDrv.read_cb = touchRead;
  lv_indev_drv_register(&inputDrv);

  screen = lv_scr_act();
  lv_obj_set_style_bg_color(screen, color(BG), 0);
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

  label(screen, "VENUS MONITOR", 18, 8, 250, &lv_font_montserrat_24, TEXT_CYAN);
  pageLabel = label(screen, "Energy Overview", 280, 12, 240, &lv_font_montserrat_16, TEXT_WHITE);
  statusLabel = label(screen, "Connecting...", 530, 13, 258, &lv_font_montserrat_12, MUTED);
  lv_obj_set_style_text_align(statusLabel, LV_TEXT_ALIGN_RIGHT, 0);

  lv_obj_t *line = lv_obj_create(screen);
  lv_obj_set_pos(line, 0, 43);
  lv_obj_set_size(line, 800, 2);
  lv_obj_set_style_bg_color(line, color(TEXT_CYAN), 0);
  lv_obj_set_style_border_width(line, 0, 0);

  content = lv_obj_create(screen);
  lv_obj_set_pos(content, 0, 47);
  lv_obj_set_size(content, 800, 368);
  lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(content, 0, 0);
  lv_obj_set_style_pad_all(content, 0, 0);
  lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);

  makeNavigation();
  buildPage();
  lv_obj_invalidate(lv_scr_act());
}

// ============================================================================
// ARDUINO SETUP & LOOP
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n--- Starting Victron Cerbo GX Display Firmware ---");

  prefs.begin("venus", false);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("wifi", "");
  mqttHost = prefs.getString("host", "");
  mqttPort = prefs.getUShort("port", 1883);
  portalId = prefs.getString("portal", "");
  mqttUser = prefs.getString("user", "");
  mqttPass = prefs.getString("pass", "");
  selectedBattery = prefs.getString("battery", "auto");
  configuredBatteryAh = prefs.getFloat("bat_ah", 0.0f);
  if (!isfinite(configuredBatteryAh) || configuredBatteryAh < 0.0f) configuredBatteryAh = 0.0f;
  selectedSolar = prefs.getString("solar", "auto");
  selectedInverter = prefs.getString("inverter", "auto");
  brightnessPct = prefs.getUChar("bright", 100);
  if (brightnessPct < 10 || brightnessPct > 100) brightnessPct = 100;
  sleepTimeoutSec = prefs.getUInt("sleep", 300);

  Serial.printf("PSRAM total: %u bytes, free: %u bytes, brightness: %u%%\n",
                (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFreePsram(), brightnessPct);

  mqtt.setBufferSize(2048);
  mqtt.setCallback(onMessage);

  Serial.println("Initializing touchscreen (GT911)...");
  initTouch();

  Serial.println("Initializing display (ST7262)...");
  initDisplay();

  lv_timer_handler();
  loopStartMs = millis();
  lastActivityMs = millis();
  Serial.printf("Setup completed (initial flushes=%u). Staged network startup initiated.\n", (unsigned)flushCount);
}

void loop() {
  const uint32_t now = millis();

  // Screen sleep / timeout handling
  if (sleepTimeoutSec > 0 && !isScreenSleeping && (now - lastActivityMs >= sleepTimeoutSec * 1000UL)) {
    isScreenSleeping = true;
    setBacklightBrightness(0);
  }

  // UI and touch tasks
  refreshUi();
  lv_timer_handler();

  // Stage 1: SoftAP & Web configuration server (starts 2.5s after boot)
#if VENUS_TEST_STAGE >= 1
  if (!wifiApStarted && now - loopStartMs >= 2500) {
    wifiApStarted = true;
    Serial.printf("[Display] LVGL flushCount before Wi-Fi AP: %u\n", (unsigned)flushCount);
    setupWiFi();
  }
  if (wifiApStarted) server.handleClient();
#endif

  // Stage 2: Wi-Fi STA connection (starts 6s after boot)
#if VENUS_TEST_STAGE >= 2
  static uint32_t lastWifiRetry = 0;
  if (wifiApStarted && !wifiStaStarted && now - loopStartMs >= 6000 && !wifiSsid.isEmpty()) {
    wifiStaStarted = true;
    lastWifiRetry = now;
    Serial.printf("[WiFi] Connecting to %s...\n", wifiSsid.c_str());
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  }

  if (wifiStaStarted) {
    if (WiFi.status() == WL_CONNECTED) {
      lastWifiRetry = now;
    } else if (now - lastWifiRetry >= WIFI_RETRY_MS) {
      lastWifiRetry = now;
      Serial.println("[WiFi] Connection lost or pending. Retrying...");
      WiFi.disconnect(false, false);
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    }
  }
#endif

  // Stage 3: Victron Cerbo GX MQTT connection & Keepalive
#if VENUS_TEST_STAGE >= 3
  if (wifiStaStarted && WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
    if (!mqtt.connected()) connectMqtt();
    if (mqtt.connected()) {
      mqtt.loop();
      if (lastKeepalive == 0 || now - lastKeepalive >= KEEPALIVE_MS) {
        sendKeepalive();
      }
    }
  }
#endif

  delay(5);
}
