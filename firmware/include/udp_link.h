/**
 * @file udp_link.h
 * @brief UDP command receive and telemetry send on port 9050.
 *
 * All calls run from the Arduino loop. There is no second task.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "config.h"

/**
 * @brief Last accepted command and the counters reported in telemetry.
 */
struct UdpLinkState {
  /** @brief True after the first accepted command. */
  bool have_command = false;
  /** @brief Most recent accepted command, including its sequence number. */
  Command last_command{};
  /** @brief millis() when last_command was accepted. */
  uint32_t last_command_ms = 0;
  /** @brief Increments once per accepted command, including keepalives. */
  uint32_t command_gen = 0;
  /** @brief Host control-cycle counter copied from the last accepted command. */
  uint32_t control_loopback_fb = 0;
  /** @brief Dropped packets. Wraps at 16 bits. */
  uint16_t rx_crc_errors = 0;
  /** @brief FAULT_CMD_RANGE while the last accepted command was out of range. */
  uint16_t cmd_range_fault = 0;
};

bool udpLinkBegin();
void udpLinkPoll();
void udpLinkSendTelemetry(const Telemetry &pkt);
UdpLinkState udpLinkState();
