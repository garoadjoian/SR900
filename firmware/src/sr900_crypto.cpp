/**
 * @file sr900_crypto.cpp
 * @brief SR900 v02.06.06 AUTH1/AUTH2 verification and AES-128-GCM transport.
 */

#include "sr900_crypto.h"

#include <Arduino.h>
#include <string.h>

#include "psa/crypto.h"

namespace {

constexpr uint8_t AUTH_VERSION = 0x01;
constexpr size_t AUTH1_LEN = 129;
constexpr size_t AUTH2_LEN = 361;
constexpr size_t FRAME_LEN = 34;
constexpr size_t WIRE_LEN = 60;
constexpr uint8_t DIR_C2D = 0x01;
constexpr uint8_t DIR_D2C = 0x02;

constexpr uint8_t PSK[32] = {
    0x98, 0x35, 0xE9, 0x75, 0x4E, 0x42, 0x0A, 0xB6, 0x78, 0xBB, 0xB4, 0x91,
    0x72, 0xD2, 0x36, 0xF7, 0x8E, 0xF7, 0xD7, 0xBA, 0x1A, 0xC8, 0xC6, 0xEA,
    0x16, 0xE0, 0xA4, 0x18, 0x56, 0xD1, 0xCE, 0xE3};

constexpr uint8_t CA_PUB[65] = {
    0x04, 0xB3, 0x0D, 0x2B, 0x46, 0xA9, 0x77, 0x69, 0x1B, 0x8D, 0x0A, 0x9C,
    0xE3, 0x99, 0xB9, 0xF8, 0x34, 0xD8, 0x21, 0x7B, 0x4B, 0x4B, 0x17, 0xF5,
    0x06, 0x87, 0x4A, 0xBA, 0xAB, 0x42, 0x98, 0x49, 0x97, 0xF3, 0x51, 0x6E,
    0x39, 0x82, 0x0E, 0xA0, 0x30, 0x27, 0x66, 0xC2, 0xDF, 0x1D, 0xD1, 0x88,
    0x01, 0x59, 0x95, 0x97, 0x23, 0x5B, 0x3F, 0xDD, 0x2E, 0xBC, 0x12, 0xCD,
    0x17, 0xE4, 0x37, 0xE7, 0x9D};

constexpr char AUTH1_LABEL[] = "SR900-AUTH1";
constexpr char AUTH2_LABEL[] = "SR900-AUTH2";
constexpr char SIG2_LABEL[] = "SR900-SIG2";
constexpr char HKDF_INFO[] = "SR900-BLE-v1";

bool g_psaReady = false;

/**
 * @brief Constant-time equality for two equal-length buffers.
 */
bool equalBytes(const uint8_t *a, const uint8_t *b, size_t len) {
  uint8_t diff = 0;
  for (size_t i = 0; i < len; ++i) {
    diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
  }
  return diff == 0;
}

/**
 * @brief Import a 32-byte HMAC-SHA256 key.
 */
bool importHmacKey(const uint8_t key[32], mbedtls_svc_key_id_t *id) {
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_VERIFY_MESSAGE);
  psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
  const psa_status_t st = psa_import_key(&attr, key, 32, id);
  psa_reset_key_attributes(&attr);
  return st == PSA_SUCCESS;
}

/**
 * @brief HMAC-SHA256 with a raw 32-byte key.
 */
bool hmacSha256(const uint8_t key[32], const uint8_t *msg, size_t msgLen, uint8_t out[32]) {
  mbedtls_svc_key_id_t id = 0;
  if (!importHmacKey(key, &id)) {
    return false;
  }
  size_t outLen = 0;
  const psa_status_t st =
      psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg, msgLen, out, 32, &outLen);
  psa_destroy_key(id);
  return st == PSA_SUCCESS && outLen == 32;
}

/**
 * @brief SHA-256 of one buffer.
 */
bool sha256(const uint8_t *msg, size_t msgLen, uint8_t out[32]) {
  size_t outLen = 0;
  return psa_hash_compute(PSA_ALG_SHA_256, msg, msgLen, out, 32, &outLen) == PSA_SUCCESS &&
         outLen == 32;
}

/**
 * @brief Import an uncompressed P-256 public key for ECDSA verify.
 */
bool importVerifyKey(const uint8_t pub65[65], mbedtls_svc_key_id_t *id) {
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  const psa_status_t st = psa_import_key(&attr, pub65, 65, id);
  psa_reset_key_attributes(&attr);
  return st == PSA_SUCCESS;
}

/**
 * @brief Verify a raw r||s ECDSA-P256 signature over a SHA-256 digest.
 */
bool verifyEcdsa(const uint8_t pub65[65], const uint8_t digest[32], const uint8_t sig[64]) {
  mbedtls_svc_key_id_t id = 0;
  if (!importVerifyKey(pub65, &id)) {
    return false;
  }
  const psa_status_t st =
      psa_verify_hash(id, PSA_ALG_ECDSA(PSA_ALG_SHA_256), digest, 32, sig, 64);
  psa_destroy_key(id);
  return st == PSA_SUCCESS;
}

/**
 * @brief Build uncompressed SEC1 bytes from X||Y.
 */
void uncompressedPub(const uint8_t x[32], const uint8_t y[32], uint8_t out[65]) {
  out[0] = 0x04;
  memcpy(out + 1, x, 32);
  memcpy(out + 33, y, 32);
}

/**
 * @brief Write a big-endian uint64.
 */
void putBe64(uint8_t *out, uint64_t value) {
  for (int i = 7; i >= 0; --i) {
    out[i] = static_cast<uint8_t>(value & 0xFF);
    value >>= 8;
  }
}

/**
 * @brief Read a big-endian uint64.
 */
uint64_t getBe64(const uint8_t *in) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | in[i];
  }
  return value;
}

}  // namespace

/** @brief Initialize PSA Crypto once. */
bool Sr900Crypto::begin() {
  if (g_psaReady) {
    return true;
  }
  if (psa_crypto_init() != PSA_SUCCESS) {
    Serial.println("PSA crypto init failed");
    return false;
  }
  g_psaReady = true;
  return true;
}

/** @brief Drop session keys and handshake material. */
void Sr900Crypto::reset() {
  destroyKeys();
  ready_ = false;
  haveAuth1_ = false;
  txCounter_ = 0;
  rxCounter_ = 0;
  memset(clientNonce_, 0, sizeof(clientNonce_));
  memset(clientPubX_, 0, sizeof(clientPubX_));
  memset(clientPubY_, 0, sizeof(clientPubY_));
  memset(noncePrefixC2d_, 0, sizeof(noncePrefixC2d_));
  memset(noncePrefixD2c_, 0, sizeof(noncePrefixD2c_));
}

/** @brief True after AUTH2 has been accepted. */
bool Sr900Crypto::ready() const {
  return ready_;
}

/** @brief Destroy PSA key ids held by this session. */
void Sr900Crypto::destroyKeys() {
  if (ephKeyId_ != 0) {
    psa_destroy_key(ephKeyId_);
    ephKeyId_ = 0;
  }
  if (keyC2dId_ != 0) {
    psa_destroy_key(keyC2dId_);
    keyC2dId_ = 0;
  }
  if (keyD2cId_ != 0) {
    psa_destroy_key(keyD2cId_);
    keyD2cId_ = 0;
  }
}

/**
 * @brief Import a 16-byte AES-GCM key.
 * @param key Raw AES-128 key.
 * @param id Receives the PSA key id.
 */
bool Sr900Crypto::importAesKey(const uint8_t key[16], uint32_t *id) {
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attr, 128);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&attr, PSA_ALG_GCM);
  mbedtls_svc_key_id_t kid = 0;
  const psa_status_t st = psa_import_key(&attr, key, 16, &kid);
  psa_reset_key_attributes(&attr);
  if (st != PSA_SUCCESS) {
    return false;
  }
  *id = static_cast<uint32_t>(kid);
  return true;
}

/**
 * @brief Build a 129-byte AUTH1 frame and keep the ephemeral private key.
 * @param out AUTH1 buffer.
 */
bool Sr900Crypto::makeAuth1(uint8_t out[129]) {
  if (!g_psaReady && !begin()) {
    return false;
  }
  reset();
  if (psa_generate_random(clientNonce_, sizeof(clientNonce_)) != PSA_SUCCESS) {
    Serial.println("AUTH1 nonce failed");
    return false;
  }

  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDH);
  mbedtls_svc_key_id_t kid = 0;
  psa_status_t st = psa_generate_key(&attr, &kid);
  psa_reset_key_attributes(&attr);
  if (st != PSA_SUCCESS) {
    Serial.printf("AUTH1 keygen failed %d\n", static_cast<int>(st));
    return false;
  }
  ephKeyId_ = static_cast<uint32_t>(kid);

  uint8_t pub[65];
  size_t pubLen = 0;
  st = psa_export_public_key(kid, pub, sizeof(pub), &pubLen);
  if (st != PSA_SUCCESS || pubLen != 65 || pub[0] != 0x04) {
    Serial.println("AUTH1 public export failed");
    reset();
    return false;
  }
  memcpy(clientPubX_, pub + 1, 32);
  memcpy(clientPubY_, pub + 33, 32);

  out[0] = AUTH_VERSION;
  memcpy(out + 1, clientNonce_, 32);
  memcpy(out + 33, clientPubX_, 32);
  memcpy(out + 65, clientPubY_, 32);

  uint8_t macMsg[11 + 97];
  memcpy(macMsg, AUTH1_LABEL, 11);
  memcpy(macMsg + 11, out, 97);
  if (!hmacSha256(PSK, macMsg, sizeof(macMsg), out + 97)) {
    Serial.println("AUTH1 HMAC failed");
    reset();
    return false;
  }
  haveAuth1_ = true;
  return true;
}

/**
 * @brief Verify AUTH2 and derive directional AES-GCM keys.
 * @param auth2 Reassembled 361-byte AUTH2 payload.
 * @param len AUTH2 length.
 */
bool Sr900Crypto::acceptAuth2(const uint8_t *auth2, size_t len) {
  if (!haveAuth1_ || ephKeyId_ == 0 || auth2 == nullptr || len != AUTH2_LEN) {
    return false;
  }
  if (auth2[0] != AUTH_VERSION) {
    Serial.println("AUTH2 version mismatch");
    return false;
  }

  const uint8_t *deviceId = auth2 + 0x01;
  const uint8_t *deviceNonce = auth2 + 0x11;
  const uint8_t *deviceEph = auth2 + 0x31;
  const uint8_t *cert = auth2 + 0x71;
  const uint8_t *certSig = auth2 + 0xC9;
  const uint8_t *auth2Hmac = auth2 + 0x109;
  const uint8_t *deviceSig = auth2 + 0x129;

  if (memcmp(cert, "RTC1", 4) != 0 || cert[4] != 0x01 || cert[5] != 0x01 || cert[6] != 0x00 ||
      cert[7] != 0x00) {
    Serial.println("AUTH2 cert header mismatch");
    return false;
  }
  if (memcmp(cert + 8, deviceId, 16) != 0) {
    Serial.println("AUTH2 cert device id mismatch");
    return false;
  }

  uint8_t digest[32];
  if (!sha256(cert, 88, digest) || !verifyEcdsa(CA_PUB, digest, certSig)) {
    Serial.println("AUTH2 cert signature failed");
    return false;
  }

  uint8_t hmacMsg[11 + 1 + 32 + 32 + 32 + 0x108];
  size_t off = 0;
  memcpy(hmacMsg + off, AUTH2_LABEL, 11);
  off += 11;
  hmacMsg[off++] = AUTH_VERSION;
  memcpy(hmacMsg + off, clientNonce_, 32);
  off += 32;
  memcpy(hmacMsg + off, clientPubX_, 32);
  off += 32;
  memcpy(hmacMsg + off, clientPubY_, 32);
  off += 32;
  memcpy(hmacMsg + off, auth2 + 0x01, 0x108);
  off += 0x108;
  uint8_t expectHmac[32];
  if (!hmacSha256(PSK, hmacMsg, off, expectHmac) || !equalBytes(expectHmac, auth2Hmac, 32)) {
    Serial.println("AUTH2 HMAC failed");
    return false;
  }

  uint8_t identPub[65];
  uncompressedPub(cert + 0x18, cert + 0x38, identPub);
  uint8_t sigMsg[10 + 1 + 32 + 32 + 32 + 0x128];
  off = 0;
  memcpy(sigMsg + off, SIG2_LABEL, 10);
  off += 10;
  sigMsg[off++] = AUTH_VERSION;
  memcpy(sigMsg + off, clientNonce_, 32);
  off += 32;
  memcpy(sigMsg + off, clientPubX_, 32);
  off += 32;
  memcpy(sigMsg + off, clientPubY_, 32);
  off += 32;
  memcpy(sigMsg + off, auth2 + 0x01, 0x128);
  off += 0x128;
  if (!sha256(sigMsg, off, digest) || !verifyEcdsa(identPub, digest, deviceSig)) {
    Serial.println("AUTH2 device signature failed");
    return false;
  }

  uint8_t peerPub[65];
  uncompressedPub(deviceEph, deviceEph + 32, peerPub);
  uint8_t ecdh[32];
  size_t ecdhLen = 0;
  psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, ephKeyId_, peerPub, 65, ecdh, sizeof(ecdh),
                                          &ecdhLen);
  if (st != PSA_SUCCESS || ecdhLen != 32) {
    Serial.printf("AUTH2 ECDH failed %d\n", static_cast<int>(st));
    return false;
  }

  uint8_t saltMsg[80];
  memcpy(saltMsg, clientNonce_, 32);
  memcpy(saltMsg + 32, deviceNonce, 32);
  memcpy(saltMsg + 64, deviceId, 16);
  uint8_t salt[32];
  if (!hmacSha256(PSK, saltMsg, sizeof(saltMsg), salt)) {
    Serial.println("AUTH2 salt HMAC failed");
    return false;
  }

  psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
  st = psa_key_derivation_setup(&op, PSA_ALG_HKDF(PSA_ALG_SHA_256));
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, 32);
  }
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SECRET, ecdh, 32);
  }
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO,
                                        reinterpret_cast<const uint8_t *>(HKDF_INFO), 12);
  }
  uint8_t okm[40];
  if (st == PSA_SUCCESS) {
    st = psa_key_derivation_output_bytes(&op, okm, sizeof(okm));
  }
  psa_key_derivation_abort(&op);
  memset(ecdh, 0, sizeof(ecdh));
  if (st != PSA_SUCCESS) {
    Serial.printf("AUTH2 HKDF failed %d\n", static_cast<int>(st));
    return false;
  }

  if (!importAesKey(okm, &keyC2dId_) || !importAesKey(okm + 16, &keyD2cId_)) {
    Serial.println("AUTH2 AES key import failed");
    memset(okm, 0, sizeof(okm));
    destroyKeys();
    return false;
  }
  memcpy(noncePrefixC2d_, okm + 32, 4);
  memcpy(noncePrefixD2c_, okm + 36, 4);
  memset(okm, 0, sizeof(okm));
  psa_destroy_key(ephKeyId_);
  ephKeyId_ = 0;
  txCounter_ = 0;
  rxCounter_ = 0;
  ready_ = true;
  Serial.println("AUTH2 accepted, encrypted session ready");
  return true;
}

/**
 * @brief Encrypt one 34-byte legacy frame into a 60-byte client-to-device packet.
 * @param plain Legacy frame.
 * @param out Wire packet.
 */
bool Sr900Crypto::encryptC2d(const uint8_t plain[34], uint8_t out[60]) {
  if (!ready_ || keyC2dId_ == 0) {
    return false;
  }
  const uint64_t counter = txCounter_ + 1;
  out[0] = AUTH_VERSION;
  out[1] = DIR_C2D;
  putBe64(out + 2, counter);

  uint8_t nonce[12];
  memcpy(nonce, noncePrefixC2d_, 4);
  memcpy(nonce + 4, out + 2, 8);

  size_t cipherLen = 0;
  const psa_status_t st =
      psa_aead_encrypt(keyC2dId_, PSA_ALG_GCM, nonce, sizeof(nonce), out, 10, plain, FRAME_LEN,
                       out + 10, WIRE_LEN - 10, &cipherLen);
  if (st != PSA_SUCCESS || cipherLen != 50) {
    Serial.printf("AES-GCM encrypt failed %d\n", static_cast<int>(st));
    return false;
  }
  txCounter_ = counter;
  return true;
}

/**
 * @brief Decrypt one 60-byte device-to-client packet into a 34-byte legacy frame.
 * @param in Wire packet.
 * @param plain Legacy frame.
 */
bool Sr900Crypto::decryptD2c(const uint8_t in[60], uint8_t plain[34]) {
  if (!ready_ || keyD2cId_ == 0) {
    return false;
  }
  if (in[0] != AUTH_VERSION || in[1] != DIR_D2C) {
    return false;
  }
  const uint64_t counter = getBe64(in + 2);
  if (counter == 0 || counter <= rxCounter_) {
    Serial.println("AES-GCM counter replay");
    return false;
  }

  uint8_t nonce[12];
  memcpy(nonce, noncePrefixD2c_, 4);
  memcpy(nonce + 4, in + 2, 8);

  size_t plainLen = 0;
  const psa_status_t st =
      psa_aead_decrypt(keyD2cId_, PSA_ALG_GCM, nonce, sizeof(nonce), in, 10, in + 10, 50, plain,
                       FRAME_LEN, &plainLen);
  if (st != PSA_SUCCESS || plainLen != FRAME_LEN) {
    Serial.printf("AES-GCM decrypt failed %d\n", static_cast<int>(st));
    return false;
  }
  rxCounter_ = counter;
  return true;
}
