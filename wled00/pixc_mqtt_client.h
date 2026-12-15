#pragma once

#include <Arduino.h>
#include <IPAddress.h>
#include <mqtt_client.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <functional>

namespace pixc_net {
extern bool pixcLoginThisBoot;
}

struct AsyncMqttClientMessageProperties {
  uint8_t qos = 0;
  bool dup = false;
  bool retain = false;
};

class PixcMqttClient {
 public:
  using MessageCallback = std::function<void(char* topic, char* payload,
                                             AsyncMqttClientMessageProperties properties,
                                             size_t len, size_t index, size_t total)>;
  using ConnectCallback = std::function<void(bool sessionPresent)>;

  PixcMqttClient() = default;

  PixcMqttClient& onMessage(MessageCallback cb) { _onMessage = std::move(cb); return *this; }
  PixcMqttClient& onConnect(ConnectCallback cb) { _onConnect = std::move(cb); return *this; }

  PixcMqttClient& setServer(const char* host, uint16_t port);
  PixcMqttClient& setServer(IPAddress ip, uint16_t port);
  PixcMqttClient& setClientId(const char* clientId);
  PixcMqttClient& setCredentials(const char* username, const char* password);
  PixcMqttClient& setKeepAlive(uint16_t seconds);
  PixcMqttClient& setWill(const char* topic, uint8_t qos, bool retain, const char* payload);

  void connect();
  void disconnect(bool force = false);
  bool connected() const { return _connected; }
  uint8_t loginRefusals() const { return _loginRefusals; }

  void loop();

  uint16_t publish(const char* topic, uint8_t qos, bool retain, const char* payload);
  uint16_t publish(const char* topic, uint8_t qos, bool retain, const char* payload, size_t length);
  uint16_t subscribe(const char* topic, uint8_t qos);

  uint32_t dropped() const { return _dropped; }

 private:
  static void eventHandler(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData);
  void handle(esp_mqtt_event_handle_t event);
  bool start();

  bool enqueue(uint8_t kind, esp_mqtt_event_handle_t event);
  void scheduleReconnect();
  void flushEvents();

  esp_mqtt_client_handle_t _client = nullptr;
  QueueHandle_t _events = nullptr;
  bool _connected = false;
  volatile uint8_t _loginRefusals = 0;
  volatile bool _lastWasRefusal = false;
  uint8_t _attempt = 0;
  bool _reconnectDue = false;
  bool _bootJitterDone = false;
  uint32_t _nextAttemptAt = 0;
  volatile uint32_t _dropped = 0;
  uint32_t _rxTotal = 0;
  uint32_t _rxNext = 0;
  bool _started = false;
  bool _dirty = true;

  String _host;
  uint16_t _port = 1883;
  String _clientId;
  String _user;
  String _pass;
  String _willTopic;
  String _willPayload;
  uint8_t _willQos = 0;
  bool _willRetain = false;
  uint16_t _keepAlive = 60;

  String _lastTopic;

  MessageCallback _onMessage;
  ConnectCallback _onConnect;
};
