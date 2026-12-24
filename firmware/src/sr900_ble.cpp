/**
 * @file sr900_ble.cpp
 * @brief SR900 scan, handshake, status parsing, and command frames.
 *
 * Notifications arrive on the NimBLE task and are copied into a small queue.
 * The Arduino loop drains that queue. Everything else runs on the loop.
 */

#include "sr900_ble.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <string.h>

#include "config.h"

namespace {

/** @brief Fixed SR900 frame length. */
constexpr uint8_t FRAME_LEN = 34;
/** @brief Frame start byte. */
constexpr uint8_t STX = 0x20;
/** @brief Low end-of-frame byte. */
constexpr uint8_t ETX_LO = 0x30;
/** @brief High end-of-frame byte. */
constexpr uint8_t ETX_HI = 0x03;
/** @brief Checksum byte. It covers bytes 1 through 30. */
constexpr uint8_t CHECKSUM_POS = 31;
/** @brief Placeholder in bytes 1–4 until the session token is known. */
constexpr uint8_t SEQO[4] = {0x53, 0x45, 0x51, 0x4F};

/** @brief Write type: set heater. */
constexpr uint8_t TYPE_HEAT = 1;
/** @brief Write type: set fan. */
constexpr uint8_t TYPE_FAN = 2;
/** @brief Write type: start a manual roast. */
constexpr uint8_t TYPE_START = 21;
/** @brief Write type: start cool-down. */
constexpr uint8_t TYPE_COOL = 24;
/** @brief Write type: stop. */
constexpr uint8_t TYPE_STOP = 25;
/** @brief Write type: request the roaster MAC. */
constexpr uint8_t TYPE_MAC_REQ = 38;
/** @brief Write type: push settings. */
constexpr uint8_t TYPE_SETTINGS = 43;
/** @brief Write type: RTA1 attestation request. */
constexpr uint8_t TYPE_ATTEST = 48;
/** @brief Write type: start the periodic status stream. */
constexpr uint8_t TYPE_STREAM = 50;
/** @brief Byte 5 of the status-stream start frame. */
constexpr uint8_t STREAM_BYTE = 0xDF;

/** @brief Notify type: settings, faults, and other status codes. */
constexpr uint8_t RES_REPLY_28 = 28;
/** @brief Notify type: periodic status. */
constexpr uint8_t RES_STATUS = 33;
/** @brief Notify type: roast started. */
constexpr uint8_t RES_STARTED = 34;
/** @brief Notify type: cooler started. */
constexpr uint8_t RES_COOLER = 35;
/** @brief Notify type: roast finished, back to idle. */
constexpr uint8_t RES_FINISHED = 36;
/** @brief Notify type: MAC and the random bytes' matching token source. */
constexpr uint8_t RES_MAC = 39;
/** @brief Notify type: START or STOP refused. */
constexpr uint8_t RES_REFUSED = 40;
/** @brief Notify type: one RTA1 attestation fragment. */
constexpr uint8_t RES_ATTEST = 49;

/** @brief How often @ref Sr900Ble::heartbeat runs. */
constexpr uint32_t HEARTBEAT_MS = 1000;
/** @brief AUTH1 frame length. */
constexpr uint8_t AUTH1_LEN = 129;
/** @brief Reassembled AUTH2 length. */
constexpr uint16_t AUTH2_LEN = 361;
/** @brief AUTH2 notification chunk header length. */
constexpr uint8_t AUTH2_HDR_LEN = 10;
/** @brief Encrypted transport packet length. */
constexpr uint8_t WIRE_LEN = 60;
/** @brief Heartbeats to wait before repeating an unanswered AUTH1. */
constexpr uint8_t AUTH_RETRY_TICKS = 2;
/** @brief Unanswered AUTH1 frames before the link is dropped. */
constexpr uint8_t AUTH_RETRY_LIMIT = 3;
/** @brief Heartbeats to wait for RTA1 fragments before continuing. */
constexpr uint8_t ATTEST_WAIT_TICKS = 3;
/** @brief Heartbeats to wait before repeating an unanswered MAC request. */
constexpr uint8_t MAC_RETRY_TICKS = 4;
/** @brief Unanswered MAC requests before the link is dropped. */
constexpr uint8_t MAC_RETRY_LIMIT = 3;
/** @brief Heartbeats to wait for the first status frame after DF 32. */
constexpr uint8_t STREAM_WAIT_TICKS = 4;
/** @brief DF 32 writes before the link is dropped. */
constexpr uint8_t STREAM_RETRY_LIMIT = 3;
/** @brief Heartbeats a commanded level may be missing before reconnect. */
constexpr uint8_t TOKEN_CHECK_TICKS = 6;
/** @brief Maximum STOP retries after the first send. */
constexpr uint8_t STOP_RETRY_LIMIT = 10;
/** @brief Extra seconds added to the cool time before STOP is retried. */
constexpr uint32_t STOP_RETRY_MARGIN_S = 30;
/** @brief Reply 28 code: no zero crossing detected. */
constexpr uint8_t REPLY28_NO_ZERO_CROSSING = 2;
/** @brief Reply 28 code: settings accepted. */
constexpr uint8_t REPLY28_SETTINGS_ACK = 6;
/** @brief Reply 40 code: STOP refused, more cooling required. */
constexpr uint8_t REPLY40_STOP_REFUSED = 0;
/** @brief Reply 40 code: START refused, base too hot. */
constexpr uint8_t REPLY40_START_REFUSED = 1;
/** @brief Status byte 21 value that Roast-Tech treats as cooling. */
constexpr uint8_t STATUS_COOLING_BYTE = 2;

/**
 * @brief Print one BLE payload as hex on the serial console.
 * @param label Write or notify tag.
 * @param data Payload bytes.
 * @param len Payload length.
 */
void printPayload(const char *label, const uint8_t *data, size_t len) {
  Serial.printf("%s len=%u", label, static_cast<unsigned>(len));
  for (size_t i = 0; i < len; ++i) {
    Serial.printf(" %02X", data[i]);
  }
  Serial.println();
}

/** @brief SR900 data service. */
constexpr const char *SERVICE_UUID = "0000df00-0000-1000-8000-00805f9b34fb";
/** @brief Notification characteristic. */
constexpr const char *NOTIFY_UUID = "0000df01-0000-1000-8000-00805f9b34fb";
/** @brief Write characteristic. Writes require a response. */
constexpr const char *WRITE_UUID = "0000df02-0000-1000-8000-00805f9b34fb";

/**
 * @brief Read a big-endian uint16.
 * @param d Frame bytes.
 * @param i Index of the high byte.
 */
uint16_t be16(const uint8_t *d, size_t i) {
  return static_cast<uint16_t>((d[i] << 8) | d[i + 1]);
}

/**
 * @brief Fill inclusive padding bytes. They are part of the checksum.
 * @param b Frame.
 * @param start First byte to fill.
 * @param endInclusive Last byte to fill.
 */
void fillRandom(uint8_t *b, size_t start, size_t endInclusive) {
  for (size_t i = start; i <= endInclusive; ++i) {
    b[i] = static_cast<uint8_t>(esp_random() & 0xFF);
  }
}

/**
 * @brief Write the checksum and the end marker.
 * @param b Frame whose payload is already filled.
 */
void finalizeFrame(uint8_t *b) {
  uint16_t sum = 0;
  for (size_t i = 1; i < 31; ++i) {
    sum = static_cast<uint16_t>(sum + b[i]);
  }
  b[CHECKSUM_POS] = static_cast<uint8_t>(sum & 0xFF);
  b[32] = ETX_LO;
  b[33] = ETX_HI;
}

/**
 * @brief Start a frame with STX, SEQO, and the end marker.
 * @param b 34-byte buffer.
 */
void newFrame(uint8_t *b) {
  memset(b, 0, FRAME_LEN);
  b[0] = STX;
  memcpy(b + 1, SEQO, 4);
  b[32] = ETX_LO;
  b[33] = ETX_HI;
}

/**
 * @brief True for a 34-byte frame with the right ends and checksum.
 * @param d Frame bytes.
 * @param len Length reported by the notification.
 */
bool frameValid(const uint8_t *d, size_t len) {
  if (len != FRAME_LEN || d[0] != STX) {
    return false;
  }
  if (d[32] != ETX_LO || d[33] != ETX_HI) {
    return false;
  }
  uint16_t sum = 0;
  for (size_t i = 1; i < 31; ++i) {
    sum = static_cast<uint16_t>(sum + d[i]);
  }
  return d[CHECKSUM_POS] == static_cast<uint8_t>(sum & 0xFF);
}

/**
 * @brief Factor applied to one MAC byte before it is multiplied into the token.
 *
 * Zero and powers of two from 2 up are incremented. One is left alone.
 * @param mb MAC byte, taken from the end of the address.
 */
constexpr uint8_t tokenFactor(uint8_t mb) {
  const bool bump = mb == 0 || (mb >= 2 && (mb & (mb - 1)) == 0);
  return bump ? static_cast<uint8_t>(mb + 1) : mb;
}

static_assert(tokenFactor(0) == 1);
static_assert(tokenFactor(1) == 1);
static_assert(tokenFactor(2) == 3);
static_assert(tokenFactor(4) == 5);
static_assert(tokenFactor(128) == 129);
static_assert(tokenFactor(3) == 3);

/**
 * @brief Derive the session token from the MAC and the request's random bytes.
 * @param mac Six-byte MAC from the type-39 reply.
 * @param rnd Four random bytes sent in the MAC request.
 * @param token Four-byte result.
 */
void computeToken(const uint8_t mac[6], const uint8_t rnd[4], uint8_t token[4]) {
  for (int i = 0; i < 4; ++i) {
    token[i] = static_cast<uint8_t>((tokenFactor(mac[5 - i]) * rnd[i]) & 0xFF);
  }
}

}  // namespace

/**
 * @brief Copy one notification into the ring. Drops it when the ring is full.
 * @param data Notification bytes.
 * @param len Notification length. Longer payloads are truncated to kNotifyMax.
 */
void Sr900Ble::enqueueNotify(const uint8_t *data, size_t len) {
  static_assert(FRAME_LEN == kFrameLen, "frame length must match Sr900Ble::kFrameLen");
  if (data == nullptr || len == 0) {
    return;
  }
  const uint16_t stored = len > kNotifyMax ? kNotifyMax : static_cast<uint16_t>(len);
  portENTER_CRITICAL(&notifyMux_);
  const uint8_t next = static_cast<uint8_t>((notifyHead_ + 1) % kNotifySlots);
  if (next != notifyTail_) {
    memcpy(notifyQ_[notifyHead_], data, stored);
    notifyLen_[notifyHead_] = stored;
    notifyHead_ = next;
  }
  portEXIT_CRITICAL(&notifyMux_);
}

/** @brief Drop queued frames from the previous connection. */
void Sr900Ble::clearNotifyQueue() {
  portENTER_CRITICAL(&notifyMux_);
  notifyHead_ = 0;
  notifyTail_ = 0;
  memset(notifyLen_, 0, sizeof(notifyLen_));
  portEXIT_CRITICAL(&notifyMux_);
}

/** @brief Records a disconnect so the loop starts scanning again. */
class Sr900ClientCB : public NimBLEClientCallbacks {
  /**
   * @brief Clear the session and ask the loop to scan.
   * @param reason NimBLE disconnect reason.
   */
  void onDisconnect(NimBLEClient *, int reason) override {
    Serial.printf("SR900 disconnected, reason=%d\n", reason);
    g_sr900.connected_ = false;
    g_sr900.wantScan_ = true;
    g_sr900.handshakeDone_ = false;
    g_sr900.haveToken_ = false;
    g_sr900.bleState_ = BLE_STATE_SCANNING;
  }
} g_clientCb;

/** @brief Stops the scan when an advertisement name starts with SR900. */
class Sr900ScanCB : public NimBLEScanCallbacks {
  /**
   * @brief Remember the first SR900 and stop scanning.
   * @param dev Advertisement being examined.
   */
  void onResult(const NimBLEAdvertisedDevice *dev) override {
    if (g_sr900.doConnect_ || g_sr900.connected_) {
      return;
    }
    bool match = false;
    if (dev->haveName()) {
      const std::string name = dev->getName();
      if (name.rfind("SR900", 0) == 0) {
        match = true;
      }
    }
    if (!match && dev->isAdvertisingService(NimBLEUUID(SERVICE_UUID))) {
      match = true;
    }
    if (!match) {
      return;
    }
    Serial.printf("Found SR900 %s\n", dev->getAddress().toString().c_str());
    g_sr900.foundAddr_ = dev->getAddress();
    g_sr900.haveFound_ = true;
    g_sr900.doConnect_ = true;
    NimBLEDevice::getScan()->stop();
  }

  /** @brief Ask for another scan when nothing was found. */
  void onScanEnd(const NimBLEScanResults &, int) override {
    if (!g_sr900.connected_ && !g_sr900.doConnect_) {
      g_sr900.wantScan_ = true;
    }
  }
} g_scanCb;

/** @brief Initialize NimBLE and start the first scan. */
void Sr900Ble::begin() {
  crypto_.begin();
  NimBLEDevice::init("sr900-bridge");
  NimBLEDevice::setPower(9);
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&g_scanCb, false);
  scan->setInterval(100);
  scan->setWindow(80);
  scan->setActiveScan(true);
  resetSession();
  startScan();
}

/**
 * @brief Clear handshake and status for a new connection.
 *
 * Cooling is kept. Status still reports roasting while the cooler runs.
 */
void Sr900Ble::resetSession() {
  crypto_.reset();
  memset(auth2Chunk_, 0, sizeof(auth2Chunk_));
  memset(auth2ChunkLen_, 0, sizeof(auth2ChunkLen_));
  auth2Got_ = 0;
  authAttempts_ = 0;
  authWaited_ = 0;
  attestSent_ = false;
  attestGot_ = 0;
  attestWaited_ = 0;
  haveToken_ = false;
  streamStarted_ = false;
  streamAttempts_ = 0;
  streamWaited_ = 0;
  settingsPushed_ = false;
  settingsAcked_ = false;
  settingsSessionHandled_ = false;
  settingsWaited_ = 0;
  handshakeDone_ = false;
  macWaited_ = 0;
  macAttempts_ = 0;
  tokenConfirmed_ = false;
  tokenWaited_ = 0;
  heatCommanded_ = false;
  fanCommanded_ = false;
  stopRequested_ = false;
  stopAttempts_ = 0;
  stopWaitedS_ = 0;
  // Keep cooling_. The roaster reports ROASTING for the whole cool, so the
  // flag is the only way a status frame after reconnect can show cooling.
  roasterState_ = ROASTER_UNKNOWN;
  bt_ = -1;
  et_ = -1;
  active_ = -1;
  heat_ = 0;
  fan_ = 0;
  statusCoolingByte_ = false;
  eventBits_ = 0;
  lastReply_ = 0;
  baseTempF_ = -1;
  fwMajor_ = 0;
  fwMinor_ = 0;
  fwPatch_ = 0;
  bleChip_ = 0;
  thermistorFlag_ = 0;
  startRefused_ = false;
  roastTimeS_ = 0;
  lastStatusMs_ = 0;
  memset(mac_, 0, sizeof(mac_));
  memset(token_, 0, sizeof(token_));
  clearNotifyQueue();
}

/** @brief Start an active scan. */
void Sr900Ble::startScan() {
  bleState_ = BLE_STATE_SCANNING;
  doConnect_ = false;
  NimBLEScan *scan = NimBLEDevice::getScan();
  if (!scan->isScanning()) {
    scan->start(5000, false, true);
    Serial.println("BLE scan start");
  }
  wantScan_ = false;
}

/**
 * @brief Connect, subscribe to notifications, and send AUTH1.
 * @return True when AUTH1 was written.
 */
bool Sr900Ble::connectToFound() {
  bleState_ = BLE_STATE_CONNECTING;
  if (client_ == nullptr) {
    client_ = NimBLEDevice::createClient();
    client_->setClientCallbacks(&g_clientCb, false);
    client_->setConnectTimeout(5000);
    client_->setConnectionParams(12, 24, 0, 200);
  }
  if (!client_->connect(foundAddr_)) {
    Serial.println("BLE connect failed");
    wantScan_ = true;
    return false;
  }
  NimBLERemoteService *svc = client_->getService(SERVICE_UUID);
  if (svc == nullptr) {
    Serial.println("df00 service missing");
    client_->disconnect();
    wantScan_ = true;
    return false;
  }
  NimBLERemoteCharacteristic *notifyChr = svc->getCharacteristic(NOTIFY_UUID);
  writeChr_ = svc->getCharacteristic(WRITE_UUID);
  if (notifyChr == nullptr || writeChr_ == nullptr) {
    Serial.println("df01/df02 characteristic missing");
    client_->disconnect();
    wantScan_ = true;
    return false;
  }
  if (!notifyChr->subscribe(true, [this](NimBLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
        enqueueNotify(data, len);
      })) {
    Serial.println("notify subscribe failed");
    client_->disconnect();
    wantScan_ = true;
    return false;
  }
  connected_ = true;
  bleState_ = BLE_STATE_HANDSHAKE;
  resetSession();
  handshakeFault_ = false;
  tokenFault_ = false;
  settingsTimeout_ = false;
  Serial.printf("BLE connected, MTU %u, sending AUTH1\n", client_->getMTU());
  sendAuth1();
  lastHeartbeatMs_ = millis();
  return true;
}

/**
 * @brief Write raw bytes to df02 with a response.
 * @param data Payload.
 * @param len Payload length.
 * @return True when the stack acknowledged the write.
 */
bool Sr900Ble::writeRaw(const uint8_t *data, size_t len) {
  if (!connected_) {
    return false;
  }
  NimBLERemoteCharacteristic *chr = writeChr_;
  if (chr == nullptr) {
    return false;
  }
  printPayload("BLE write", data, len);
  const bool ok = chr->writeValue(data, len, true);
  if (!ok) {
    Serial.println("BLE write failed");
  }
  return ok;
}

/** @brief Build and write AUTH1, then wait for AUTH2 chunks. */
bool Sr900Ble::sendAuth1() {
  uint8_t auth1[AUTH1_LEN];
  if (!crypto_.makeAuth1(auth1)) {
    Serial.println("AUTH1 build failed");
    return false;
  }
  memset(auth2Chunk_, 0, sizeof(auth2Chunk_));
  memset(auth2ChunkLen_, 0, sizeof(auth2ChunkLen_));
  auth2Got_ = 0;
  authAttempts_++;
  authWaited_ = 0;
  return writeRaw(auth1, AUTH1_LEN);
}

/**
 * @brief Checksum a frame and write it with a response.
 * @param frame Frame to finish and send.
 * @param applyToken Replace SEQO with the session token.
 * @return True when the stack acknowledged the write.
 */
bool Sr900Ble::writeFrame(uint8_t *frame, bool applyToken) {
  if (!connected_ || writeChr_ == nullptr) {
    return false;
  }
  if (applyToken) {
    if (!haveToken_) {
      return false;
    }
    memcpy(frame + 1, token_, 4);
  }
  finalizeFrame(frame);
  if (!crypto_.ready()) {
    Serial.println("BLE write before encrypted session");
    return false;
  }
  uint8_t wire[WIRE_LEN];
  if (!crypto_.encryptC2d(frame, wire)) {
    return false;
  }
  return writeRaw(wire, WIRE_LEN);
}

/** @brief Write a MAC request. It keeps SEQO and stores four random bytes. */
bool Sr900Ble::sendMacRequest() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_MAC_REQ;
  fillRandom(frame, 7, 30);
  memcpy(rnd_, frame + 7, 4);
  macAttempts_++;
  macWaited_ = 0;
  return writeFrame(frame, false);
}

/** @brief Write the RTA1 attestation request with a zero payload. */
bool Sr900Ble::sendAttest() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_ATTEST;
  if (!writeFrame(frame, true)) {
    return false;
  }
  attestSent_ = true;
  attestWaited_ = 0;
  return true;
}

/** @brief Write DF 32 to start the periodic status stream. */
bool Sr900Ble::sendStreamStart() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = STREAM_BYTE;
  frame[6] = TYPE_STREAM;
  Serial.println("Start status stream");
  if (!writeFrame(frame, true)) {
    return false;
  }
  streamStarted_ = true;
  streamAttempts_++;
  streamWaited_ = 0;
  return true;
}

/** @brief Write the current settings byte. */
bool Sr900Ble::sendSettings() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = lastSettings_;
  frame[6] = TYPE_SETTINGS;
  memcpy(frame + 7, mac_, 6);
  fillRandom(frame, 13, 30);
  Serial.printf("Push settings byte=0x%02X\n", lastSettings_);
  if (!writeFrame(frame, true)) {
    return false;
  }
  settingsPushed_ = true;
  settingsAcked_ = false;
  settingsTimeout_ = false;
  settingsWaited_ = 0;
  return true;
}

/**
 * @brief Write a heater level.
 * @param level Level 0–9.
 */
bool Sr900Ble::sendHeat(uint8_t level) {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_HEAT;
  memcpy(frame + 7, mac_, 6);
  frame[13] = level;
  frame[14] = 0;
  fillRandom(frame, 15, 30);
  return writeFrame(frame, true);
}

/**
 * @brief Write a fan level.
 * @param level Level 0–9.
 */
bool Sr900Ble::sendFan(uint8_t level) {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_FAN;
  memcpy(frame + 7, mac_, 6);
  frame[13] = level;
  fillRandom(frame, 14, 30);
  return writeFrame(frame, true);
}

/**
 * @brief Write START.
 * @param roastMin Roast timer in minutes.
 * @param coolMin Cool timer in minutes.
 * @param heat Starting heater level.
 * @param fan Starting fan level.
 * @param autoStop Hardware auto-stop code for byte 17.
 * @param coolFan Cooling fan level for byte 18.
 */
bool Sr900Ble::sendStart(uint8_t roastMin, uint8_t coolMin, uint8_t heat, uint8_t fan,
                         uint8_t autoStop, uint8_t coolFan) {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_START;
  memcpy(frame + 7, mac_, 6);
  frame[13] = roastMin;
  frame[14] = coolMin;
  frame[15] = heat;
  frame[16] = fan;
  frame[17] = autoStop;
  frame[18] = coolFan;
  fillRandom(frame, 19, 30);
  return writeFrame(frame, true);
}

/** @brief Write COOL_DN. */
bool Sr900Ble::sendCoolDn() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_COOL;
  memcpy(frame + 7, mac_, 6);
  fillRandom(frame, 13, 30);
  return writeFrame(frame, true);
}

/** @brief Write STOP. */
bool Sr900Ble::sendStop() {
  uint8_t frame[FRAME_LEN];
  newFrame(frame);
  frame[5] = 0;
  frame[6] = TYPE_STOP;
  memcpy(frame + 7, mac_, 6);
  fillRandom(frame, 13, 30);
  return writeFrame(frame, true);
}

/**
 * @brief Drop a bad frame, otherwise parse it.
 * @param data Frame bytes.
 * @param len Frame length.
 */
void Sr900Ble::handleNotify(const uint8_t *data, size_t len) {
  if (data == nullptr || len == 0) {
    return;
  }
  if (!crypto_.ready()) {
    handleAuth2Chunk(data, len);
    return;
  }
  if (len != WIRE_LEN) {
    Serial.printf("Encrypted frame rejected, len=%u\n", static_cast<unsigned>(len));
    return;
  }
  uint8_t plain[FRAME_LEN];
  if (!crypto_.decryptD2c(data, plain)) {
    return;
  }
  printPayload("BLE plain", plain, FRAME_LEN);
  if (!frameValid(plain, FRAME_LEN)) {
    Serial.println("Inner frame rejected");
    return;
  }
  processFrame(plain);
}

/**
 * @brief Collect one AUTH2 notification and accept AUTH2 when all chunks arrive.
 * @param data Notification bytes.
 * @param len Notification length.
 */
void Sr900Ble::handleAuth2Chunk(const uint8_t *data, size_t len) {
  if (len < AUTH2_HDR_LEN || data[0] != 'S' || data[1] != 'R' || data[2] != 0x01 ||
      data[3] != 0x02) {
    Serial.printf("AUTH2 chunk rejected, len=%u\n", static_cast<unsigned>(len));
    return;
  }
  const uint8_t idx = data[4];
  const uint8_t total = data[5];
  const uint16_t totalLen = static_cast<uint16_t>((data[6] << 8) | data[7]);
  const uint16_t chunkLen = static_cast<uint16_t>(data[8] | (data[9] << 8));
  if (total != 4 || totalLen != AUTH2_LEN || idx > 3 || chunkLen > 110 ||
      len != AUTH2_HDR_LEN + chunkLen) {
    Serial.println("AUTH2 chunk header mismatch");
    return;
  }
  memcpy(auth2Chunk_[idx], data + AUTH2_HDR_LEN, chunkLen);
  auth2ChunkLen_[idx] = static_cast<uint8_t>(chunkLen);
  auth2Got_ = static_cast<uint8_t>(auth2Got_ | (1u << idx));
  if (auth2Got_ != 0x0F) {
    return;
  }
  uint8_t auth2[AUTH2_LEN];
  size_t off = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    memcpy(auth2 + off, auth2Chunk_[i], auth2ChunkLen_[i]);
    off += auth2ChunkLen_[i];
  }
  if (off != AUTH2_LEN) {
    Serial.println("AUTH2 reassembly length mismatch");
    auth2Got_ = 0;
    return;
  }
  if (!crypto_.acceptAuth2(auth2, AUTH2_LEN)) {
    handshakeFault_ = true;
    requestReconnect();
    return;
  }
  sendMacRequest();
}

/**
 * @brief Update handshake and status from one valid frame.
 * @param d 34-byte frame.
 */
void Sr900Ble::processFrame(const uint8_t *d) {
  const uint8_t type = d[6];
  if (type == RES_ATTEST) {
    const uint8_t frag = d[5];
    if (frag < 4) {
      attestGot_ = static_cast<uint8_t>(attestGot_ | (1u << frag));
    }
    return;
  }
  if (type == RES_MAC) {
    memcpy(mac_, d + 7, 6);
    computeToken(mac_, rnd_, token_);
    haveToken_ = true;
    bt_ = static_cast<int16_t>(be16(d, 13));
    et_ = static_cast<int16_t>(be16(d, 15));
    fwMajor_ = d[18];
    fwMinor_ = d[19];
    fwPatch_ = d[20];
    bleChip_ = d[23];
    thermistorFlag_ = d[24];
    Serial.printf("MAC %02X:%02X:%02X:%02X:%02X:%02X token %02X%02X%02X%02X fw %u.%u.%u chip %u therm %u\n",
                  mac_[0], mac_[1], mac_[2], mac_[3], mac_[4], mac_[5],
                  token_[0], token_[1], token_[2], token_[3],
                  fwMajor_, fwMinor_, fwPatch_, bleChip_, thermistorFlag_);
    return;
  }
  if (type == RES_STATUS) {
    fan_ = d[13];
    heat_ = d[14];
    active_ = static_cast<int16_t>(be16(d, 15));
    bt_ = static_cast<int16_t>(be16(d, 17));
    et_ = static_cast<int16_t>(be16(d, 19));
    const uint8_t started = d[21];
    statusCoolingByte_ = started == STATUS_COOLING_BYTE;
    if (cooling_ && started == ROASTER_ROASTING) {
      roasterState_ = ROASTER_COOLING;
    } else {
      roasterState_ = started;
      if (started == ROASTER_COOLING) {
        cooling_ = true;
      }
      if (started == ROASTER_IDLE) {
        cooling_ = false;
      }
    }
    roastTimeS_ = static_cast<uint16_t>(d[22] * 60 + d[23]);
    statusSeq_++;
    lastStatusMs_ = millis();
    return;
  }
  if (type == RES_REPLY_28) {
    const uint8_t code = d[5];
    lastReply_ = static_cast<uint16_t>((static_cast<uint16_t>(type) << 8) | code);
    if (code == REPLY28_NO_ZERO_CROSSING) {
      eventBits_ = static_cast<uint16_t>(eventBits_ | EVENT_NO_ZERO_CROSSING);
      Serial.println("No Zero Crossing Detected");
    } else if (code == REPLY28_SETTINGS_ACK) {
      settingsAcked_ = true;
      settingsTimeout_ = false;
      settingsWaited_ = 0;
      Serial.println("Settings acknowledged");
    } else {
      Serial.printf("Reply 28 code %u\n", code);
    }
    return;
  }
  if (type == RES_REFUSED) {
    const uint8_t code = d[5];
    lastReply_ = static_cast<uint16_t>((static_cast<uint16_t>(type) << 8) | code);
    if (code == REPLY40_STOP_REFUSED) {
      eventBits_ = static_cast<uint16_t>(eventBits_ | EVENT_STOP_REFUSED);
      Serial.println("STOP refused, additional cooling time required");
    } else if (code == REPLY40_START_REFUSED) {
      eventBits_ = static_cast<uint16_t>(eventBits_ | EVENT_START_REFUSED);
      baseTempF_ = static_cast<int16_t>(be16(d, 13));
      startRefused_ = true;
      Serial.printf("START refused, base too hot (%d F)\n", baseTempF_);
    } else {
      Serial.printf("Reply 40 code %u\n", code);
    }
    return;
  }
  if (type == RES_STARTED) {
    cooling_ = false;
    stopRequested_ = false;
    roasterState_ = ROASTER_ROASTING;
    eventBits_ = static_cast<uint16_t>(eventBits_ & ~EVENT_START_REFUSED);
    baseTempF_ = -1;
    startRefused_ = false;
    return;
  }
  if (type == RES_COOLER) {
    cooling_ = true;
    roasterState_ = ROASTER_COOLING;
    return;
  }
  if (type == RES_FINISHED) {
    cooling_ = false;
    stopRequested_ = false;
    roasterState_ = ROASTER_IDLE;
    eventBits_ = static_cast<uint16_t>(eventBits_ & ~EVENT_STOP_REFUSED);
  }
}

/** @brief Parse every frame currently in the notification ring. */
void Sr900Ble::drainNotifyQueue() {
  while (true) {
    uint8_t frame[kNotifyMax];
    uint16_t len = 0;
    bool have = false;
    portENTER_CRITICAL(&notifyMux_);
    if (notifyTail_ != notifyHead_) {
      len = notifyLen_[notifyTail_];
      memcpy(frame, notifyQ_[notifyTail_], len);
      notifyTail_ = static_cast<uint8_t>((notifyTail_ + 1) % kNotifySlots);
      have = true;
    }
    portEXIT_CRITICAL(&notifyMux_);
    if (!have) {
      break;
    }
    printPayload("BLE notify", frame, len);
    handleNotify(frame, len);
  }
}

/** @brief Start a new window for the commanded level to show up in status. */
void Sr900Ble::armTokenCheck() {
  tokenConfirmed_ = false;
  tokenWaited_ = 0;
  tokenFault_ = false;
}

/** @brief Reconnect if a commanded level is still missing after six heartbeats. */
void Sr900Ble::checkToken() {
  if (tokenConfirmed_ || !handshakeDone_) {
    return;
  }
  if (!fanCommanded_ && !heatCommanded_) {
    return;
  }
  if (lastStatusMs_ == 0) {
    return;
  }
  const bool fanOk = !fanCommanded_ || fan_ == lastFan_;
  const bool heatOk = !heatCommanded_ || heat_ == lastHeat_;
  if (fanOk && heatOk) {
    tokenConfirmed_ = true;
    tokenWaited_ = 0;
    tokenFault_ = false;
    Serial.println("Command token confirmed");
    return;
  }
  tokenWaited_++;
  if (tokenWaited_ >= TOKEN_CHECK_TICKS) {
    Serial.printf("Token check failed, roaster heat/fan %u/%u commanded %u/%u\n",
                  heat_, fan_, lastHeat_, lastFan_);
    tokenFault_ = true;
    requestReconnect();
  }
}

/** @brief Advance handshake retries, the token check, and STOP retries. */
void Sr900Ble::heartbeat() {
  if (!connected_) {
    return;
  }
  if (!crypto_.ready()) {
    authWaited_++;
    if (authWaited_ >= AUTH_RETRY_TICKS) {
      if (authAttempts_ >= AUTH_RETRY_LIMIT) {
        Serial.println("No AUTH2 response, reconnecting");
        handshakeFault_ = true;
        requestReconnect();
      } else {
        Serial.println("AUTH1 retry");
        sendAuth1();
      }
    }
    return;
  }
  if (!haveToken_) {
    macWaited_++;
    if (macWaited_ >= MAC_RETRY_TICKS) {
      if (macAttempts_ >= MAC_RETRY_LIMIT) {
        Serial.println("No MAC response, reconnecting");
        handshakeFault_ = true;
        requestReconnect();
      } else {
        Serial.println("MAC request retry");
        sendMacRequest();
      }
    }
    return;
  }
  if (!attestSent_) {
    sendAttest();
    return;
  }
  if (attestGot_ != 0x0F && attestWaited_ < ATTEST_WAIT_TICKS) {
    attestWaited_++;
    return;
  }
  if (attestGot_ != 0x0F) {
    Serial.println("RTA1 fragments incomplete, continuing");
  }
  if (!streamStarted_) {
    sendStreamStart();
    return;
  }
  if (!handshakeDone_) {
    if (lastStatusMs_ == 0 && streamWaited_ < STREAM_WAIT_TICKS) {
      streamWaited_++;
      return;
    }
    if (lastStatusMs_ == 0) {
      if (streamAttempts_ >= STREAM_RETRY_LIMIT) {
        Serial.println("No status after DF 32, reconnecting");
        handshakeFault_ = true;
        requestReconnect();
      } else {
        Serial.println("DF 32 retry");
        sendStreamStart();
      }
      return;
    }
    handshakeDone_ = true;
    bleState_ = BLE_STATE_READY;
    Serial.println("Handshake complete");
    return;
  }
  if (!settingsSessionHandled_ && lastStatusMs_ != 0) {
    settingsSessionHandled_ = true;
    if (roasterState_ == ROASTER_IDLE && !cooling_) {
      applySettings(lastSettings_);
    } else {
      Serial.println("Skip settings push; roaster is not idle");
    }
  }
  if (settingsPushed_ && !settingsAcked_ && !settingsTimeout_) {
    settingsWaited_++;
    if (settingsWaited_ >= SETTINGS_WAIT_TICKS) {
      settingsTimeout_ = true;
      Serial.println("Settings acknowledgement timed out");
    }
  }
  if (stopRequested_) {
    stopWaitedS_++;
    const uint32_t retryS = static_cast<uint32_t>(coolMin_) * 60u + STOP_RETRY_MARGIN_S;
    if (stopWaitedS_ >= retryS) {
      stopWaitedS_ = 0;
      if (stopAttempts_ >= STOP_RETRY_LIMIT) {
        Serial.println("STOP retry limit reached");
        stopRequested_ = false;
      } else {
        stopAttempts_++;
        Serial.println("STOP retry");
        sendStop();
      }
    }
  }
  checkToken();
}

/** @brief Drain notifications, connect or scan, then run the heartbeat. */
void Sr900Ble::loop() {
  drainNotifyQueue();

  if (!connected_) {
    writeChr_ = nullptr;
  }

  if (doConnect_) {
    doConnect_ = false;
    connectToFound();
  } else if (!connected_ && wantScan_) {
    startScan();
  }

  const uint32_t now = millis();
  if (connected_ && (now - lastHeartbeatMs_) >= HEARTBEAT_MS) {
    lastHeartbeatMs_ = now;
    heartbeat();
  }

  if ((now - lastStatusPrintMs_) >= 1000) {
    lastStatusPrintMs_ = now;
    const Sr900Status s = status();
    Serial.printf("ble=%u roast=%u BT=%d ET=%d heat=%u fan=%u t=%u seq=%lu\n",
                  s.ble_state, s.roaster_state, s.bt_f, s.et_f, s.heat, s.fan,
                  s.roast_time_s, static_cast<unsigned long>(s.status_seq));
  }
}

/** @brief True when commands may be written. */
bool Sr900Ble::ready() const {
  return connected_ && handshakeDone_;
}

/** @brief Copy the latest roaster and link status. */
Sr900Status Sr900Ble::status() const {
  Sr900Status s{};
  s.ble_state = bleState_;
  s.roaster_state = roasterState_;
  s.bt_f = bt_;
  s.et_f = et_;
  s.active_f = active_;
  s.heat_raw = heat_;
  s.fan_raw = fan_;
  s.heat = statusCoolingByte_ ? 0 : heat_;
  s.fan = statusCoolingByte_ ? 0 : fan_;
  s.roast_time_s = roastTimeS_;
  s.status_seq = statusSeq_;
  s.last_status_ms = lastStatusMs_;
  s.token_fault = tokenFault_;
  s.handshake_fault = handshakeFault_;
  s.settings_timeout = settingsTimeout_;
  s.event_bits = eventBits_;
  s.last_reply = lastReply_;
  s.base_temp_f = baseTempF_;
  s.fw_major = fwMajor_;
  s.fw_minor = fwMinor_;
  s.fw_patch = fwPatch_;
  s.ble_chip = bleChip_;
  s.thermistor_flag = thermistorFlag_;
  s.start_refused = startRefused_;
  s.status_cooling = statusCoolingByte_;
  return s;
}

/**
 * @brief Send HEAT and start a token check.
 * @param level Level 0–9.
 */
bool Sr900Ble::setHeat(uint8_t level) {
  if (!ready()) {
    return false;
  }
  if (level > HEAT_FAN_MAX) {
    level = HEAT_FAN_MAX;
  }
  if (!sendHeat(level)) {
    return false;
  }
  lastHeat_ = level;
  heatCommanded_ = true;
  armTokenCheck();
  return true;
}

/**
 * @brief Send FAN and start a token check.
 * @param level Level 0–9.
 */
bool Sr900Ble::setFan(uint8_t level) {
  if (!ready()) {
    return false;
  }
  if (level > HEAT_FAN_MAX) {
    level = HEAT_FAN_MAX;
  }
  if (!sendFan(level)) {
    return false;
  }
  lastFan_ = level;
  fanCommanded_ = true;
  armTokenCheck();
  return true;
}

/**
 * @brief Send START. Heat and fan below 1 are raised to 1 in that frame.
 * @param roastMin Roast timer in minutes.
 * @param coolMin Cool timer in minutes.
 * @param heat Heater level. Zero is written as 1.
 * @param fan Fan level. Zero is written as 1.
 * @param autoStop Hardware auto-stop code.
 * @param coolFan Cooling fan level.
 */
bool Sr900Ble::startRoast(uint8_t roastMin, uint8_t coolMin, uint8_t heat, uint8_t fan,
                          uint8_t autoStop, uint8_t coolFan) {
  if (!ready()) {
    return false;
  }
  if (roastMin < 1) {
    roastMin = DEFAULT_ROAST_MIN;
  }
  if (roastMin > MAX_ROAST_MIN) {
    roastMin = MAX_ROAST_MIN;
  }
  if (coolMin < 1) {
    coolMin = DEFAULT_COOL_MIN;
  }
  if (coolMin > MAX_COOL_MIN) {
    coolMin = MAX_COOL_MIN;
  }
  if (heat < START_LEVEL_MIN) {
    heat = START_LEVEL_MIN;
  }
  if (fan < START_LEVEL_MIN) {
    fan = START_LEVEL_MIN;
  }
  if (heat > HEAT_FAN_MAX) {
    heat = HEAT_FAN_MAX;
  }
  if (fan > HEAT_FAN_MAX) {
    fan = HEAT_FAN_MAX;
  }
  if (coolFan > HEAT_FAN_MAX) {
    coolFan = HEAT_FAN_MAX;
  }
  coolMin_ = coolMin;
  if (!sendStart(roastMin, coolMin, heat, fan, autoStop, coolFan)) {
    return false;
  }
  cooling_ = false;
  stopRequested_ = false;
  stopAttempts_ = 0;
  stopWaitedS_ = 0;
  lastHeat_ = heat;
  lastFan_ = fan;
  heatCommanded_ = true;
  fanCommanded_ = true;
  armTokenCheck();
  return true;
}

/** @brief Send COOL_DN and remember that cooling is in progress. */
bool Sr900Ble::coolDown() {
  if (!ready()) {
    return false;
  }
  if (!sendCoolDn()) {
    return false;
  }
  cooling_ = true;
  stopRequested_ = false;
  stopAttempts_ = 0;
  stopWaitedS_ = 0;
  return true;
}

/**
 * @brief Send STOP and start the retry timer.
 * @param coolMin Cool minutes used to space retries.
 */
bool Sr900Ble::stopRoast(uint8_t coolMin) {
  if (!ready()) {
    return false;
  }
  if (coolMin >= 1 && coolMin <= MAX_COOL_MIN) {
    coolMin_ = coolMin;
  }
  stopRequested_ = true;
  stopAttempts_ = 1;
  stopWaitedS_ = 0;
  return sendStop();
}

/**
 * @brief Write settings when the roaster is idle.
 * @param settings Validated 0x2B bitmask.
 */
bool Sr900Ble::applySettings(uint8_t settings) {
  if (!ready()) {
    return false;
  }
  if (cooling_ || roasterState_ == ROASTER_ROASTING || roasterState_ == ROASTER_COOLING) {
    Serial.println("Ignore settings write while roasting or cooling");
    return false;
  }
  lastSettings_ = settings;
  return sendSettings();
}

/** @brief Drop the link and scan again. */
void Sr900Ble::requestReconnect() {
  if (client_ != nullptr && client_->isConnected()) {
    client_->disconnect();
  }
  connected_ = false;
  writeChr_ = nullptr;
  wantScan_ = true;
  bleState_ = BLE_STATE_SCANNING;
  resetSession();
}
