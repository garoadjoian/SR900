/**
 * @file sr900_ble.h
 * @brief BLE central for one FreshRoast SR900.
 */

#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "sr900_crypto.h"

class Sr900ClientCB;
class Sr900ScanCB;

/**
 * @brief Latest roaster reading and link faults visible to the bridge.
 */
struct Sr900Status {
  /** @brief One of BLE_STATE_SCANNING .. BLE_STATE_READY. */
  uint8_t ble_state = BLE_STATE_SCANNING;
  /** @brief Idle, roasting, cooling, or unknown. */
  uint8_t roaster_state = ROASTER_UNKNOWN;
  /** @brief Bean temperature in °F, or -1 when unknown. */
  int16_t bt_f = -1;
  /** @brief Chaff / inlet temperature in °F, or -1 when unknown. */
  int16_t et_f = -1;
  /** @brief Active probe temperature in °F, or -1 when unknown. */
  int16_t active_f = -1;
  /** @brief Heater level reported to the host. Zero while status byte 21 is 2. */
  uint8_t heat = 0;
  /** @brief Fan level reported to the host. Zero while status byte 21 is 2. */
  uint8_t fan = 0;
  /** @brief Raw heater level from the last status frame, used by the bridge. */
  uint8_t heat_raw = 0;
  /** @brief Raw fan level from the last status frame, used by the bridge. */
  uint8_t fan_raw = 0;
  /** @brief Refusal and hardware event bits. */
  uint16_t event_bits = 0;
  /** @brief Latest reply 28 or 40 packed as (type << 8) | code. */
  uint16_t last_reply = 0;
  /** @brief Base temperature from a START refusal, or -1 when none is active. */
  int16_t base_temp_f = -1;
  /** @brief Roaster firmware major from reply 39. */
  uint8_t fw_major = 0;
  /** @brief Roaster firmware minor from reply 39. */
  uint8_t fw_minor = 0;
  /** @brief Roaster firmware patch from reply 39. */
  uint8_t fw_patch = 0;
  /** @brief BLE chip id from reply 39. */
  uint8_t ble_chip = 0;
  /** @brief Raw thermistor flag from reply 39 byte 24. */
  uint8_t thermistor_flag = 0;
  /** @brief START was refused; the bridge should clear its START latch. */
  bool start_refused = false;
  /** @brief Status byte 21 was 2 on the last status frame. */
  bool status_cooling = false;
  /** @brief Roast time in seconds from the last status frame. */
  uint16_t roast_time_s = 0;
  /** @brief Increments once per status frame. */
  uint32_t status_seq = 0;
  /** @brief millis() of the last status frame. Zero means none yet. */
  uint32_t last_status_ms = 0;
  /** @brief Commanded heat or fan did not show up in status. */
  bool token_fault = false;
  /** @brief AUTH or MAC handshake failed. */
  bool handshake_fault = false;
  /** @brief Settings acknowledgement timed out. */
  bool settings_timeout = false;
};

/**
 * @brief Scans, connects, completes the SR900 handshake, and writes commands.
 */
class Sr900Ble {
 public:
  void begin();
  void loop();
  bool ready() const;
  Sr900Status status() const;
  bool setHeat(uint8_t level);
  bool setFan(uint8_t level);
  bool startRoast(uint8_t roastMin, uint8_t coolMin, uint8_t heat, uint8_t fan,
                  uint8_t autoStop, uint8_t coolFan);
  bool coolDown();
  bool stopRoast(uint8_t coolMin);
  bool applySettings(uint8_t settings);
  void requestReconnect();

 private:
  friend class Sr900ClientCB;
  friend class Sr900ScanCB;

  bool writeRaw(const uint8_t *data, size_t len);
  bool writeFrame(uint8_t *frame, bool applyToken);
  bool sendAuth1();
  bool sendMacRequest();
  bool sendAttest();
  bool sendStreamStart();
  bool sendSettings();
  bool sendHeat(uint8_t level);
  bool sendFan(uint8_t level);
  bool sendStart(uint8_t roastMin, uint8_t coolMin, uint8_t heat, uint8_t fan,
                 uint8_t autoStop, uint8_t coolFan);
  bool sendCoolDn();
  bool sendStop();
  void handleNotify(const uint8_t *data, size_t len);
  void handleAuth2Chunk(const uint8_t *data, size_t len);
  void processFrame(const uint8_t *d);
  void resetSession();
  void startScan();
  bool connectToFound();
  void heartbeat();
  void checkToken();
  void drainNotifyQueue();
  void enqueueNotify(const uint8_t *data, size_t len);
  void clearNotifyQueue();
  void armTokenCheck();

  /** @brief Fixed SR900 frame length. Matches the frame helpers in the .cpp. */
  static constexpr uint8_t kFrameLen = 34;
  /** @brief Largest notify copied out of the NimBLE callback. */
  static constexpr uint16_t kNotifyMax = 256;
  /** @brief Notification slots. One slot stays empty so full and empty differ. */
  static constexpr uint8_t kNotifySlots = 8;

  /** @brief Notify payloads copied out of the NimBLE callback. */
  uint8_t notifyQ_[kNotifySlots][kNotifyMax] = {};
  /** @brief Byte count stored in each notify slot. */
  uint16_t notifyLen_[kNotifySlots] = {};
  /** @brief Next slot the callback will write. */
  volatile uint8_t notifyHead_ = 0;
  /** @brief Next slot the loop will read. */
  volatile uint8_t notifyTail_ = 0;
  /** @brief Protects the notification ring. */
  portMUX_TYPE notifyMux_ = portMUX_INITIALIZER_UNLOCKED;

  /** @brief Reused BLE client. */
  NimBLEClient *client_ = nullptr;
  /** @brief df02 characteristic. Null until discovery succeeds. */
  NimBLERemoteCharacteristic *writeChr_ = nullptr;
  /** @brief Address from the latest matching advertisement. */
  NimBLEAddress foundAddr_{};
  /** @brief True after a matching advertisement has been stored. */
  bool haveFound_ = false;
  /** @brief The loop should connect to foundAddr_. */
  bool doConnect_ = false;
  /** @brief Notifications are subscribed and the link is up. */
  bool connected_ = false;
  /** @brief The loop should start another scan. */
  bool wantScan_ = true;

  /** @brief Scanning, connecting, handshake, or ready. */
  uint8_t bleState_ = BLE_STATE_SCANNING;
  /** @brief Last known roaster state, or unknown before the first status. */
  uint8_t roasterState_ = ROASTER_UNKNOWN;
  /** @brief Last bean temperature, °F. -1 until a frame carries one. */
  int16_t bt_ = -1;
  /** @brief Last chaff / inlet temperature, °F. -1 until a frame carries one. */
  int16_t et_ = -1;
  /** @brief Last active probe temperature, °F. -1 until a frame carries one. */
  int16_t active_ = -1;
  /** @brief Heater level from the last status frame. */
  uint8_t heat_ = 0;
  /** @brief Fan level from the last status frame. */
  uint8_t fan_ = 0;
  /** @brief True when the last status frame had byte 21 equal to 2. */
  bool statusCoolingByte_ = false;
  /** @brief Refusal and hardware event bits reported in telemetry. */
  uint16_t eventBits_ = 0;
  /** @brief Latest packed reply 28 or 40. */
  uint16_t lastReply_ = 0;
  /** @brief Base temperature from the latest START refusal. */
  int16_t baseTempF_ = -1;
  /** @brief Firmware major from reply 39. */
  uint8_t fwMajor_ = 0;
  /** @brief Firmware minor from reply 39. */
  uint8_t fwMinor_ = 0;
  /** @brief Firmware patch from reply 39. */
  uint8_t fwPatch_ = 0;
  /** @brief BLE chip id from reply 39. */
  uint8_t bleChip_ = 0;
  /** @brief Raw thermistor flag from reply 39. */
  uint8_t thermistorFlag_ = 0;
  /** @brief START refusal is waiting to be observed by the bridge. */
  bool startRefused_ = false;
  /** @brief Roast seconds from the last status frame. */
  uint16_t roastTimeS_ = 0;
  /** @brief Count of status frames seen since boot. */
  uint32_t statusSeq_ = 0;
  /** @brief millis() of the last status frame. Zero means none this session. */
  uint32_t lastStatusMs_ = 0;
  /** @brief Cooler is running. Kept across reconnect because status still says roasting. */
  bool cooling_ = false;

  /** @brief AUTH1/AUTH2 session and AES-GCM transport. */
  Sr900Crypto crypto_{};
  /** @brief AUTH2 chunk payloads, indexed by chunk number. */
  uint8_t auth2Chunk_[4][110] = {};
  /** @brief Bytes stored in each AUTH2 chunk. */
  uint8_t auth2ChunkLen_[4] = {};
  /** @brief Bit mask of AUTH2 chunks received. */
  uint8_t auth2Got_ = 0;
  /** @brief AUTH1 frames sent on this connection. */
  uint8_t authAttempts_ = 0;
  /** @brief Heartbeats spent waiting for AUTH2. */
  uint8_t authWaited_ = 0;
  /** @brief RTA1 attestation request has been written. */
  bool attestSent_ = false;
  /** @brief Bit mask of RTA1 fragments received. */
  uint8_t attestGot_ = 0;
  /** @brief Heartbeats spent waiting for RTA1 fragments. */
  uint8_t attestWaited_ = 0;

  /** @brief Roaster MAC from the type-39 reply. */
  uint8_t mac_[6] = {};
  /** @brief Random bytes from the MAC request. The token is derived from these. */
  uint8_t rnd_[4] = {};
  /** @brief Session token placed in bytes 1–4 of later commands. */
  uint8_t token_[4] = {};
  /** @brief True after a MAC reply has produced a token. */
  bool haveToken_ = false;
  /** @brief DF 32 status-stream start has been written. */
  bool streamStarted_ = false;
  /** @brief DF 32 writes sent on this connection. */
  uint8_t streamAttempts_ = 0;
  /** @brief Heartbeats spent waiting for the first status frame. */
  uint8_t streamWaited_ = 0;
  /** @brief Settings frame was written on this connection. */
  bool settingsPushed_ = false;
  /** @brief Roaster sent the settings acknowledgement. */
  bool settingsAcked_ = false;
  /** @brief Post-handshake settings decision has been made for this session. */
  bool settingsSessionHandled_ = false;
  /** @brief Heartbeats spent waiting for reply 28 code 6. */
  uint8_t settingsWaited_ = 0;
  /** @brief Last settings byte written, or the default before the first write. */
  uint8_t lastSettings_ = DEFAULT_SETTINGS;
  /** @brief Handshake finished. Commands may be written. */
  bool handshakeDone_ = false;
  /** @brief Heartbeats since the last MAC request. */
  uint8_t macWaited_ = 0;
  /** @brief MAC requests sent on this connection. */
  uint8_t macAttempts_ = 0;
  /** @brief A commanded heat or fan level has matched status. */
  bool tokenConfirmed_ = false;
  /** @brief Heartbeats the latest command has disagreed with status. */
  uint8_t tokenWaited_ = 0;
  /** @brief Token check failed on this connection. */
  bool tokenFault_ = false;
  /** @brief MAC requests were exhausted. */
  bool handshakeFault_ = false;
  /** @brief Settings acknowledgement did not arrive in time. */
  bool settingsTimeout_ = false;

  /** @brief A heater level has been written on this connection. */
  bool heatCommanded_ = false;
  /** @brief A fan level has been written on this connection. */
  bool fanCommanded_ = false;
  /** @brief Last heater level written. */
  uint8_t lastHeat_ = 1;
  /** @brief Last fan level written. */
  uint8_t lastFan_ = 1;

  /** @brief STOP was sent and the roaster has not finished yet. */
  bool stopRequested_ = false;
  /** @brief STOP attempts so far, including the first. */
  uint8_t stopAttempts_ = 0;
  /** @brief Seconds waited since the last STOP. */
  uint32_t stopWaitedS_ = 0;
  /** @brief Cool minutes used to space STOP retries. */
  uint8_t coolMin_ = DEFAULT_COOL_MIN;

  /** @brief millis() of the last heartbeat. */
  uint32_t lastHeartbeatMs_ = 0;
  /** @brief millis() of the last status line on serial. */
  uint32_t lastStatusPrintMs_ = 0;
};

/** @brief The one SR900 connection used by the bridge. */
inline Sr900Ble g_sr900;
