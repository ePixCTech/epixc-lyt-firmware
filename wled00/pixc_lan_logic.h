#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pixc_lan_auth.h"

namespace pixc {
namespace lan {

inline bool unreserved(const char* s, bool path) {
  if (s == nullptr) return true;
  for (; *s; s++) {
    const char c = *s;
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (alnum || c == '-' || c == '.' || c == '_' || c == '~' || (path && c == '/')) continue;
    return false;
  }
  return true;
}

struct QueryParam {
  const char* name;
  const char* value;
  bool skip;
};

template <class Str, class GetParam>
bool buildPathAndQuery(Str& out, const char* path, size_t nParams, GetParam get) {
  if (path == nullptr || !unreserved(path, true)) return false;
  out = path;
  bool first = true;
  for (size_t i = 0; i < nParams; i++) {
    const QueryParam p = get(i);
    if (p.skip) continue;
    if (!unreserved(p.name, false) || !unreserved(p.value, false)) return false;
    out += first ? '?' : '&';
    first = false;
    out += p.name ? p.name : "";
    out += '=';
    out += p.value ? p.value : "";
  }
  return true;
}

constexpr size_t kPairBodyMax = 1024;
constexpr size_t kDevKeyHexLen = 64;

inline bool onHotspotSubnet(uint32_t ip) {
  return (ip & 0x00FFFFFFu) == (4u | (3u << 8) | (2u << 16));
}

inline bool pairAllowed(bool hotspotUp, uint32_t callerIp) { return hotspotUp && onHotspotSubnet(callerIp); }

struct CaptiveProbe { const char* path; uint16_t status; const char* type; const char* body; };

// OS connectivity probes, answered with the OS success reply in setup mode so no sign-in sheet opens.
inline constexpr CaptiveProbe kCaptiveProbes[] = {
  {"/hotspot-detect.html", 200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>"},
  {"/library/test/success.html", 200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>"},
  {"/generate_204", 204, "text/plain", ""},
  {"/gen_204", 204, "text/plain", ""},
  {"/connecttest.txt", 200, "text/plain", "Microsoft Connect Test"},
  {"/ncsi.txt", 200, "text/plain", "Microsoft NCSI"},
  {"/success.txt", 200, "text/plain", "success\n"},
};

inline const CaptiveProbe* captiveProbe(const char* path) {
  if (path == nullptr) return nullptr;
  for (const CaptiveProbe& p : kCaptiveProbes)
    if (strcmp(p.path, path) == 0) return &p;
  return nullptr;
}

inline bool pairBodySizeOk(size_t len) { return len > 0 && len <= kPairBodyMax; }

inline bool validPairBody(const char* ssid, const char* psk, const char* kDev, const char* kLan) {
  if (ssid == nullptr || psk == nullptr || kDev == nullptr || kLan == nullptr) return false;
  const size_t ssidLen = strlen(ssid);
  if (ssidLen == 0 || ssidLen > 32) return false;
  if (!validPsk(psk, strlen(psk))) return false;
  return isLowerHex(kDev, kDevKeyHexLen) && isLowerHex(kLan, kKeyHexLen);
}

inline bool pairConflicts(bool keyed, const char* storedLan, const char* storedDev,
                          const char* kLan, const char* kDev) {
  if (!keyed) return false;
  const bool lanOk = equalConstTime(storedLan, kLan, kKeyHexLen);
  const bool devOk = equalConstTime(storedDev, kDev, kDevKeyHexLen);
  return !(lanOk && devOk);
}

class LeaseTable {
 public:
  static constexpr uint8_t kSlots = 4;
  static constexpr uint16_t kMaxS = 120;

  void grant(uint32_t ip, int wantS, uint32_t now) {
    if (ip == 0) return;
    const uint16_t secs = wantS <= 0 ? 0 : (wantS > kMaxS ? kMaxS : static_cast<uint16_t>(wantS));
    uint8_t slot = 0;
    for (uint8_t i = 0; i < kSlots; i++) {
      if (_l[i].ip == ip) { slot = i; break; }
      if (_l[i].ip == 0 || !live(i, now)) slot = i;
      else if (_l[slot].ip != 0 && live(slot, now) &&
               static_cast<int32_t>(_l[i].until - _l[slot].until) < 0) slot = i;
    }
    if (secs == 0) { if (_l[slot].ip == ip) _l[slot].ip = 0; return; }
    _l[slot].ip = ip;
    _l[slot].until = now + secs * 1000u;
  }

  bool allowed(uint32_t ip, uint32_t now) const {
    if (ip == 0) return false;
    for (uint8_t i = 0; i < kSlots; i++) if (_l[i].ip == ip && live(i, now)) return true;
    return false;
  }

 private:
  bool live(uint8_t i, uint32_t now) const { return static_cast<int32_t>(now - _l[i].until) < 0; }
  struct Lease { uint32_t ip; uint32_t until; };
  Lease _l[kSlots] = {};
};

template <class Obj>
void sanitizeLanCfg(Obj root) {
  root.remove("if");
  root.remove("ap");
  root.remove("ota");
  root.remove("pin");
  root.remove("pixc");
  Obj um = root["um"];
  if (!um.isNull()) um.remove("PixcConnect");
  Obj hw = root["hw"];
  if (!hw.isNull()) {
    hw.remove("btn");
    hw.remove("relay");
    hw.remove("ir");
  }
}

struct WifiNet {
  char ssid[33];
  char psk[65];
};

template <class Arr>
size_t mergeWifiList(Arr ins, const WifiNet* saved, size_t savedCount, WifiNet* out, size_t maxNets) {
  const size_t n = ins.size();
  if (n == 0 || n > maxNets) return 0;
  size_t i = 0;
  for (auto e : ins) {
    const char* ssid = e["ssid"].template as<const char*>();
    const size_t ssidLen = ssid ? strlen(ssid) : 0;
    if (ssidLen == 0 || ssidLen > 32) return 0;
    memcpy(out[i].ssid, ssid, ssidLen + 1);
    if (e.containsKey("psk")) {
      const char* psk = e["psk"].template as<const char*>();
      if (psk == nullptr || !validPsk(psk, strlen(psk))) return 0;
      memcpy(out[i].psk, psk, strlen(psk) + 1);
    } else {
      const WifiNet* kept = nullptr;
      if (i < savedCount && strcmp(saved[i].ssid, ssid) == 0) kept = &saved[i];
      for (size_t j = 0; kept == nullptr && j < savedCount; j++) {
        if (strcmp(saved[j].ssid, ssid) == 0) kept = &saved[j];
      }
      if (kept == nullptr) return 0;
      memcpy(out[i].psk, kept->psk, sizeof(out[i].psk));
    }
    i++;
  }
  return n;
}

template <class Obj>
void sanitizeState(Obj root, bool fromPreset) {
  root.remove("win");
  Obj udpn = root["udpn"];
  if (!udpn.isNull()) {
    udpn.remove("send");
    udpn.remove("sgrp");
    udpn.remove("rgrp");
  }
  if (fromPreset) {
    root.remove("rb");
    root.remove("psave");
    root.remove("pdel");
    root.remove("rmcpal");
  }
}

class WriteBudget {
 public:
  WriteBudget(uint8_t burst, uint32_t refillMs) : _burst(burst), _refillMs(refillMs), _tokens(burst) {}

  bool take(uint64_t now, uint64_t* waitMs = nullptr) {
    tick(now);
    if (_tokens > 0) {
      _tokens--;
      if (waitMs != nullptr) *waitMs = 0;
      return true;
    }
    if (waitMs != nullptr) *waitMs = _refillMs - (now - _lastRefill);
    return false;
  }
  uint8_t tokens(uint64_t now) { tick(now); return _tokens; }

 private:
  void tick(uint64_t now) {
    if (!_started) { _started = true; _lastRefill = now; }
    if (now < _lastRefill) _lastRefill = now;
    while (_tokens < _burst && now - _lastRefill >= _refillMs) {
      _tokens++;
      _lastRefill += _refillMs;
    }
    if (_tokens == _burst) _lastRefill = now;
  }
  uint8_t _burst;
  uint32_t _refillMs;
  uint8_t _tokens;
  uint64_t _lastRefill = 0;
  bool _started = false;
};

constexpr uint8_t kCfgWriteBurst = 3;
constexpr uint32_t kCfgWriteRefillMs = 30000;
constexpr uint8_t kPresetWriteBurst = 5;
constexpr uint32_t kPresetWriteRefillMs = 30000;

template <class Obj>
bool persistsState(Obj root) {
  const uint8_t save = root["psave"].template as<uint8_t>();
  const uint8_t del = root["pdel"].template as<uint8_t>();
  if (save > 0 && save < 251) return true;
  if (del > 0 && del < 251) return true;
  return root.containsKey("rmcpal");
}

enum class BodyRoute : uint8_t { Normal, SignedWrite, Discard };
constexpr size_t kJsonBodyMax = 16384;

inline bool asciiEqualNoCase(const char* a, const char* b) {
  for (; *a && *b; a++, b++) {
    char x = *a, y = *b;
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return *a == *b;
}

inline BodyRoute classifyBody(bool writeMethod, const char* url, const char* contentType,
                              size_t contentLength, bool multipart) {
  if (contentLength == 0 || url == nullptr) return BodyRoute::Normal;
  const char* ct = contentType ? contentType : "";
  if (multipart || strncmp(ct, "application/x-www-form-urlencoded", 33) == 0 || strcmp(ct, "text/plain") == 0)
    return BodyRoute::Discard;
  const bool jsonPath = strcmp(url, "/json") == 0 || strncmp(url, "/json/", 6) == 0;
  const bool pairPath = strcmp(url, "/json/pixc/pair") == 0 || strncmp(url, "/json/pixc/pair/", 16) == 0;
  if (!writeMethod || !jsonPath || pairPath || !asciiEqualNoCase(ct, "application/json") ||
      contentLength >= kJsonBodyMax)
    return BodyRoute::Normal;
  return BodyRoute::SignedWrite;
}

}
}
