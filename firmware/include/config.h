/**
 * @file config.h
 * @brief Rates, pins, modes, and fault bits shared by the bridge firmware.
 *
 * Packet layout lives in protocol_generated.h. Behavior is described in
 * docs/protocol.md.
 */

#pragma once

#include <stdint.h>

#include "protocol_generated.h"

#ifndef TELEMETRY_HZ
/** @brief Telemetry packets per second. Commands run at half this rate. */
#define TELEMETRY_HZ 100
#endif

static_assert(TELEMETRY_HZ >= 2 && (TELEMETRY_HZ % 2) == 0,
              "TELEMETRY_HZ must be an even number of at least 2");

/** @brief Expected host command rate, half of @ref TELEMETRY_HZ. */
static constexpr uint16_t COMMAND_HZ = TELEMETRY_HZ / 2;
/** @brief UDP port for commands and telemetry. */
static constexpr uint16_t UDP_PORT = 9050;
/** @brief Hold last outputs after this long without an accepted roast command. */
static constexpr uint32_t WATCHDOG_MS = 500;
/** @brief Accept any command sequence after this idle gap. */
static constexpr uint32_t SEQ_RESET_MS = 1000;
/** @brief Minimum gap between BLE writes to the roaster. */
static constexpr uint32_t BLE_WRITE_MIN_INTERVAL_MS = 200;
/** @brief How often to retry a dropped Wi-Fi association. */
static constexpr uint32_t WIFI_RETRY_MS = 5000;
/** @brief LED blink period while a link is still coming up. */
static constexpr uint32_t LED_BLINK_MS = 400;

/** @brief AtomS3 Lite RGB LED, a single WS2812. */
static constexpr int ATOMS3_RGB_PIN = 35;
/** @brief AtomS3 Lite button, active low. */
static constexpr int ATOMS3_BUTTON_PIN = 41;

/** @brief mDNS name, advertised as sr900-bridge.local. */
static constexpr const char *MDNS_HOSTNAME = "sr900-bridge";

/** @brief Command mode: leave the roaster alone. */
static constexpr uint8_t MODE_IDLE = 0;
/** @brief Command mode: start or continue a roast. */
static constexpr uint8_t MODE_ROAST = 1;
/** @brief Command mode: run the cool-down sequence. */
static constexpr uint8_t MODE_COOL = 2;
/** @brief Command mode: stop the roaster once it will accept STOP. */
static constexpr uint8_t MODE_STOP = 3;

/** @brief Looking for an SR900 advertisement. */
static constexpr uint8_t BLE_STATE_SCANNING = 0;
/** @brief Connecting and discovering the df00 service. */
static constexpr uint8_t BLE_STATE_CONNECTING = 1;
/** @brief AUTH1/AUTH2, MAC request, token, RTA1, and DF 32 handshake. */
static constexpr uint8_t BLE_STATE_HANDSHAKE = 2;
/** @brief Handshake finished; commands may be written. */
static constexpr uint8_t BLE_STATE_READY = 3;

/** @brief Roaster reports idle. */
static constexpr uint8_t ROASTER_IDLE = 0;
/** @brief Roaster reports roasting. It also reports this during cool. */
static constexpr uint8_t ROASTER_ROASTING = 1;
/** @brief Cooler is running. Often inferred, because status still says roasting. */
static constexpr uint8_t ROASTER_COOLING = 2;
/** @brief No status frame yet for this BLE session. */
static constexpr uint8_t ROASTER_UNKNOWN = 255;

/** @brief No accepted command for @ref WATCHDOG_MS during a roast. */
static constexpr uint16_t FAULT_WATCHDOG = 1u << 0;
/** @brief BLE link is not ready. */
static constexpr uint16_t FAULT_BLE_DOWN = 1u << 1;
/** @brief Commanded heat or fan did not appear in status. */
static constexpr uint16_t FAULT_TOKEN = 1u << 2;
/** @brief Wi-Fi is not connected. */
static constexpr uint16_t FAULT_WIFI_DOWN = 1u << 3;
/** @brief MAC handshake failed and the link is being rebuilt. */
static constexpr uint16_t FAULT_HANDSHAKE = 1u << 4;
/** @brief The board button requested emergency cool. */
static constexpr uint16_t FAULT_LOCAL_COOL = 1u << 5;
/** @brief The last accepted command had a field outside its range. */
static constexpr uint16_t FAULT_CMD_RANGE = 1u << 6;
/** @brief Settings acknowledgement timed out. */
static constexpr uint16_t FAULT_SETTINGS_TIMEOUT = 1u << 7;
/** @brief Reply 28 reported no zero crossing. Latched until reconnect. */
static constexpr uint16_t FAULT_NO_ZERO_CROSSING = 1u << 8;

/** @brief Reply 40 refused START because the base is too hot. */
static constexpr uint16_t EVENT_START_REFUSED = 1u << 0;
/** @brief Reply 40 refused STOP because more cooling is required. */
static constexpr uint16_t EVENT_STOP_REFUSED = 1u << 1;
/** @brief Reply 28 reported no zero crossing. Latched until reconnect. */
static constexpr uint16_t EVENT_NO_ZERO_CROSSING = 1u << 2;

/** @brief Highest heater or fan level the roaster accepts. */
static constexpr uint8_t HEAT_FAN_MAX = 9;
/** @brief Lowest heater or fan level a START frame may carry. */
static constexpr uint8_t START_LEVEL_MIN = 1;
/** @brief Roast minutes used when the command sends 0. */
static constexpr uint8_t DEFAULT_ROAST_MIN = 15;
/** @brief Longest roast time the roaster will start. */
static constexpr uint8_t MAX_ROAST_MIN = 15;
/** @brief Cool minutes used when the command sends 0. */
static constexpr uint8_t DEFAULT_COOL_MIN = 4;
/** @brief Longest cool time accepted by the firmware. */
static constexpr uint8_t MAX_COOL_MIN = 15;
/** @brief Fan level written after COOL_DN when the command does not override it. */
static constexpr uint8_t COOL_FAN_LEVEL = 3;
/** @brief Default 0x2B settings: external probe and above 118 V. */
static constexpr uint8_t DEFAULT_SETTINGS = 68;
/** @brief Bits allowed in the settings mask. */
static constexpr uint8_t SETTINGS_VALID_MASK = 0x4F;
/** @brief Voltage bits inside the settings mask. Exactly one must be set. */
static constexpr uint8_t SETTINGS_VOLTAGE_MASK = 0x07;
/** @brief Settings acknowledgement wait, in heartbeats. */
static constexpr uint8_t SETTINGS_WAIT_TICKS = 4;
