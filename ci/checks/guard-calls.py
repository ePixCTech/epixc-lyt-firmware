#!/usr/bin/env python3
import re, sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else "."
BLINK = "usermods/pixc_connect_blink/pixc_connect_blink.cpp"
HTTPS = "usermods/pixc_connect_blink/pixc_https.cpp"
LAN = "wled00/pixc_lan.cpp"
SERVER = "wled00/wled_server.cpp"
CAP = "if (bri > pixcBriMax) bri = pixcBriMax;"

GUARDS = [
    ("update signature", BLINK, "const char* verifySignatureBytes(", [
        "rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig, sigLen);",
        "return rc == 0 ? nullptr : pixc::ota_fail::kSigMismatch;"]),
    ("update signature", BLINK, "const char* verifySignature(", [
        "if (got <= 0) return pixc::ota_fail::kSigDownload;",
        "return verifySignatureBytes(sig, (size_t)got, digest);"]),
    ("update signature and hash", BLINK, "void doOta(", [
        "if (mbedtls_sha256_update(&sha, buf, n) != 0) { ok = false;",
        "if (mbedtls_sha256_finish(&sha, digest) != 0 && ok) { ok = false;",
        "failMsg = pixc::otaImageFault(failMsg, j.sha256, digest, desc, PIXC_FW_BUILD, securityFloor,"
        " [&j](const uint8_t* d) { return verifySignature(j.sigUrl, d); });",
        "if (failMsg != nullptr) { Update.abort();", "return; }", "Update.end(true)"]),
    ("update host", BLINK, "void stageOta(", [
        "const char* fault = pixc::otaCommandFault(fits, job.url, job.sigUrl, job.sha256, job.version, PIXC_OTA_URL_PREFIX);",
        "if (fault != nullptr) {", "return; }", "pixc_net::submit(job)"]),
    ("cloud reset flag", BLINK, "void factoryReset(", [
        "if (deserializeJson(doc, payload)) return;", "if (!pixc::resetConfirmed(doc)) {", "return; }",
        'pixcRequestFactoryReset("cloud");']),
    ("rollback", BLINK, "void checkImageHealth(", [
        "h.wasOnline = _wasOnline;", "h.brokerReached = _brokerReached;",
        "const pixc::ImageVerdict v = pixc::imageVerdict(h);",
        "if (v == pixc::ImageVerdict::Confirm) { confirmImageIfPending(); return; }",
        "if (v == pixc::ImageVerdict::Wait) return;",
        "reportRollback(pixc::imageFault(h), h.freeHeap);",
        "esp_ota_mark_app_invalid_rollback_and_reboot();"]),
    ("rollback", BLINK, "void loop() override", ["checkImageHealth();"]),
    ("rollback", BLINK, "void setup() override", ["_wasOnline = haveBrokerLogin();"]),
    ("rollback", BLINK, "void onMqttConnect(", ["_brokerReached = true;"]),
    ("TLS", HTTPS, "esp_err_t pixcTlsAttach(", [
        "mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_REQUIRED);",
        "if (roots == nullptr) return ESP_FAIL;",
        "mbedtls_ssl_conf_ca_chain(conf, roots, nullptr);",
        "mbedtls_ssl_conf_verify(conf, pixcVerifyDates, nullptr);"]),
    ("TLS", HTTPS, "static int pixcVerifyDates(", [
        "if (v == pixc::CertTime::Ok) return 0;", "*flags |= v == pixc::CertTime::NotYetValid"]),
    ("TLS", HTTPS, "static void pixcHttpsConfigure(", ["cfg.crt_bundle_attach = pixcTlsAttach;", "cfg.disable_auto_redirect = true;"]),
    ("TLS", "wled00/pixc_mqtt_client.cpp", "bool PixcMqttClient::start(", [
        'uri = String("wss://")', "cfg.broker.verification.crt_bundle_attach = pixcTlsAttach;",
        "MQTT_TRANSPORT_OVER_SSL;", "cfg.broker.verification.crt_bundle_attach = pixcTlsAttach;",
        "#else", "return false; #endif"]),
    ("LAN refusal", LAN, "bool pixcAuthorise(", [
        "v = pixc::lan::verify(", "if (v == pixc::lan::Verdict::Ok) {", "return true; }",
        "if (v == pixc::lan::Verdict::Unauthorised) authGuard.onWrong(ip, nowMs64());",
        "sendError(request, 401, pixc::lan::verdictCode(v)); return false;"]),
    ("LAN refusal", SERVER, "server.on(FPSTR(_json), HTTP_GET,", [
        "#ifdef PIXC_LAN_AUTH", "if (!pixcPreAuthorise(request)) return;",
        "if (!pixcAuthorise(request, nullptr, 0, signer)) { releaseJSONBufferLock(); return; }",
        "serveJson(request, &signer, true); return; #endif"]),
    ("LAN refusal", SERVER, "new AsyncCallbackJsonWebHandler(FPSTR(_json),", [
        "#ifdef PIXC_LAN_AUTH", "if (!pixcPreAuthorise(request)) return;", "#ifdef PIXC_LAN_AUTH",
        "if (!pixcAuthorise(request, static_cast<const uint8_t*>(request->_tempObject), request->contentLength(), signer))"
        " { releaseJSONBufferLock(); return; } #endif",
        "deserializeState(root)"]),
    ("pairing", LAN, "bool pairReachable(", ["{ return pixc::lan::pairAllowed(apActive, pixcCallerIp(request)); }"]),
    ("pairing", LAN, "void handlePairGet(", ["{ if (!pairReachable(request)) { request->send(404); return; }"]),
    ("pairing", LAN, "void handleNetworksGet(", ["{ if (!pairReachable(request)) { request->send(404); return; }"]),
    ("pairing", LAN, "void handlePairPost(", ["{ if (!pairReachable(request)) { request->send(404); return; }"]),
    ("brightness limit", "wled00/json.cpp", "bool deserializeState(", [
        'getVal(root["bri"], bri);', "#ifdef PIXC_LAN_AUTH " + CAP + " #endif", "toggleOnOff();"]),
    ("brightness limit", "wled00/led.cpp", "void stateUpdated(", ["#ifdef PIXC_LAN_AUTH " + CAP + " #endif"]),
    ("brightness limit", "wled00/led.cpp", "uint16_t scaledBri16(", [
        "#ifdef PIXC_LAN_AUTH if (val > ((uint32_t)pixcBriMax << 8)) val = (uint32_t)pixcBriMax << 8; #endif"]),
    ("brightness limit", "wled00/FX_fcn.cpp", "void WS2812FX::setBrightness16(", [
        "#ifdef PIXC_LAN_AUTH if (b > ((uint16_t)pixcBriMax << 8)) b = (uint16_t)pixcBriMax << 8; #endif"]),
]


def body(path, head):
    src = re.sub(r"/\*.*?\*/", " ", open(f"{ROOT}/{path}").read(), flags=re.S)
    src = re.sub(r"(?m)(?<![:\"])//.*$", "", src)
    at = src.find(head)
    if at < 0:
        return None
    start = src.find("{", at)
    depth = 0
    for i in range(start, len(src)):
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        if depth == 0:
            return " ".join(src[start:i + 1].split())
    return None


bad = []
for guard, path, head, calls in GUARDS:
    text = body(path, head)
    if text is None:
        bad.append(f"{guard}: {path} has no {head}")
        continue
    if re.search(r"# ?if (0|false)\b", text):
        bad.append(f"{guard}: {path}: {head} has a switched-off part")
    at = 0
    for call in calls:
        found = text.find(call, at)
        if found < 0:
            bad.append(f"{guard}: {path}: {head} no longer has, in order: {call}")
            break
        at = found + len(call)
if bad:
    sys.exit("\n".join("error: " + b for b in bad))
print(f"{len({g[0] for g in GUARDS})} safety guards are still called in the device code ({len(GUARDS)} places)")
