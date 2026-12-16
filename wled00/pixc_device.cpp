#include "wled.h"

#ifdef PIXC_LAN_AUTH

#include "pixc_device.h"
#include "../usermods/pixc_connect_blink/pixc_logic.h"

#include <Preferences.h>
#include <esp_core_dump.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <mutex>
#include <nvs_flash.h>
#include <soc/rtc_cntl_reg.h>

namespace {
constexpr const char* kNsReset = "pixc_rst";
constexpr const char* kNsFactory = "pixc_fac";
constexpr const char* kNsOtaCheck = "pixc_otack";
constexpr uint8_t kBootButtonPin = 0;
constexpr uint32_t kAmber = RGBW32(255, 110, 0, 0);
constexpr uint8_t kAmberBri = 160;
constexpr uint32_t kAmberRepaintMs = 100;

bool resetPending = false;
uint32_t rebootAt = 0;
pixc::ResetGesture gesture;
bool gestureLoaded = false;
const char* resetWhy = "";
char bootId[9] = "";

char factoryHuid[pixc::kHuidLen + 2] = "";
char factoryHwRev[33] = "";
uint8_t baseMac[6] = {};

pixc::BootButton bootButton;
bool buttonReady = false;
bool amberHeld = false;
uint32_t amberPaintedAt = 0;

pixc::LineReader serialLine;
bool serialListening = false;

void paintAll(uint32_t col, uint8_t b) {
  b = pixc::capBri(b, pixcBriMax);
  if (gammaCorrectBri) b = gamma8(b);
  BusManager::setBrightness16(scaledBri16((uint16_t)b << 8));
  const unsigned n = strip.getLengthTotal();
  for (unsigned i = 0; i < n; i++) BusManager::setPixelColor(i, col);
  BusManager::show();
}

void flashAmberThreeTimes() {
  for (uint8_t k = 0; k < 3; k++) {
    paintAll(kAmber, kAmberBri);
    delay(350);
    paintAll(0, kAmberBri);
    delay(250);
  }
}

void readIdentity() {
  Preferences p;
  if (p.begin(kNsFactory, true)) {
    if (p.isKey("huid")) p.getString("huid", factoryHuid, sizeof(factoryHuid));
    if (p.isKey("hw_rev")) p.getString("hw_rev", factoryHwRev, sizeof(factoryHwRev));
    p.end();
  }
  if (!pixc::validHuid(factoryHuid)) factoryHuid[0] = 0;
  for (char* v : {factoryHuid, factoryHwRev}) {
    for (char* c = v; *c; c++) if (*c < 0x20 || *c > 0x7e) *c = '?';
  }
  if (esp_efuse_mac_get_default(baseMac) != ESP_OK) memset(baseMac, 0, sizeof(baseMac));
}

void buttonLoop() {
  if (!buttonReady || resetPending) return;
  const uint32_t now = millis();
  switch (bootButton.tick(now, digitalRead(kBootButtonPin) == LOW)) {
    case pixc::ButtonEvent::Toggle:
      toggleOnOff();
      stateUpdated(CALL_MODE_BUTTON);
      break;
    case pixc::ButtonEvent::Amber:
      DEBUG_PRINTLN(F("[ePixC] BOOT held 10 s: release to reset"));
      amberHeld = true;
      amberPaintedAt = 0;
      break;
    case pixc::ButtonEvent::Cancel:
      DEBUG_PRINTLN(F("[ePixC] BOOT held 30 s: ignored"));
      amberHeld = false;
      BusManager::setBrightness16(scaledBri16(strip.getBrightness16()));
      strip.resume();
      strip.trigger();
      break;
    case pixc::ButtonEvent::Reset:
      amberHeld = false;
      pixcRequestFactoryReset("button");
      break;
    case pixc::ButtonEvent::None:
      break;
  }
  if (amberHeld) {
    strip.suspend();
    if (amberPaintedAt == 0 || now - amberPaintedAt >= kAmberRepaintMs) {
      paintAll(kAmber, kAmberBri);
      amberPaintedAt = now ? now : 1;
    }
  }
}
}

void pixcRequestFactoryReset(const char* why) {
  if (resetPending) return;
  resetPending = true;
  resetWhy = why ? why : "";
  DEBUG_PRINTF("[ePixC] factory reset requested (%s)\n", resetWhy);
}

bool pixcFactoryResetPending() { return resetPending; }

void pixcFactoryWipeNow() {
  DEBUG_PRINTF("[ePixC] factory reset: wiping (%s)\n", resetWhy);
  esp_wifi_restore();
  for (const char* ns : {kNsReset, "pixc_prov", "pixc_e", kNsOtaCheck}) {
    Preferences p;
    if (p.begin(ns, false)) { p.clear(); p.end(); }
  }
  esp_core_dump_image_erase();
  WLED_FS.format();
  delay(100);
  ESP.restart();
  for (;;) {}
}

void storeGesture() {
  Preferences p;
  if (!p.begin(kNsReset, false)) return;
  p.putUChar("n", gesture.n);
  p.putBool("pend", gesture.pend);
  p.end();
}

void pixcBootCounterOnBoot() {
  readIdentity();
  REG_CLR_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
  if (PinManager::allocatePin(kBootButtonPin, false, PinOwner::UM_Unspecified)) {
    pinMode(kBootButtonPin, INPUT_PULLUP);
    buttonReady = true;
  } else {
    DEBUG_PRINTLN(F("[ePixC] BOOT pin 0 busy: button off until reboot"));
  }
  const esp_reset_reason_t r = esp_reset_reason();
  const bool powerUp = (r == ESP_RST_POWERON);
  Preferences p;
  if (!p.begin(kNsReset, false)) return;
  gesture.n = p.getUChar("n", 0);
  gesture.pend = p.getBool("pend", false);
  p.end();
  gestureLoaded = true;
  if (gesture.boot(powerUp)) storeGesture();
  DEBUG_PRINTF("[ePixC] reset gesture: %u short power-ons before this one\n", (unsigned)gesture.n);
  if (gesture.reset) pixcRequestFactoryReset("power-cycle");
}

void pixcRebootAfter(uint32_t ms) { rebootAt = millis() + (ms ? ms : 1); }

void pixcDeviceLoop() {
  if (rebootAt != 0 && (long)(millis() - rebootAt) >= 0) { rebootAt = 0; doReboot = true; }
  if (gestureLoaded && gesture.tick(millis())) storeGesture();
  buttonLoop();
  if (resetPending) {
    flashAmberThreeTimes();
    pixcFactoryWipeNow();
  }
}

bool pixcFactoryApPsk(char* out, size_t cap) {
  if (out == nullptr || cap < 9) return false;
  out[0] = 0;
  Preferences p;
  if (p.begin(kNsFactory, true)) {
    p.getString("ap_psk", out, cap);
    p.end();
  }
  if (pixc::validApPsk(out)) return true;
#ifdef PIXC_DEV_AP_PSK
  strlcpy(out, PIXC_DEV_AP_PSK, cap);
  return pixc::validApPsk(out);
#else
  out[0] = 0;
  return false;
#endif
}

const char* pixcBootId() {
  static std::once_flag once;
  std::call_once(once, [] { snprintf(bootId, sizeof(bootId), "%08x", (unsigned)esp_random()); });
  return bootId;
}

uint8_t pixcBriMax = pixc::kBriMaxNone;

bool pixcSetBriMax(int cap) {
  if (!pixc::validBriMax(cap) || cap == pixcBriMax) return false;
  pixcBriMax = (uint8_t)cap;
  BusManager::setBrightness16(scaledBri16(strip.getBrightness16()));
  strip.trigger();
  if (pixc::capState(bri, briLast, pixcBriMax)) stateUpdated(CALL_MODE_DIRECT_CHANGE);
  DEBUG_PRINTF("[ePixC] brightness cap %u\n", (unsigned)pixcBriMax);
  return true;
}

const char* pixcFactoryHuid() { return factoryHuid; }
const char* pixcFactoryHwRev() { return factoryHwRev; }
const uint8_t* pixcBaseMac() { return baseMac; }

namespace {
bool serialPending = false;
}

void pixcSerialListen(bool on) {
  if (serialListening && !on) { serialLine.reset(); serialPending = false; }
  serialListening = on;
}

bool pixcSerialListening() { return serialListening; }

bool pixcSerialFeed(uint8_t b) {
  const bool done = serialLine.feed(b);
  if (done) serialPending = true;
  return done;
}

const char* pixcSerialPoll() {
  if (!serialListening) return nullptr;
#ifndef WLED_ENABLE_ADALIGHT
  while (!serialPending && serialCanRX && Serial.available() > 0) pixcSerialFeed((uint8_t)Serial.read());
#endif
  if (!serialPending) return nullptr;
  serialPending = false;
  return serialLine.line();
}

namespace {
constexpr uint8_t kTestPins[2] = {21, 16};
constexpr uint16_t kTestFrames = 60;
constexpr uint32_t kTestBase = RGBW32(4, 4, 4, 0);
constexpr uint32_t kTestDot = RGBW32(48, 48, 48, 0);
constexpr uint32_t kTestIdleTimeoutUs = 100000;

bool waitIdle(Bus* bus) {
  const uint32_t t0 = micros();
  while (!bus->canShow()) {
    if (micros() - t0 > kTestIdleTimeoutUs) return false;
  }
  return true;
}

uint32_t timeOutput(Bus* bus) {
  const unsigned len = bus->getLength();
  if (len == 0 || !waitIdle(bus)) return 0;
  const uint32_t t0 = micros();
  for (uint16_t f = 0; f < kTestFrames; f++) {
    for (unsigned i = 0; i < len; i++) bus->setPixelColor(i, i == f % len ? kTestDot : kTestBase);
    bus->show();
  }
  if (!waitIdle(bus)) return 0;
  return micros() - t0;
}
}

const char* driverName(uint8_t type) {
  return type == BUSDRV_RMT ? "RMT" : type == BUSDRV_PARHW ? "PAR" : "BitBang";
}

const char* pixcLiveLedDriver() {
  const Bus* bus = BusManager::getBus(0);
  return bus == nullptr ? "" : driverName(bus->getDriverType());
}

int pixcBootButtonJson(char* out, size_t cap) {
  return pixc::formatBootButtonJson(out, cap, buttonReady, digitalRead(kBootButtonPin) == HIGH,
                                    PinManager::isPinAllocated(kBootButtonPin));
}

PixcLedResult pixcLedTest() {
  static char error[48];
  PixcLedResult r = {false, 0.0f, 0.0f, 0, nullptr, nullptr};
  if (doInitBusses) { r.error = "LED settings are being changed"; return r; }

  std::vector<BusConfig> kept;
  kept.reserve(BusManager::getNumBusses());
  for (size_t i = 0; i < BusManager::getNumBusses(); i++) {
    const Bus* bus = BusManager::getBus(i);
    if (bus == nullptr) break;
    uint8_t pins[OUTPUT_MAX_PINS] = {255, 255, 255, 255, 255};
    bus->getPins(pins);
    const uint8_t type = (bus->getType() & 0x7F) | (bus->isOffRefreshRequired() ? 0x80 : 0x00);
    BusConfig bc(type, pins, bus->getStart(), bus->getLength());
    bc.colorOrder = bus->getColorOrder();
    bc.reversed = bus->isReversed();
    bc.skipAmount = bus->skippedLeds();
    bc.autoWhite = bus->getAutoWhiteMode();
    bc.frequency = bus->getFrequency();
    bc.milliAmpsPerLed = bus->getLEDCurrent();
    bc.milliAmpsMax = bus->getMaxCurrent();
    bc.driverType = bus->getDriverType();
    kept.push_back(bc);
  }
  const bool aligned = strip.checkSegmentAlignment();

  uint32_t us[2] = {0, 0};
  bool started[2] = {false, false};
  const char* driver[2] = {nullptr, nullptr};
  for (uint8_t k = 0; k < 2; k++) {
    busConfigs.clear();
    uint8_t pins[OUTPUT_MAX_PINS] = {kTestPins[k], 255, 255, 255, 255};
    BusConfig bc(TYPE_WS2812_RGB, pins, 0, pixc::kTestLeds);
    bc.colorOrder = COL_ORDER_GRB;
    bc.autoWhite = RGBW_MODE_MANUAL_ONLY;
    bc.milliAmpsPerLed = LED_MILLIAMPS_DEFAULT;
    bc.milliAmpsMax = ABL_MILLIAMPS_DEFAULT;
    busConfigs.push_back(bc);
    strip.finalizeInit();
    BusManager::setBrightness(255);
    Bus* bus = BusManager::getBus(0);
    uint8_t got[OUTPUT_MAX_PINS] = {255, 255, 255, 255, 255};
    if (bus != nullptr) bus->getPins(got);
    if (bus == nullptr || !bus->isOk() || bus->isPlaceholder() || got[0] != kTestPins[k] ||
        bus->getLength() != pixc::kTestLeds) continue;
    started[k] = true;
    driver[k] = driverName(bus->getDriverType());
    r.driver = driver[k];
    us[k] = timeOutput(bus);
    for (unsigned i = 0; i < bus->getLength(); i++) bus->setPixelColor(i, 0);
    bus->show();
    waitIdle(bus);
  }
  r.fpsDt1 = pixc::framesPerSecond(kTestFrames, us[0]);
  r.fpsDt2 = pixc::framesPerSecond(kTestFrames, us[1]);
  r.frameUs = us[1] / kTestFrames;

  busConfigs.clear();
  for (const BusConfig& c : kept) busConfigs.push_back(c);
  strip.finalizeInit();
  if (aligned) strip.makeAutoSegments();
  else strip.fixInvalidSegments();
  BusManager::setBrightness16(scaledBri16(bri << 8));
  strip.trigger();

  for (uint8_t k = 0; k < 2 && r.error == nullptr; k++) {
    const float fps = k == 0 ? r.fpsDt1 : r.fpsDt2;
    if (!started[k]) snprintf(error, sizeof(error), "DT%u (GPIO%u) did not start", k + 1u, (unsigned)kTestPins[k]);
    else if (!pixcLedDriverOk(driver[k])) snprintf(error, sizeof(error), "DT%u (GPIO%u) on bit-bang", k + 1u, (unsigned)kTestPins[k]);
    else if (!pixc::ledFpsPasses(fps)) snprintf(error, sizeof(error), "DT%u (GPIO%u) at %.1f fps", k + 1u, (unsigned)kTestPins[k], fps);
    else continue;
    r.error = error;
  }
  if (BusManager::getNumBusses() != kept.size()) r.error = "LED settings not restored";
  r.ok = r.error == nullptr;
  return r;
}

void pixcRestartToDownload() {
  Serial.flush();
  REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
  esp_restart();
}

#endif
