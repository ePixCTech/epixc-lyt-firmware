#pragma once

#define PIXC_OTA_PUBKEY_PEM \
  "-----BEGIN PUBLIC KEY-----\n" \
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE4T1/7RAZTWk+aH53Yaesy/BKOIf8\n" \
  "w4RNI/K8wjT2sUzxanGKDvHdEt4fNmI6DTCKSIqjXOEMvuYxw0vEsoQUVg==\n" \
  "-----END PUBLIC KEY-----\n"

#ifdef EPIXC_CI_TEST_ONLY_OTA_KEY
  #undef PIXC_OTA_PUBKEY_PEM
  #define PIXC_OTA_PUBKEY_PEM \
    "-----BEGIN PUBLIC KEY-----\n" \
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE+mwPzzuKWEmMljqq5sntR6nX3wS3\n" \
    "E6/+UCycr/U9YRws/PUkvebZQSyPW4QGubpauwqWDbbBVuE4e1zYvlfB0w==\n" \
    "-----END PUBLIC KEY-----\n"
#endif

#ifndef EPIXC_OTA_UNSIGNED_DEV_BUILD

namespace pixc_ota_key_guard {
  constexpr bool startsWith(const char* s, const char* prefix) {
    return *prefix == '\0' ? true
         : (*s != *prefix ? false : startsWith(s + 1, prefix + 1));
  }
}

static_assert(sizeof(PIXC_OTA_PUBKEY_PEM) > 1,
  "PIXC_OTA_PUBKEY_PEM is empty: this image could never accept an OTA update, and would only "
  "say so once it was installed on a device. Paste the PEM public half of the ePixC signing key "
  "into usermods/pixc_connect_blink/pixc_ota_pubkey.h. For a bench build that is not "
  "meant to take updates, build PixC_V1_dev or add -D EPIXC_OTA_UNSIGNED_DEV_BUILD.");

static_assert(sizeof(PIXC_OTA_PUBKEY_PEM) <= 1 ||
              pixc_ota_key_guard::startsWith(PIXC_OTA_PUBKEY_PEM, "-----BEGIN PUBLIC KEY-----"),
  "PIXC_OTA_PUBKEY_PEM is not an X.509 SubjectPublicKeyInfo PEM. mbedtls_pk_parse_public_key "
  "reads exactly that, and anything else fails as 'bad signing key' on the device rather than "
  "here. Use: openssl pkey -in ota.pem -pubout -outform PEM. A private key, a bare base64 DER "
  "blob, or a certificate will all land here.");

static_assert(sizeof(PIXC_OTA_PUBKEY_PEM) <= 1 ||
              (sizeof(PIXC_OTA_PUBKEY_PEM) >= 170 && sizeof(PIXC_OTA_PUBKEY_PEM) <= 220),
  "PIXC_OTA_PUBKEY_PEM is not the size of a P-256 public key PEM (~178 bytes). Either the paste "
  "is truncated, or this is not prime256v1 — and the curve is not negotiable: it is what the "
  "admin service signs with and what mbedTLS on the S3 can verify.");

#endif

