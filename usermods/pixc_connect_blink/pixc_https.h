#pragma once

#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

esp_err_t pixcTlsAttach(void* sslConf);

void pixcTlsBegin();

int pixcHttpsGet(const char* url, char* out, size_t cap);

int pixcHttpsPostJson(const char* url, const char* body, char* out, size_t cap, int* outLen, int timeoutMs);

struct PixcHttpsStream;

PixcHttpsStream* pixcHttpsOpen(const char* url, int* outStatus, int* outLen, int timeoutMs);

int pixcHttpsRead(PixcHttpsStream* s, uint8_t* buf, size_t cap);

bool pixcHttpsComplete(PixcHttpsStream* s);

void pixcHttpsClose(PixcHttpsStream* s);

int pixcHttpsGetBinary(const char* url, uint8_t* out, size_t cap, int timeoutMs);
