#include "wled.h"

#ifdef PIXC_MQTT_ESP_IDF

#include "pixc_mqtt_client.h"
#include "../usermods/pixc_connect_blink/pixc_https.h"
#include "../usermods/pixc_connect_blink/pixc_logic.h"
#include <esp_random.h>

static constexpr uint16_t kMqttsPort = 8883;
static constexpr uint16_t kMqttWssPort = 443;

extern bool pixcLoginThisBoot;

PixcMqttClient& PixcMqttClient::setServer(const char* host, uint16_t port) {
  if (_host != host || _port != port) {
    _host = host;
    _port = port;
    _dirty = true;
  }
  return *this;
}

PixcMqttClient& PixcMqttClient::setServer(IPAddress ip, uint16_t port) {
  return setServer(ip.toString().c_str(), port);
}

PixcMqttClient& PixcMqttClient::setClientId(const char* clientId) {
  if (_clientId != clientId) { _clientId = clientId; _dirty = true; }
  return *this;
}

PixcMqttClient& PixcMqttClient::setCredentials(const char* username, const char* password) {
  const char* u = username ? username : "";
  const char* p = password ? password : "";
  if (_user != u || _pass != p) {
    _user = u; _pass = p; _dirty = true; _loginRefusals = 0; _lastWasRefusal = false;
  }
  return *this;
}

PixcMqttClient& PixcMqttClient::setKeepAlive(uint16_t seconds) {
  if (_keepAlive != seconds) { _keepAlive = seconds; _dirty = true; }
  return *this;
}

PixcMqttClient& PixcMqttClient::setWill(const char* topic, uint8_t qos, bool retain,
                                        const char* payload) {
  const char* t = topic ? topic : "";
  const char* p = payload ? payload : "";
  if (_willTopic != t || _willPayload != p || _willQos != qos || _willRetain != retain) {
    _willTopic = t;
    _willPayload = p;
    _willQos = qos;
    _willRetain = retain;
    _dirty = true;
  }
  return *this;
}

namespace {
struct QueuedEvent {
  uint8_t kind;
  uint8_t qos;
  bool retain;
  bool dup;
  bool sessionPresent;
  uint16_t topicLen;
  uint32_t len, index, total;
  char buf[1];
};
constexpr uint8_t kEvConnected = 1, kEvDisconnected = 2, kEvData = 3;
constexpr UBaseType_t kQueueDepth = 24;
constexpr uint32_t kMaxMessage = 16384;
constexpr uint8_t kDrainPerLoop = 8;
constexpr uint32_t kBackoffBaseMs = 2000, kBackoffMaxMs = 300000;
}

void PixcMqttClient::eventHandler(void* handlerArgs, esp_event_base_t, int32_t, void* eventData) {
  auto* self = static_cast<PixcMqttClient*>(handlerArgs);
  auto event = static_cast<esp_mqtt_event_handle_t>(eventData);
  if (self != nullptr && event != nullptr) self->handle(event);
}

void PixcMqttClient::handle(esp_mqtt_event_handle_t event) {
  switch (event->event_id) {
    case MQTT_EVENT_CONNECTED:    enqueue(kEvConnected, event); break;
    case MQTT_EVENT_DISCONNECTED: enqueue(kEvDisconnected, event); break;
    case MQTT_EVENT_DATA: {
      if (event->topic_len > 0) {
        _lastTopic = String();
        _lastTopic.concat(event->topic, event->topic_len);
      }
      if (_lastTopic.length() == 0) break;
      if ((uint32_t)event->total_data_len > kMaxMessage) break;
      enqueue(kEvData, event);
      break;
    }
    case MQTT_EVENT_ERROR: {
      bool refused = false;
      if (event->error_handle != nullptr) {
        DEBUG_PRINTF("[ePixC] MQTT error type=%d tls=%d sock_errno=%d\n",
                     (int)event->error_handle->error_type,
                     (int)event->error_handle->esp_tls_last_esp_err,
                     (int)event->error_handle->esp_transport_sock_errno);
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED &&
            (event->error_handle->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME ||
             event->error_handle->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED)) {
          refused = true;
          if (_loginRefusals < 255) _loginRefusals = _loginRefusals + 1;
        }
      }
      _lastWasRefusal = refused;
      break;
    }
    default:
      break;
  }
}

bool PixcMqttClient::enqueue(uint8_t kind, esp_mqtt_event_handle_t event) {
  if (_events == nullptr) return false;
  const size_t topicLen = kind == kEvData ? _lastTopic.length() : 0;
  const size_t dataLen = kind == kEvData ? (size_t)event->data_len : 0;
  auto* ev = static_cast<QueuedEvent*>(malloc(sizeof(QueuedEvent) + topicLen + 1 + dataLen + 1));
  if (ev == nullptr) { _dropped = _dropped + 1; return false; }
  ev->kind = kind;
  ev->qos = (uint8_t)event->qos;
  ev->retain = event->retain;
  ev->dup = event->dup;
  ev->sessionPresent = event->session_present != 0;
  ev->topicLen = (uint16_t)topicLen;
  ev->len = (uint32_t)dataLen;
  ev->index = kind == kEvData ? (uint32_t)event->current_data_offset : 0;
  ev->total = kind == kEvData ? (uint32_t)event->total_data_len : 0;
  if (topicLen) memcpy(ev->buf, _lastTopic.c_str(), topicLen);
  ev->buf[topicLen] = 0;
  if (dataLen) memcpy(ev->buf + topicLen + 1, event->data, dataLen);
  ev->buf[topicLen + 1 + dataLen] = 0;
  const TickType_t wait = pdMS_TO_TICKS(kind == kEvData ? 20 : 50);
  if (xQueueSend(_events, &ev, wait) != pdTRUE) { free(ev); _dropped = _dropped + 1; return false; }
  return true;
}

void PixcMqttClient::scheduleReconnect() {
  const pixc::ReconnectWait w = pixc::mqttReconnectWait(_attempt, _lastWasRefusal, _loginRefusals,
                                                        kBackoffBaseMs, kBackoffMaxMs, esp_random());
  if (w.backoffStep && _attempt < 16) _attempt++;
  _reconnectDue = true;
  _nextAttemptAt = millis() + w.ms;
  DEBUG_PRINTF("[ePixC] MQTT reconnect in %u ms (attempt %u)\n", (unsigned)w.ms, (unsigned)_attempt);
}

void PixcMqttClient::loop() {
  if (_events != nullptr) {
    for (uint8_t n = 0; n < kDrainPerLoop; n++) {
      QueuedEvent* ev = nullptr;
      if (xQueueReceive(_events, &ev, 0) != pdTRUE || ev == nullptr) break;
      switch (ev->kind) {
        case kEvConnected:
          _connected = true;
          _attempt = 0;
          _loginRefusals = 0;
          _lastWasRefusal = false;
          _reconnectDue = false;
          if (_onConnect) _onConnect(ev->sessionPresent);
          break;
        case kEvDisconnected:
          _connected = false;
          if (_started) scheduleReconnect();
          break;
        case kEvData:
          if (ev->index == 0) {
            _rxTotal = ev->total;
            _rxNext = 0;
          }
          if (ev->total != _rxTotal || ev->index != _rxNext || ev->len > ev->total - ev->index) {
            _rxTotal = 0;
            _rxNext = UINT32_MAX;
            _dropped = _dropped + 1;
            break;
          }
          _rxNext += ev->len;
          if (_onMessage) {
            AsyncMqttClientMessageProperties props;
            props.qos = ev->qos;
            props.retain = ev->retain;
            props.dup = ev->dup;
            _onMessage(ev->buf, ev->buf + ev->topicLen + 1, props, ev->len, ev->index, ev->total);
          }
          break;
      }
      free(ev);
    }
  }
  switch (pixc::mqttDue(_client != nullptr, _started, _connected, _reconnectDue,
                        (int32_t)(millis() - _nextAttemptAt))) {
    case pixc::MqttDue::Start:
      _reconnectDue = false;
      if (!start()) scheduleReconnect();
      break;
    case pixc::MqttDue::Reconnect:
      if (esp_mqtt_client_reconnect(_client) == ESP_OK) _reconnectDue = false;
      else _nextAttemptAt = millis() + 1000;
      break;
    case pixc::MqttDue::Wait:
      break;
  }
}

bool PixcMqttClient::start() {
  if (_host.length() == 0) return false;
  if (_events == nullptr) {
    _events = xQueueCreate(kQueueDepth, sizeof(QueuedEvent*));
    if (_events == nullptr) return false;
  }

  esp_mqtt_client_config_t cfg = {};
  cfg.session.keepalive = _keepAlive;
  cfg.buffer.size = 2048;
  cfg.buffer.out_size = 4096;
  cfg.task.stack_size = 8192;
  cfg.network.disable_auto_reconnect = true;
  cfg.network.reconnect_timeout_ms = 1000;
  if (_clientId.length() > 0) cfg.credentials.client_id = _clientId.c_str();
  if (_user.length() > 0) cfg.credentials.username = _user.c_str();
  if (_pass.length() > 0) cfg.credentials.authentication.password = _pass.c_str();
  if (_willTopic.length() > 0) {
    cfg.session.last_will.topic = _willTopic.c_str();
    cfg.session.last_will.msg = _willPayload.c_str();
    cfg.session.last_will.qos = _willQos;
    cfg.session.last_will.retain = _willRetain ? 1 : 0;
  }
  String uri;
  if (_port == kMqttWssPort) {
    uri = String("wss://") + _host + ":" + String(_port) + "/mqtt";
    cfg.broker.address.uri = uri.c_str();
    cfg.broker.verification.crt_bundle_attach = pixcTlsAttach;
  } else if (_port == kMqttsPort) {
    cfg.broker.address.hostname = _host.c_str();
    cfg.broker.address.port = _port;
    cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
    cfg.broker.verification.crt_bundle_attach = pixcTlsAttach;
  } else {
#ifdef EPIXC_ALLOW_PLAINTEXT_MQTT
    cfg.broker.address.hostname = _host.c_str();
    cfg.broker.address.port = _port;
    cfg.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
#else
    DEBUG_PRINTF("[ePixC] MQTT refused: port %u is not TLS (443 or 8883)\n", (unsigned)_port);
    return false;
#endif
  }

  _client = esp_mqtt_client_init(&cfg);
  if (_client == nullptr) {
    DEBUG_PRINTLN(F("[ePixC] MQTT client refused its config"));
    return false;
  }
  if (esp_mqtt_client_register_event(_client, MQTT_EVENT_ANY, &PixcMqttClient::eventHandler, this) != ESP_OK ||
      esp_mqtt_client_start(_client) != ESP_OK) {
    esp_mqtt_client_destroy(_client);
    _client = nullptr;
    return false;
  }
  _dirty = false;
  _started = true;
  _reconnectDue = false;
  return true;
}

void PixcMqttClient::connect() {
  if (_client != nullptr && _dirty) {
    esp_mqtt_client_stop(_client);
    esp_mqtt_client_destroy(_client);
    _client = nullptr;
    _connected = false;
    _started = false;
    _lastWasRefusal = false;
    flushEvents();
  }
  if (_reconnectDue && (int32_t)(millis() - _nextAttemptAt) < 0) return;
  if (_client == nullptr) {
    if (!_bootJitterDone) {
      _bootJitterDone = true;
      const uint32_t jitter = pixc::bootJitterMs(pixcLoginThisBoot, esp_random());
      if (jitter > 0) {
        _reconnectDue = true;
        _nextAttemptAt = millis() + jitter;
        return;
      }
    }
    if (!start()) scheduleReconnect();
    return;
  }
  if (!_started) {
    _started = esp_mqtt_client_start(_client) == ESP_OK;
    return;
  }
}

void PixcMqttClient::disconnect(bool) {
  if (_client == nullptr || !_started) return;
  esp_mqtt_client_stop(_client);
  _connected = false;
  _started = false;
  _reconnectDue = false;
  flushEvents();
}

void PixcMqttClient::flushEvents() {
  if (_events == nullptr) return;
  void* ev = nullptr;
  while (xQueueReceive(_events, &ev, 0) == pdTRUE) free(ev);
}

uint16_t PixcMqttClient::publish(const char* topic, uint8_t qos, bool retain, const char* payload) {
  return publish(topic, qos, retain, payload, payload ? strlen(payload) : 0);
}

uint16_t PixcMqttClient::publish(const char* topic, uint8_t qos, bool retain, const char* payload,
                                 size_t length) {
  if (_client == nullptr || !_connected) return 0;
  int id = esp_mqtt_client_publish(_client, topic, payload, (int)length, qos, retain ? 1 : 0);
  return id < 0 ? 0 : (uint16_t)(id == 0 ? 1 : id);
}

uint16_t PixcMqttClient::subscribe(const char* topic, uint8_t qos) {
  if (_client == nullptr) return 0;
  int id = esp_mqtt_client_subscribe(_client, topic, qos);
  return id < 0 ? 0 : (uint16_t)(id == 0 ? 1 : id);
}

#endif
