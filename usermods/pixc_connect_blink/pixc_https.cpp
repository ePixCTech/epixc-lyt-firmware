#include "pixc_https.h"
#include "pixc_logic.h"
#include "pixc_roots.h"

#include <esp_http_client.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char* TAG = "epixc";

#ifndef PIXC_FW_BUILD
#define PIXC_FW_BUILD 0
#endif
static constexpr int64_t kTlsTimeFloor = static_cast<int64_t>(PIXC_FW_BUILD) * 60;

static int64_t x509Seconds(const mbedtls_x509_time& t) {
  return pixc::utcSeconds(t.year, t.mon, t.day, t.hour, t.min, t.sec);
}

static int pixcVerifyDates(void*, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
  if (crt == nullptr || flags == nullptr) return MBEDTLS_ERR_X509_BAD_INPUT_DATA;
  const pixc::CertTime v = pixc::certTimeVerdict(x509Seconds(crt->valid_from), x509Seconds(crt->valid_to),
                                                 static_cast<int64_t>(time(nullptr)), kTlsTimeFloor);
  if (v == pixc::CertTime::Ok) return 0;
  *flags |= v == pixc::CertTime::NotYetValid ? MBEDTLS_X509_BADCERT_FUTURE : MBEDTLS_X509_BADCERT_EXPIRED;
  ESP_LOGW(TAG, "TLS refused: certificate %d of the chain is %s (valid %04d-%02d-%02d to %04d-%02d-%02d)%s",
           depth, v == pixc::CertTime::NotYetValid ? "not valid yet" : "expired",
           crt->valid_from.year, crt->valid_from.mon, crt->valid_from.day,
           crt->valid_to.year, crt->valid_to.mon, crt->valid_to.day,
           pixc::clockTrusted(time(nullptr), kTlsTimeFloor) ? "" : " - before this firmware was built");
  return 0;
}

static mbedtls_x509_crt* s_roots = nullptr;

static mbedtls_x509_crt* pinnedRoots() {
  static StaticSemaphore_t lockBuf;
  static SemaphoreHandle_t lock = xSemaphoreCreateMutexStatic(&lockBuf);
  xSemaphoreTake(lock, portMAX_DELAY);
  if (s_roots == nullptr) {
    mbedtls_x509_crt* c = static_cast<mbedtls_x509_crt*>(calloc(1, sizeof(mbedtls_x509_crt)));
    if (c != nullptr) {
      mbedtls_x509_crt_init(c);
      const int ret = mbedtls_x509_crt_parse(c, reinterpret_cast<const unsigned char*>(PIXC_TRUSTED_ROOTS),
                                             sizeof(PIXC_TRUSTED_ROOTS));
      if (ret < 0) {
        ESP_LOGE(TAG, "pinned roots did not parse (-0x%x): every TLS connection is refused", -ret);
        mbedtls_x509_crt_free(c);
        free(c);
        c = nullptr;
      } else {
        if (ret > 0) ESP_LOGW(TAG, "%d pinned root(s) did not parse", ret);
        s_roots = c;
      }
    }
  }
  mbedtls_x509_crt* out = s_roots;
  xSemaphoreGive(lock);
  return out;
}

void pixcTlsBegin() { pinnedRoots(); }

esp_err_t pixcTlsAttach(void* sslConf) {
  mbedtls_ssl_config* conf = static_cast<mbedtls_ssl_config*>(sslConf);
  if (conf == nullptr) return ESP_ERR_INVALID_ARG;
  mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_REQUIRED);
  mbedtls_x509_crt* roots = pinnedRoots();
  if (roots == nullptr) return ESP_FAIL;
  mbedtls_ssl_conf_ca_chain(conf, roots, nullptr);
  mbedtls_ssl_conf_verify(conf, pixcVerifyDates, nullptr);
  return ESP_OK;
}

static bool pixcUrlAllowed(const char* url) {
  if (url == nullptr) return false;
#ifdef EPIXC_ALLOW_PLAINTEXT_PROVISION
  return true;
#else
  if (strncmp(url, "https://", 8) == 0) return true;
  ESP_LOGW(TAG, "refused: not an https:// URL");
  return false;
#endif
}

static void pixcHttpsConfigure(esp_http_client_config_t& cfg, const char* url, int timeoutMs) {
  cfg.url = url;
  cfg.crt_bundle_attach = pixcTlsAttach;
  cfg.timeout_ms = timeoutMs;
  cfg.disable_auto_redirect = true;
  cfg.method = HTTP_METHOD_GET;
}

int pixcHttpsGet(const char* url, char* out, size_t cap) {
  if (!pixcUrlAllowed(url) || out == nullptr || cap < 2) return -1;

  esp_http_client_config_t cfg = {};
  pixcHttpsConfigure(cfg, url, 8000);

  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (c == nullptr) return -1;

  int len = -1;
  const esp_err_t err = esp_http_client_open(c, 0);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "provisioning refused: TLS failed (%s) - certificate did not chain to any "
                  "pinned root or is out of date, or the host is unreachable", esp_err_to_name(err));
    esp_http_client_cleanup(c);
    return -1;
  }

  esp_http_client_fetch_headers(c);
  const int status = esp_http_client_get_status_code(c);
  if (status == 200) {
    const int n = esp_http_client_read(c, out, cap - 1);
    if (n > 0) {
      out[n] = 0;
      len = n;
    }
  } else {
    ESP_LOGW(TAG, "provisioning failed: HTTP %d", status);
  }

  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return len;
}

int pixcHttpsPostJson(const char* url, const char* body, char* out, size_t cap, int* outLen, int timeoutMs) {
  if (outLen != nullptr) *outLen = 0;
  if (out != nullptr && cap > 0) out[0] = 0;
  if (!pixcUrlAllowed(url) || body == nullptr) return 0;

  esp_http_client_config_t cfg = {};
  pixcHttpsConfigure(cfg, url, timeoutMs);
  cfg.method = HTTP_METHOD_POST;

  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (c == nullptr) return 0;
  esp_http_client_set_header(c, "Content-Type", "application/json");
  const int bodyLen = (int)strlen(body);
  if (esp_http_client_open(c, bodyLen) != ESP_OK) {
    ESP_LOGW(TAG, "provisioning refused: TLS failed - certificate did not chain to any pinned "
                  "root or is out of date, or the host is unreachable");
    esp_http_client_cleanup(c);
    return 0;
  }
  if (esp_http_client_write(c, body, bodyLen) != bodyLen) {
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return 0;
  }
  esp_http_client_fetch_headers(c);
  const int status = esp_http_client_get_status_code(c);
  if (out != nullptr && cap > 1) {
    int got = 0;
    while (got < (int)cap - 1) {
      const int n = esp_http_client_read(c, out + got, (int)cap - 1 - got);
      if (n <= 0) break;
      got += n;
    }
    out[got] = 0;
    if (outLen != nullptr) *outLen = got;
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return status;
}

struct PixcHttpsStream {
  esp_http_client_handle_t c;
};

PixcHttpsStream* pixcHttpsOpen(const char* url, int* outStatus, int* outLen, int timeoutMs) {
  if (outStatus != nullptr) *outStatus = 0;
  if (outLen != nullptr) *outLen = -1;
  if (!pixcUrlAllowed(url)) return nullptr;

  esp_http_client_config_t cfg = {};
  pixcHttpsConfigure(cfg, url, timeoutMs);

  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (c == nullptr) return nullptr;

  const esp_err_t err = esp_http_client_open(c, 0);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "download refused: TLS failed (%s) - certificate did not chain to any "
                  "pinned root or is out of date, or the host is unreachable", esp_err_to_name(err));
    esp_http_client_cleanup(c);
    return nullptr;
  }

  const int contentLen = esp_http_client_fetch_headers(c);
  const int status = esp_http_client_get_status_code(c);
  if (outStatus != nullptr) *outStatus = status;
  if (outLen != nullptr) *outLen = contentLen;

  if (status != 200) {
    ESP_LOGW(TAG, "download failed: HTTP %d", status);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return nullptr;
  }

  PixcHttpsStream* s = (PixcHttpsStream*)malloc(sizeof(PixcHttpsStream));
  if (s == nullptr) {
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return nullptr;
  }
  s->c = c;
  return s;
}

int pixcHttpsRead(PixcHttpsStream* s, uint8_t* buf, size_t cap) {
  if (s == nullptr || buf == nullptr || cap == 0) return -1;
  const int n = esp_http_client_read(s->c, (char*)buf, (int)cap);
  return n < 0 ? -1 : n;
}

bool pixcHttpsComplete(PixcHttpsStream* s) {
  return s != nullptr && esp_http_client_is_complete_data_received(s->c);
}

void pixcHttpsClose(PixcHttpsStream* s) {
  if (s == nullptr) return;
  esp_http_client_close(s->c);
  esp_http_client_cleanup(s->c);
  free(s);
}

int pixcHttpsGetBinary(const char* url, uint8_t* out, size_t cap, int timeoutMs) {
  if (out == nullptr || cap == 0) return -1;

  int contentLen = -1;
  PixcHttpsStream* s = pixcHttpsOpen(url, nullptr, &contentLen, timeoutMs);
  if (s == nullptr) return -1;

  if (contentLen > (int)cap) {
    ESP_LOGW(TAG, "signature too large: %d bytes, buffer is %u", contentLen, (unsigned)cap);
    pixcHttpsClose(s);
    return -1;
  }

  size_t got = 0;
  while (got < cap) {
    const int n = pixcHttpsRead(s, out + got, cap - got);
    if (n < 0) { pixcHttpsClose(s); return -1; }
    if (n == 0) break;
    got += (size_t)n;
  }

  const bool complete = pixcHttpsComplete(s);
  pixcHttpsClose(s);

  if (!complete || got == 0) return -1;
  if (contentLen >= 0 && got != (size_t)contentLen) return -1;
  return (int)got;
}
