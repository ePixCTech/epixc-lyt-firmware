#include "wled.h"

#ifdef PIXC_LAN_AUTH

#include "pixc_lan.h"
#include "pixc_lan_guard.h"
#include "pixc_lan_logic.h"
#include "pixc_join_logic.h"
#include "pixc_device.h"
#include "../usermods/pixc_connect_blink/pixc_logic.h"

namespace {

pixc::lan::ReplayTable replay;
SemaphoreHandle_t keyMutex = nullptr;
struct KeyLock {
  KeyLock() { if (keyMutex) xSemaphoreTake(keyMutex, portMAX_DELAY); }
  ~KeyLock() { if (keyMutex) xSemaphoreGive(keyMutex); }
};

struct PendingPair {
  volatile bool ready = false;
  char ssid[33];
  char psk[65];
  char kDev[65];
  char kLan[33];
  char apiHost[64];
} pendingPair;
struct PendingWifi {
  volatile bool ready = false;
  size_t count = 0;
  pixc::lan::WifiNet nets[WLED_MAX_WIFI_COUNT];
} pendingWifi;
// Test join of the pending pair. The Wi-Fi event handler writes failed/reason only while listening.
struct JoinTrack {
  volatile bool requested = false;
  volatile bool listening = false;
  volatile bool failed = false;
  volatile uint8_t reason = 0;
  volatile uint8_t state = static_cast<uint8_t>(pixc::join::State::Idle);
  volatile bool okServed = false;
  volatile uint32_t servedMs = 0;
  uint32_t startMs = 0, okMs = 0;
} joinTrack;
pixc::join::ScanNet scanNets[64];
pixc::PinGuard authGuard(false, 2);
char previousLanKey[pixc::lan::kKeyHexLen + 1] = "";

pixc::lan::LeaseTable leases;

uint64_t nowMs64() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

void sendError(AsyncWebServerRequest* request, int code, const char* err) {
  char body[48];
  snprintf(body, sizeof(body), "{\"error\":\"%s\"}", err);
  request->send(code, FPSTR(CONTENT_TYPE_JSON), body);
}

void sendLimited(AsyncWebServerRequest* request, uint64_t retryAfterMs) {
  const uint32_t secs = static_cast<uint32_t>(retryAfterMs / 1000) + 1;
  char body[48];
  snprintf(body, sizeof(body), "{\"error\":\"RATE_LIMITED\",\"retry_after\":%u}", (unsigned)secs);
  AsyncWebServerResponse* response = request->beginResponse(429, FPSTR(CONTENT_TYPE_JSON), body);
  response->addHeader(F("Retry-After"), String(secs));
  request->send(response);
}

pixc::lan::WriteBudget cfgWrites(pixc::lan::kCfgWriteBurst, pixc::lan::kCfgWriteRefillMs);
pixc::lan::WriteBudget presetWrites(pixc::lan::kPresetWriteBurst, pixc::lan::kPresetWriteRefillMs);

enum class PreCheck : uint8_t { Ok, Limited, NoKey, BadHeader, StaleBoot };

PreCheck preCheck(AsyncWebServerRequest* request, uint64_t* retryMs) {
  const uint32_t ip = pixcCallerIp(request);
  if (!authGuard.mayTry(ip, nowMs64(), retryMs)) return PreCheck::Limited;
  if (!pixcIsKeyed()) return PreCheck::NoKey;
  const AsyncWebHeader* h = request->getHeader(F("X-PixC-Auth"));
  pixc::lan::ParsedAuth pa;
  if (h == nullptr || !pixc::lan::parseAuthHeader(h->value().c_str(), pa)) {
    authGuard.onWrong(ip, nowMs64());
    return PreCheck::BadHeader;
  }
  if (strcmp(pa.bootId, pixcBootId()) != 0) return PreCheck::StaleBoot;
  return PreCheck::Ok;
}

void sendPreRefusal(AsyncWebServerRequest* request, PreCheck v, uint64_t retryMs) {
  switch (v) {
    case PreCheck::Limited:   sendLimited(request, retryMs); break;
    case PreCheck::StaleBoot: sendError(request, 401, "STALE_BOOT"); break;
    default:                  sendError(request, 401, "UNAUTHORISED"); break;
  }
}

struct GateVerdict { uint8_t route; uint8_t check; uint32_t retryMs; };

class PixcBodyGate : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest* request) override {
    const WebRequestMethodComposite m = request->method();
    const bool write = (m & (HTTP_POST | HTTP_PUT | HTTP_PATCH)) != 0;
    pixc::lan::BodyRoute route = pixc::lan::classifyBody(write, request->url().c_str(),
        request->contentType().c_str(), request->contentLength(), request->multipart());
#ifdef WLED_ENABLE_HTML
    if (route == pixc::lan::BodyRoute::Discard) route = pixc::lan::BodyRoute::Normal;
#endif
    if (route == pixc::lan::BodyRoute::Normal) return false;
    uint64_t retry = 0;
    PreCheck check = PreCheck::Ok;
    if (route == pixc::lan::BodyRoute::SignedWrite) {
      check = preCheck(request, &retry);
      if (check == PreCheck::Ok) return false;
    }
    GateVerdict* g = static_cast<GateVerdict*>(malloc(sizeof(GateVerdict)));
    if (g != nullptr) {
      g->route = static_cast<uint8_t>(route);
      g->check = static_cast<uint8_t>(check);
      g->retryMs = retry > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(retry);
      request->_tempObject = g;
    }
    return true;
  }

  void handleRequest(AsyncWebServerRequest* request) override {
    const GateVerdict* g = static_cast<const GateVerdict*>(request->_tempObject);
    const bool signedWrite = g != nullptr
        ? g->route == static_cast<uint8_t>(pixc::lan::BodyRoute::SignedWrite)
        : pixc::lan::classifyBody(true, request->url().c_str(), request->contentType().c_str(),
                                  request->contentLength(), request->multipart()) == pixc::lan::BodyRoute::SignedWrite;
    if (!signedWrite) {
      request->send(404, FPSTR(CONTENT_TYPE_PLAIN), F("Not found"));
      return;
    }
    sendPreRefusal(request, g != nullptr ? static_cast<PreCheck>(g->check) : PreCheck::BadHeader,
                   g != nullptr ? g->retryMs : 0);
  }
};

String pathAndQuery(AsyncWebServerRequest* request) {
  String out;
  const bool ok = pixc::lan::buildPathAndQuery(out, request->url().c_str(), request->params(),
      [request](size_t i) {
        const AsyncWebParameter* p = request->getParam(i);
        if (p == nullptr || p->isPost() || p->isFile()) return pixc::lan::QueryParam{nullptr, nullptr, true};
        return pixc::lan::QueryParam{p->name().c_str(), p->value().c_str(), false};
      });
  return ok ? out : String();
}

bool validKey(const char* s, size_t n) { return pixc::lan::isLowerHex(s, n); }

bool pairReachable(AsyncWebServerRequest* request) {
  return apActive && pixc::lan::onHotspotSubnet(pixcCallerIp(request));
}

void handlePairGet(AsyncWebServerRequest* request) {
  if (!pairReachable(request)) { request->send(404); return; }
  if (joinTrack.state == static_cast<uint8_t>(pixc::join::State::Ok) && !joinTrack.okServed) {
    joinTrack.servedMs = millis();
    joinTrack.okServed = true;
  }
  char body[200];
  const char* join = pixc::join::stateName(static_cast<pixc::join::State>(joinTrack.state));
  if (joinTrack.failed) {
    snprintf(body, sizeof(body), "{\"mac\":\"%s\",\"fw\":\"%s\",\"leds\":%u,\"state\":\"%s\",\"join\":\"%s\",\"reason\":%u}",
             escapedMac.c_str(), versionString, (unsigned)strip.getLengthTotal(),
             pixcIsKeyed() ? "keyed" : "new", join, (unsigned)joinTrack.reason);
  } else {
    snprintf(body, sizeof(body), "{\"mac\":\"%s\",\"fw\":\"%s\",\"leds\":%u,\"state\":\"%s\",\"join\":\"%s\"}",
             escapedMac.c_str(), versionString, (unsigned)strip.getLengthTotal(),
             pixcIsKeyed() ? "keyed" : "new", join);
  }
  request->send(200, FPSTR(CONTENT_TYPE_JSON), body);
}

// Copies the finished scan into scanNets. Runs before a refresh, because a new scan deletes the old results.
size_t readScan(int found) {
  const size_t n = static_cast<size_t>(found) < 64 ? static_cast<size_t>(found) : 64;
  for (size_t i = 0; i < n; i++) {
    const uint8_t idx = static_cast<uint8_t>(i);
    strlcpy(scanNets[i].ssid, WiFi.SSID(idx).c_str(), sizeof(scanNets[i].ssid));
    scanNets[i].rssi = static_cast<int16_t>(WiFi.RSSI(idx));
    scanNets[i].secure = WiFi.encryptionType(idx) != WIFI_AUTH_OPEN;
  }
  return pixc::join::shapeScan(scanNets, n);
}

size_t scanCount = 0;

void handleNetworksGet(AsyncWebServerRequest* request) {
  if (!pairReachable(request)) { request->send(404); return; }
  const int found = WiFi.scanComplete();
  if (found >= 0) scanCount = readScan(found);
  bool scanning = found == WIFI_SCAN_RUNNING;
  if (!scanning && (request->hasParam("refresh") || found == WIFI_SCAN_FAILED)) {
    WiFi.scanNetworks(true);  // -2 is also "never started"
    scanning = true;
  }
  const size_t cap = 8192;
  char* body = static_cast<char*>(malloc(cap));
  if (body == nullptr) { request->send(503); return; }
  const size_t len = pixc::join::networksJson(body, cap, scanning, scanNets, scanCount);
  if (len) request->send(200, FPSTR(CONTENT_TYPE_JSON), body);
  else request->send(503);
  free(body);
}

void handlePairPost(AsyncWebServerRequest* request) {
  if (!pairReachable(request)) { request->send(404); return; }
  const size_t len = request->contentLength();
  if (request->_tempObject == nullptr || !pixc::lan::pairBodySizeOk(len)) { sendError(request, 400, "BAD_REQUEST"); return; }
  StaticJsonDocument<768> doc;
  if (deserializeJson(doc, static_cast<const char*>(request->_tempObject), len)) { sendError(request, 400, "BAD_REQUEST"); return; }
  const char* ssid = doc["ssid"] | "";
  const char* psk = doc["psk"] | "";
  const char* kDev = doc["k_dev"] | "";
  const char* kLan = doc["k_lan"] | "";
  if (!pixc::lan::validPairBody(ssid, psk, kDev, kLan)) {
    sendError(request, 400, "BAD_REQUEST");
    return;
  }
  {
    KeyLock lock;
    if (pixc::lan::pairConflicts(pixcIsKeyed(), pixcLanKey, pixcDeviceKey, kLan, kDev)) {
      sendError(request, 409, "ALREADY_PAIRED");
      return;
    }
  }
  if (pendingPair.ready) { sendError(request, 409, "BUSY"); return; }
  strlcpy(pendingPair.ssid, ssid, sizeof(pendingPair.ssid));
  strlcpy(pendingPair.psk, psk, sizeof(pendingPair.psk));
  strlcpy(pendingPair.kDev, kDev, sizeof(pendingPair.kDev));
  strlcpy(pendingPair.kLan, kLan, sizeof(pendingPair.kLan));
  strlcpy(pendingPair.apiHost, doc["api_host"] | "", sizeof(pendingPair.apiHost));
  joinTrack.failed = false;
  joinTrack.reason = 0;
  joinTrack.state = static_cast<uint8_t>(pixc::join::State::Testing);
  joinTrack.requested = true;
  pendingPair.ready = true;
  request->send(202, FPSTR(CONTENT_TYPE_JSON), "{\"join\":\"testing\"}");
}

void applyPendingPair() {
  PendingPair& pp = pendingPair;
  bool sameKeys;
  {
    KeyLock lock;
    sameKeys = strcmp(pixcLanKey, pp.kLan) == 0 && strcmp(pixcDeviceKey, pp.kDev) == 0;
    strlcpy(pixcDeviceKey, pp.kDev, sizeof(pixcDeviceKey));
    strlcpy(pixcLanKey, pp.kLan, sizeof(pixcLanKey));
    previousLanKey[0] = 0;
    if (!sameKeys) {
      mqttUser[0] = 0;
      mqttPass[0] = 0;
      mqttServer[0] = 0;
    }
  }
  selectedWiFi = 0;
  if (!sameKeys || multiWiFi.empty()) multiWiFi.resize(1);
  multiWiFi[0] = WiFiConfig(pp.ssid, pp.psk);
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
  if (pp.apiHost[0]) {
    StaticJsonDocument<192> um;
    char host[64];
    strlcpy(host, pp.apiHost, sizeof(host));
    char* colon = strchr(host, ':');
    JsonObject top = um.createNestedObject("PixcConnect");
    if (colon) { *colon = 0; top["apiPort"] = atoi(colon + 1); }
    top["apiHost"] = host;
    JsonObject umRoot = um.as<JsonObject>();
    UsermodManager::readFromConfig(umRoot);
  }
#endif
  memset(&pp, 0, sizeof(pp));
  configNeedsWrite = true;
  pixcRebootAfter(1500);
}

void applyPendingWifi() {
  PendingWifi& pw = pendingWifi;
  size_t inUse = 0;
  if (static_cast<size_t>(selectedWiFi) < multiWiFi.size()) {
    const WiFiConfig& cur = multiWiFi[selectedWiFi];
    for (size_t i = 0; i < pw.count; i++) {
      if (strcmp(pw.nets[i].ssid, cur.clientSSID) == 0 && strcmp(pw.nets[i].psk, cur.clientPass) == 0) {
        inUse = i;
        break;
      }
    }
  }
  multiWiFi.resize(pw.count);
  for (size_t i = 0; i < pw.count; i++) multiWiFi[i] = WiFiConfig(pw.nets[i].ssid, pw.nets[i].psk);
  selectedWiFi = inUse;
  memset(pw.nets, 0, sizeof(pw.nets));
  pw.count = 0;
  pw.ready = false;
  configNeedsWrite = true;
}

}

int pixcStageLanWifi(JsonObject root) {
  JsonObject nw = root["nw"];
  if (nw.isNull() || !nw.containsKey("ins")) return 0;
  if (pendingWifi.ready) return 503;
  pixc::lan::WifiNet saved[WLED_MAX_WIFI_COUNT];
  size_t savedCount = 0;
  for (; savedCount < multiWiFi.size() && savedCount < WLED_MAX_WIFI_COUNT; savedCount++) {
    strlcpy(saved[savedCount].ssid, multiWiFi[savedCount].clientSSID, sizeof(saved[0].ssid));
    strlcpy(saved[savedCount].psk, multiWiFi[savedCount].clientPass, sizeof(saved[0].psk));
  }
  const size_t n = pixc::lan::mergeWifiList(nw["ins"].as<JsonArray>(), saved, savedCount,
                                            pendingWifi.nets, WLED_MAX_WIFI_COUNT);
  memset(saved, 0, sizeof(saved));
  if (n == 0) {
    memset(pendingWifi.nets, 0, sizeof(pendingWifi.nets));
    return 400;
  }
  pendingWifi.count = n;
  pendingWifi.ready = true;
  nw.remove("ins");
  return 0;
}

uint32_t pixcCallerIp(AsyncWebServerRequest* request) {
  AsyncClient* c = request ? request->client() : nullptr;
  return c ? static_cast<uint32_t>(c->remoteIP()) : 0;
}

bool pixcIsKeyed() { return validKey(pixcLanKey, pixc::lan::kKeyHexLen); }

bool pixcSetLanKey(const char* keyHex) {
  KeyLock lock;
  if (!validKey(keyHex, pixc::lan::kKeyHexLen) || strcmp(keyHex, pixcLanKey) == 0) return false;
  strlcpy(previousLanKey, pixcLanKey, sizeof(previousLanKey));
  strlcpy(pixcLanKey, keyHex, sizeof(pixcLanKey));
  return true;
}

bool pixcLanKeyIs(const char* keyHex) {
  KeyLock lock;
  return validKey(keyHex, pixc::lan::kKeyHexLen) && pixc::lan::equalConstTime(keyHex, pixcLanKey, pixc::lan::kKeyHexLen);
}

// Test join for the pending pair: the hotspot stays up (AP+STA), nothing is saved until "ok" has been
// read or 20 s have passed, and a failure saves nothing and drops the pending keys.
void pixcJoinTick() {
  JoinTrack& j = joinTrack;
  const uint32_t now = millis();
  if (j.requested && WiFi.scanComplete() == WIFI_SCAN_RUNNING) return;  // a scan would fail WiFi.begin
  if (j.requested) {
    j.requested = false;
    WiFi.disconnect();  // stop an old station attempt so its disconnect is not taken for this one
    delay(100);
    j.failed = false;
    j.reason = 0;
    j.okServed = false;
    j.startMs = now;
    j.listening = true;
    if (WiFi.begin(pendingPair.ssid, pendingPair.psk) == WL_CONNECT_FAILED) j.failed = true;
  }
  const auto st = static_cast<pixc::join::State>(j.state);
  if (st == pixc::join::State::Testing) {
    const pixc::join::State v = pixc::join::verdict(WiFi.status() == WL_CONNECTED, j.failed, j.reason, now - j.startMs);
    if (v == pixc::join::State::Testing) return;
    j.listening = false;
    j.state = static_cast<uint8_t>(v);
    if (v == pixc::join::State::Ok) {
      j.okMs = now;
    } else {
      WiFi.disconnect();
      memset(&pendingPair, 0, sizeof(pendingPair));
      lastReconnectAttempt = now;
    }
  } else if (st == pixc::join::State::Ok && pendingPair.ready) {
    if (pixc::join::commitDue(now - j.okMs, j.okServed, now - j.servedMs)) applyPendingPair();
  }
}

void pixcLanLoop() {
  pixcJoinTick();
  if (pendingWifi.ready) applyPendingWifi();
}

bool pixcJoinTesting() { return joinTrack.listening; }

void pixcNetworksScanStart() { WiFi.scanNetworks(true); }

bool pixcPreAuthorise(AsyncWebServerRequest* request) {
  uint64_t retry = 0;
  const PreCheck v = preCheck(request, &retry);
  if (v == PreCheck::Ok) return true;
  sendPreRefusal(request, v, retry);
  return false;
}

bool pixcConfigWriteDue() { return cfgWrites.take(nowMs64()); }

bool pixcStateWriteAllowed(JsonObject root, uint32_t* retryMs) {
  if (retryMs != nullptr) *retryMs = 0;
  if (!pixc::lan::persistsState(root)) return true;
  uint64_t wait = 0;
  if (presetWrites.take(nowMs64(), &wait)) return true;
  if (retryMs != nullptr) *retryMs = wait > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(wait);
  return false;
}

void pixcSendLimitedSigned(AsyncWebServerRequest* request, const PixcReplySigner& signer, uint32_t retryMs) {
  const uint32_t secs = retryMs / 1000 + 1;
  char body[48];
  snprintf(body, sizeof(body), "{\"error\":\"RATE_LIMITED\",\"retry_after\":%u}", (unsigned)secs);
  char bh[65];
  pixc::lan::bodyHashHex(reinterpret_cast<const uint8_t*>(body), strlen(body), bh);
  AsyncWebServerResponse* response = request->beginResponse(429, FPSTR(CONTENT_TYPE_JSON), body);
  response->addHeader(F("Retry-After"), String(secs));
  pixcSignResponse(response, signer, bh);
  request->send(response);
}

void pixcSerializeSecrets(JsonObject root) {
  JsonObject p = root.createNestedObject("pixc");
  p["lan"] = pixcLanKey;
  p["dev"] = pixcDeviceKey;
}

void pixcDeserializeSecrets(JsonObject root) {
  JsonObject p = root["pixc"];
  if (p.isNull()) return;
  const char* lan = p["lan"] | "";
  const char* dev = p["dev"] | "";
  strlcpy(pixcLanKey, validKey(lan, pixc::lan::kKeyHexLen) ? lan : "", sizeof(pixcLanKey));
  strlcpy(pixcDeviceKey, validKey(dev, 64) ? dev : "", sizeof(pixcDeviceKey));
}

bool pixcAuthorise(AsyncWebServerRequest* request, const uint8_t* body, size_t len, PixcReplySigner& out) {
  out.active = false;
  const uint32_t ip = pixcCallerIp(request);
  uint64_t retry = 0;
  if (!authGuard.mayTry(ip, nowMs64(), &retry)) { sendLimited(request, retry); return false; }
  const AsyncWebHeader* h = request->getHeader(F("X-PixC-Auth"));
  const String path = pathAndQuery(request);
  const String method(request->methodToString());
  pixc::lan::ParsedAuth pa;
  pixc::lan::Verdict v;
  {
    KeyLock lock;
    v = pixc::lan::verify(h ? h->value().c_str() : nullptr, pixcLanKey, previousLanKey,
        pixcBootId(), method.c_str(), path.c_str(), body, len, replay, &pa);
  }
  if (v == pixc::lan::Verdict::Ok) {
    authGuard.onRight(ip);
    out.active = true;
    strlcpy(out.clientId, pa.clientId, sizeof(out.clientId));
    out.ctr = pa.ctr;
    return true;
  }
  if (v == pixc::lan::Verdict::Unauthorised) authGuard.onWrong(ip, nowMs64());
  sendError(request, 401, pixc::lan::verdictCode(v));
  return false;
}

void pixcSignResponse(AsyncWebServerResponse* response, const PixcReplySigner& signer, const char* bodyHashHex) {
  if (!signer.active || response == nullptr) return;
  char sig[pixc::lan::kMacB64Len + 1];
  bool ok;
  { KeyLock lock; ok = pixc::lan::replySig(pixcLanKey, pixcBootId(), signer.ctr, signer.clientId, bodyHashHex, sig); }
  if (!ok) return;
  String v = F("v2 ");
  v += sig;
  response->addHeader(F("X-PixC-Sig"), v);
}

void pixcSendSigned(AsyncWebServerRequest* request, const PixcReplySigner& signer, int code,
                    const char* contentType, const char* body) {
  char bh[65];
  pixc::lan::bodyHashHex(reinterpret_cast<const uint8_t*>(body), strlen(body), bh);
  AsyncWebServerResponse* response = request->beginResponse(code, contentType, body);
  pixcSignResponse(response, signer, bh);
  request->send(response);
}

void pixcLanBegin() {
  if (keyMutex != nullptr) return;
  keyMutex = xSemaphoreCreateMutex();
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    if (!joinTrack.listening || joinTrack.failed) return;
    joinTrack.reason = info.wifi_sta_disconnected.reason;
    joinTrack.failed = true;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
}

void pixcRegisterRoutes(AsyncWebServer& srv) {
  srv.addHandler(new PixcBodyGate());
  srv.on(F("/json/id"), HTTP_GET, [](AsyncWebServerRequest* request) {
    char body[80];
    snprintf(body, sizeof(body), "{\"mac\":\"%s\",\"boot_id\":\"%s\",\"v\":2}", escapedMac.c_str(), pixcBootId());
    request->send(200, FPSTR(CONTENT_TYPE_JSON), body);
  });
  srv.on(F("/json/pixc/pair"), HTTP_GET, handlePairGet);
  srv.on(F("/json/pixc/networks"), HTTP_GET, handleNetworksGet);
  AsyncCallbackJsonWebHandler* pair = new AsyncCallbackJsonWebHandler(F("/json/pixc/pair"), handlePairPost);
  pair->setMaxContentLength(1024);
  srv.addHandler(pair);
}

bool pixcHandleAuthedPost(AsyncWebServerRequest* request, JsonObject root, const PixcReplySigner& signer) {
  if (pixc::lan::isPixcNamespace(request->url().c_str())) {
    pixcSendSigned(request, signer, 404, CONTENT_TYPE_JSON, pixc::lan::kNotFoundBody);
    return true;
  }
  JsonVariant lease = root["pixc"]["rt_lease"];
  if (!lease.isNull()) {
    leases.grant(pixcCallerIp(request), lease.as<int>(), millis());
  }
  root.remove("pixc");
  if (!lease.isNull() && root.size() == 0) {
    pixcSendSigned(request, signer, 200, CONTENT_TYPE_JSON, "{\"success\":true}");
    return true;
  }
  return false;
}

bool pixcRealtimeAllowed(uint32_t ip) { return leases.allowed(ip, millis()); }

void pixcSanitizeLanCfg(JsonObject root) { pixc::lan::sanitizeLanCfg(root); }
void pixcSanitizeState(JsonObject root, bool fromPreset) { pixc::lan::sanitizeState(root, fromPreset); }

#endif
