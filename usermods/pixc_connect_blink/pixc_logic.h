#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "../../wled00/pixc_lan_auth.h"

namespace pixc {

enum class Topic : uint8_t { None, Cfg, Reset, Ota, Live, EnergyAck };

inline Topic classifyTopic(const char* topic, const char* deviceTopic) {
  if (topic == nullptr) return Topic::None;
  const char* rest = topic;
  const size_t baseLen = deviceTopic ? strlen(deviceTopic) : 0;
  if (baseLen > 0 && strncmp(topic, deviceTopic, baseLen) == 0) rest = topic + baseLen;
  if (strcmp(rest, "/cfg") == 0) return Topic::Cfg;
  if (strcmp(rest, "/reset") == 0) return Topic::Reset;
  if (strcmp(rest, "/ota") == 0) return Topic::Ota;
  if (strcmp(rest, "/live") == 0) return Topic::Live;
  if (strcmp(rest, "/energy/ack") == 0) return Topic::EnergyAck;
  return Topic::None;
}

namespace detail {
inline char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

inline bool keyEquals(const char* k, size_t n, const char* lit) {
  size_t i = 0;
  for (; i < n && lit[i] != 0; i++) if (lower(k[i]) != lit[i]) return false;
  return i == n && lit[i] == 0;
}

inline bool keyContains(const char* k, size_t n, const char* lit) {
  const size_t m = strlen(lit);
  for (size_t i = 0; i + m <= n; i++) {
    size_t j = 0;
    while (j < m && lower(k[i + j]) == lit[j]) j++;
    if (j == m) return true;
  }
  return false;
}

inline bool keyEndsWith(const char* k, size_t n, const char* lit) {
  const size_t m = strlen(lit);
  return n >= m && keyEquals(k + n - m, m, lit);
}
}

inline bool isSecretKey(const char* k, size_t n) {
  using namespace detail;
  return keyEndsWith(k, n, "pin") || keyContains(k, n, "psk") || keyContains(k, n, "pass") ||
         keyContains(k, n, "pwd") || keyContains(k, n, "secret") || keyContains(k, n, "token") ||
         keyEquals(k, n, "key") || keyEndsWith(k, n, "_key") || keyEndsWith(k, n, "apikey");
}

inline void redactJsonSecrets(char* s) {
  if (s == nullptr) return;
  char* p = s;
  while (*p) {
    if (*p != '"') { p++; continue; }
    char* keyStart = ++p;
    while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
    if (!*p) return;
    const size_t keyLen = static_cast<size_t>(p - keyStart);
    p++;
    char* q = p;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    if (*q != ':') continue;
    q++;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    if (!isSecretKey(keyStart, keyLen)) { p = q; continue; }
    if (*q == '"') {
      q++;
      while (*q && *q != '"') {
        if (*q == '\\' && q[1]) { *q++ = '*'; }
        *q++ = '*';
      }
      p = *q ? q + 1 : q;
    } else if (*q != '{' && *q != '[') {
      while (*q && *q != ',' && *q != '}' && *q != ']' && *q != ' ' && *q != '\n') *q++ = '*';
      p = q;
    } else {
      p = q;
    }
  }
}

inline uint32_t backoffWithJitter(uint8_t attempt, uint32_t baseMs, uint32_t maxMs, uint32_t rnd) {
  uint64_t d = baseMs;
  for (uint8_t i = 0; i < attempt && d < maxMs; i++) d <<= 1;
  if (d > maxMs) d = maxMs;
  const uint64_t half = d / 2;
  const uint64_t span = d - half + 1;
  return static_cast<uint32_t>(half + (rnd % span));
}

inline uint32_t backoffPlusMinus20(uint8_t attempt, uint32_t baseMs, uint32_t maxMs, uint32_t rnd) {
  uint64_t d = baseMs;
  for (uint8_t i = 0; i < attempt && d < maxMs; i++) d <<= 1;
  if (d > maxMs) d = maxMs;
  const uint64_t lo = d * 8 / 10, span = d * 4 / 10 + 1;
  return static_cast<uint32_t>(lo + (rnd % span));
}

constexpr uint8_t kLoginRefusalsBeforePull = 10;
constexpr uint32_t kLoginRetryMs = 2000;

struct ReconnectWait {
  uint32_t ms;
  bool backoffStep;
};
inline ReconnectWait mqttReconnectWait(uint8_t attempt, bool lastWasRefusal, uint8_t refusals,
                                       uint32_t baseMs, uint32_t maxMs, uint32_t rnd) {
  if (lastWasRefusal && refusals < kLoginRefusalsBeforePull) return {kLoginRetryMs + rnd % 1000, false};
  return {backoffWithJitter(attempt, baseMs, maxMs, rnd), true};
}

enum class MqttDue : uint8_t { Wait, Start, Reconnect };
inline MqttDue mqttDue(bool haveClient, bool started, bool connected, bool reconnectDue, int32_t sinceDueMs) {
  if (connected || !reconnectDue || sinceDueMs < 0) return MqttDue::Wait;
  if (!haveClient) return MqttDue::Start;
  return started ? MqttDue::Reconnect : MqttDue::Wait;
}

constexpr int kWillQos = 1;
static_assert(kWillQos == 1, "the offline will must be queued by the broker");

constexpr size_t kCidMax = 16;
inline bool validCid(const char* s) {
  if (s == nullptr) return false;
  size_t n = 0;
  for (; s[n]; n++) {
    const char c = s[n];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
    if (!ok || n >= kCidMax) return false;
  }
  return n > 0;
}

constexpr size_t kStateJsonMax = 288;
struct StateFrame {
  bool on;
  uint8_t bri;
  uint8_t col[4];
  uint8_t fx, pal, sx, ix;
  bool live;
  const char* liveSource;
  uint8_t liveOverride;
  const char* cid;
};
inline int formatStateJson(char* buf, size_t n, const StateFrame& s) {
  char cid[kCidMax + 16] = "";
  if (validCid(s.cid)) snprintf(cid, sizeof(cid), ",\"cid\":\"%s\"", s.cid);
  return snprintf(buf, n,
    "{\"on\":%s,\"bri\":%u,\"seg\":[{\"col\":[[%u,%u,%u,%u]],\"fx\":%u,\"pal\":%u,\"sx\":%u,\"ix\":%u}]"
    ",\"live\":%s,\"live_source\":\"%s\",\"live_override\":%u%s}",
    s.on ? "true" : "false", s.bri, s.col[0], s.col[1], s.col[2], s.col[3], s.fx, s.pal, s.sx, s.ix,
    s.live ? "true" : "false", s.liveSource, s.liveOverride, cid);
}

inline size_t jsonEscape(const char* in, char* out, size_t cap) {
  if (out == nullptr || cap == 0) return 0;
  size_t o = 0;
  static const char* hex = "0123456789abcdef";
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(in ? in : ""); *p; p++) {
    char esc[7];
    size_t n = 0;
    switch (*p) {
      case '"':  esc[0] = '\\'; esc[1] = '"';  n = 2; break;
      case '\\': esc[0] = '\\'; esc[1] = '\\'; n = 2; break;
      case '\n': esc[0] = '\\'; esc[1] = 'n';  n = 2; break;
      case '\r': esc[0] = '\\'; esc[1] = 'r';  n = 2; break;
      case '\t': esc[0] = '\\'; esc[1] = 't';  n = 2; break;
      default:
        if (*p < 0x20) {
          esc[0] = '\\'; esc[1] = 'u'; esc[2] = '0'; esc[3] = '0';
          esc[4] = hex[*p >> 4]; esc[5] = hex[*p & 0xF]; n = 6;
        } else {
          esc[0] = static_cast<char>(*p); n = 1;
        }
    }
    if (o + n >= cap) break;
    for (size_t i = 0; i < n; i++) out[o++] = esc[i];
  }
  out[o] = 0;
  return o;
}

struct Health {
  int rssi;
  int signal;
  const char* ssid;
  const char* ip;
  uint32_t freeHeap;
  uint32_t largestBlock;
  uint32_t minFreeHeap;
  uint32_t uptimeS;
  const char* fwVersion;
  uint32_t mqttDropped;
};

#define PIXC_HEALTH_FMT                                                                          \
  "{\"rssi\":%d,\"signal\":%d,\"ssid\":\"%s\",\"ip\":\"%.15s\",\"free_heap\":%u,"               \
  "\"heap_largest\":%u,\"heap_min\":%u,\"uptime\":%u,\"fw_version\":\"%.63s\",\"mqtt_dropped\":%u}"

constexpr size_t kSsidEscapedMax = 32 * 6;
constexpr size_t kFwVersionMax = 63;
constexpr size_t kHealthSpecifierChars = 2 + 2 + 2 + 5 + 2 + 2 + 2 + 2 + 5 + 2;
constexpr size_t kHealthPayloadMax = (sizeof(PIXC_HEALTH_FMT) - 1 - kHealthSpecifierChars)
    + 11 + 11
    + kSsidEscapedMax + 15
    + 5 * 10
    + kFwVersionMax
    + 1;
static_assert(kHealthPayloadMax <= 512, "the health report lives on the stack of the LED loop");

inline int formatHealthPayload(char* buf, size_t n, const Health& h) {
  char ssid[kSsidEscapedMax + 1];
  jsonEscape(h.ssid, ssid, sizeof(ssid));
  return snprintf(buf, n, PIXC_HEALTH_FMT, h.rssi, h.signal, ssid, h.ip ? h.ip : "",
                  static_cast<unsigned>(h.freeHeap), static_cast<unsigned>(h.largestBlock),
                  static_cast<unsigned>(h.minFreeHeap), static_cast<unsigned>(h.uptimeS),
                  h.fwVersion ? h.fwVersion : "", static_cast<unsigned>(h.mqttDropped));
}

constexpr uint8_t kPowerCyclesToReset = 5;
constexpr uint32_t kGestureMinOnMs = 1500;
constexpr uint32_t kGestureMaxOnMs = 6000;

struct ResetGesture {
  uint8_t n = 0;
  bool pend = false;
  uint8_t stage = 0;
  bool reset = false;

  bool boot(bool powerUp) {
    const uint8_t was = n; const bool wasPend = pend;
    n = (powerUp && pend && n < kPowerCyclesToReset) ? static_cast<uint8_t>(n + 1) : 0;
    pend = false;
    stage = 0;
    reset = n >= kPowerCyclesToReset;
    if (reset) { n = 0; stage = 2; }
    return n != was || pend != wasPend;
  }

  bool tick(uint32_t uptimeMs) {
    if (stage == 0 && uptimeMs >= kGestureMaxOnMs) {
      stage = 2;
      return clear();
    }
    if (stage == 0 && uptimeMs >= kGestureMinOnMs) {
      stage = 1;
      pend = true;
      return true;
    }
    if (stage == 1 && uptimeMs >= kGestureMaxOnMs) {
      stage = 2;
      return clear();
    }
    return false;
  }

 private:
  bool clear() {
    const bool changed = n != 0 || pend;
    n = 0;
    pend = false;
    return changed;
  }
};

inline bool validApPsk(const char* s) {
  if (s == nullptr) return false;
  const size_t n = strlen(s);
  if (n < 8 || n > 63) return false;
  for (size_t i = 0; i < n; i++) if (s[i] < 0x20 || s[i] > 0x7e) return false;
  return true;
}

inline void hotspotName(const char* mac, char* out, size_t cap) {
  if (out == nullptr || cap == 0) return;
  const size_t n = mac ? strlen(mac) : 0;
  char tail[5] = "0000";
  if (n >= 4) {
    for (int i = 0; i < 4; i++) {
      const char c = mac[n - 4 + i];
      tail[i] = (c >= 'a' && c <= 'f') ? static_cast<char>(c - 'a' + 'A') : c;
    }
  }
  const char* base = "ePixC-";
  size_t o = 0;
  for (const char* b = base; *b && o + 1 < cap; b++) out[o++] = *b;
  for (int i = 0; i < 4 && o + 1 < cap; i++) out[o++] = tail[i];
  out[o] = 0;
}

#ifndef PIXC_SECURITY_VERSION
#define PIXC_SECURITY_VERSION 1
#endif

constexpr size_t kBuildMagicLen = 16;
#define PIXC_BUILD_MAGIC {'e','P','i','X','C','-','B','U','I','L','D','D','E','S','C', 0x01}

struct BuildDesc {
  uint8_t magic[kBuildMagicLen];
  uint32_t build;
  uint32_t security;
};

class DescScanner {
 public:
  explicit DescScanner(const uint8_t* magic) : _magic(magic) {}
  void feed(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n && !_found; i++) step(p[i]);
  }
  bool found() const { return _found; }
  uint32_t build() const { return _build; }
  uint32_t security() const { return _security; }

 private:
  void step(uint8_t b) {
    if (_matched < kBuildMagicLen) {
      if (b == _magic[_matched]) { _matched++; return; }
      for (size_t k = _matched; k > 0; k--) {
        if (_magic[k - 1] == b && memcmp(_magic, _magic + _matched - (k - 1), k - 1) == 0) { _matched = k; return; }
      }
      _matched = 0;
      return;
    }
    const size_t k = _matched - kBuildMagicLen;
    if (k < 4) _build |= static_cast<uint32_t>(b) << (8 * k);
    else       _security |= static_cast<uint32_t>(b) << (8 * (k - 4));
    if (++_matched == kBuildMagicLen + 8) _found = true;
  }
  const uint8_t* _magic;
  size_t _matched = 0;
  bool _found = false;
  uint32_t _build = 0, _security = 0;
};

constexpr const char* kOtaUrlPrefixProduction = "https://api.epixc.in/firmware/";

inline bool isHexDigit(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
inline bool isUuid(const char* s) {
  if (s == nullptr) return false;
  for (int i = 0; i < 36; i++) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? s[i] != '-' : !isHexDigit(s[i])) return false;
  }
  return s[36] == 0;
}
inline bool isSha256Hex(const char* s) {
  if (s == nullptr) return false;
  for (int i = 0; i < 64; i++) if (!isHexDigit(s[i])) return false;
  return s[64] == 0;
}
inline bool isVersion(const char* s) {
  if (s == nullptr || !((s[0] >= '0' && s[0] <= '9') || (s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z'))) return false;
  size_t n = 0;
  for (; s[n]; n++) {
    const char c = s[n];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '+' || c == '-';
    if (!ok || n >= 32) return false;
  }
  return n > 0;
}

inline bool otaUrlAllowed(const char* url, const char* prefix) {
  if (url == nullptr || prefix == nullptr || prefix[0] == 0) return false;
  const size_t n = strlen(prefix);
  if (prefix[n - 1] != '/' || strncmp(url, prefix, n) != 0) return false;
  const char* p = url + n;
  if (*p == 0) return false;
  bool segmentStart = true;
  for (; *p; p++) {
    const char c = *p;
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (c == '/') {
      if (segmentStart) return false;
      segmentStart = true;
      continue;
    }
    if (segmentStart && !alnum) return false;
    if (!alnum && c != '.' && c != '_' && c != '-') return false;
    segmentStart = false;
  }
  return !segmentStart;
}

inline const char* otaRefusal(bool found, uint32_t newBuild, uint32_t newSecurity,
                              uint32_t runningBuild, uint32_t securityFloor) {
  if (!found) return "no build descriptor";
  if (newSecurity < securityFloor) return "security downgrade";
  if (newBuild < runningBuild) return "downgrade";
  return nullptr;
}

namespace ota_fail {
constexpr const char* kLowMemory     = "low memory";
constexpr const char* kNoSpace       = "no space";
constexpr const char* kRead          = "read";
constexpr const char* kStalled       = "stalled";
constexpr const char* kFlashWrite    = "flash write";
constexpr const char* kNoDigest      = "command has no digest";
constexpr const char* kFieldTooLong  = "command field too long";
constexpr const char* kHostNotAllowed = "download host not allowed";
constexpr const char* kBadField      = "command field malformed";
constexpr const char* kShaMismatch   = "sha256 mismatch";
constexpr const char* kDigestFailed  = "image digest failed";
constexpr const char* kSigDownload   = "verify file: connect or read failed";
constexpr const char* kNoSigUrl      = "no verify file url";
constexpr const char* kSigMismatch   = "signature mismatch";
constexpr const char* kNoSigningKey  = "no signing key in firmware";
constexpr const char* kBadSigningKey = "bad signing key";
constexpr const char* kNotConfirmed  = "busy: running image not confirmed";
}

inline void hex32(const uint8_t* d, char* out) {
  static const char* H = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { out[i * 2] = H[d[i] >> 4]; out[i * 2 + 1] = H[d[i] & 0xF]; }
  out[64] = 0;
}

inline const char* otaCommandFault(bool fits, const char* url, const char* sigUrl, const char* sha256,
                                   const char* version, const char* prefix) {
  if (!fits) return ota_fail::kFieldTooLong;
  if ((sha256[0] != 0 && !isSha256Hex(sha256)) || (version[0] != 0 && !isVersion(version))) return ota_fail::kBadField;
  if (sigUrl[0] == 0) return ota_fail::kNoSigUrl;
  if (!otaUrlAllowed(url, prefix) || !otaUrlAllowed(sigUrl, prefix)) return ota_fail::kHostNotAllowed;
  return nullptr;
}

template <class VerifySignature>
const char* otaImageFault(const char* downloadFault, const char* wantSha256, const uint8_t* digest,
                          const DescScanner& desc, uint32_t runningBuild, uint32_t securityFloor,
                          VerifySignature verifySignature) {
  if (downloadFault != nullptr) return downloadFault;
  if (strlen(wantSha256) != 64) return ota_fail::kNoDigest;
  char got[65];
  hex32(digest, got);
  if (strcasecmp(wantSha256, got) != 0) return ota_fail::kShaMismatch;
  const char* why = otaRefusal(desc.found(), desc.build(), desc.security(), runningBuild, securityFloor);
  return why != nullptr ? why : verifySignature(digest);
}

template <class Doc>
bool resetConfirmed(Doc& doc) {
  auto v = doc["reset"];
  return v.template is<bool>() && v.template as<bool>();
}

namespace detail {
inline void paddedWords(const char* raw, char* out, size_t cap) {
  size_t o = 0;
  bool inWord = false;
  if (cap < 3) { if (cap) out[0] = 0; return; }
  out[o++] = ' ';
  for (const char* p = raw; *p && o + 2 < cap; p++) {
    const char c = lower(*p);
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (alnum) { out[o++] = c; inWord = true; }
    else if (inWord) { out[o++] = ' '; inWord = false; }
  }
  if (inWord) out[o++] = ' ';
  out[o] = 0;
}
inline bool hasWord(const char* padded, const char* w) {
  char pat[24];
  snprintf(pat, sizeof(pat), " %s ", w);
  return strstr(padded, pat) != nullptr;
}
}

inline const char* otaErrorCode(const char* raw) {
  if (raw == nullptr) return nullptr;
  char e[96];
  detail::paddedWords(raw, e, sizeof(e));
  if (e[0] == 0 || strcmp(e, " ") == 0) return nullptr;
  using detail::hasWord;
  if (hasWord(e, "signing key")) return "OTA_UNSIGNED_BUILD";
  if (hasWord(e, "signature") || hasWord(e, "sig")) return "OTA_SIGNATURE_INVALID";
  if (hasWord(e, "sha256") || hasWord(e, "checksum")) return "OTA_CORRUPT_DOWNLOAD";
  if (hasWord(e, "downgrade") || hasWord(e, "older")) return "OTA_DOWNGRADE_REFUSED";
  if (hasWord(e, "no space") || hasWord(e, "too large")) return "OTA_NO_SPACE";
  if (hasWord(e, "flash")) return "OTA_FLASH_FAILED";
  if (hasWord(e, "low memory") || hasWord(e, "busy")) return "OTA_BUSY";
  static const char* const net[] = {"stalled", "read", "http", "connect", "timeout", "tls", "dns"};
  for (const char* w : net) if (hasWord(e, w)) return "OTA_DOWNLOAD_FAILED";
  return "OTA_FAILED";
}

constexpr size_t kEnergyHours = 72;
constexpr size_t kEnergyPerMessage = 24;
constexpr uint32_t kHourS = 3600;
constexpr uint32_t kClockValidAfter = 1704067200;
constexpr size_t kEnergyPayloadMax = 16 + kEnergyPerMessage * 44;

struct EnergyBucket {
  uint32_t t;
  float ah;
  uint16_t s;
};

struct EnergyLog {
  EnergyBucket closed[kEnergyHours] = {};
  uint8_t count = 0;
  EnergyBucket open = {};
  float openSecs = 0;

  bool add(uint32_t nowUtc, float amps, float dtS) {
    if (nowUtc < kClockValidAfter) return false;
    const uint32_t hour = nowUtc - nowUtc % kHourS;
    bool changed = false;
    if (open.t != hour) {
      changed = closeOpen();
      open.t = hour;
      open.ah = 0;
      open.s = 0;
      openSecs = 0;
    }
    if (!(dtS > 0)) return changed;
    if (!(amps > 0)) amps = 0;
    open.ah += amps * dtS / 3600.0f;
    openSecs += dtS;
    if (openSecs > kHourS) openSecs = kHourS;
    open.s = static_cast<uint16_t>(openSecs + 0.5f);
    return changed;
  }

  bool closeOpen() {
    if (open.t == 0) return false;
    EnergyBucket b = open;
    b.s = static_cast<uint16_t>(openSecs + 0.5f);
    if (b.s > kHourS) b.s = kHourS;
    open = {};
    openSecs = 0;
    if (b.s == 0) return false;
    push(b);
    return true;
  }

  void push(const EnergyBucket& b) {
    if (count > 0 && closed[count - 1].t == b.t) {
      EnergyBucket& last = closed[count - 1];
      last.ah += b.ah;
      const uint32_t s = static_cast<uint32_t>(last.s) + b.s;
      last.s = static_cast<uint16_t>(s > kHourS ? kHourS : s);
      return;
    }
    if (count == kEnergyHours) {
      memmove(closed, closed + 1, (kEnergyHours - 1) * sizeof(EnergyBucket));
      count--;
    }
    closed[count++] = b;
  }

  bool ack(uint32_t through) {
    uint8_t kept = 0;
    for (uint8_t i = 0; i < count; i++) {
      if (closed[i].t > through) closed[kept++] = closed[i];
    }
    const bool changed = kept != count;
    count = kept;
    return changed;
  }

  size_t format(char* buf, size_t cap, uint32_t* newest) const {
    if (count == 0 || buf == nullptr || cap < kEnergyPayloadMax) return 0;
    const uint8_t n = count < kEnergyPerMessage ? count : static_cast<uint8_t>(kEnergyPerMessage);
    size_t len = static_cast<size_t>(snprintf(buf, cap, "{\"buckets\":["));
    uint32_t latest = 0;
    for (uint8_t i = 0; i < n; i++) {
      const EnergyBucket& b = closed[i];
      float ah = b.ah;
      if (!(ah >= 0)) ah = 0;
      if (ah > 99.0f) ah = 99.0f;
      len += static_cast<size_t>(snprintf(buf + len, cap - len, "%s{\"t\":%lu,\"ah\":%.4f,\"s\":%u}",
                                          i ? "," : "", static_cast<unsigned long>(b.t),
                                          static_cast<double>(ah), static_cast<unsigned>(b.s)));
      if (b.t > latest) latest = b.t;
    }
    len += static_cast<size_t>(snprintf(buf + len, cap - len, "]}"));
    if (newest) *newest = latest;
    return len;
  }
};

inline bool jsonUint(const char* json, const char* key, uint32_t* out) {
  if (json == nullptr || key == nullptr || out == nullptr) return false;
  char quoted[40];
  const int n = snprintf(quoted, sizeof(quoted), "\"%s\"", key);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(quoted)) return false;
  const char* p = strstr(json, quoted);
  if (p == nullptr) return false;
  p += n;
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  if (*p != ':') return false;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  if (*p < '0' || *p > '9') return false;
  uint64_t v = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + static_cast<uint64_t>(*p - '0');
    if (v > 0xFFFFFFFFull) return false;
    p++;
  }
  if (*p == '.' || *p == 'e' || *p == 'E') return false;
  *out = static_cast<uint32_t>(v);
  return true;
}

constexpr uint32_t kLiveMinS = 10;
constexpr uint32_t kLiveMaxS = 300;
inline uint32_t clampLiveSeconds(uint32_t s) {
  return s < kLiveMinS ? kLiveMinS : (s > kLiveMaxS ? kLiveMaxS : s);
}

constexpr int64_t kBadTime = INT64_MIN;
inline int64_t utcSeconds(int year, int mon, int day, int hour, int min, int sec) {
  if (year < 1950 || year > 9999 || mon < 1 || mon > 12 || day < 1 || day > 31 || hour < 0 ||
      hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60)
    return kBadTime;
  const int64_t y = year - (mon <= 2 ? 1 : 0);
  const int64_t era = y / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = era * 146097 + doe - 719468;
  return days * 86400 + hour * 3600 + min * 60 + sec;
}

inline bool clockTrusted(int64_t now, int64_t floor) {
  return now >= static_cast<int64_t>(kClockValidAfter) && now >= floor;
}

enum class CertTime : uint8_t { Ok, Expired, NotYetValid };

inline CertTime certTimeVerdict(int64_t validFrom, int64_t validTo, int64_t now, int64_t floor) {
  if (validFrom == kBadTime || validTo == kBadTime) return CertTime::Expired;
  if (clockTrusted(now, floor)) {
    if (now > validTo) return CertTime::Expired;
    if (now < validFrom) return CertTime::NotYetValid;
    return CertTime::Ok;
  }
  if (floor > 0 && validTo < floor) return CertTime::Expired;
  return CertTime::Ok;
}

inline bool pullLoginOnConnect(bool haveLogin, bool onProbation, bool gotLoginThisBoot) {
  return !haveLogin || (onProbation && !gotLoginThisBoot);
}

constexpr uint32_t kBootJitterMaxMs = 3000;
inline uint32_t bootJitterMs(bool loginThisBoot, uint32_t random) {
  return loginThisBoot ? 0 : random % kBootJitterMaxMs;
}

constexpr uint32_t kConfirmAfterMs = 60UL * 1000;
constexpr uint32_t kWifiJoinDeadlineMs = 10UL * 60 * 1000;
constexpr uint32_t kBrokerReturnDeadlineMs = 15UL * 60 * 1000;
constexpr uint32_t kConfirmHeapMin = 55000;

enum class ImageVerdict : uint8_t { Wait, Confirm, Rollback };

struct ImageHealth {
  uint32_t uptimeMs;
  bool ledShowing;
  bool otaKeyOk;
  bool cryptoOk;
  uint32_t freeHeap;
  bool homeConfigured;
  bool wifiUp;
  bool wasOnline;
  bool brokerReached;
};

inline const char* imageFault(const ImageHealth& h) {
  if (h.uptimeMs < kConfirmAfterMs) return nullptr;
  if (!h.ledShowing) return "led";
  if (!h.otaKeyOk) return "ota key";
  if (!h.cryptoOk) return "crypto";
  if (h.freeHeap < kConfirmHeapMin && (!h.wasOnline || h.brokerReached)) return "heap";
  if (h.wasOnline) {
    if (h.brokerReached || h.uptimeMs < kBrokerReturnDeadlineMs) return nullptr;
    return h.wifiUp ? "broker" : "wifi";
  }
  return (h.homeConfigured && !h.wifiUp && h.uptimeMs >= kWifiJoinDeadlineMs) ? "wifi" : nullptr;
}

inline ImageVerdict imageVerdict(const ImageHealth& h) {
  if (h.uptimeMs < kConfirmAfterMs) return ImageVerdict::Wait;
  if (imageFault(h) != nullptr) return ImageVerdict::Rollback;
  const bool waiting = h.wasOnline ? !h.brokerReached : h.homeConfigured && !h.wifiUp;
  return waiting ? ImageVerdict::Wait : ImageVerdict::Confirm;
}

inline bool hmacSelfTest() {
  static const uint8_t key[20] = {0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
                                  0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b};
  static const uint8_t want[32] = {0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53, 0x5c, 0xa8, 0xaf,
                                   0xce, 0xaf, 0x0b, 0xf1, 0x2b, 0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83,
                                   0x3d, 0xa7, 0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7};
  uint8_t got[32];
  pixc::lan::HmacSha256 h(key, sizeof(key));
  h.update("Hi There", 8);
  h.finish(got);
  return memcmp(got, want, sizeof(want)) == 0;
}

constexpr size_t kPanicTaskMax = 15;
constexpr size_t kPanicBtMax = 8;
constexpr size_t kPanicElfMax = 16;
constexpr size_t kPanicElfMin = 8;
constexpr size_t kPanicVersionMax = 48;

enum class PanicImage : uint8_t { Unknown = 0, Running, Other };

struct PanicSummary {
  char task[kPanicTaskMax + 1];
  uint32_t pc;
  uint32_t bt[kPanicBtMax];
  uint8_t depth;
  char elf[kPanicElfMax + 1];
  PanicImage image;
  char version[kPanicVersionMax + 1];
  uint32_t build;
};

inline void panicFrom(PanicSummary& out, const char* task, size_t taskLen, uint32_t pc,
                      const uint32_t* bt, uint32_t depth, const char* elf, size_t elfLen) {
  out = {};
  size_t n = 0;
  for (; task != nullptr && n < taskLen && n < kPanicTaskMax && task[n] != 0; n++) {
    const unsigned char c = static_cast<unsigned char>(task[n]);
    out.task[n] = (c >= 0x20 && c <= 0x7e) ? static_cast<char>(c) : '?';
  }
  out.task[n] = 0;
  out.pc = pc;
  out.depth = static_cast<uint8_t>(bt == nullptr ? 0 : (depth < kPanicBtMax ? depth : kPanicBtMax));
  for (uint8_t i = 0; i < out.depth; i++) out.bt[i] = bt[i];
  n = 0;
  for (size_t i = 0; elf != nullptr && i < elfLen && elf[i] != 0 && n < kPanicElfMax; i++) {
    if (isHexDigit(elf[i])) out.elf[n++] = detail::lower(elf[i]);
  }
  out.elf[n] = 0;
}

inline bool elfKnown(const char* elfHex) {
  if (elfHex == nullptr) return false;
  size_t n = 0;
  bool nonZero = false;
  for (; n < 64 && isHexDigit(elfHex[n]); n++) nonZero = nonZero || elfHex[n] != '0';
  return n == 64 && nonZero;
}

inline bool elfMatches(const char* digits, const char* elfHex) {
  if (digits == nullptr || !elfKnown(elfHex)) return false;
  size_t n = 0;
  for (; digits[n] != 0; n++) {
    if (n >= 64 || detail::lower(digits[n]) != detail::lower(elfHex[n])) return false;
  }
  return n >= kPanicElfMin;
}

inline PanicImage crashedImage(const char* digits, const char* runningElfHex) {
  if (!elfKnown(runningElfHex) || digits == nullptr || strlen(digits) < kPanicElfMin) return PanicImage::Unknown;
  return elfMatches(digits, runningElfHex) ? PanicImage::Running : PanicImage::Other;
}

inline void panicImage(PanicSummary& p, PanicImage image, const char* elfHex, const char* version,
                       size_t versionLen, uint32_t build) {
  p.image = image;
  if (elfKnown(elfHex)) {
    for (size_t i = 0; i < kPanicElfMax; i++) p.elf[i] = detail::lower(elfHex[i]);
    p.elf[kPanicElfMax] = 0;
  }
  size_t n = 0;
  for (; version != nullptr && n < versionLen && n < kPanicVersionMax && version[n] != 0; n++) {
    const unsigned char c = static_cast<unsigned char>(version[n]);
    p.version[n] = (c >= 0x20 && c <= 0x7e && c != '"' && c != '\\') ? static_cast<char>(c) : '?';
  }
  p.version[n] = 0;
  p.build = build;
}

constexpr size_t kPanicJsonMax = 17 + kPanicTaskMax * 2
    + 8 + 10
    + 8 + kPanicBtMax * 12 + (kPanicBtMax - 1)
    + 9 + kPanicElfMax + 1
    + 16
    + 15 + kPanicVersionMax + 1
    + 12 + 10
    + 1
    + 1;

inline size_t formatPanic(char* buf, size_t cap, const PanicSummary& p) {
  if (buf == nullptr || cap == 0) return 0;
  char name[kPanicTaskMax + 1];
  for (size_t i = 0; i < kPanicTaskMax; i++) {
    const unsigned char c = static_cast<unsigned char>(p.task[i]);
    name[i] = (c == 0 || (c >= 0x20 && c <= 0x7e)) ? static_cast<char>(c) : '?';
  }
  name[kPanicTaskMax] = 0;
  char task[kPanicTaskMax * 2 + 1];
  jsonEscape(name, task, sizeof(task));
  int n = snprintf(buf, cap, "\"panic\":{\"task\":\"%s\",\"pc\":\"0x%08lx\",\"bt\":[", task,
                   static_cast<unsigned long>(p.pc));
  size_t len = n > 0 ? static_cast<size_t>(n) : cap;
  const uint8_t depth = p.depth < kPanicBtMax ? p.depth : static_cast<uint8_t>(kPanicBtMax);
  for (uint8_t i = 0; i < depth && len < cap; i++) {
    n = snprintf(buf + len, cap - len, "%s\"0x%08lx\"", i ? "," : "", static_cast<unsigned long>(p.bt[i]));
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  char elf[kPanicElfMax + 1];
  size_t e = 0;
  for (; e < kPanicElfMax && p.elf[e] != 0 && isHexDigit(p.elf[e]); e++) elf[e] = p.elf[e];
  elf[e] = 0;
  if (len < cap) {
    n = snprintf(buf + len, cap - len, "],\"elf\":\"%s\"", elf);
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  if (p.image != PanicImage::Unknown && len < cap) {
    n = snprintf(buf + len, cap - len, ",\"reverted\":%s", p.image == PanicImage::Other ? "true" : "false");
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  char version[kPanicVersionMax + 1];
  size_t v = 0;
  for (; v < kPanicVersionMax && p.version[v] != 0; v++) {
    const unsigned char c = static_cast<unsigned char>(p.version[v]);
    version[v] = (c >= 0x20 && c <= 0x7e && c != '"' && c != '\\') ? static_cast<char>(c) : '?';
  }
  version[v] = 0;
  if (p.image == PanicImage::Other && v > 0 && len < cap) {
    n = snprintf(buf + len, cap - len, ",\"fw_version\":\"%s\"", version);
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  if (p.image == PanicImage::Other && p.build != 0 && len < cap) {
    n = snprintf(buf + len, cap - len, ",\"fw_build\":%lu", static_cast<unsigned long>(p.build));
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  if (len < cap) {
    n = snprintf(buf + len, cap - len, "}");
    len = n > 0 ? len + static_cast<size_t>(n) : cap;
  }
  if (len >= cap) { buf[0] = 0; return 0; }
  return len;
}

struct BootEvent {
  const char* reason;
  const char* fwVersion;
  uint32_t fwBuild;
  bool rollbackArmed;
  bool rollbackSupported;
  uint32_t minFreeHeap;
  const char* rollbackWhy;
  bool factoryData;
  const PanicSummary* panic;
};

constexpr size_t kBootEventMax = 512;

inline size_t formatBootEvent(char* buf, size_t cap, const BootEvent& e) {
  int n = snprintf(buf, cap,
                   "\"reason\":\"%s\",\"fw_version\":\"%s\",\"fw_build\":%u,\"rollback_armed\":%s,"
                   "\"rollback_supported\":%s,\"heap_min\":%u%s%s%s%s",
                   e.reason, e.fwVersion, static_cast<unsigned>(e.fwBuild), e.rollbackArmed ? "true" : "false",
                   e.rollbackSupported ? "true" : "false", static_cast<unsigned>(e.minFreeHeap),
                   e.rollbackWhy[0] ? ",\"rollback_why\":\"" : "", e.rollbackWhy, e.rollbackWhy[0] ? "\"" : "",
                   e.factoryData ? "" : ",\"factory_data\":false");
  if (n < 0 || static_cast<size_t>(n) >= cap) { buf[0] = 0; return 0; }
  size_t len = static_cast<size_t>(n);
  if (e.panic != nullptr && len + kPanicJsonMax < cap) {
    const size_t crash = formatPanic(buf + len + 1, cap - len - 1, *e.panic);
    buf[len] = crash ? ',' : 0;
    if (crash) len += 1 + crash;
  }
  return len;
}

constexpr uint8_t kBriMaxNone = 255;

inline bool validBriMax(long cap) { return cap >= 1 && cap <= 255; }

inline uint8_t capBri(uint8_t b, uint8_t cap) { return b > cap ? cap : b; }

inline bool capState(uint8_t& bri, uint8_t& briLast, uint8_t cap) {
  briLast = capBri(briLast, cap);
  if (bri <= cap) return false;
  bri = cap;
  return true;
}

constexpr size_t kHuidLen = 64;
constexpr size_t kHwRevLen = 6;

inline void macHex(const uint8_t mac[6], char* out, size_t cap) {
  if (out == nullptr || cap == 0) return;
  if (mac == nullptr || cap < 13) { out[0] = 0; return; }
  snprintf(out, cap, "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

inline bool validHuid(const char* s) {
  if (s == nullptr || strncmp(s, "PIXC_", 5) != 0) return false;
  const size_t n = strnlen(s, kHuidLen + 1);
  if (n < 6 || n > kHuidLen || s[n] != 0) return false;
  for (size_t i = 0; i < n; i++) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x21 || c > 0x7e || c == '"' || c == '\\') return false;
  }
  return true;
}

inline bool validHwRev(const char* s) {
  if (s == nullptr) return false;
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  return s[0] == 'H' && digit(s[1]) && digit(s[2]) && s[3] == '-' && s[4] >= 'A' && s[4] <= 'Z' &&
         digit(s[5]) && s[6] == 0;
}

constexpr uint32_t kSerialWindowMs = 10UL * 60 * 1000;
constexpr size_t kSerialLineMax = 160;

inline bool serialCommandsOpen(uint32_t uptimeMs, bool wifiConfigured) {
  return uptimeMs < kSerialWindowMs || !wifiConfigured;
}

class LineReader {
 public:
  bool feed(uint8_t b) {
    if (_done) { _len = 0; _bad = false; _done = false; }
    if (b == '\n' || b == '\r') {
      const bool ok = _len > 0 && !_bad;
      _buf[_len < kSerialLineMax ? _len : kSerialLineMax] = 0;
      if (ok) { _done = true; return true; }
      _len = 0;
      _bad = false;
      return false;
    }
    if (b < 0x20 || b > 0x7e || _len >= kSerialLineMax) { _bad = true; return false; }
    _buf[_len++] = static_cast<char>(b);
    return false;
  }
  const char* line() const { return _done ? _buf : ""; }
  void reset() { _len = 0; _bad = false; _done = false; _buf[0] = 0; }

 private:
  char _buf[kSerialLineMax + 1] = {};
  size_t _len = 0;
  bool _bad = false;
  bool _done = false;
};

enum class SerialCmd : uint8_t { NotPixc, Unknown, Info, Runcheck, Otacheck, OtacheckStatus, Download };

inline SerialCmd parseSerialCommand(const char* line, const char** arg, size_t* argLen) {
  if (arg) *arg = "";
  if (argLen) *argLen = 0;
  if (line == nullptr || strncmp(line, "pixc", 4) != 0 || (line[4] != ' ' && line[4] != 0)) return SerialCmd::NotPixc;
  const char* p = line + 4;
  while (*p == ' ') p++;
  const char* word = p;
  while (*p && *p != ' ') p++;
  const size_t n = static_cast<size_t>(p - word);
  while (*p == ' ') p++;
  const char* rest = p;
  const char* end = rest + strlen(rest);
  while (end > rest && end[-1] == ' ') end--;
  bool oneWord = true;
  for (const char* q = rest; q < end; q++) if (*q == ' ') oneWord = false;
  const bool none = end == rest;
  const auto is = [&](const char* w) { return strlen(w) == n && strncmp(word, w, n) == 0; };
  if (is("info")) return none ? SerialCmd::Info : SerialCmd::Unknown;
  if (is("runcheck")) return none ? SerialCmd::Runcheck : SerialCmd::Unknown;
  if (is("download")) return none ? SerialCmd::Download : SerialCmd::Unknown;
  if (is("otacheck")) {
    if (!oneWord) return SerialCmd::Unknown;
    if (static_cast<size_t>(end - rest) == 6 && strncmp(rest, "status", 6) == 0) return SerialCmd::OtacheckStatus;
    if (arg) *arg = rest;
    if (argLen) *argLen = static_cast<size_t>(end - rest);
    return SerialCmd::Otacheck;
  }
  return SerialCmd::Unknown;
}

inline int base64Decode(const char* in, size_t n, uint8_t* out, size_t cap) {
  if (in == nullptr || out == nullptr) return -1;
  size_t len = 0;
  while (len < n && in[len] != 0) len++;
  size_t pad = 0;
  while (len > 0 && in[len - 1] == '=') { len--; pad++; }
  if (pad > 2 || (pad > 0 && (len + pad) % 4 != 0) || len % 4 == 1) return -1;
  uint32_t acc = 0;
  int bits = 0;
  size_t o = 0;
  for (size_t i = 0; i < len; i++) {
    const char c = in[i];
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else return -1;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (o >= cap) return -1;
      out[o++] = static_cast<uint8_t>((acc >> bits) & 0xFF);
    }
  }
  return static_cast<int>(o);
}

inline bool wifiScanPasses(int networks, int bestRssi) {
  return networks > 0 && bestRssi >= -95 && bestRssi <= -10;
}

constexpr uint16_t kTestLeds = 300;
constexpr float kLedFpsMin = 60.0f;
constexpr float kLedFpsMax = 125.0f;
inline bool ledFpsPasses(float fps) { return fps >= kLedFpsMin && fps <= kLedFpsMax; }
inline float framesPerSecond(uint32_t frames, uint32_t us) {
  return us == 0 ? 0.0f : static_cast<float>(frames) * 1000000.0f / static_cast<float>(us);
}

inline int formatBootButtonJson(char* out, size_t cap, bool ready, bool level, bool allocated) {
  return snprintf(out, cap, "{\"ready\":%s,\"level\":%d,\"allocated\":%s}", ready ? "true" : "false", level ? 1 : 0,
                  allocated ? "true" : "false");
}

constexpr uint32_t kButtonIgnoreMs = 2000;
constexpr uint32_t kButtonHoldMs = 10000;
constexpr uint32_t kButtonMaxHoldMs = 30000;
constexpr uint32_t kButtonDebounceMs = 50;

enum class ButtonEvent : uint8_t { None, Toggle, Amber, Cancel, Reset };

class BootButton {
 public:
  ButtonEvent tick(uint32_t nowMs, bool pressed) {
    if (!_started) {
      if (nowMs < kButtonIgnoreMs) return ButtonEvent::None;
      _started = true;
      _raw = _level = pressed;
      _rawSince = _levelSince = nowMs;
    }
    if (pressed != _raw) { _raw = pressed; _rawSince = nowMs; }
    if (_raw != _level && nowMs - _rawSince >= kButtonDebounceMs) { _level = _raw; _levelSince = _rawSince; }
    switch (_phase) {
      case Phase::Wait:
        if (!_level) _phase = Phase::Idle;
        return ButtonEvent::None;
      case Phase::Idle:
        if (_level) { _phase = Phase::Held; _pressAt = _levelSince; }
        return ButtonEvent::None;
      case Phase::Held:
        if (!_level) {
          _phase = Phase::Idle;
          return _levelSince - _pressAt < kButtonHoldMs ? ButtonEvent::Toggle : ButtonEvent::None;
        }
        if (_raw && nowMs - _pressAt >= kButtonHoldMs) { _phase = Phase::Amber; return ButtonEvent::Amber; }
        return ButtonEvent::None;
      case Phase::Amber:
        if (!_level) {
          const uint32_t held = _levelSince - _pressAt;
          if (held >= kButtonHoldMs && held < kButtonMaxHoldMs) { _phase = Phase::Done; return ButtonEvent::Reset; }
          _phase = Phase::Idle;
          return ButtonEvent::Cancel;
        }
        if (_raw && nowMs - _pressAt >= kButtonMaxHoldMs) { _phase = Phase::Ignored; return ButtonEvent::Cancel; }
        return ButtonEvent::None;
      case Phase::Ignored:
        if (!_level) _phase = Phase::Idle;
        return ButtonEvent::None;
      case Phase::Done:
        return ButtonEvent::None;
    }
    return ButtonEvent::None;
  }

 private:
  enum class Phase : uint8_t { Wait, Idle, Held, Amber, Ignored, Done };
  Phase _phase = Phase::Wait;
  bool _started = false;
  bool _raw = false, _level = false;
  uint32_t _rawSince = 0, _levelSince = 0, _pressAt = 0;
};

enum class OtaPhase : uint8_t { None = 0, BootSpare = 1, Back = 2, Done = 3 };
enum class OtaStep : int8_t { NotRun = -1, Fail = 0, Ok = 1 };

constexpr size_t kOtaLabelMax = 16;
constexpr size_t kOtaErrorMax = 47;

struct OtaCheckState {
  uint8_t version = 1;
  OtaPhase phase = OtaPhase::None;
  OtaStep signature = OtaStep::NotRun;
  OtaStep copy = OtaStep::NotRun;
  OtaStep bootSpare = OtaStep::NotRun;
  OtaStep back = OtaStep::NotRun;
  uint8_t returns = 0;
  char orig[kOtaLabelMax + 1] = {};
  char spare[kOtaLabelMax + 1] = {};
  char error[kOtaErrorMax + 1] = {};

  bool ok() const {
    return signature == OtaStep::Ok && copy == OtaStep::Ok && bootSpare == OtaStep::Ok && back == OtaStep::Ok;
  }
  void fail(const char* why) {
    if (error[0] == 0 && why != nullptr) strncpy(error, why, kOtaErrorMax);
    error[kOtaErrorMax] = 0;
    phase = OtaPhase::Done;
  }
};

inline bool otaCheckStateValid(OtaCheckState& s) {
  const auto step = [](OtaStep v) { return v == OtaStep::NotRun || v == OtaStep::Fail || v == OtaStep::Ok; };
  s.orig[kOtaLabelMax] = 0;
  s.spare[kOtaLabelMax] = 0;
  s.error[kOtaErrorMax] = 0;
  return s.version == 1 && static_cast<uint8_t>(s.phase) <= static_cast<uint8_t>(OtaPhase::Done) &&
         step(s.signature) && step(s.copy) && step(s.bootSpare) && step(s.back) && s.returns <= 1;
}

enum class OtaBootAction : uint8_t { None, ReturnFromSpare, SetBootOriginal, Report };

inline OtaBootAction otaCheckOnBoot(OtaCheckState& s, const char* running) {
  if (s.phase != OtaPhase::BootSpare && s.phase != OtaPhase::Back) return OtaBootAction::None;
  const bool onOrig = running != nullptr && strcmp(running, s.orig) == 0;
  const bool onSpare = running != nullptr && strcmp(running, s.spare) == 0;
  if (s.phase == OtaPhase::BootSpare) {
    if (onSpare) {
      s.bootSpare = OtaStep::Ok;
      s.phase = OtaPhase::Back;
      return OtaBootAction::ReturnFromSpare;
    }
    s.bootSpare = OtaStep::Fail;
    s.fail(onOrig ? "the spare slot did not start" : "started from an unexpected slot");
    return OtaBootAction::Report;
  }
  if (onOrig) {
    s.back = OtaStep::Ok;
    s.phase = OtaPhase::Done;
    return OtaBootAction::Report;
  }
  if (onSpare && s.returns == 0) {
    s.returns = 1;
    return OtaBootAction::SetBootOriginal;
  }
  s.back = OtaStep::Fail;
  s.fail(onSpare ? "still on the spare slot" : "started from an unexpected slot");
  return OtaBootAction::Report;
}

inline size_t formatOtaCheckDone(char* buf, size_t cap, const OtaCheckState& s) {
  if (buf == nullptr || cap == 0) return 0;
  const auto v = [](OtaStep st) { return st == OtaStep::Ok ? "true" : st == OtaStep::Fail ? "false" : "null"; };
  char err[kOtaErrorMax * 6 + 1];
  jsonEscape(s.error, err, sizeof(err));
  const bool ok = s.ok();
  const int n = snprintf(buf, cap,
                         "{\"otacheck\":\"done\",\"ok\":%s,\"steps\":{\"signature\":%s,\"copy\":%s,\"boot_spare\":%s,"
                         "\"back\":%s}%s%s%s}",
                         ok ? "true" : "false", v(s.signature), v(s.copy), v(s.bootSpare), v(s.back),
                         (!ok && err[0]) ? ",\"error\":\"" : "", (!ok && err[0]) ? err : "", (!ok && err[0]) ? "\"" : "");
  if (n <= 0 || static_cast<size_t>(n) >= cap) { buf[0] = 0; return 0; }
  return static_cast<size_t>(n);
}

inline bool isLanKey(const char* s) {
  if (s == nullptr || strlen(s) != 32) return false;
  for (size_t i = 0; i < 32; i++) {
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  }
  return true;
}

enum class LanKeyStep : uint8_t { None, Ask, Confirm, Settled };

inline bool asksForLanKey(int provisionStatus, bool hadBrokerLogin, LanKeyStep step) {
  return provisionStatus == 401 && hadBrokerLogin && step == LanKeyStep::None;
}

inline LanKeyStep lanKeyStepAfter(LanKeyStep step, int httpStatus) {
  if (step == LanKeyStep::Confirm && (httpStatus == 204 || httpStatus == 200)) return LanKeyStep::Settled;
  if (step == LanKeyStep::Ask && httpStatus == 401) return LanKeyStep::Settled;
  return LanKeyStep::None;
}

}
