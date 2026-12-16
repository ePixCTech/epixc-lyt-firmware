#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

void pixcRequestFactoryReset(const char* why);
bool pixcFactoryResetPending();

[[noreturn]] void pixcFactoryWipeNow();

void pixcRebootAfter(uint32_t ms);

void pixcBootCounterOnBoot();
void pixcDeviceLoop();

bool pixcFactoryApPsk(char* out, size_t cap);

int pixcBootButtonJson(char* out, size_t cap);
const char* pixcLiveLedDriver();

const char* pixcBootId();

extern uint8_t pixcBriMax;

bool pixcSetBriMax(int cap);

const char* pixcFactoryHuid();
const char* pixcFactoryHwRev();
const uint8_t* pixcBaseMac();

void pixcSerialListen(bool on);
bool pixcSerialListening();
bool pixcSerialFeed(uint8_t b);
const char* pixcSerialPoll();

struct PixcLedResult {
  bool ok;
  float fpsDt1, fpsDt2;
  uint32_t frameUs;
  const char* error;
  const char* driver;
};
PixcLedResult pixcLedTest();
inline bool pixcLedDriverOk(const char* driver) { return driver != nullptr && strcmp(driver, "BitBang") != 0; }

[[noreturn]] void pixcRestartToDownload();
