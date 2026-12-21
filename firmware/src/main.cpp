/**
 * @file main.cpp
 * @brief Arduino entry point for the SR900 bridge.
 *
 * The loop polls the button, Wi-Fi, UDP, BLE, and the command bridge, then
 * sends telemetry at @ref TELEMETRY_HZ. Nothing here runs on a second task.
 */

#include <Arduino.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#include "board.h"
#include "bridge.h"
#include "config.h"
#include "sr900_ble.h"
#include "udp_link.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Copy firmware/include/secrets.h.example to firmware/include/secrets.h and set WIFI_SSID / WIFI_PASSWORD"
#endif

namespace {

/** @brief millis() of the last Wi-Fi begin attempt. Zero until the first try. */
uint32_t g_lastWifiAttemptMs = 0;
/** @brief True after mDNS has been started for the current association. */
bool g_mdnsUp = false;
/** @brief millis() of the last LED blink toggle. */
uint32_t g_lastLedMs = 0;
/** @brief Current half of the blink pattern. */
bool g_ledOn = true;
/** @brief millis() of the last telemetry send. */
uint32_t g_lastTelemMs = 0;

/** @brief Join Wi-Fi and publish sr900-bridge.local once associated. */
void wifiEnsure() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!g_mdnsUp) {
      if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("sr900", "udp", UDP_PORT);
        g_mdnsUp = true;
        Serial.printf("mDNS %s.local IP %s\n", MDNS_HOSTNAME, WiFi.localIP().toString().c_str());
      }
    }
    return;
  }

  g_mdnsUp = false;
  const uint32_t now = millis();
  if (g_lastWifiAttemptMs != 0 && (now - g_lastWifiAttemptMs) < WIFI_RETRY_MS) {
    return;
  }
  g_lastWifiAttemptMs = now;
  Serial.printf("Wi-Fi connecting to %s\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

/** @brief Show Wi-Fi, BLE, and fault state on the RGB LED. */
void updateLed() {
  const uint32_t now = millis();
  if ((now - g_lastLedMs) >= LED_BLINK_MS) {
    g_lastLedMs = now;
    g_ledOn = !g_ledOn;
  }

  Telemetry pkt{};
  bridgeFillTelemetry(&pkt);
  if (pkt.fault_bits & (FAULT_WATCHDOG | FAULT_LOCAL_COOL | FAULT_TOKEN | FAULT_HANDSHAKE)) {
    boardSetLed(g_ledOn ? 32 : 0, 0, 0);
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    boardSetLed(g_ledOn ? 24 : 0, g_ledOn ? 16 : 0, 0);
    return;
  }
  switch (pkt.ble_state) {
    case BLE_STATE_SCANNING:
      boardSetLed(0, 0, g_ledOn ? 24 : 4);
      break;
    case BLE_STATE_CONNECTING:
      boardSetLed(0, g_ledOn ? 20 : 4, g_ledOn ? 20 : 4);
      break;
    case BLE_STATE_HANDSHAKE:
      boardSetLed(g_ledOn ? 20 : 4, 0, g_ledOn ? 20 : 4);
      break;
    case BLE_STATE_READY:
      boardSetLed(0, 24, 0);
      break;
    default:
      boardSetLed(8, 8, 8);
      break;
  }
}

/** @brief Send one telemetry packet when the @ref TELEMETRY_HZ interval has elapsed. */
void sendTelemetryIfDue() {
  const uint32_t now = millis();
  if ((now - g_lastTelemMs) < (1000u / TELEMETRY_HZ)) {
    return;
  }
  g_lastTelemMs = now;
  Telemetry pkt{};
  bridgeFillTelemetry(&pkt);
  udpLinkSendTelemetry(pkt);
}

}  // namespace

/** @brief Start serial, the board, Wi-Fi, BLE, and UDP. */
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("SR900 bridge boot");

  boardBegin();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  wifiEnsure();

  g_sr900.begin();
  udpLinkBegin();
  bridgeBegin();
}

/** @brief One pass of button, network, roaster, LED, and telemetry. */
void loop() {
  boardPollButton();
  if (boardButtonPressed()) {
    bridgeRequestLocalCool();
  }
  wifiEnsure();
  udpLinkPoll();
  g_sr900.loop();
  bridgeLoop();
  updateLed();
  sendTelemetryIfDue();
  delay(1);
}
