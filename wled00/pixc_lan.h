#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

#include "pixc_lan_auth.h"

class AsyncWebServer;
class AsyncWebServerRequest;
class AsyncWebServerResponse;

struct PixcReplySigner {
  bool active = false;
  char clientId[pixc::lan::kClientIdLen + 1] = "";
  uint32_t ctr = 0;
};

class PixcHashPrint : public Print {
 public:
  size_t write(uint8_t c) override { _s.update(&c, 1); return 1; }
  size_t write(const uint8_t* b, size_t n) override { _s.update(b, n); return n; }
  void hex(char out[65]) { uint8_t d[32]; _s.finish(d); pixc::lan::toHex(d, 32, out); }
 private:
  pixc::lan::Sha256 _s;
};

bool pixcPreAuthorise(AsyncWebServerRequest* request);

void pixcLanLoop();

bool pixcJoinTesting();
void pixcNetworksScanStart();

bool pixcConfigWriteDue();
bool pixcStateWriteAllowed(JsonObject root, uint32_t* retryMs);
void pixcSendLimitedSigned(AsyncWebServerRequest* request, const PixcReplySigner& signer, uint32_t retryMs);

bool pixcAuthorise(AsyncWebServerRequest* request, const uint8_t* body, size_t len, PixcReplySigner& out);

void pixcSignResponse(AsyncWebServerResponse* response, const PixcReplySigner& signer, const char* bodyHashHex);
void pixcSendSigned(AsyncWebServerRequest* request, const PixcReplySigner& signer, int code,
                    const char* contentType, const char* body);

void pixcLanBegin();

void pixcRegisterRoutes(AsyncWebServer& server);

bool pixcHandleAuthedPost(AsyncWebServerRequest* request, JsonObject root, const PixcReplySigner& signer);

void pixcSanitizeLanCfg(JsonObject root);

int pixcStageLanWifi(JsonObject root);

void pixcSanitizeState(JsonObject root, bool fromPreset);

bool pixcSetLanKey(const char* keyHex);
bool pixcLanKeyIs(const char* keyHex);
bool pixcIsKeyed();

void pixcSerializeSecrets(JsonObject root);
void pixcDeserializeSecrets(JsonObject root);

bool pixcRealtimeAllowed(uint32_t ip);

uint32_t pixcCallerIp(AsyncWebServerRequest* request);
