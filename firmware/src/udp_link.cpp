/**
 * @file udp_link.cpp
 * @brief Command decode, sequence check, and telemetry send.
 */

#include "udp_link.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <string.h>

namespace {

/** @brief Socket bound to @ref UDP_PORT. */
WiFiUDP g_udp;
/** @brief True after a successful bind. */
bool g_udpUp = false;
/** @brief True after at least one command has been accepted. */
bool g_havePeer = false;
/** @brief Address of the last accepted command. */
IPAddress g_peerIp;
/** @brief Port of the last accepted command. Telemetry is sent here. */
uint16_t g_peerPort = 0;
/** @brief Next telemetry sequence number. */
uint32_t g_telemSeq = 0;

/** @brief Accepted-command state copied into telemetry. */
UdpLinkState g_state{};

/** @brief Last settings mask that passed the 0x4F / voltage check. */
uint8_t g_lastValidSettings = DEFAULT_SETTINGS;
/** @brief Last auto-stop code that the roaster accepts. */
uint8_t g_lastValidAutoStop = 0;

/** @brief Count a packet that failed length, header, or CRC checks. */
void noteDrop() {
  g_state.rx_crc_errors++;
}

/** @brief True for the Roast-Tech auto-stop codes written into START byte 17. */
bool autoStopAllowed(uint8_t code) {
  return code == 0 || code == 6 || code == 7 || code == 8 || code == 9 || code == 16 ||
         code == 17;
}

/**
 * @brief True when @p settings uses only 0x4F bits and exactly one voltage bit.
 * @param settings Command settings mask.
 */
bool settingsMaskValid(uint8_t settings) {
  if ((settings & static_cast<uint8_t>(~SETTINGS_VALID_MASK)) != 0) {
    return false;
  }
  const uint8_t voltage = static_cast<uint8_t>(settings & SETTINGS_VOLTAGE_MASK);
  return voltage == 1 || voltage == 2 || voltage == 4;
}

/**
 * @brief True when @p seq is strictly newer than @p lastSeq, with uint32 wrap.
 * @param seq Sequence from the packet being considered.
 * @param lastSeq Sequence of the last accepted command.
 */
bool seqNewer(uint32_t seq, uint32_t lastSeq) {
  return static_cast<int32_t>(seq - lastSeq) > 0;
}

/**
 * @brief Read and accept at most one datagram.
 * @return False when the socket has nothing waiting. True when a datagram was consumed.
 */
bool pollOnePacket() {
  const int packetLen = g_udp.parsePacket();
  if (packetLen <= 0) {
    return false;
  }

  uint8_t buf[COMMAND_PACKET_LEN];
  const int n = g_udp.read(buf, sizeof(buf));
  if (n <= 0) {
    noteDrop();
    return true;
  }

  Command cmd{};
  if (!decode_command(buf, static_cast<size_t>(n), &cmd)) {
    noteDrop();
    return true;
  }

  bool rangeFault = false;
  if (cmd.mode > MODE_STOP) {
    rangeFault = true;
    cmd.mode = MODE_IDLE;
  }
  if (cmd.heat > HEAT_FAN_MAX) {
    rangeFault = true;
    cmd.heat = HEAT_FAN_MAX;
  }
  if (cmd.fan > HEAT_FAN_MAX) {
    rangeFault = true;
    cmd.fan = HEAT_FAN_MAX;
  }
  if (cmd.roast_min > MAX_ROAST_MIN) {
    rangeFault = true;
    cmd.roast_min = MAX_ROAST_MIN;
  }
  if (cmd.cool_min > MAX_COOL_MIN) {
    rangeFault = true;
    cmd.cool_min = MAX_COOL_MIN;
  }
  if (cmd.cool_fan > HEAT_FAN_MAX) {
    rangeFault = true;
    cmd.cool_fan = HEAT_FAN_MAX;
  }
  if (!autoStopAllowed(cmd.auto_stop_code)) {
    rangeFault = true;
    cmd.auto_stop_code = g_lastValidAutoStop;
  } else {
    g_lastValidAutoStop = cmd.auto_stop_code;
  }
  if (!settingsMaskValid(cmd.settings)) {
    rangeFault = true;
    cmd.settings = g_lastValidSettings;
  } else {
    g_lastValidSettings = cmd.settings;
  }

  const IPAddress ip = g_udp.remoteIP();
  const uint16_t port = g_udp.remotePort();
  const uint32_t now = millis();
  const bool peerChanged = g_havePeer && (ip != g_peerIp || port != g_peerPort);
  const bool idleReset = g_state.have_command && g_state.last_command_ms != 0 &&
                         (now - g_state.last_command_ms) >= SEQ_RESET_MS;
  const bool seqOk = !g_state.have_command || peerChanged || idleReset ||
                     seqNewer(cmd.seq, g_state.last_command.seq);
  if (!seqOk) {
    return true;
  }

  g_state.have_command = true;
  g_state.last_command = cmd;
  g_state.last_command_ms = now;
  g_state.command_gen++;
  g_state.control_loopback_fb = cmd.control_loopback_cmd;
  g_state.cmd_range_fault = rangeFault ? FAULT_CMD_RANGE : 0;

  g_peerIp = ip;
  g_peerPort = port;
  g_havePeer = true;
  return true;
}

}  // namespace

/**
 * @brief Bind @ref UDP_PORT.
 * @return True when listening.
 */
bool udpLinkBegin() {
  g_udpUp = g_udp.begin(UDP_PORT);
  if (g_udpUp) {
    Serial.printf("UDP listening on %u\n", UDP_PORT);
  } else {
    Serial.println("UDP bind failed");
  }
  return g_udpUp;
}

/** @brief Drain up to 32 waiting datagrams. */
void udpLinkPoll() {
  if (!g_udpUp) {
    if (WiFi.status() == WL_CONNECTED) {
      udpLinkBegin();
    }
    return;
  }

  for (uint8_t i = 0; i < 32; ++i) {
    if (!pollOnePacket()) {
      break;
    }
  }
}

/**
 * @brief Send telemetry to the last accepted host.
 * @param pkt Payload. Sequence is assigned here.
 */
void udpLinkSendTelemetry(const Telemetry &pkt) {
  if (!g_udpUp || !g_havePeer || WiFi.status() != WL_CONNECTED) {
    return;
  }

  Telemetry out = pkt;
  out.seq = g_telemSeq++;
  uint8_t buf[TELEMETRY_PACKET_LEN];
  if (encode_telemetry(out, buf, sizeof(buf)) != TELEMETRY_PACKET_LEN) {
    return;
  }

  g_udp.beginPacket(g_peerIp, g_peerPort);
  g_udp.write(buf, TELEMETRY_PACKET_LEN);
  g_udp.endPacket();
}

/** @brief Current accepted-command state. */
UdpLinkState udpLinkState() {
  return g_state;
}
