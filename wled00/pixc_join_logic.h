#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace pixc {
namespace join {

// Outcome of a test join started by the pairing POST. stateName() is what GET /json/pixc/pair reports.
enum class State : uint8_t { Idle, Testing, Ok, NoAp, Auth, Other };

// esp_wifi_types_generic.h (ESP-IDF v5.5, Arduino-ESP32 3.3): the disconnect reasons that name a cause.
constexpr uint8_t kReasonAuthExpire = 2;
constexpr uint8_t kReason4WayHandshakeTimeout = 15;
constexpr uint8_t kReason802_1xAuthFailed = 23;
constexpr uint8_t kReasonNoApFound = 201;
constexpr uint8_t kReasonAuthFail = 202;
constexpr uint8_t kReasonHandshakeTimeout = 204;

constexpr uint32_t kTestTimeoutMs = 30000;
constexpr uint32_t kCommitAfterOkMs = 20000;
constexpr uint32_t kCommitAfterServedMs = 5000;
constexpr size_t kMaxNetworks = 30;

inline State stateFromReason(uint8_t reason) {
  switch (reason) {
    case kReasonNoApFound: return State::NoAp;
    case kReasonAuthFail:
    case kReason4WayHandshakeTimeout:
    case kReasonHandshakeTimeout:
    case kReasonAuthExpire:
    case kReason802_1xAuthFailed: return State::Auth;
    default: return State::Other;
  }
}

inline const char* stateName(State s) {
  switch (s) {
    case State::Idle: return "idle";
    case State::Testing: return "testing";
    case State::Ok: return "ok";
    case State::NoAp: return "no_ap";
    case State::Auth: return "auth";
    default: return "other";
  }
}

// connected wins; otherwise the first disconnect decides; otherwise the attempt is still running until it times out.
inline State verdict(bool connected, bool failed, uint8_t reason, uint32_t elapsedMs) {
  if (connected) return State::Ok;
  if (failed) return stateFromReason(reason);
  if (elapsedMs >= kTestTimeoutMs) return State::Other;
  return State::Testing;
}

// Persist and reboot once the app has had 5 s to read "ok", or 20 s after "ok" for an app that left.
inline bool commitDue(uint32_t msSinceOk, bool okServed, uint32_t msSinceServed) {
  if (msSinceOk >= kCommitAfterOkMs) return true;
  return okServed && msSinceServed >= kCommitAfterServedMs;
}

struct ScanNet {
  char ssid[33];
  int16_t rssi;
  bool secure;
};

// Length of the UTF-8 sequence starting at s (0 if invalid). A NUL is never a continuation byte, so it stops the scan.
inline size_t utf8SeqLen(const char* s) {
  const uint8_t c = static_cast<uint8_t>(s[0]);
  size_t len;
  uint8_t lo = 0x80, hi = 0xBF;
  if (c >= 0xC2 && c <= 0xDF) len = 2;
  else if (c >= 0xE0 && c <= 0xEF) {
    len = 3;
    if (c == 0xE0) lo = 0xA0;
    if (c == 0xED) hi = 0x9F;
  } else if (c >= 0xF0 && c <= 0xF4) {
    len = 4;
    if (c == 0xF0) lo = 0x90;
    if (c == 0xF4) hi = 0x8F;
  } else return 0;
  for (size_t i = 1; i < len; i++) {
    const uint8_t b = static_cast<uint8_t>(s[i]);
    if (b < (i == 1 ? lo : 0x80) || b > (i == 1 ? hi : 0xBF)) return 0;
  }
  return len;
}

// In place: drop hidden (empty) names, keep the strongest entry per name, sort strongest first, cap the count.
// Returns how many entries nets[0..) now holds.
inline size_t shapeScan(ScanNet* nets, size_t n) {
  size_t m = 0;
  for (size_t i = 0; i < n; i++) {
    if (nets[i].ssid[0] == 0) continue;
    size_t k = 0;
    while (k < m && strcmp(nets[k].ssid, nets[i].ssid) != 0) k++;
    if (k < m) {
      if (nets[i].rssi > nets[k].rssi) nets[k] = nets[i];
      continue;
    }
    nets[m++] = nets[i];
  }
  for (size_t i = 1; i < m; i++) {
    const ScanNet v = nets[i];
    size_t j = i;
    for (; j > 0 && nets[j - 1].rssi < v.rssi; j--) nets[j] = nets[j - 1];
    nets[j] = v;
  }
  return m < kMaxNetworks ? m : kMaxNetworks;
}

namespace detail {

struct Writer {
  char* out;
  size_t cap;
  size_t len = 0;
  bool ok = true;

  void put(const char* s, size_t n) {
    if (!ok || cap == 0 || n >= cap - len) { ok = false; return; }
    memcpy(out + len, s, n);
    len += n;
  }
  void put(const char* s) { put(s, strlen(s)); }
  void putc(char c) { put(&c, 1); }
};

inline void putSsid(Writer& w, const char* s) {
  static const char kHex[] = "0123456789abcdef";
  for (const char* p = s; *p;) {
    const uint8_t c = static_cast<uint8_t>(*p);
    if (c == '"') { w.put("\\\""); p++; }
    else if (c == '\\') { w.put("\\\\"); p++; }
    else if (c < 0x20) {
      char e[6] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 15]};
      w.put(e, 6);
      p++;
    } else if (c < 0x80) { w.putc(static_cast<char>(c)); p++; }
    else {
      const size_t n = utf8SeqLen(p);
      if (n) { w.put(p, n); p += n; }
      else { w.put("\\ufffd"); p++; }
    }
  }
}

}  // namespace detail

// {"scanning":bool,"networks":[{"ssid":"..","rssi":-40,"secure":true},...]}. Returns the length, or 0 if it does not fit.
inline size_t networksJson(char* out, size_t cap, bool scanning, const ScanNet* nets, size_t n) {
  detail::Writer w{out, cap};
  w.put("{\"scanning\":");
  w.put(scanning ? "true" : "false");
  w.put(",\"networks\":[");
  for (size_t i = 0; i < n; i++) {
    if (i) w.putc(',');
    w.put("{\"ssid\":\"");
    detail::putSsid(w, nets[i].ssid);
    char num[48];
    snprintf(num, sizeof(num), "\",\"rssi\":%d,\"secure\":%s}", static_cast<int>(nets[i].rssi),
             nets[i].secure ? "true" : "false");
    w.put(num);
  }
  w.put("]}");
  if (!w.ok) return 0;
  out[w.len] = 0;
  return w.len;
}

}  // namespace join
}  // namespace pixc
