#include "wled.h"
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include "mbedtls/sha256.h"
#include "mbedtls/pk.h"
#include "mbedtls/md.h"
#include "pixc_ota_pubkey.h"
#include <esp_system.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_core_dump.h>
#include <esp_image_format.h>
#include <esp_chip_info.h>
#include <esp_flash.h>
#include <esp_psram.h>
#include <esp_timer.h>
#include <sdkconfig.h>
#include "pixc_https.h"
#include "pixc_led_bus.h"
#include "pixc_logic.h"
#include "../../wled00/pixc_device.h"
#include "../../wled00/pixc_last_state.h"
#ifdef PIXC_LAN_AUTH
#include "../../wled00/pixc_lan.h"
#endif

#ifndef PIXC_API_HOST
  #define PIXC_API_HOST "api.epixc.in"
#endif
#ifndef PIXC_API_PORT
  #define PIXC_API_PORT 443
#endif
#ifndef PIXC_MQTT_HOST
  #define PIXC_MQTT_HOST ""
#endif
#ifndef PIXC_MQTT_PORT
  #define PIXC_MQTT_PORT 443
#endif

#ifndef PIXC_OTA_URL_PREFIX
  #define PIXC_OTA_URL_PREFIX "https://api.epixc.in/firmware/"
#endif
namespace {
constexpr bool pixcSameText(const char* a, const char* b) {
  return *a == *b && (*a == '\0' || pixcSameText(a + 1, b + 1));
}
char pendingCid[pixc::kCidMax + 1];
}
void pixcSetCommandCid(const char* cid) {
  if (pixc::validCid(cid)) strlcpy(pendingCid, cid, sizeof(pendingCid));
}
#ifndef EPIXC_ALLOW_OTA_HOST_OVERRIDE
static_assert(pixcSameText(PIXC_OTA_URL_PREFIX, pixc::kOtaUrlPrefixProduction),
              "PIXC_OTA_URL_PREFIX must be https://api.epixc.in/firmware/ in a release build; "
              "a bench build that names another host also sets EPIXC_ALLOW_OTA_HOST_OVERRIDE");
#endif

#ifdef PIXC_CONFIRM_ON_BROKER
extern "C" bool verifyRollbackLater() { return true; }
#endif

#ifndef PIXC_FW_BUILD
  #define PIXC_FW_BUILD 0
#endif
#ifndef PIXC_FW_GIT
  #define PIXC_FW_GIT "unknown"
#endif

extern "C" __attribute__((used)) const pixc::BuildDesc pixc_build_desc = {
  PIXC_BUILD_MAGIC, (uint32_t)PIXC_FW_BUILD, (uint32_t)PIXC_SECURITY_VERSION
};

namespace pixc_net {

constexpr size_t kUrlMax = 256;

struct Job {
  enum Kind : uint8_t { Provision, Confirm, Ota, OtaCheck, LanKey, LanKeyConfirm } kind;
  bool tls;
  char url[kUrlMax];
  char body[256];
  char sigUrl[kUrlMax];
  char jobId[48];
  char sha256[65];
  char version[33];
  uint8_t sig[80];
  uint8_t sigLen;
};

struct Result {
  enum Kind : uint8_t { ProvisionOk, ProvisionFailed, ConfirmOk, ConfirmFailed, OtaProgress, OtaCheckDone,
                        LanKeyOffered, LanKeyDone } kind;
  char host[MQTT_MAX_SERVER_LEN + 1];
  uint16_t port;
  char user[41];
  char pass[65];
  char lanKey[33];
  int16_t httpStatus;
  char jobId[48];
  char status[16];
  int8_t percent;
  char err[48];
  pixc::OtaStep signature, copy;
  char orig[pixc::kOtaLabelMax + 1];
  char spare[pixc::kOtaLabelMax + 1];
  uint32_t msSignature, msCopy;
};

uint32_t securityFloor = PIXC_SECURITY_VERSION;

QueueHandle_t jobs = nullptr;
QueueHandle_t results = nullptr;
volatile bool busy = false;

void post(const Result& r) { xQueueSend(results, &r, portMAX_DELAY); }

void otaProgress(const Job& j, const char* status, int pct, const char* err = nullptr) {
  Result r = {};
  r.kind = Result::OtaProgress;
  strlcpy(r.jobId, j.jobId, sizeof(r.jobId));
  strlcpy(r.status, status, sizeof(r.status));
  r.percent = (int8_t)pct;
  if (err) strlcpy(r.err, err, sizeof(r.err));
  post(r);
}

#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
int httpPostJson(const char* url, const char* body, char* out, size_t cap, int* outLen) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(4000);
  *outLen = 0;
  out[0] = 0;
  if (!http.begin(client, url)) return 0;
  http.addHeader(F("Content-Type"), F("application/json"));
  const int code = http.POST((uint8_t*)body, strlen(body));
  if (code > 0) {
    String payload = http.getString();
    const size_t len = payload.length() < cap ? payload.length() : cap - 1;
    memcpy(out, payload.c_str(), len);
    out[len] = 0;
    *outLen = (int)len;
  }
  http.end();
  return code > 0 ? code : 0;
}
#endif

int postJson(const Job& j, char* out, size_t cap, int* outLen) {
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
  if (!j.tls) return httpPostJson(j.url, j.body, out, cap, outLen);
#endif
  return pixcHttpsPostJson(j.url, j.body, out, cap, outLen, 8000);
}

void doProvision(const Job& j) {
  Result r = {};
  r.kind = Result::ProvisionFailed;
  if (j.tls && ESP.getFreeHeap() < 50000) { strlcpy(r.err, "low memory", sizeof(r.err)); post(r); return; }

  char body[768];
  int len = 0;
  const int status = postJson(j, body, sizeof(body), &len);
  r.httpStatus = (int16_t)status;
  if (status != 200 || len <= 0) {
    snprintf(r.err, sizeof(r.err), status == 404 ? "not registered" : status == 401 ? "device key refused"
             : status == 0 ? "no answer" : "http %d", status);
    post(r);
    return;
  }
  DynamicJsonDocument doc(768);
  if (deserializeJson(doc, body, len)) { strlcpy(r.err, "json", sizeof(r.err)); post(r); return; }
  JsonObject d = doc["data"];
  const char* host = d["mqtt_host"] | "";
  const int port = d["mqtt_port"] | 0;
  const char* user = d["mqtt_username"] | "";
  const char* pass = d["mqtt_password"] | "";
  if (host[0] == 0 || strlen(host) > MQTT_MAX_SERVER_LEN || user[0] == 0 || strlen(user) > 40 ||
      strlen(pass) != 64 || port <= 0 || port > 65535) {
    strlcpy(r.err, "bad reply", sizeof(r.err)); post(r); return;
  }
  r.kind = Result::ProvisionOk;
  strlcpy(r.host, host, sizeof(r.host));
  r.port = (uint16_t)port;
  strlcpy(r.user, user, sizeof(r.user));
  strlcpy(r.pass, pass, sizeof(r.pass));
  post(r);
  memset(body, 0, sizeof(body));
}

void doConfirm(const Job& j) {
  Result r = {};
  r.kind = Result::ConfirmFailed;
  if (j.tls && ESP.getFreeHeap() < 50000) { strlcpy(r.err, "low memory", sizeof(r.err)); post(r); return; }
  char body[256];
  int len = 0;
  const int status = postJson(j, body, sizeof(body), &len);
  r.httpStatus = (int16_t)status;
  if (status == 204 || status == 200) r.kind = Result::ConfirmOk;
  else snprintf(r.err, sizeof(r.err), "confirm http %d", status);
  post(r);
}

void doLanKey(const Job& j) {
  Result r = {};
  r.kind = Result::LanKeyDone;
  if (j.tls && ESP.getFreeHeap() < 50000) { strlcpy(r.err, "low memory", sizeof(r.err)); post(r); return; }
  char body[256];
  int len = 0;
  const int status = postJson(j, body, sizeof(body), &len);
  r.httpStatus = (int16_t)status;
  if (status == 200 && len > 0) {
    DynamicJsonDocument doc(256);
    if (!deserializeJson(doc, body, len)) {
      const char* key = doc["data"]["lan_key"] | "";
      if (pixc::isLanKey(key)) {
        r.kind = Result::LanKeyOffered;
        strlcpy(r.lanKey, key, sizeof(r.lanKey));
      }
    }
  }
  if (r.kind != Result::LanKeyOffered) snprintf(r.err, sizeof(r.err), "lan key http %d", status);
  post(r);
  memset(body, 0, sizeof(body));
}

void doLanKeyConfirm(const Job& j) {
  Result r = {};
  r.kind = Result::LanKeyDone;
  if (j.tls && ESP.getFreeHeap() < 50000) { strlcpy(r.err, "low memory", sizeof(r.err)); post(r); return; }
  char body[128];
  int len = 0;
  const int status = postJson(j, body, sizeof(body), &len);
  r.httpStatus = (int16_t)status;
  if (status != 204 && status != 200) snprintf(r.err, sizeof(r.err), "lan key confirm http %d", status);
  post(r);
}

void hex32(const uint8_t* d, char* out ) {
  static const char* H = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { out[i*2] = H[d[i] >> 4]; out[i*2+1] = H[d[i] & 0xF]; }
  out[64] = 0;
}

const char* verifySignatureBytes(const uint8_t* sig, size_t sigLen, const uint8_t* digest) {
  if (sizeof(PIXC_OTA_PUBKEY_PEM) <= 1) return pixc::ota_fail::kNoSigningKey;
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  int rc = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)PIXC_OTA_PUBKEY_PEM,
                                       sizeof(PIXC_OTA_PUBKEY_PEM));
  if (rc != 0) { mbedtls_pk_free(&pk); return pixc::ota_fail::kBadSigningKey; }

  rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig, sigLen);
  mbedtls_pk_free(&pk);
  return rc == 0 ? nullptr : pixc::ota_fail::kSigMismatch;
}

bool pixcLoginThisBoot = false;

bool otaKeyParses() {
  if (sizeof(PIXC_OTA_PUBKEY_PEM) <= 1) return false;
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  const bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)PIXC_OTA_PUBKEY_PEM,
                                              sizeof(PIXC_OTA_PUBKEY_PEM)) == 0;
  mbedtls_pk_free(&pk);
  return ok;
}

const char* verifySignature(const char* sigUrl, const uint8_t* digest) {
  if (sizeof(PIXC_OTA_PUBKEY_PEM) <= 1) return pixc::ota_fail::kNoSigningKey;
  if (sigUrl == nullptr || sigUrl[0] == 0) return pixc::ota_fail::kNoSigUrl;

  uint8_t sig[80];
  const int got = pixcHttpsGetBinary(sigUrl, sig, sizeof(sig), 10000);
  if (got <= 0) return pixc::ota_fail::kSigDownload;
  return verifySignatureBytes(sig, (size_t)got, digest);
}

void doOta(const Job& j) {
  if (ESP.getFreeHeap() < 50000) { otaProgress(j, "failed", 0, pixc::ota_fail::kLowMemory); return; }
  {
    esp_ota_img_states_t st;
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running != nullptr && esp_ota_get_state_partition(running, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
      otaProgress(j, "failed", 0, pixc::ota_fail::kNotConfirmed);
      return;
    }
  }

  DEBUG_PRINTF("[ePixC] OTA start v%s <- %s\n", j.version, j.url);
  otaProgress(j, "downloading", 0);

  int status = 0;
  int total = -1;
  PixcHttpsStream* stream = pixcHttpsOpen(j.url, &status, &total, 20000);
  if (stream == nullptr) {
    char e[32];
    if (status > 0) snprintf(e, sizeof(e), "http %d", status);
    else            snprintf(e, sizeof(e), "tls/connect");
    otaProgress(j, "failed", 0, e);
    return;
  }

  if (!Update.begin(total > 0 ? (size_t)total : UPDATE_SIZE_UNKNOWN)) {
    otaProgress(j, "failed", 0, pixc::ota_fail::kNoSpace); pixcHttpsClose(stream); return;
  }

  static uint8_t buf[1024];
  size_t written = 0;
  int lastPct = -1;
  bool ok = true;
  const char* failMsg = nullptr;
  pixc::DescScanner desc(pixc_build_desc.magic);

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  if (mbedtls_sha256_starts(&sha, 0) != 0) { ok = false; failMsg = pixc::ota_fail::kDigestFailed; }

  while (ok) {
    const int n = pixcHttpsRead(stream, buf, sizeof(buf));
    if (n < 0) { ok = false; failMsg = pixc::ota_fail::kRead; break; }
    if (n == 0) break;
    if (Update.write(buf, n) != (size_t)n) { ok = false; failMsg = pixc::ota_fail::kFlashWrite; break; }
    if (mbedtls_sha256_update(&sha, buf, n) != 0) { ok = false; failMsg = pixc::ota_fail::kDigestFailed; break; }
    written += n;
    if (!desc.found()) {
      desc.feed(buf, n);
      if (desc.found()) {
        const char* why = pixc::otaRefusal(true, desc.build(), desc.security(), PIXC_FW_BUILD, securityFloor);
        if (why != nullptr) { ok = false; failMsg = why; break; }
      }
    }
    if (total > 0) {
      int pct = (int)((written * 90ULL) / (size_t)total);
      if (pct != lastPct && pct % 10 == 0) { otaProgress(j, "downloading", pct); lastPct = pct; }
      if (written >= (size_t)total) break;
    }
    vTaskDelay(1);
  }

  if (ok && !pixcHttpsComplete(stream)) { ok = false; failMsg = pixc::ota_fail::kStalled; }
  pixcHttpsClose(stream);

  uint8_t digest[32] = {};
  if (mbedtls_sha256_finish(&sha, digest) != 0 && ok) { ok = false; failMsg = pixc::ota_fail::kDigestFailed; }
  mbedtls_sha256_free(&sha);

  if (ok) {
    if (strlen(j.sha256) != 64) {
      ok = false;
      failMsg = pixc::ota_fail::kNoDigest;
    } else {
      char got[65]; hex32(digest, got);
      if (strcasecmp(j.sha256, got) != 0) { ok = false; failMsg = pixc::ota_fail::kShaMismatch; }
    }
  }

  if (ok) {
    const char* why = pixc::otaRefusal(desc.found(), desc.build(), desc.security(), PIXC_FW_BUILD, securityFloor);
    if (why != nullptr) { ok = false; failMsg = why; }
  }

  if (ok) {
    const char* sigFail = verifySignature(j.sigUrl, digest);
    if (sigFail != nullptr) { ok = false; failMsg = sigFail; }
  }

  if (!ok) {
    Update.abort();
    DEBUG_PRINTF("[ePixC] OTA failed: %s\n", failMsg ? failMsg : "?");
    otaProgress(j, "failed", 0, failMsg);
    return;
  }

  otaProgress(j, "installing", 95);
  if (!Update.end(true)) {
    char e[40]; snprintf(e, sizeof(e), "finalize %u", Update.getError());
    otaProgress(j, "failed", 0, e);
    return;
  }
  DEBUG_PRINTLN("[ePixC] OTA done; reboot scheduled");
  otaProgress(j, "done", 100);
}

const char* partitionDigest(const esp_partition_t* part, uint32_t len, uint8_t* digest, uint8_t* buf, size_t bufLen) {
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  const char* why = nullptr;
  if (mbedtls_sha256_starts(&sha, 0) != 0) why = pixc::ota_fail::kDigestFailed;
  for (uint32_t off = 0; why == nullptr && off < len; off += bufLen) {
    const size_t n = std::min(bufLen, (size_t)(len - off));
    if (esp_partition_read(part, off, buf, n) != ESP_OK) why = "flash read";
    else if (mbedtls_sha256_update(&sha, buf, n) != 0) why = pixc::ota_fail::kDigestFailed;
  }
  if (mbedtls_sha256_finish(&sha, digest) != 0 && why == nullptr) why = pixc::ota_fail::kDigestFailed;
  mbedtls_sha256_free(&sha);
  return why;
}

void doOtaCheck(const Job& j) {
  Result r = {};
  r.kind = Result::OtaCheckDone;
  r.signature = r.copy = pixc::OtaStep::NotRun;
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* spare = esp_ota_get_next_update_partition(nullptr);
  esp_image_metadata_t meta = {};
  if (running == nullptr || spare == nullptr || spare == running) { strlcpy(r.err, "no spare OTA slot", sizeof(r.err)); post(r); return; }
  strlcpy(r.orig, running->label, sizeof(r.orig));
  strlcpy(r.spare, spare->label, sizeof(r.spare));
  esp_ota_img_states_t st;
  if (esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
    strlcpy(r.err, "running image not confirmed", sizeof(r.err)); post(r); return;
  }
  const esp_partition_pos_t pos = {running->address, running->size};
  if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK || meta.image_len == 0 ||
      meta.image_len > spare->size) {
    strlcpy(r.err, "running image unreadable", sizeof(r.err)); post(r); return;
  }
  static constexpr size_t kChunk = 4096;
  uint8_t* buf = (uint8_t*)malloc(kChunk);
  if (buf == nullptr) { strlcpy(r.err, pixc::ota_fail::kLowMemory, sizeof(r.err)); post(r); return; }

  uint8_t digest[32] = {};
  unsigned long t0 = millis();
  const char* why = partitionDigest(running, meta.image_len, digest, buf, kChunk);
  if (why == nullptr) why = verifySignatureBytes(j.sig, j.sigLen, digest);
  r.msSignature = millis() - t0;
  r.signature = why ? pixc::OtaStep::Fail : pixc::OtaStep::Ok;

  if (why == nullptr) {
    t0 = millis();
    esp_ota_handle_t h = 0;
    if (esp_ota_begin(spare, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) why = "spare slot: begin";
    for (uint32_t off = 0; why == nullptr && off < meta.image_len; off += kChunk) {
      const size_t n = std::min(kChunk, (size_t)(meta.image_len - off));
      if (esp_partition_read(running, off, buf, n) != ESP_OK) why = "flash read";
      else if (esp_ota_write(h, buf, n) != ESP_OK) why = pixc::ota_fail::kFlashWrite;
      vTaskDelay(1);
    }
    if (why == nullptr) {
      if (esp_ota_end(h) != ESP_OK) why = "spare slot: copy invalid";
    } else if (h != 0) {
      esp_ota_abort(h);
    }
    uint8_t copied[32] = {};
    if (why == nullptr) why = partitionDigest(spare, meta.image_len, copied, buf, kChunk);
    if (why == nullptr && memcmp(copied, digest, sizeof(digest)) != 0) why = pixc::ota_fail::kShaMismatch;
    if (why == nullptr) why = verifySignatureBytes(j.sig, j.sigLen, copied);
    r.msCopy = millis() - t0;
    r.copy = why ? pixc::OtaStep::Fail : pixc::OtaStep::Ok;
  }
  free(buf);
  if (why != nullptr) strlcpy(r.err, why, sizeof(r.err));
  post(r);
}

void task(void*) {
  for (;;) {
    Job* j = nullptr;
    if (xQueueReceive(jobs, &j, portMAX_DELAY) != pdTRUE || j == nullptr) continue;
    busy = true;
    if (j->kind == Job::Provision)          doProvision(*j);
    else if (j->kind == Job::Confirm)       doConfirm(*j);
    else if (j->kind == Job::LanKey)        doLanKey(*j);
    else if (j->kind == Job::LanKeyConfirm) doLanKeyConfirm(*j);
    else if (j->kind == Job::OtaCheck)      doOtaCheck(*j);
    else                                    doOta(*j);
    memset(j->body, 0, sizeof(j->body));
    busy = false;
    free(j);
  }
}

bool start() {
  if (jobs != nullptr) return true;
  jobs = xQueueCreate(2, sizeof(Job*));
  results = xQueueCreate(16, sizeof(Result));
  if (jobs == nullptr || results == nullptr) return false;
  return xTaskCreatePinnedToCore(task, "pixc_net", 16384, nullptr, 1, nullptr, 0) == pdPASS;
}

bool submit(const Job& job) {
  if (jobs == nullptr || busy || uxQueueMessagesWaiting(jobs) > 0) return false;
  Job* j = static_cast<Job*>(malloc(sizeof(Job)));
  if (j == nullptr) return false;
  memcpy(j, &job, sizeof(Job));
  if (xQueueSend(jobs, &j, 0) != pdTRUE) { free(j); return false; }
  return true;
}

}

class PixcConnectBlink : public Usermod {
  private:
    enum class Look : uint8_t { None, Setup, Joined };
    static constexpr unsigned long kJoinedRunMs = 3000;
    Look _look = Look::None;
    bool _painting = false;
    unsigned long _lookAt = 0;
    uint32_t _keptCol[3] = {0, 0, 0};
    bool _announced = false;
    unsigned long _lastState = 0;
    unsigned long _lastHealth = 0;
    unsigned long _lastPower = 0;
    pixc::EnergyLog _energy;
    unsigned long _lastEnergySample = 0;
    unsigned long _lastEnergySave = 0;
    unsigned long _energyDueAt = 0;
    bool _energyDue = false;
    bool _clockStarted = false;
    unsigned long _liveUntil = 0;
    bool _statePending = false;
    uint8_t _lastRealtime = 0;
    uint8_t _lastOverride = 0;
    bool _bootReported = false;
    pixc::PanicSummary _panic = {};
    bool _panicRead = false;
    bool _dumpFound = false;

    bool _reannouncePending = false;

    bool _awaitingConfirm = false;
    bool _confirmed = false;
    bool _gotCredentialsThisBoot = false;
    bool _wasOnline = false;
    bool _brokerReached = false;

    #ifdef CONFIG_APP_ROLLBACK_ENABLE
    static constexpr bool kRollbackSupported = true;
    #else
    static constexpr bool kRollbackSupported = false;
    #endif
    String _apiHost = PIXC_API_HOST;
    uint16_t _apiPort = PIXC_API_PORT;
    enum class Prov : uint8_t { Idle, Pull, Confirm };
    Prov _prov = Prov::Idle;
    bool _provWanted = false;
    bool _provisionInFlight = false;
    char _pendingPass[65] = "";
    char _pendingHost[MQTT_MAX_SERVER_LEN + 1] = "";
    char _pendingUser[41] = "";
    uint16_t _pendingPort = 0;
    unsigned long _healthAt = 0;
    uint8_t _provisionAttempt = 0;
    unsigned long _nextProvisionAt = 0;
    pixc::LanKeyStep _handover = pixc::LanKeyStep::None;
    char _handoverKey[33] = "";

    bool _otaRunning = false;
    char _otaJobId[48] = "";
    unsigned long _rebootAt = 0;

    static constexpr bool kOtaDisabled = (sizeof(PIXC_OTA_PUBKEY_PEM) <= 1);

    static const char* fwVersion() {
#ifdef EPIXC_CI_TEST_ONLY_OTA_KEY
      static char ci[WLED_VERSION_MAX_LEN + 16];
      if (ci[0] == '\0') snprintf(ci, sizeof(ci), "%s-CI-TEST-KEY", versionString);
      return ci;
#endif
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
      if (!kOtaDisabled) {
        static char dev[WLED_VERSION_MAX_LEN + 16];
        if (dev[0] == '\0') snprintf(dev, sizeof(dev), "%s-DEV", versionString);
        return dev;
      }
#endif
      if (!kOtaDisabled) return versionString;
      static char v[WLED_VERSION_MAX_LEN + 16];
      if (v[0] == '\0') snprintf(v, sizeof(v), "%s-UNSIGNED-DEV", versionString);
      return v;
    }

    static constexpr unsigned long kHealthIntervalMs = 10UL * 60 * 1000;
    static constexpr unsigned long kLivePowerIntervalMs = 2000;
    static constexpr unsigned long kEnergySampleMs = 1000;
    static constexpr unsigned long kEnergySaveMs = 15UL * 60 * 1000;
    static constexpr unsigned long kEnergySpreadMs = 10UL * 60 * 1000;
    static constexpr unsigned long kEnergyConnectSpreadMs = 60UL * 1000;
    static constexpr unsigned long kEnergyRetryMs = 60UL * 60 * 1000;
    static constexpr unsigned long kEnergyNextChunkMs = 2000;
    static constexpr uint8_t kEnergyStoreVersion = 1;
    static constexpr uint32_t kProvisionBaseMs = 5000;
    static constexpr uint32_t kProvisionMaxMs = 300000;
    static constexpr unsigned long kStateChangeMinMs = 250;

    bool publishKind(const char* kind, const char* payload, int qos = 0) {
      if (!WLED_MQTT_CONNECTED) return false;
      char topic[MQTT_MAX_TOPIC_LEN + 16];
      snprintf(topic, sizeof(topic), "%s/%s", mqttDeviceTopic, kind);
      return mqtt->publish(topic, qos, false, payload) != 0;
    }

    void publishAnnounce() {
      char buf[320];
      const char* ledChannels = strip.hasWhiteChannel() ? "RGBW" : "RGB";
      char huid[pixc::kHuidLen + 3], hwRev[pixc::kHwRevLen + 3];
      identityJson(huid, sizeof(huid), hwRev, sizeof(hwRev));
      snprintf(buf, sizeof(buf),
        "{\"fw_version\":\"%s\",\"fw_build\":%u,\"fw_git\":\"%s\",\"led_channels\":\"%s\",\"led_count\":%u,"
        "\"huid\":%s,\"hw_rev\":%s}",
        fwVersion(), (unsigned)PIXC_FW_BUILD, PIXC_FW_GIT, ledChannels, strip.getLengthTotal(), huid, hwRev);
      publishKind("announce", buf);
    }

    static void identityJson(char* huid, size_t huidCap, char* hwRev, size_t hwRevCap) {
      const char* h = pixcFactoryHuid();
      const char* r = pixcFactoryHwRev();
      if (pixc::validHuid(h)) snprintf(huid, huidCap, "\"%s\"", h);
      else strlcpy(huid, "null", huidCap);
      if (pixc::validHwRev(r)) snprintf(hwRev, hwRevCap, "\"%s\"", r);
      else strlcpy(hwRev, "null", hwRevCap);
    }

    static float currentAmps() { return BusManager::currentMilliamps() / 1000.0f; }

    void publishPower() {
      char buf[96];
      snprintf(buf, sizeof(buf), "{\"amps\":%.3f,\"estimated\":true,\"live\":true}", currentAmps());
      publishKind("power", buf);
    }

    void startLive(const char* payload) {
      uint32_t secs = 120;
      pixc::jsonUint(payload, "power_s", &secs);
      const unsigned long now = millis();
      _liveUntil = now + pixc::clampLiveSeconds(secs) * 1000UL;
      if (_liveUntil == 0) _liveUntil = 1;
      _lastPower = now - kLivePowerIntervalMs;
    }

    void startClock() {
      if (_clockStarted || WiFi.status() != WL_CONNECTED) return;
      _clockStarted = true;
      configTime(0, 0, "pool.ntp.org", "time.cloudflare.com", "time.google.com");
    }

    void loadEnergy() {
      Preferences p;
      if (!p.begin("pixc_e", true)) return;
      if (p.getUChar("v", 0) == kEnergyStoreVersion && p.getBytesLength("log") == sizeof(_energy)) {
        p.getBytes("log", &_energy, sizeof(_energy));
        if (_energy.count > pixc::kEnergyHours) _energy = pixc::EnergyLog();
      }
      p.end();
    }

    void saveEnergy(unsigned long now) {
      _lastEnergySave = now;
      Preferences p;
      if (!p.begin("pixc_e", false)) return;
      p.putUChar("v", kEnergyStoreVersion);
      p.putBytes("log", &_energy, sizeof(_energy));
      p.end();
    }

    void energyDueWithin(unsigned long now, unsigned long spreadMs) {
      if (_energy.count == 0) return;
      const unsigned long at = now + (spreadMs ? esp_random() % spreadMs : 0);
      if (!_energyDue || (long)(at - _energyDueAt) < 0) {
        _energyDue = true;
        _energyDueAt = at;
      }
    }

    void measureEnergy(unsigned long now) {
      if (_lastEnergySample == 0) { _lastEnergySample = now ? now : 1; return; }
      if (now - _lastEnergySample < kEnergySampleMs) return;
      float dt = (now - _lastEnergySample) / 1000.0f;
      _lastEnergySample = now;
      if (dt > 10.0f) dt = 10.0f;
      const time_t utc = time(nullptr);
      if (utc < (time_t)pixc::kClockValidAfter) return;
      if (_energy.add((uint32_t)utc, currentAmps(), dt)) {
        saveEnergy(now);
        energyDueWithin(now, kEnergySpreadMs);
      } else if (now - _lastEnergySave >= kEnergySaveMs) {
        saveEnergy(now);
      }
    }

    void sendEnergy(unsigned long now) {
      if (!_energyDue || (long)(now - _energyDueAt) < 0) return;
      static char buf[pixc::kEnergyPayloadMax];
      uint32_t newest = 0;
      if (_energy.format(buf, sizeof(buf), &newest) == 0) { _energyDue = false; return; }
      char topic[MQTT_MAX_TOPIC_LEN + 16];
      snprintf(topic, sizeof(topic), "%s/energy", mqttDeviceTopic);
      mqtt->publish(topic, 1, false, buf);
      _energyDueAt = now + kEnergyRetryMs;
    }

    void energyAcked(const char* payload) {
      uint32_t through = 0;
      if (!pixc::jsonUint(payload, "through", &through)) return;
      const unsigned long now = millis();
      if (_energy.ack(through)) saveEnergy(now);
      if (_energy.count > 0) {
        _energyDue = true;
        _energyDueAt = now + kEnergyNextChunkMs;
      } else {
        _energyDue = false;
      }
    }

    static const char* realtimeSourceName(uint8_t mode) {
      switch (mode) {
        case REALTIME_MODE_UDP:      return "UDP";
        case REALTIME_MODE_HYPERION: return "Hyperion";
        case REALTIME_MODE_E131:     return "E1.31";
        case REALTIME_MODE_ADALIGHT: return "USB Adalight/TPM2";
        case REALTIME_MODE_ARTNET:   return "Art-Net";
        case REALTIME_MODE_TPM2NET:  return "tpm2.net";
        case REALTIME_MODE_DDP:      return "DDP";
        case REALTIME_MODE_DMX:      return "DMX";
        default:                     return "";
      }
    }

    void publishState() {
      char buf[pixc::kStateJsonMax];
      Segment& seg = strip.getSegment(strip.getMainSegmentId());
      const pixc::StateFrame f{bri > 0, bri, {colPri[0], colPri[1], colPri[2], colPri[3]}, effectCurrent,
        seg.palette, seg.speed, seg.intensity, realtimeMode != 0, realtimeSourceName(realtimeMode),
        realtimeOverride, pendingCid};
      pixc::formatStateJson(buf, sizeof(buf), f);
      if (publishKind("state", buf, pendingCid[0] ? 1 : 0)) pendingCid[0] = 0;
    }

    static constexpr size_t kEventExtraMax = 192 + pixc::kPanicJsonMax;
    static_assert(kEventExtraMax <= 512, "the boot event is built twice on the LED loop's stack (onMqttConnect, publishEvent)");
    bool publishEvent(const char* type, const char* extraJson = nullptr) {
      char buf[kEventExtraMax + 32];
      if (extraJson != nullptr) {
        snprintf(buf, sizeof(buf), "{\"type\":\"%s\",%s}", type, extraJson);
      } else {
        snprintf(buf, sizeof(buf), "{\"type\":\"%s\"}", type);
      }
      return publishKind("event", buf);
    }

    static const char* resetReasonName() {
      switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  return "power_on";
        case ESP_RST_SW:       return "software";
        case ESP_RST_PANIC:    return "panic";
        case ESP_RST_INT_WDT:  return "int_watchdog";
        case ESP_RST_TASK_WDT: return "task_watchdog";
        case ESP_RST_WDT:      return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_DEEPSLEEP:return "deep_sleep";
        case ESP_RST_EXT:      return "external";
        default:               return "unknown";
      }
    }

    void readCrashDump() {
      const esp_err_t check = esp_core_dump_image_check();
      _dumpFound = (check == ESP_OK || check == ESP_ERR_INVALID_CRC);
      if (check != ESP_OK) return;
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
      esp_core_dump_summary_t* s = (esp_core_dump_summary_t*)malloc(sizeof(esp_core_dump_summary_t));
      if (s == nullptr) return;
      if (esp_core_dump_get_summary(s) == ESP_OK) {
        pixc::panicFrom(_panic, s->exc_task, sizeof(s->exc_task), s->exc_pc, s->exc_bt_info.bt,
                        s->exc_bt_info.depth, (const char*)s->app_elf_sha256, sizeof(s->app_elf_sha256));
        _panicRead = true;
      }
      free(s);
      if (_panicRead) {
        const unsigned long at = millis();
        findCrashedImage();
        DEBUG_PRINTF("[ePixC] crash dump: task %s, pc 0x%08lx, elf %s, image %u (found in %lu ms)\n", _panic.task,
                     (unsigned long)_panic.pc, _panic.elf, (unsigned)_panic.image, millis() - at);
        (void)at;
      }
#endif
    }

    static_assert(sizeof(wled_metadata_t::wled_version) == pixc::kPanicVersionMax,
                  "the crash report sends another image's whole WLED version");
    void findCrashedImage() {
      esp_app_desc_t* d = (esp_app_desc_t*)malloc(sizeof(esp_app_desc_t));
      if (d == nullptr) return;
      char hex[65];
      const esp_partition_t* running = esp_ota_get_running_partition();
      if (running == nullptr || esp_ota_get_partition_description(running, d) != ESP_OK) { free(d); return; }
      pixc_net::hex32(d->app_elf_sha256, hex);
      const pixc::PanicImage image = pixc::crashedImage(_panic.elf, hex);
      if (image == pixc::PanicImage::Running) pixc::panicImage(_panic, image, hex, nullptr, 0, 0);
      if (image != pixc::PanicImage::Other) { free(d); return; }

      const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
      bool inOther = other != nullptr && esp_ota_get_partition_description(other, d) == ESP_OK;
      if (inOther) { pixc_net::hex32(d->app_elf_sha256, hex); inOther = pixc::elfMatches(_panic.elf, hex); }
      free(d);
      if (!inOther) { pixc::panicImage(_panic, image, nullptr, nullptr, 0, 0); return; }
      static constexpr size_t kChunk = 4096;
      uint8_t* buf = (uint8_t*)malloc(kChunk);
      wled_metadata_t meta;
      bool haveMeta = false;
      pixc::DescScanner desc(pixc_build_desc.magic);
      for (size_t off = 0; buf != nullptr && off < other->size && !desc.found(); off += kChunk) {
        const size_t n = std::min(kChunk, (size_t)(other->size - off));
        if (esp_partition_read(other, off, buf, n) != ESP_OK) break;
        if (off == 0) haveMeta = findWledMetadata(buf, n, &meta);
        desc.feed(buf, n);
      }
      free(buf);
      pixc::panicImage(_panic, image, hex, haveMeta ? meta.wled_version : nullptr, sizeof(meta.wled_version),
                       desc.found() ? desc.build() : 0);
    }

    void eraseCrashDump() {
      if (!_dumpFound) return;
      _dumpFound = false;
      _panicRead = false;
      if (esp_core_dump_image_erase() != ESP_OK) DEBUG_PRINTLN(F("[ePixC] crash dump: erase failed"));
    }

    void publishHealth() {
      char buf[pixc::kHealthPayloadMax];
      const String ssid = WiFi.SSID();
      const String ip = WiFi.localIP().toString();
      const int rssi = WiFi.RSSI();
      pixc::Health h;
      h.rssi = rssi;
      h.signal = constrain(2 * (rssi + 100), 0, 100);
      h.ssid = ssid.c_str();
      h.ip = ip.c_str();
      h.freeHeap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
      h.largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
      h.minFreeHeap = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
      h.uptimeS = millis() / 1000;
      h.fwVersion = fwVersion();
#ifdef PIXC_MQTT_ESP_IDF
      h.mqttDropped = mqtt ? mqtt->dropped() : 0;
#else
      h.mqttDropped = 0;
#endif
      pixc::formatHealthPayload(buf, sizeof(buf), h);
      publishKind("health", buf);
    }

    bool applyLedWidth(const char* channels) {
      const pixc_led_bus::Width* want = pixc_led_bus::find(channels);
      if (want == nullptr) return false;

      size_t busCount = BusManager::getNumBusses();
      if (busCount == 0) return false;

      bool changed = false;
      for (size_t i = 0; i < busCount; i++) {
        const Bus* bus = BusManager::getBus(i);
        if (bus == nullptr) continue;
        if ((bus->getType() & 0x7F) != want->type ||
            bus->getAutoWhiteMode() != want->autoWhite) { changed = true; break; }
      }
      if (!changed) return false;

      busConfigs.clear();
      for (size_t i = 0; i < busCount; i++) {
        const Bus* bus = BusManager::getBus(i);
        if (bus == nullptr) break;
        uint8_t pins[OUTPUT_MAX_PINS] = {255, 255, 255, 255, 255};
        bus->getPins(pins);
        BusConfig bc(want->type, pins, bus->getStart(), bus->getLength());
        bc.colorOrder = bus->getColorOrder();
        bc.reversed = bus->isReversed();
        bc.skipAmount = bus->skippedLeds();
        bc.autoWhite = want->autoWhite;
        bc.frequency = bus->getFrequency();
        bc.milliAmpsPerLed = bus->getLEDCurrent();
        bc.milliAmpsMax = bus->getMaxCurrent();
        bc.driverType = bus->getDriverType();
        bc.refreshReq = bus->isOffRefreshRequired();
        busConfigs.push_back(bc);
      }
      doInitBusses = true;
      _reannouncePending = true;
      DEBUG_PRINTF("[ePixC] LED bus -> %s (type %u, aw %u)\n",
                   want->channels, (unsigned)want->type, (unsigned)want->autoWhite);
      return true;
    }

    void applyCfg(const char* payload) {
      DynamicJsonDocument doc(2048);
      if (deserializeJson(doc, payload)) return;
      JsonObject root = doc.as<JsonObject>();
      if (root.isNull()) return;
      bool changed = false;

      JsonObject def = root["def"];
      if (!def.isNull()) {
        if (def["bri"].is<int>()) {
          const int b = def["bri"];
          if (b >= 1 && b <= 255 && briS != b) { briS = (byte)b; changed = true; }
        }
        if (def["on"].is<bool>() && turnOnAtBoot != def["on"].as<bool>()) {
          turnOnAtBoot = def["on"]; changed = true;
        }
      }
      JsonVariant dur = root["light"]["tr"]["dur"];
      if (dur.is<int>()) {
        const int d = dur;
        if (d >= 0 && d <= 655 && transitionDelayDefault != (uint16_t)(d * 100)) {
          transitionDelay = transitionDelayDefault = (uint16_t)(d * 100);
          strip.setTransition(transitionDelayDefault);
          changed = true;
        }
      }
      if (pixcSetRestoreMode(root["pixc"]["restore"] | (const char*)nullptr)) changed = true;
      JsonVariant briMax = root["pixc"]["bri_max"];
      if (briMax.is<int>()) {
        _painting = (_look != Look::None);
        if (pixcSetBriMax(briMax.as<int>())) changed = true;
        _painting = false;
      }
      if (applyLanKey(root["um"]["PixcConnect"]["settingsPin"] | (const char*)nullptr)) changed = true;
      if (root["pixc"]["reprovision"].is<bool>() && root["pixc"]["reprovision"].as<bool>() && _prov == Prov::Idle) {
        _provWanted = true;
        _provisionAttempt = 0;
        _nextProvisionAt = 0;
      }

      bool busChange = applyLedWidth(root["pixc"]["led_channels"] | (const char*)nullptr);

      if (busChange) return;
      if (changed) serializeConfigToFS();
    }

    void factoryReset(const char* payload) {
      StaticJsonDocument<64> doc;
      if (deserializeJson(doc, payload)) return;
      JsonVariant v = doc["reset"];
      if (!doc.is<JsonObject>() || !v.is<bool>() || !v.as<bool>()) {
        DEBUG_PRINTLN(F("[ePixC] /reset ignored: payload is not {\"reset\":true}"));
        return;
      }
      pixcRequestFactoryReset("cloud");
    }

    void publishOtaProgress(const char* jobId, const char* status, int percent, const char* err = nullptr) {
      if (!WLED_MQTT_CONNECTED) return;
      char buf[224];
      if (err && err[0]) {
        char e[64];
        pixc::jsonEscape(err, e, sizeof(e));
        snprintf(buf, sizeof(buf), "{\"job_id\":\"%s\",\"status\":\"%s\",\"percent\":%d,\"error\":\"%s\"}",
                 jobId, status, percent, e);
      } else {
        snprintf(buf, sizeof(buf), "{\"job_id\":\"%s\",\"status\":\"%s\",\"percent\":%d}",
                 jobId, status, percent);
      }
      publishKind("ota/progress", buf);
    }

    bool buildProvisionJob(pixc_net::Job& job, pixc_net::Job::Kind kind) {
      if (_apiHost.length() == 0 || !validDeviceKey()) return false;
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
      const bool useTls = (_apiPort == 443);
#else
      const bool useTls = true;
#endif
      job = {};
      job.kind = kind;
      job.tls = useTls;
      const char* path = kind == pixc_net::Job::Confirm ? "/confirm"
                         : kind == pixc_net::Job::LanKey ? "/lan-key"
                         : kind == pixc_net::Job::LanKeyConfirm ? "/lan-key/confirm" : "";
      snprintf(job.url, sizeof(job.url), "%s://%s:%u/api/v1/provision%s",
               useTls ? "https" : "http", _apiHost.c_str(), _apiPort, path);
      if (kind == pixc_net::Job::Confirm) {
        snprintf(job.body, sizeof(job.body), "{\"mac\":\"%s\",\"device_key\":\"%s\",\"mqtt_password\":\"%s\"}",
                 escapedMac.c_str(), pixcDeviceKey, _pendingPass);
      } else if (kind == pixc_net::Job::LanKeyConfirm) {
        snprintf(job.body, sizeof(job.body), "{\"mac\":\"%s\",\"device_key\":\"%s\",\"lan_key\":\"%s\"}",
                 escapedMac.c_str(), pixcDeviceKey, _handoverKey);
      } else {
        snprintf(job.body, sizeof(job.body), "{\"mac\":\"%s\",\"device_key\":\"%s\"}",
                 escapedMac.c_str(), pixcDeviceKey);
      }
      return true;
    }

    static bool validDeviceKey() {
#ifdef PIXC_LAN_AUTH
      return pixc::lan::isLowerHex(pixcDeviceKey, 64);
#else
      return false;
#endif
    }

    bool haveBrokerLogin() const { return mqttServer[0] && mqttUser[0] && strlen(mqttPass) == 64; }

    void paintRun(uint32_t col) {
      Segment& seg = strip.getMainSegment();
      _painting = true;
      seg.setMode(FX_MODE_RUNNING_LIGHTS);
      seg.setPalette(0);
      seg.setColor(0, col);
      seg.setColor(1, BLACK);
      seg.speed = 128;
      seg.intensity = 32;
      if (bri == 0) bri = briS ? briS : 128;
      stateChanged = true;
      stateUpdated(CALL_MODE_NO_NOTIFY);
      _painting = false;
    }

    void endSetupLook() {
      _look = Look::None;
      Segment& seg = strip.getMainSegment();
      for (uint8_t i = 0; i < 3; i++) seg.setColor(i, _keptCol[i]);
      pixcFirstLook();
      stateChanged = true;
      stateUpdated(CALL_MODE_DIRECT_CHANGE);
    }

    void stepProvisioning(unsigned long now) {
      if (_provisionInFlight || WiFi.status() != WL_CONNECTED || (long)(now - _nextProvisionAt) < 0) return;
      if (stepHandover(now)) return;
      if (_prov == Prov::Idle && !_provWanted) return;
      pixc_net::Job job;
      const bool confirm = (_prov == Prov::Confirm);
      if (!buildProvisionJob(job, confirm ? pixc_net::Job::Confirm : pixc_net::Job::Provision)) return;
      if (pixc_net::submit(job)) {
        _provisionInFlight = true;
        if (!confirm) _prov = Prov::Pull;
      } else {
        _nextProvisionAt = now + 1000;
      }
      memset(job.body, 0, sizeof(job.body));
    }

    bool stepHandover(unsigned long now) {
      if (_handover != pixc::LanKeyStep::Ask && _handover != pixc::LanKeyStep::Confirm) return false;
      pixc_net::Job job;
      const bool confirm = (_handover == pixc::LanKeyStep::Confirm);
      if (!buildProvisionJob(job, confirm ? pixc_net::Job::LanKeyConfirm : pixc_net::Job::LanKey)) {
        _handover = pixc::LanKeyStep::None;
        return false;
      }
      if (pixc_net::submit(job)) _provisionInFlight = true;
      else _nextProvisionAt = now + 1000;
      memset(job.body, 0, sizeof(job.body));
      return true;
    }

    void takeHandedOverKey(const pixc_net::Result& r) {
      _provisionInFlight = false;
      _handover = pixc::LanKeyStep::None;
#ifdef PIXC_LAN_AUTH
      applyLanKey(r.lanKey);
      if (pixcLanKeyIs(r.lanKey)) {
        strlcpy(_handoverKey, r.lanKey, sizeof(_handoverKey));
        _handover = pixc::LanKeyStep::Confirm;
        DEBUG_PRINTLN(F("[ePixC] removed from its home: took the new LAN key"));
      }
#else
      (void)r;
#endif
    }

    void lanKeyDone(const pixc_net::Result& r) {
      _provisionInFlight = false;
      _handover = pixc::lanKeyStepAfter(_handover, r.httpStatus);
      memset(_handoverKey, 0, sizeof(_handoverKey));
      DEBUG_PRINTF("[ePixC] LAN key handover: http %d\n", (int)r.httpStatus);
    }

    void provisionFailed(unsigned long now, const char* why) {
      _provisionInFlight = false;
      const uint32_t wait = pixc::backoffPlusMinus20(_provisionAttempt, kProvisionBaseMs, kProvisionMaxMs, esp_random());
      if (_provisionAttempt < 16) _provisionAttempt++;
      _nextProvisionAt = now + wait;
      DEBUG_PRINTF("[ePixC] provisioning: %s; retry in %u ms\n", why, (unsigned)wait);
    }

    void applyProvision(const pixc_net::Result& r) {
      _provisionInFlight = false;
      _gotCredentialsThisBoot = true;
      pixc_net::pixcLoginThisBoot = true;
      uint16_t port = r.port;
#ifdef PIXC_DEV_FORCE_MQTT_PORT
      port = PIXC_DEV_FORCE_MQTT_PORT;
#endif
#ifndef EPIXC_ALLOW_PLAINTEXT_MQTT
      if (port != 443 && port != 8883) {
        _prov = Prov::Idle;
        provisionFailed(millis(), "mqtt_port is not 443 or 8883");
        return;
      }
#endif
      strlcpy(_pendingHost, r.host, sizeof(_pendingHost));
      strlcpy(_pendingUser, r.user, sizeof(_pendingUser));
      strlcpy(_pendingPass, r.pass, sizeof(_pendingPass));
      _pendingPort = port;
      savePending();
      _prov = Prov::Confirm;
      _provisionAttempt = 0;
      _nextProvisionAt = 0;
      DEBUG_PRINTF("[ePixC] broker login from API: %s:%u, confirming\n", _pendingHost, _pendingPort);
    }

    void savePending() {
      Preferences p;
      if (!p.begin("pixc_prov", false)) return;
      if (_pendingPass[0]) {
        p.putString("h", _pendingHost);
        p.putString("u", _pendingUser);
        p.putString("pw", _pendingPass);
        p.putUShort("p", _pendingPort);
      } else {
        p.clear();
      }
      p.end();
    }

    void loadPending() {
      Preferences p;
      if (!p.begin("pixc_prov", true)) return;
      p.getString("h", _pendingHost, sizeof(_pendingHost));
      p.getString("u", _pendingUser, sizeof(_pendingUser));
      p.getString("pw", _pendingPass, sizeof(_pendingPass));
      _pendingPort = p.getUShort("p", 0);
      p.end();
      if (strlen(_pendingPass) == 64 && _pendingHost[0] && _pendingUser[0] && _pendingPort) {
        _prov = Prov::Confirm;
        DEBUG_PRINTLN(F("[ePixC] resuming an unconfirmed broker login"));
      } else {
        _pendingPass[0] = 0;
      }
    }

    void applyConfirm() {
      _provisionInFlight = false;
      _prov = Prov::Idle;
      _provWanted = false;
      _provisionAttempt = 0;
      _gotCredentialsThisBoot = true;
      pixc_net::pixcLoginThisBoot = true;
      strlcpy(mqttServer, _pendingHost, MQTT_MAX_SERVER_LEN + 1);
      mqttPort = _pendingPort;
      strlcpy(mqttUser, _pendingUser, sizeof(mqttUser));
      strlcpy(mqttPass, _pendingPass, sizeof(mqttPass));
      mqttEnabled = true;
      serializeConfigToFS();
      memset(_pendingPass, 0, sizeof(_pendingPass));
      savePending();
      _brokerDownSince = 0;
      DEBUG_PRINTLN(F("[ePixC] broker login confirmed; connecting"));
      if (mqtt != nullptr) mqtt->disconnect();
      initMqtt();
    }

    void confirmFailed(unsigned long now, const pixc_net::Result& r) {
      if (r.httpStatus == 409) {
        _prov = Prov::Idle;
        _provWanted = true;
        memset(_pendingPass, 0, sizeof(_pendingPass));
        savePending();
      }
      provisionFailed(now, r.err);
    }

    static constexpr unsigned long kBrokerStaleMs = 10UL * 60 * 1000;
    static constexpr unsigned long kBrokerStaleMaxMs = 160UL * 60 * 1000;
    unsigned long _brokerDownSince = 0;
    uint8_t _stalePulls = 0;
    uint32_t _staleRnd = 0;
#ifdef PIXC_MQTT_ESP_IDF
    static constexpr unsigned long kRefusalPullBaseMs = 60UL * 1000;
    static constexpr unsigned long kRefusalPullMaxMs = 30UL * 60 * 1000;
    unsigned long _refusalPullAfter = 0;
    unsigned long _refusalPullWait = kRefusalPullBaseMs;
#endif
    void watchBroker(unsigned long now) {
#ifdef PIXC_MQTT_ESP_IDF
      if (WLED_MQTT_CONNECTED) _refusalPullWait = kRefusalPullBaseMs;
      if (mqtt != nullptr && !WLED_MQTT_CONNECTED && WiFi.status() == WL_CONNECTED &&
          _prov == Prov::Idle && !_provWanted && mqtt->loginRefusals() >= pixc::kLoginRefusalsBeforePull &&
          (_refusalPullAfter == 0 || (long)(now - _refusalPullAfter) >= 0)) {
        DEBUG_PRINTLN(F("[ePixC] broker refused the stored login: pulling a new one"));
        _provWanted = true;
        _provisionAttempt = 0;
        _nextProvisionAt = 0;
        _brokerDownSince = 0;
        _refusalPullAfter = (now + _refusalPullWait) ? now + _refusalPullWait : 1;
        _refusalPullWait = _refusalPullWait >= kRefusalPullMaxMs / 2 ? kRefusalPullMaxMs : _refusalPullWait * 2;
        return;
      }
#endif
      if (WLED_MQTT_CONNECTED) _stalePulls = 0;
      if (WiFi.status() != WL_CONNECTED || WLED_MQTT_CONNECTED || _prov != Prov::Idle || _provWanted) {
        _brokerDownSince = 0;
        return;
      }
      if (_brokerDownSince == 0) { _brokerDownSince = now ? now : 1; _staleRnd = esp_random(); return; }
      if (now - _brokerDownSince > pixc::backoffPlusMinus20(_stalePulls, kBrokerStaleMs, kBrokerStaleMaxMs, _staleRnd)) {
        DEBUG_PRINTLN(F("[ePixC] broker unreachable with the stored login: pulling a new one"));
        _provWanted = true;
        _brokerDownSince = 0;
        if (_stalePulls < 8) _stalePulls++;
      }
    }

    void drainNetResults(unsigned long now) {
      if (pixc_net::results == nullptr) return;
      pixc_net::Result r;
      for (uint8_t n = 0; n < 4 && xQueueReceive(pixc_net::results, &r, 0) == pdTRUE; n++, memset(&r, 0, sizeof(r))) {
        switch (r.kind) {
          case pixc_net::Result::ProvisionOk:     _handover = pixc::LanKeyStep::None; applyProvision(r); break;
          case pixc_net::Result::ProvisionFailed:
            _prov = Prov::Idle;
            _provWanted = true;
            provisionFailed(now, r.err);
            if (pixc::asksForLanKey(r.httpStatus, haveBrokerLogin(), _handover)) _handover = pixc::LanKeyStep::Ask;
            break;
          case pixc_net::Result::ConfirmOk:       applyConfirm(); break;
          case pixc_net::Result::ConfirmFailed:   confirmFailed(now, r); break;
          case pixc_net::Result::LanKeyOffered:   takeHandedOverKey(r); break;
          case pixc_net::Result::LanKeyDone:      lanKeyDone(r); break;
          case pixc_net::Result::OtaCheckDone:    applyOtaCheck(r); break;
          case pixc_net::Result::OtaProgress:
            publishOtaProgress(r.jobId, r.status, r.percent, r.err);
            if (strcmp(r.status, "done") == 0) {
              bootloopCheckOTA();
              _rebootAt = now + 1500;
            } else if (strcmp(r.status, "failed") == 0) {
              if (_otaRunning) UsermodManager::onUpdateBegin(false);
              _otaRunning = false;
            }
            break;
        }
      }
    }

    enum class Runcheck : uint8_t { Idle, Wifi, Led };
    Runcheck _runcheck = Runcheck::Idle;
    unsigned long _rcStepAt = 0;
    unsigned long _rcScanAt = 0;
    uint8_t _rcScans = 0;
    bool _rcOk = true;
    char _rcFailed[40] = "";
    bool _otaCheckRunning = false;
    pixc::OtaCheckState _otaCheck;
    bool _firstPass = true;
    static constexpr unsigned long kScanNotBeforeMs = 4000;
    static constexpr unsigned long kScanRetryMs = 1000;
    static constexpr unsigned long kScanTimeoutMs = 20000;
    static constexpr uint8_t kScanTries = 3;

    static void answer(const char* json) {
      if (serialCanTX) Serial.printf("pixc %s\r\n", json);
    }

    static constexpr size_t kIdJson = pixc::kHuidLen + 3;
    static void jsonStringOrNull(const char* v, char* out, size_t cap) {
      if (cap < 5) { if (cap) out[0] = 0; return; }
      if (v == nullptr || v[0] == 0) { strlcpy(out, "null", cap); return; }
      out[0] = '"';
      const size_t n = pixc::jsonEscape(v, out + 1, cap - 2);
      out[1 + n] = '"';
      out[2 + n] = 0;
    }

    static const char* runningSlot() {
      const esp_partition_t* p = esp_ota_get_running_partition();
      return p != nullptr ? p->label : "";
    }

    static uint32_t uptimeMs() {
      const uint64_t ms = (uint64_t)esp_timer_get_time() / 1000;
      return ms > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ms;
    }

    void banner() {
      char huid[kIdJson], buf[320];
      jsonStringOrNull(pixcFactoryHuid(), huid, sizeof(huid));
      snprintf(buf, sizeof(buf), "{\"ready\":true,\"fw_version\":\"%s\",\"huid\":%s,\"ota_slot\":\"%s\",\"reset_reason\":\"%s\"}",
               fwVersion(), huid, runningSlot(), resetReasonName());
      answer(buf);
    }

    void serialInfo() {
      char huid[kIdJson], hwRev[kIdJson], mac[13], btn[64], buf[768];
      jsonStringOrNull(pixcFactoryHuid(), huid, sizeof(huid));
      jsonStringOrNull(pixcFactoryHwRev(), hwRev, sizeof(hwRev));
      pixcBootButtonJson(btn, sizeof(btn));
      pixc::macHex(pixcBaseMac(), mac, sizeof(mac));
      esp_chip_info_t chip;
      esp_chip_info(&chip);
      uint32_t flash = 0;
      if (esp_flash_get_physical_size(esp_flash_default_chip, &flash) != ESP_OK) flash = 0;
      const size_t psram = esp_psram_is_initialized() ? esp_psram_get_size() : 0;
      snprintf(buf, sizeof(buf),
               "{\"huid\":%s,\"hw_rev\":%s,\"mac\":\"%s\",\"fw_version\":\"%s\",\"fw_build\":%u,\"chip_rev\":\"v%u.%u\","
               "\"flash_mb\":%u,\"psram_mb\":%u,\"ota_slot\":\"%s\",\"reset_reason\":\"%s\","
               "\"led_driver\":\"%s\",\"boot_btn\":%s}",
               huid, hwRev, mac, fwVersion(), (unsigned)PIXC_FW_BUILD, (unsigned)(chip.revision / 100),
               (unsigned)(chip.revision % 100), (unsigned)(flash >> 20), (unsigned)(psram >> 20), runningSlot(),
               resetReasonName(), pixcLiveLedDriver(), btn);
      answer(buf);
    }

    void checkDone(const char* name, bool ok) {
      if (ok) return;
      _rcOk = false;
      const size_t n = strlen(_rcFailed);
      snprintf(_rcFailed + n, sizeof(_rcFailed) - n, "%s\"%s\"", n ? "," : "", name);
    }

    void runcheckStart() {
      if (_runcheck != Runcheck::Idle) { answer("{\"error\":\"busy\"}"); return; }
      _rcOk = true;
      _rcFailed[0] = 0;
      const unsigned long t0 = millis();
      const char* huid = pixcFactoryHuid();
      const char* hwRev = pixcFactoryHwRev();
      const char* why = nullptr;
      if (huid[0] == 0) why = "no huid";
      else if (hwRev[0] == 0) why = "no hw_rev";
      else if (!pixc::validHwRev(hwRev)) why = "hw_rev malformed";
      char h[kIdJson], r[kIdJson], mac[13], buf[320];
      jsonStringOrNull(huid, h, sizeof(h));
      jsonStringOrNull(hwRev, r, sizeof(r));
      pixc::macHex(pixcBaseMac(), mac, sizeof(mac));
      snprintf(buf, sizeof(buf), "{\"check\":\"factory\",\"ok\":%s,\"ms\":%lu,\"huid\":%s,\"hw_rev\":%s,\"mac\":\"%s\"%s%s%s}",
               why ? "false" : "true", millis() - t0, h, r, mac, why ? ",\"error\":\"" : "", why ? why : "", why ? "\"" : "");
      answer(buf);
      checkDone("factory", why == nullptr);
      _runcheck = Runcheck::Wifi;
      _rcStepAt = millis();
      _rcScanAt = 0;
      _rcScans = 0;
    }

    void runcheckStep(unsigned long now) {
      if (_runcheck == Runcheck::Wifi) {
        if (_rcScanAt == 0) {
          if (millis() < kScanNotBeforeMs) return;
          WiFi.scanNetworks(true, true);
          _rcScanAt = now ? now : 1;
          _rcScans = 1;
          return;
        }
        const int16_t st = WiFi.scanComplete();
        const bool timedOut = now - _rcStepAt >= kScanTimeoutMs;
        if (st == WIFI_SCAN_RUNNING && !timedOut) return;
        if (st <= 0 && !timedOut && _rcScans < kScanTries) {
          if (now - _rcScanAt < kScanRetryMs) return;
          WiFi.scanNetworks(true, true);
          _rcScanAt = now ? now : 1;
          _rcScans++;
          return;
        }
        const int networks = st > 0 ? st : 0;
        int best = 0;
        for (int i = 0; i < networks; i++) {
          const int rssi = WiFi.RSSI(i);
          if (i == 0 || rssi > best) best = rssi;
        }
        const bool ok = pixc::wifiScanPasses(networks, best);
        const char* why = ok ? nullptr : st == WIFI_SCAN_RUNNING ? "scan timed out" : st < 0 ? "scan failed"
                          : networks == 0 ? "no network found" : "rssi out of range";
        char rssi[12], buf[200];
        if (networks > 0) snprintf(rssi, sizeof(rssi), "%d", best);
        else strlcpy(rssi, "null", sizeof(rssi));
        snprintf(buf, sizeof(buf), "{\"check\":\"wifi\",\"ok\":%s,\"ms\":%lu,\"networks\":%d,\"best_rssi\":%s%s%s%s}",
                 ok ? "true" : "false", now - _rcStepAt, networks, rssi, why ? ",\"error\":\"" : "", why ? why : "",
                 why ? "\"" : "");
        answer(buf);
        checkDone("wifi", ok);
        _runcheck = Runcheck::Led;
        return;
      }
      if (_runcheck == Runcheck::Led) {
        const unsigned long t0 = millis();
        const PixcLedResult led = pixcLedTest();
        char buf[384];
        snprintf(buf, sizeof(buf), "{\"check\":\"led\",\"ok\":%s,\"ms\":%lu,\"fps_dt1\":%.1f,\"fps_dt2\":%.1f,\"frame_us\":%u,\"led_driver\":\"%s\"%s%s%s}",
                 led.ok ? "true" : "false", millis() - t0, (double)led.fpsDt1, (double)led.fpsDt2, (unsigned)led.frameUs,
                 led.driver ? led.driver : "", led.error ? ",\"error\":\"" : "", led.error ? led.error : "", led.error ? "\"" : "");
        answer(buf);
        checkDone("led", led.ok);
        char h[kIdJson], r[kIdJson], btn[64];
        jsonStringOrNull(pixcFactoryHuid(), h, sizeof(h));
        jsonStringOrNull(pixcFactoryHwRev(), r, sizeof(r));
        pixcBootButtonJson(btn, sizeof(btn));
        snprintf(buf, sizeof(buf), "{\"runcheck\":\"done\",\"ok\":%s,\"failed\":[%s],\"huid\":%s,\"hw_rev\":%s,\"fw_version\":\"%s\",\"boot_btn\":%s}",
                 _rcOk ? "true" : "false", _rcFailed, h, r, fwVersion(), btn);
        answer(buf);
        _runcheck = Runcheck::Idle;
      }
    }

    void loadOtaCheck() {
      Preferences p;
      if (!p.begin("pixc_otack", true)) return;
      pixc::OtaCheckState s;
      if (p.getBytesLength("s") == sizeof(s) && p.getBytes("s", &s, sizeof(s)) == sizeof(s) && pixc::otaCheckStateValid(s)) {
        _otaCheck = s;
      }
      p.end();
    }

    void storeOtaCheck() {
      Preferences p;
      if (!p.begin("pixc_otack", false)) return;
      p.putBytes("s", &_otaCheck, sizeof(_otaCheck));
      p.end();
    }

    static void otaStepLine(const char* step, bool ok, unsigned long ms) {
      char buf[96];
      snprintf(buf, sizeof(buf), "{\"otacheck\":\"step\",\"step\":\"%s\",\"ok\":%s,\"ms\":%lu}", step, ok ? "true" : "false", ms);
      answer(buf);
    }

    static void otaRestartLine(const char* slot) {
      char buf[64];
      snprintf(buf, sizeof(buf), "{\"otacheck\":\"restart\",\"slot\":\"%s\"}", slot);
      answer(buf);
      Serial.flush();
    }

    void finishOtaCheck(pixc::OtaCheckState& s) {
      s.phase = pixc::OtaPhase::Done;
      _otaCheck = s;
      storeOtaCheck();
      otacheckStatus();
    }

    void otacheckStatus() {
      char buf[400];
      if (_otaCheckRunning) answer("{\"otacheck\":\"running\"}");
      else if (_otaCheck.phase == pixc::OtaPhase::Done && pixc::formatOtaCheckDone(buf, sizeof(buf), _otaCheck) > 0) answer(buf);
      else answer("{\"otacheck\":\"none\"}");
    }

    void otacheckStart(const char* arg, size_t argLen) {
      if (_otaCheckRunning) { answer("{\"error\":\"busy\"}"); return; }
      pixc::OtaCheckState s;
      pixc_net::Job job = {};
      job.kind = pixc_net::Job::OtaCheck;
      const int n = pixc::base64Decode(arg, argLen, job.sig, sizeof(job.sig));
      if (argLen == 0 || n <= 0) {
        s.signature = pixc::OtaStep::Fail;
        s.fail(argLen == 0 ? "no signature" : "signature is not base64");
        finishOtaCheck(s);
        return;
      }
      job.sigLen = (uint8_t)n;
      if (!pixc_net::submit(job)) {
        s.fail("busy");
        finishOtaCheck(s);
        return;
      }
      _otaCheckRunning = true;
      answer("{\"otacheck\":\"started\"}");
    }

    void applyOtaCheck(const pixc_net::Result& r) {
      _otaCheckRunning = false;
      pixc::OtaCheckState s;
      s.signature = r.signature;
      s.copy = r.copy;
      strlcpy(s.orig, r.orig, sizeof(s.orig));
      strlcpy(s.spare, r.spare, sizeof(s.spare));
      if (r.signature != pixc::OtaStep::NotRun) otaStepLine("signature", r.signature == pixc::OtaStep::Ok, r.msSignature);
      if (r.copy != pixc::OtaStep::NotRun) otaStepLine("copy", r.copy == pixc::OtaStep::Ok, r.msCopy);
      if (s.signature != pixc::OtaStep::Ok || s.copy != pixc::OtaStep::Ok) {
        s.fail(r.err[0] ? r.err : "failed");
        finishOtaCheck(s);
        return;
      }
      s.phase = pixc::OtaPhase::BootSpare;
      _otaCheck = s;
      storeOtaCheck();
      const esp_partition_t* spare = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, s.spare);
      if (spare == nullptr || esp_ota_set_boot_partition(spare) != ESP_OK) {
        s.bootSpare = pixc::OtaStep::Fail;
        s.fail("spare slot: set boot failed");
        finishOtaCheck(s);
        return;
      }
      otaRestartLine(s.spare);
      doReboot = true;
    }

    void continueOtaCheck() {
      pixc::OtaCheckState s = _otaCheck;
      const char* running = runningSlot();
      switch (pixc::otaCheckOnBoot(s, running)) {
        case pixc::OtaBootAction::None:
          return;
        case pixc::OtaBootAction::ReturnFromSpare:
          _otaCheck = s;
          storeOtaCheck();
          otaStepLine("boot_spare", true, millis());
          otaRestartLine(s.orig);
          esp_ota_mark_app_invalid_rollback_and_reboot();
          esp_restart();
        case pixc::OtaBootAction::SetBootOriginal: {
          _otaCheck = s;
          storeOtaCheck();
          const esp_partition_t* orig = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, s.orig);
          if (orig != nullptr && esp_ota_set_boot_partition(orig) == ESP_OK) {
            otaRestartLine(s.orig);
            esp_restart();
          }
          s.back = pixc::OtaStep::Fail;
          s.fail("original slot: set boot failed");
          finishOtaCheck(s);
          return;
        }
        case pixc::OtaBootAction::Report:
          if (s.back == pixc::OtaStep::Ok) {
            esp_ota_img_states_t st;
            const esp_partition_t* p = esp_ota_get_running_partition();
            if (p != nullptr && esp_ota_get_state_partition(p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY &&
                esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
              _awaitingConfirm = false;
            }
            otaStepLine("back", true, millis());
          } else if (s.bootSpare == pixc::OtaStep::Fail) {
            otaStepLine("boot_spare", false, millis());
          } else {
            otaStepLine("back", false, millis());
          }
          finishOtaCheck(s);
          return;
      }
    }

    void serialCommands() {
      pixcSerialListen(pixc::serialCommandsOpen(uptimeMs(), WLED_WIFI_CONFIGURED));
      const char* line = pixcSerialPoll();
      if (line == nullptr) return;
      const char* arg = "";
      size_t argLen = 0;
      switch (pixc::parseSerialCommand(line, &arg, &argLen)) {
        case pixc::SerialCmd::NotPixc:        return;
        case pixc::SerialCmd::Unknown:        answer("{\"error\":\"unknown command\"}"); return;
        case pixc::SerialCmd::Info:           serialInfo(); return;
        case pixc::SerialCmd::Runcheck:       runcheckStart(); return;
        case pixc::SerialCmd::Otacheck:       otacheckStart(arg, argLen); return;
        case pixc::SerialCmd::OtacheckStatus: otacheckStatus(); return;
        case pixc::SerialCmd::Download:
          answer("{\"download\":true}");
          pixcRestartToDownload();
      }
    }

  public:
    void setup() override {
      esp_log_level_set("rmt", ESP_LOG_NONE);
      pixcBootCounterOnBoot();
      loadOtaCheck();
      {
        Preferences p;
        if (p.begin("pixc_ota", true)) {
          const uint32_t floor = p.getUInt("sec", 0);
          if (floor > pixc_net::securityFloor) pixc_net::securityFloor = floor;
          p.end();
        }
      }
      loadPending();
      loadEnergy();
      readCrashDump();
      pixcTlsBegin();
      if (!pixc_net::start()) DEBUG_PRINTLN(F("[ePixC] network worker failed to start"));
      if (kOtaDisabled) {
        DEBUG_PRINTLN(F("[ePixC] ********************************************************"));
        DEBUG_PRINTLN(F("[ePixC] *  UNSIGNED DEV BUILD - NO OTA SIGNING KEY COMPILED IN  *"));
        DEBUG_PRINTLN(F("[ePixC] *  Every firmware update WILL BE REFUSED on this unit.  *"));
        DEBUG_PRINTLN(F("[ePixC] *  Not shippable. Do not flash onto a customer device.  *"));
        DEBUG_PRINTLN(F("[ePixC] ********************************************************"));
      }

      _wasOnline = haveBrokerLogin();
      apBehavior = haveBrokerLogin() ? AP_BEHAVIOR_NO_CONN : AP_BEHAVIOR_ALWAYS;
      mqttEnabled = haveBrokerLogin();
      if (!mqttEnabled) {
        const Segment& seg = strip.getMainSegment();
        for (uint8_t i = 0; i < 3; i++) _keptCol[i] = seg.colors[i];
        _look = Look::Setup;
        paintRun(RGBW32(0, 0, 255, 0));
      }

      esp_ota_img_states_t otaState;
      const esp_partition_t* running = esp_ota_get_running_partition();
      if (running != nullptr && esp_ota_get_state_partition(running, &otaState) == ESP_OK) {
        _awaitingConfirm = (otaState == ESP_OTA_IMG_PENDING_VERIFY);
      }
      if (!_awaitingConfirm) raiseSecurityFloor();
      if (strlen(PIXC_MQTT_HOST) > 0 && strlen(mqttServer) == 0) {
        strlcpy(mqttServer, PIXC_MQTT_HOST, MQTT_MAX_SERVER_LEN + 1);
        mqttPort = PIXC_MQTT_PORT;
      }
      snprintf(mqttDeviceTopic, MQTT_MAX_TOPIC_LEN + 1, "epixc/v1/d/%s",
               escapedMac.c_str());

      mqttGroupTopic[0] = 0;

      snprintf(mqttClientID, sizeof(mqttClientID), "epixc-%s", escapedMac.c_str());
    }

    void connected() override {
      _provisionAttempt = 0;
      _nextProvisionAt = 0;
      if (_prov == Prov::Idle &&
          pixc::pullLoginOnConnect(haveBrokerLogin(), _awaitingConfirm && !_confirmed, _gotCredentialsThisBoot)) {
        _provWanted = true;
      }
    }

    void addToConfig(JsonObject& root) override {
      JsonObject top = root.createNestedObject("PixcConnect");
      top["apiHost"] = _apiHost;
      top["apiPort"] = _apiPort;
      top["restore"] = pixcRestoreMode();
      top["bri_max"] = pixcBriMax;
    }

    void addToJsonInfo(JsonObject& root) override {
      JsonObject p = root.createNestedObject("pixc");
      const char* huid = pixcFactoryHuid();
      const char* hwRev = pixcFactoryHwRev();
      if (pixc::validHuid(huid)) p["huid"] = huid;
      else p["huid"] = (const char*)nullptr;
      if (pixc::validHwRev(hwRev)) p["hw_rev"] = hwRev;
      else p["hw_rev"] = (const char*)nullptr;
    }

    bool readFromConfig(JsonObject& root) override {
      JsonObject top = root["PixcConnect"];
      if (top.isNull()) return false;
      pixcSetRestoreMode(top["restore"] | (const char*)nullptr);
      const int briMax = top["bri_max"] | 0;
      if (pixc::validBriMax(briMax)) pixcBriMax = (uint8_t)briMax;
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
      _apiHost = top["apiHost"] | _apiHost;
      _apiPort = top["apiPort"] | _apiPort;
#else
#endif

      return true;
    }

    bool applyLanKey(const char* key) {
#ifdef PIXC_LAN_AUTH
      if (key == nullptr || !pixcSetLanKey(key)) return false;
      serializeConfigSec();
      DEBUG_PRINTLN(F("[ePixC] LAN key rotated by the cloud"));
#else
      (void)key;
#endif
      return false;
    }

    static void raiseSecurityFloor() {
      Preferences p;
      if (!p.begin("pixc_ota", false)) return;
      if (p.getUInt("sec", 0) < PIXC_SECURITY_VERSION) p.putUInt("sec", PIXC_SECURITY_VERSION);
      p.end();
    }

    void confirmImageIfPending() {
      if (!_awaitingConfirm || _confirmed) return;
      _confirmed = true;
      raiseSecurityFloor();
      if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        DEBUG_PRINTLN("[ePixC] OTA image confirmed; rollback cancelled");
      } else {
        DEBUG_PRINTLN("[ePixC] OTA image confirm FAILED; this image may be rolled back");
      }
    }

    void checkImageHealth() {
      if (!_awaitingConfirm || _confirmed) return;
      const unsigned long now = millis();
      if (now - _healthAt < 1000) return;
      _healthAt = now;
      pixc::ImageHealth h = {};
      const Bus* led = BusManager::getBus(0);
      h.uptimeMs = now;
      h.ledShowing = led != nullptr && led->isOk() && !led->isPlaceholder() && (offMode || strip.getFps() > 0);
      h.otaKeyOk = pixc_net::otaKeyParses();
      h.freeHeap = ESP.getFreeHeap();
      h.cryptoOk = pixc::hmacSelfTest();
      h.homeConfigured = !multiWiFi.empty() && multiWiFi[0].clientSSID[0] != 0;
      h.wifiUp = WiFi.status() == WL_CONNECTED;
      h.wasOnline = _wasOnline;
      h.brokerReached = _brokerReached;
      const pixc::ImageVerdict v = pixc::imageVerdict(h);
      if (v == pixc::ImageVerdict::Confirm) { confirmImageIfPending(); return; }
      if (v == pixc::ImageVerdict::Wait) return;
      DEBUG_PRINTLN(F("[ePixC] new image failed its health check: rolling back"));
      _confirmed = true;
      reportRollback(pixc::imageFault(h), h.freeHeap);
      esp_ota_mark_app_invalid_rollback_and_reboot();
    }

    static bool factoryDataPresent() {
      char psk[65] = "";
      const bool ok = pixcFactoryHuid()[0] != 0 && pixcFactoryApPsk(psk, sizeof(psk));
      memset(psk, 0, sizeof(psk));
      return ok;
    }

    void reportRollback(const char* why, uint32_t freeHeap) {
      Preferences p;
      if (p.begin("pixc_ota", false)) {
        char saved[24];
        snprintf(saved, sizeof(saved), "%s@%u", why, (unsigned)PIXC_FW_BUILD);
        p.putString("why", saved);
        p.end();
      }
      char extra[128];
      snprintf(extra, sizeof(extra), "\"why\":\"%s\",\"free_heap\":%u,\"fw_build\":%u", why, (unsigned)freeHeap,
               (unsigned)PIXC_FW_BUILD);
      if (publishEvent("rollback", extra)) delay(500);
    }

    void onMqttConnect(bool ) override {
      _announced = false;
      _brokerReached = true;

      char extra[kEventExtraMax];
      if (!_bootReported) {
        _bootReported = true;
        int n = snprintf(extra, sizeof(extra),
                 "\"reason\":\"%s\",\"fw_version\":\"%s\",\"fw_build\":%u,\"rollback_armed\":%s,"
                 "\"rollback_supported\":%s",
                 resetReasonName(), fwVersion(), (unsigned)PIXC_FW_BUILD,
                 _awaitingConfirm ? "true" : "false",
                 kRollbackSupported ? "true" : "false");
        char why[24] = "";
        Preferences p;
        if (p.begin("pixc_ota", true)) {
          if (p.isKey("why")) p.getString("why", why, sizeof(why));
          p.end();
        }
        if (why[0] && n > 0 && (size_t)n < sizeof(extra))
          n += snprintf(extra + n, sizeof(extra) - n, ",\"rollback_why\":\"%s\"", why);
        if (!factoryDataPresent() && n > 0 && (size_t)n < sizeof(extra))
          n += snprintf(extra + n, sizeof(extra) - n, ",\"factory_data\":false");
        if (_panicRead && n > 0 && (size_t)n + pixc::kPanicJsonMax < sizeof(extra)) {
          extra[n] = ',';
          if (pixc::formatPanic(extra + n + 1, sizeof(extra) - n - 1, _panic) == 0) extra[n] = 0;
        }
        if (publishEvent("boot", extra)) {
          eraseCrashDump();
          if (why[0] && p.begin("pixc_ota", false)) {
            p.remove("why");
            p.end();
          }
        }
      } else {
        snprintf(extra, sizeof(extra), "\"uptime\":%lu", (unsigned long)(millis() / 1000));
        publishEvent("reconnect", extra);
      }

      if (mqtt != nullptr) {
        String base = mqttDeviceTopic;
        mqtt->subscribe((base + "/cfg").c_str(), 1);
        mqtt->subscribe((base + "/reset").c_str(), 1);
        mqtt->subscribe((base + "/ota").c_str(), 1);
        mqtt->subscribe((base + "/live").c_str(), 1);
        mqtt->subscribe((base + "/energy/ack").c_str(), 1);
      }
      _liveUntil = 0;
      energyDueWithin(millis(), kEnergyConnectSpreadMs);

      if (_look == Look::Setup) {
        _look = Look::Joined;
        _lookAt = millis();
        paintRun(RGBW32(0, 255, 0, 0));
      }
    }

    bool onMqttMessage(char* topic, char* payload) override {
      switch (pixc::classifyTopic(topic, mqttDeviceTopic)) {
        case pixc::Topic::Cfg:
          applyCfg(payload);
          return true;
        case pixc::Topic::Reset:
          factoryReset(payload);
          return true;
        case pixc::Topic::Ota:
          stageOta(payload);
          return true;
        case pixc::Topic::Live:
          startLive(payload);
          return true;
        case pixc::Topic::EnergyAck:
          energyAcked(payload);
          return true;
        case pixc::Topic::None:
          break;
      }
      return false;
    }

    void stageOta(const char* payload) {
      DynamicJsonDocument doc(768);
      if (deserializeJson(doc, payload)) return;
      pixc_net::Job job = {};
      job.kind = pixc_net::Job::Ota;
      bool fits = strlcpy(job.jobId, doc["job_id"] | "", sizeof(job.jobId)) < sizeof(job.jobId);
      fits &= strlcpy(job.url, doc["url"] | "", sizeof(job.url)) < sizeof(job.url);
      fits &= strlcpy(job.version, doc["version"] | "", sizeof(job.version)) < sizeof(job.version);
      fits &= strlcpy(job.sha256, doc["sha256"] | "", sizeof(job.sha256)) < sizeof(job.sha256);
      fits &= strlcpy(job.sigUrl, doc["sig_url"] | "", sizeof(job.sigUrl)) < sizeof(job.sigUrl);
      if (job.url[0] == 0) return;
      if (!pixc::isUuid(job.jobId)) return;
      if (!fits) {
        publishOtaProgress(job.jobId, "failed", 0, pixc::ota_fail::kFieldTooLong);
        return;
      }
      if ((job.sha256[0] != 0 && !pixc::isSha256Hex(job.sha256)) || (job.version[0] != 0 && !pixc::isVersion(job.version))) {
        publishOtaProgress(job.jobId, "failed", 0, pixc::ota_fail::kBadField);
        return;
      }
      if (job.sigUrl[0] == 0) {
        publishOtaProgress(job.jobId, "failed", 0, pixc::ota_fail::kNoSigUrl);
        return;
      }
      if (!pixc::otaUrlAllowed(job.url, PIXC_OTA_URL_PREFIX) ||
          !pixc::otaUrlAllowed(job.sigUrl, PIXC_OTA_URL_PREFIX)) {
        publishOtaProgress(job.jobId, "failed", 0, pixc::ota_fail::kHostNotAllowed);
        return;
      }
      if (_otaRunning && strcmp(job.jobId, _otaJobId) == 0) return;
      if (_otaRunning || !pixc_net::submit(job)) {
        publishOtaProgress(job.jobId, "failed", 0, "busy");
        return;
      }
      _otaRunning = true;
      UsermodManager::onUpdateBegin(true);
      strlcpy(_otaJobId, job.jobId, sizeof(_otaJobId));
    }

    void loop() override {
      const unsigned long now = millis();
      apBehavior = haveBrokerLogin() ? AP_BEHAVIOR_NO_CONN : AP_BEHAVIOR_ALWAYS;
      if (apBehavior == AP_BEHAVIOR_NO_CONN && apActive && WLED_CONNECTED) {
        dnsServer.stop();
        WiFi.softAPdisconnect(true);
        apActive = false;
      }
      if (_firstPass) {
        _firstPass = false;
        banner();
        continueOtaCheck();
      }
      pixcDeviceLoop();
      serialCommands();
      runcheckStep(now);
#ifdef PIXC_LAN_AUTH
      pixcLanLoop();
#endif
      checkImageHealth();
      pixcLastStateLoop(_look != Look::None);
      drainNetResults(now);
      if (_rebootAt != 0 && (long)(now - _rebootAt) >= 0) { _rebootAt = 0; doReboot = true; }

      if (_look == Look::Joined && now - _lookAt >= kJoinedRunMs) endSetupLook();

      watchBroker(now);
      stepProvisioning(now);
      startClock();
      measureEnergy(now);

      if (!WLED_MQTT_CONNECTED) return;

      if (!_announced) {
        _announced = true;
        publishAnnounce();
        publishState();
        publishHealth();
        _lastState = now;
        _lastHealth = now;
      }
      if (_reannouncePending && !doInitBusses) {
        _reannouncePending = false;
        publishAnnounce();
      }

      if (realtimeMode != _lastRealtime) {
        _lastRealtime = realtimeMode;
        _statePending = true;
      }
      if (realtimeOverride != _lastOverride) {
        _lastOverride = realtimeOverride;
        _statePending = true;
      }
      if ((_statePending || pendingCid[0]) && now - _lastState >= kStateChangeMinMs) {
        _statePending = false;
        _lastState = now;
        publishState();
      }
      if (now - _lastHealth >= kHealthIntervalMs) {
        _lastHealth = now;
        publishHealth();
      }
      if (_liveUntil != 0) {
        if ((long)(now - _liveUntil) >= 0) {
          _liveUntil = 0;
        } else if (now - _lastPower >= kLivePowerIntervalMs) {
          _lastPower = now;
          publishPower();
        }
      }
      sendEnergy(now);
    }

    void onStateChange(uint8_t) override {
      if (_painting) return;
      _look = Look::None;
      _statePending = true;
      pixcLastStateChanged();
    }

    uint16_t getId() override { return USERMOD_ID_UNSPECIFIED; }
};

static PixcConnectBlink pixc_connect_blink;
REGISTER_USERMOD(pixc_connect_blink);
