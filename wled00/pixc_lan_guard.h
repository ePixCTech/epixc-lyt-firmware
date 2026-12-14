#pragma once

#include <stddef.h>
#include <stdint.h>

namespace pixc {

class PinGuard {
 public:
  explicit PinGuard(bool globalBudget = true, uint8_t freeFails = 0)
      : _globalBudget(globalBudget), _freeFails(freeFails) {}

  static constexpr uint64_t kBackoffBaseMs = 1000;
  static constexpr uint64_t kBackoffMaxMs = 60ULL * 60 * 1000;
  static constexpr uint64_t kForgetAfterMs = 24ULL * 60 * 60 * 1000;
  static constexpr uint8_t  kBudgetBurst = 16;
  static constexpr uint64_t kBudgetRefillMs = 15ULL * 60 * 1000;
  static constexpr uint64_t kEpochMs = 24ULL * 60 * 60 * 1000;
  static constexpr uint8_t  kSlots = 16;

  static uint8_t hostKey(uint32_t ip) { return static_cast<uint8_t>(ip >> 24); }

  bool mayTry(uint32_t ip, uint64_t now, uint64_t* retryAfterMs = nullptr) {
    tick(now);
    uint64_t wait = 0;
    const Slot* s = find(ip);
    if (s != nullptr && now < s->nextAt) wait = s->nextAt - now;
    if (wait == 0 && _globalBudget && _tokens == 0 && burned(ip)) {
      wait = kBudgetRefillMs - (now - _lastRefill);
    }
    if (retryAfterMs != nullptr) *retryAfterMs = wait;
    return wait == 0;
  }

  void onWrong(uint32_t ip, uint64_t now) {
    tick(now);
    if (_globalBudget) {
      if (_tokens > 0) _tokens--;
      burn(ip);
    }
    Slot* s = slotFor(ip, now);
    if (s == nullptr) return;
    if (s->fails < 60) s->fails++;
    s->lastAt = now;
    if (s->fails <= _freeFails) { s->nextAt = now; return; }
    const uint8_t over = static_cast<uint8_t>(s->fails - _freeFails);
    const uint8_t shift = over - 1 > 40 ? 40 : static_cast<uint8_t>(over - 1);
    uint64_t backoff = kBackoffBaseMs << shift;
    if (backoff > kBackoffMaxMs) backoff = kBackoffMaxMs;
    s->lastAt = now;
    s->nextAt = now + backoff;
  }

  void onRight(uint32_t ip) {
    Slot* s = findMutable(ip);
    if (s != nullptr) *s = Slot{};
  }

  uint8_t tokens() const { return _tokens; }

 private:
  struct Slot { uint32_t ip = 0; uint8_t fails = 0; uint64_t lastAt = 0; uint64_t nextAt = 0; };

  void tick(uint64_t now) {
    if (!_started) { _started = true; _lastRefill = now; _epochStart = now; }
    while (_tokens < kBudgetBurst && now - _lastRefill >= kBudgetRefillMs) {
      _tokens++;
      _lastRefill += kBudgetRefillMs;
    }
    if (_tokens == kBudgetBurst) _lastRefill = now;
    if (now - _epochStart >= kEpochMs) {
      for (uint8_t i = 0; i < sizeof(_burned) / sizeof(_burned[0]); i++) _burned[i] = 0;
      _epochStart = now;
    }
    for (uint8_t i = 0; i < kSlots; i++) {
      if (_slots[i].ip != 0 && now >= _slots[i].nextAt && now - _slots[i].lastAt >= kForgetAfterMs)
        _slots[i] = Slot{};
    }
  }

  bool burned(uint32_t ip) const { const uint8_t k = hostKey(ip); return (_burned[k >> 5] >> (k & 31)) & 1U; }
  void burn(uint32_t ip) { const uint8_t k = hostKey(ip); _burned[k >> 5] |= 1UL << (k & 31); }

  const Slot* find(uint32_t ip) const {
    for (uint8_t i = 0; i < kSlots; i++) if (_slots[i].ip == ip) return &_slots[i];
    return nullptr;
  }
  Slot* findMutable(uint32_t ip) {
    for (uint8_t i = 0; i < kSlots; i++) if (_slots[i].ip == ip) return &_slots[i];
    return nullptr;
  }

  Slot* slotFor(uint32_t ip, uint64_t now) {
    Slot* s = findMutable(ip);
    if (s != nullptr) return s;
    Slot* pick = nullptr;
    for (uint8_t i = 0; i < kSlots; i++) {
      if (_slots[i].ip == 0) { pick = &_slots[i]; break; }
      if (now >= _slots[i].nextAt && (pick == nullptr || _slots[i].lastAt < pick->lastAt)) pick = &_slots[i];
    }
    if (pick != nullptr) { *pick = Slot{}; pick->ip = ip; }
    return pick;
  }

  bool _globalBudget;
  uint8_t _freeFails;
  Slot _slots[kSlots];
  uint32_t _burned[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  uint8_t _tokens = kBudgetBurst;
  uint64_t _lastRefill = 0;
  uint64_t _epochStart = 0;
  bool _started = false;
};

}
