// Host tests for wled00/pixc_join_logic.h: the reason-to-state mapping of a pairing test join, its
// verdict and commit timing, and the Wi-Fi network list (shape, JSON, UTF-8). Run by test/pixc/run.sh.

#include <cstdio>
#include <cstring>
#include <string>

#include "pixc_join_logic.h"

#include "test_check.h"

using namespace pixc::join;

namespace {

ScanNet net(const char* ssid, int rssi, bool secure = true) {
  ScanNet n{};
  strlcpy(n.ssid, ssid, sizeof(n.ssid));
  n.rssi = static_cast<int16_t>(rssi);
  n.secure = secure;
  return n;
}

void testReasonMapping() {
  CHECK(stateFromReason(201) == State::NoAp);
  CHECK(stateFromReason(202) == State::Auth);
  CHECK(stateFromReason(15) == State::Auth);
  CHECK(stateFromReason(204) == State::Auth);
  CHECK(stateFromReason(2) == State::Auth);
  CHECK(stateFromReason(23) == State::Auth);
  CHECK(stateFromReason(203) == State::Other);  // association failed: not named as auth
  CHECK(stateFromReason(205) == State::Other);
  CHECK(stateFromReason(210) == State::Other);
  CHECK(stateFromReason(8) == State::Other);
  CHECK(stateFromReason(1) == State::Other);
  CHECK(stateFromReason(0) == State::Other);
}

void testNames() {
  CHECK(std::strcmp(stateName(State::Idle), "idle") == 0);
  CHECK(std::strcmp(stateName(State::Testing), "testing") == 0);
  CHECK(std::strcmp(stateName(State::Ok), "ok") == 0);
  CHECK(std::strcmp(stateName(State::NoAp), "no_ap") == 0);
  CHECK(std::strcmp(stateName(State::Auth), "auth") == 0);
  CHECK(std::strcmp(stateName(State::Other), "other") == 0);
}

void testVerdict() {
  CHECK(verdict(false, false, 0, 0) == State::Testing);
  CHECK(verdict(false, false, 0, 29999) == State::Testing);
  CHECK(verdict(false, false, 0, 30000) == State::Other);          // timeout
  CHECK(verdict(false, true, 201, 100) == State::NoAp);
  CHECK(verdict(false, true, 202, 100) == State::Auth);
  CHECK(verdict(false, true, 0, 100) == State::Other);             // disconnect without a reason
  CHECK(verdict(true, false, 0, 100) == State::Ok);
  CHECK(verdict(true, true, 202, 100) == State::Ok);               // connected wins over a stale failure
}

void testCommit() {
  CHECK(!commitDue(0, false, 0));
  CHECK(!commitDue(19999, false, 0));                  // not served: wait for the 20 s cap
  CHECK(commitDue(20000, false, 0));                   // an app that left: commit at the cap
  CHECK(!commitDue(19999, false, 19999));
  CHECK(!commitDue(1000, true, 0));
  CHECK(!commitDue(5999, true, 1000 - 1));             // served 4999 ms ago: still waiting
  CHECK(commitDue(5000, true, 5000));                     // served 5000 ms ago
  CHECK(commitDue(20000, true, 19999));                // cap wins even if just served
}

void testShapeScan() {
  ScanNet a[] = {net("", -30), net("Home", -70), net("Cafe", -40), net("", -20), net("Home", -50), net("Far", -90)};
  const size_t m = shapeScan(a, 6);
  CHECK(m == 3);
  CHECK(std::strcmp(a[0].ssid, "Cafe") == 0 && a[0].rssi == -40);
  CHECK(std::strcmp(a[1].ssid, "Home") == 0 && a[1].rssi == -50);   // strongest copy kept
  CHECK(std::strcmp(a[2].ssid, "Far") == 0);
  CHECK(shapeScan(a, 0) == 0);

  ScanNet many[50];
  for (int i = 0; i < 50; i++) {
    char name[12];
    snprintf(name, sizeof(name), "N%02d", i);
    many[i] = net(name, -i);
  }
  const size_t capped = shapeScan(many, 50);
  CHECK(capped == kMaxNetworks);
  CHECK(many[0].rssi == 0 && many[29].rssi == -29);   // the 30 strongest, in order
}

void testUtf8() {
  CHECK(utf8SeqLen("\xC3\xA9") == 2);
  CHECK(utf8SeqLen("\xE0\xA4\xA8") == 3);               // Devanagari
  CHECK(utf8SeqLen("\xF0\x90\x80\x80") == 4);
  CHECK(utf8SeqLen("\xC0\x80") == 0);                   // overlong
  CHECK(utf8SeqLen("\xE0\x80\x80") == 0);               // overlong 3-byte
  CHECK(utf8SeqLen("\xED\xA0\x80") == 0);               // surrogate
  CHECK(utf8SeqLen("\xF4\x90\x80\x80") == 0);           // above U+10FFFF
  CHECK(utf8SeqLen("\xE4\x41\x80") == 0);               // bad continuation
  CHECK(utf8SeqLen("\xE4\x80") == 0);                   // truncated: stops at NUL
  CHECK(utf8SeqLen("\xFF") == 0);
}

void testJson() {
  char buf[256];
  ScanNet one[] = {net("Home", -41, true), net("Open", -70, false)};
  const size_t len = networksJson(buf, sizeof(buf), false, one, 2);
  CHECK(len == std::strlen(buf));
  CHECK(std::string(buf) ==
        "{\"scanning\":false,\"networks\":[{\"ssid\":\"Home\",\"rssi\":-41,\"secure\":true},"
        "{\"ssid\":\"Open\",\"rssi\":-70,\"secure\":false}]}");

  const size_t empty = networksJson(buf, sizeof(buf), true, nullptr, 0);
  CHECK(std::string(buf) == "{\"scanning\":true,\"networks\":[]}");
  CHECK(empty == std::strlen(buf));

  ScanNet esc[] = {net("a\"b\\c\x01", -50), net("\xE0\xA4\xA8\xFF", -51)};
  networksJson(buf, sizeof(buf), false, esc, 2);
  CHECK(std::string(buf).find("\"ssid\":\"a\\\"b\\\\c\\u0001\"") != std::string::npos);
  CHECK(std::string(buf).find("\"ssid\":\"\xE0\xA4\xA8\\ufffd\"") != std::string::npos);

  char tiny[20];
  CHECK(networksJson(tiny, sizeof(tiny), true, one, 2) == 0);   // does not fit: 0, never a cut-off body
  CHECK(networksJson(buf, 0, true, nullptr, 0) == 0);
}

}  // namespace

void testJoinLogic() {
  testReasonMapping();
  testNames();
  testVerdict();
  testCommit();
  testShapeScan();
  testUtf8();
  testJson();
}
