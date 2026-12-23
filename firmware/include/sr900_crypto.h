/**
 * @file sr900_crypto.h
 * @brief AUTH1/AUTH2 handshake and AES-128-GCM framing for SR900 firmware v02.06.06.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

class Sr900Crypto {
 public:
  bool begin();
  void reset();
  bool ready() const;
  bool makeAuth1(uint8_t out[129]);
  bool acceptAuth2(const uint8_t *auth2, size_t len);
  bool encryptC2d(const uint8_t plain[34], uint8_t out[60]);
  bool decryptD2c(const uint8_t in[60], uint8_t plain[34]);

 private:
  void destroyKeys();
  bool importAesKey(const uint8_t key[16], uint32_t *id);

  /** @brief Session keys have been derived. */
  bool ready_ = false;
  /** @brief AUTH1 was built and is waiting for AUTH2. */
  bool haveAuth1_ = false;
  /** @brief PSA id of the ephemeral P-256 key pair. Zero when none. */
  uint32_t ephKeyId_ = 0;
  /** @brief PSA id of the client-to-device AES-128-GCM key. */
  uint32_t keyC2dId_ = 0;
  /** @brief PSA id of the device-to-client AES-128-GCM key. */
  uint32_t keyD2cId_ = 0;
  /** @brief Client nonce from the last AUTH1. */
  uint8_t clientNonce_[32] = {};
  /** @brief Client ephemeral public X from the last AUTH1. */
  uint8_t clientPubX_[32] = {};
  /** @brief Client ephemeral public Y from the last AUTH1. */
  uint8_t clientPubY_[32] = {};
  /** @brief GCM nonce prefix for client-to-device packets. */
  uint8_t noncePrefixC2d_[4] = {};
  /** @brief GCM nonce prefix for device-to-client packets. */
  uint8_t noncePrefixD2c_[4] = {};
  /** @brief Last client-to-device counter written. Next packet uses +1. */
  uint64_t txCounter_ = 0;
  /** @brief Last accepted device-to-client counter. */
  uint64_t rxCounter_ = 0;
};
