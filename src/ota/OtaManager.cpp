//
// Created by dkulpa on 8.12.2026.
//

#include "OtaManager.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include <Preferences.h>
#include <esp_ota_ops.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

namespace ota {

#if __cplusplus < 201703L
constexpr char OtaManager::OTA_SIGN_DOMAIN[];
#endif

namespace {

constexpr const char* NVS_OTA_NS         = "ota";
constexpr const char* NVS_KEY_FW_ID      = "fw_id";
constexpr const char* NVS_KEY_HW_ID      = "hw_id";
constexpr const char* NVS_KEY_FW_VER     = "fw_ver";
constexpr const char* NVS_KEY_SIZE       = "size";
constexpr const char* NVS_KEY_SHA256     = "sha256";
constexpr const char* NVS_KEY_OFFSET     = "offset";

void writeLe16(uint8_t* dst, uint16_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

void writeLe32(uint8_t* dst, uint32_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

int sha256StartsCompat(mbedtls_sha256_context* ctx) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_starts(ctx, 0);
#else
    return mbedtls_sha256_starts_ret(ctx, 0);
#endif
}

int sha256UpdateCompat(mbedtls_sha256_context* ctx, const unsigned char* input, size_t ilen) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_update(ctx, input, ilen);
#else
    return mbedtls_sha256_update_ret(ctx, input, ilen);
#endif
}

int sha256FinishCompat(mbedtls_sha256_context* ctx, unsigned char output[32]) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_finish(ctx, output);
#else
    return mbedtls_sha256_finish_ret(ctx, output);
#endif
}

bool findJsonKeyValueStart(const std::string& json, const char* key, size_t& outPos) {
    const std::string pattern = std::string("\"") + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) {
        return false;
    }
    pos += pattern.size();

    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != ':') {
        return false;
    }
    ++pos;

    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size()) {
        return false;
    }

    outPos = pos;
    return true;
}

bool extractJsonUint32(const std::string& json, const char* key, uint32_t& outVal) {
    size_t pos = 0;
    if (!findJsonKeyValueStart(json, key, pos)) {
        return false;
    }
    if (!std::isdigit(static_cast<unsigned char>(json[pos]))) {
        return false;
    }

    char* endPtr = nullptr;
    const unsigned long parsed = std::strtoul(json.c_str() + pos, &endPtr, 10);
    if (endPtr == json.c_str() + pos) {
        return false;
    }
    outVal = static_cast<uint32_t>(parsed);
    return true;
}

bool extractJsonString(const std::string& json, const char* key, std::string& outStr) {
    size_t pos = 0;
    if (!findJsonKeyValueStart(json, key, pos) || json[pos] != '"') {
        return false;
    }
    ++pos;

    const size_t endQuote = json.find('"', pos);
    if (endQuote == std::string::npos) {
        return false;
    }

    outStr = json.substr(pos, endQuote - pos);
    return true;
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool decodeHexExact(const std::string& hex, uint8_t* out, size_t expectedBytes) {
    if (out == nullptr || hex.size() != expectedBytes * 2) {
        return false;
    }
    for (size_t i = 0; i < expectedBytes; ++i) {
        const int hi = hexNibble(hex[i * 2]);
        const int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool decodeBase64Exact(const std::string& b64, uint8_t* out, size_t expectedBytes) {
    if (out == nullptr || b64.empty()) {
        return false;
    }
    size_t decodedLen = 0;
    const int rc = mbedtls_base64_decode(
        out, expectedBytes, &decodedLen,
        reinterpret_cast<const unsigned char*>(b64.data()), b64.size()
    );
    return rc == 0 && decodedLen == expectedBytes;
}

} // namespace

// ============================================================================
// Inicjalizacja i potwierdzanie rozruchu (rollback)
// ============================================================================

bool OtaManager::init(uint16_t localHwId,
                      uint32_t localFwVersion,
                      const uint8_t manufacturerPubKey64[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]) {
    if (manufacturerPubKey64 == nullptr) {
        return false;
    }

    localHwId_  = localHwId;
    localFwVer_ = localFwVersion;
    std::memcpy(manuPubKey_, manufacturerPubKey64, sizeof(manuPubKey_));
    initialized_ = true;

    state_                = State::Idle;
    lastError_            = OtaError::None;
    updatePartition_      = nullptr;
    writtenOffset_        = 0;
    erasedUntil_          = 0;
    lastCheckpointOffset_ = 0;
    return true;
}

bool OtaManager::confirmRunningAppIfPending() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr) {
        return false;
    }

    esp_ota_img_states_t otaState = ESP_OTA_IMG_UNDEFINED;
    const esp_err_t stateErr = esp_ota_get_state_partition(running, &otaState);
    if (stateErr == ESP_OK && otaState == ESP_OTA_IMG_PENDING_VERIFY) {
        return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
    }

    // Jeśli obraz jest już VALID lub bootloader nie ma włączonego rollbacku — nic do zrobienia
    return true;
}

// ============================================================================
// Parsowanie i weryfikacja manifestu
// ============================================================================

bool OtaManager::parseManifestJson(const std::string& json, OtaManifest& outManifest) {
    outManifest = OtaManifest{};

    uint32_t fwId  = 0;
    uint32_t hwId  = 0;
    uint32_t fwVer = 0;
    uint32_t size  = 0;
    std::string shaHex;
    std::string sigB64;

    if (!extractJsonUint32(json, "fw_id", fwId) ||
        !extractJsonUint32(json, "hw_id", hwId) ||
        !extractJsonUint32(json, "fw_version", fwVer) ||
        !extractJsonUint32(json, "size", size) ||
        !extractJsonString(json, "sha256", shaHex) ||
        !extractJsonString(json, "signature", sigB64)) {
        return false;
    }

    if (fwId == 0 || hwId > 0xFFFFu || size == 0) {
        return false;
    }

    if (!decodeHexExact(shaHex, outManifest.sha256, sizeof(outManifest.sha256)) ||
        !decodeBase64Exact(sigB64, outManifest.signature, sizeof(outManifest.signature))) {
        outManifest = OtaManifest{};
        return false;
    }

    outManifest.fwId      = fwId;
    outManifest.hwId      = static_cast<uint16_t>(hwId);
    outManifest.fwVersion = fwVer;
    outManifest.size      = size;
    return true;
}

bool OtaManager::verifyManifestSignature(
    const OtaManifest& manifest,
    const uint8_t manufacturerPubKey64[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]) {
    if (manufacturerPubKey64 == nullptr || manifest.fwId == 0 || manifest.size == 0) {
        return false;
    }

    // TBS(42 B) = hwId_LE(2) || fwVersion_LE(4) || size_LE(4) || sha256(32)
    uint8_t tbs[MANIFEST_TBS_LEN]{};
    writeLe16(tbs + 0, manifest.hwId);
    writeLe32(tbs + 2, manifest.fwVersion);
    writeLe32(tbs + 6, manifest.size);
    std::memcpy(tbs + 10, manifest.sha256, bleln::BLELNCrypto::SHA256_LEN);

    const bleln::ByteSpan parts[2] = {
        {reinterpret_cast<const uint8_t*>(OTA_SIGN_DOMAIN), OTA_SIGN_DOMAIN_LEN},
        {tbs, sizeof(tbs)}
    };

    uint8_t hash[bleln::BLELNCrypto::SHA256_LEN]{};
    const bool ok =
        bleln::BLELNCrypto::sha256Multi(parts, 2, hash) &&
        bleln::BLELNCrypto::ecdsaP256VerifyHash(
            hash, manifest.signature,
            manufacturerPubKey64, bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN
        );

    bleln::BLELNCrypto::zeroize(hash, sizeof(hash));
    return ok;
}

// ============================================================================
// Przebieg zapisu obrazu na nieaktywną partycję OTA
// ============================================================================

bool OtaManager::beginWithManifest(const OtaManifest& manifest) {
    if (!initialized_) {
        return fail(OtaError::NotInitialized);
    }

    if (manifest.fwId == 0 || manifest.size == 0) {
        return fail(OtaError::InvalidManifest);
    }
    if (manifest.hwId != localHwId_) {
        return fail(OtaError::WrongHardware);
    }
    if (manifest.fwVersion <= localFwVer_) {
        return fail(OtaError::NotNewerVersion);
    }
    if (!verifyManifestSignature(manifest, manuPubKey_)) {
        return fail(OtaError::SignatureInvalid);
    }

    const esp_partition_t* nextPart = esp_ota_get_next_update_partition(nullptr);
    if (nextPart == nullptr) {
        return fail(OtaError::NoOtaPartition);
    }
    if (manifest.size > nextPart->size) {
        return fail(OtaError::ImageTooLarge);
    }

    manifest_        = manifest;
    updatePartition_ = nextPart;
    lastError_       = OtaError::None;

    uint32_t resumedOffset = 0;
    if (loadMatchingCheckpoint(manifest_, resumedOffset)) {
        writtenOffset_        = resumedOffset;
        erasedUntil_          = resumedOffset;
        lastCheckpointOffset_ = resumedOffset;
    } else {
        clearCheckpoint();
        writtenOffset_        = 0;
        erasedUntil_          = 0;
        lastCheckpointOffset_ = 0;
    }

    state_ = State::Downloading;
    return true;
}

bool OtaManager::writeChunk(uint32_t offset, const uint8_t* data, size_t len) {
    if (state_ != State::Downloading || updatePartition_ == nullptr) {
        return fail(OtaError::NotInitialized);
    }
    if (data == nullptr || len == 0) {
        return fail(OtaError::InvalidManifest);
    }
    if (offset != writtenOffset_ || len > (manifest_.size - writtenOffset_)) {
        return fail(OtaError::OffsetMismatch);
    }

    const uint32_t endOffset = offset + static_cast<uint32_t>(len);

    // Przyrostowe kasowanie sektorów 4 KB przed zapisem (chroni też wznowienie po zaniku zasilania)
    while (erasedUntil_ < endOffset) {
        if ((erasedUntil_ + FLASH_SECTOR_SIZE) > updatePartition_->size) {
            return fail(OtaError::ImageTooLarge);
        }
        if (esp_partition_erase_range(updatePartition_, erasedUntil_, FLASH_SECTOR_SIZE) != ESP_OK) {
            return fail(OtaError::FlashEraseFailed);
        }
        erasedUntil_ += FLASH_SECTOR_SIZE;
    }

    if (esp_partition_write(updatePartition_, offset, data, len) != ESP_OK) {
        return fail(OtaError::FlashWriteFailed);
    }

    writtenOffset_ = endOffset;

    const uint32_t alignedCheckpoint = (writtenOffset_ / CHECKPOINT_INTERVAL) * CHECKPOINT_INTERVAL;
    if (alignedCheckpoint > lastCheckpointOffset_) {
        saveCheckpoint(alignedCheckpoint);
        lastCheckpointOffset_ = alignedCheckpoint;
    }

    return true;
}

bool OtaManager::finalizeAndSetBoot() {
    if (state_ != State::Downloading || updatePartition_ == nullptr ||
        writtenOffset_ != manifest_.size) {
        return fail(OtaError::OffsetMismatch);
    }

    uint8_t readBuf[1024]{};
    uint8_t computedHash[bleln::BLELNCrypto::SHA256_LEN]{};

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);

    if (sha256StartsCompat(&ctx) != 0) {
        mbedtls_sha256_free(&ctx);
        clearCheckpoint();
        return fail(OtaError::FlashReadFailed);
    }

    uint32_t pos = 0;
    while (pos < manifest_.size) {
        const size_t toRead = std::min<size_t>(sizeof(readBuf), manifest_.size - pos);
        if (esp_partition_read(updatePartition_, pos, readBuf, toRead) != ESP_OK) {
            mbedtls_sha256_free(&ctx);
            clearCheckpoint();
            return fail(OtaError::FlashReadFailed);
        }

        if (pos == 0 && readBuf[0] != ESP_IMAGE_MAGIC_BYTE) {
            mbedtls_sha256_free(&ctx);
            clearCheckpoint();
            return fail(OtaError::BadImageMagic);
        }

        if (sha256UpdateCompat(&ctx, readBuf, toRead) != 0) {
            mbedtls_sha256_free(&ctx);
            clearCheckpoint();
            return fail(OtaError::HashMismatch);
        }
        pos += static_cast<uint32_t>(toRead);
    }

    const int finRc = sha256FinishCompat(&ctx, computedHash);
    mbedtls_sha256_free(&ctx);

    if (finRc != 0 ||
        !bleln::BLELNCrypto::constantTimeEqual(computedHash, manifest_.sha256, sizeof(computedHash))) {
        clearCheckpoint();
        return fail(OtaError::HashMismatch);
    }

    if (esp_ota_set_boot_partition(updatePartition_) != ESP_OK) {
        clearCheckpoint();
        return fail(OtaError::SetBootFailed);
    }

    clearCheckpoint();
    state_ = State::ReadyToReboot;
    return true;
}

void OtaManager::abort(bool clearSavedCheckpoint) {
    if (clearSavedCheckpoint) {
        clearCheckpoint();
    }
    state_                = State::Idle;
    lastError_            = OtaError::None;
    manifest_             = OtaManifest{};
    updatePartition_      = nullptr;
    writtenOffset_        = 0;
    erasedUntil_          = 0;
    lastCheckpointOffset_ = 0;
}

// ============================================================================
// Stan i checkpoint NVS
// ============================================================================

OtaManager::State OtaManager::getState() const {
    return state_;
}

OtaError OtaManager::getLastError() const {
    return lastError_;
}

const OtaManifest& OtaManager::getActiveManifest() const {
    return manifest_;
}

uint32_t OtaManager::getWrittenOffset() const {
    return writtenOffset_;
}

uint32_t OtaManager::getRemainingBytes() const {
    if (state_ != State::Downloading || writtenOffset_ >= manifest_.size) {
        return 0;
    }
    return manifest_.size - writtenOffset_;
}

bool OtaManager::isDownloadComplete() const {
    return state_ == State::Downloading &&
           manifest_.size > 0 &&
           writtenOffset_ == manifest_.size;
}

uint8_t OtaManager::getProgressPercent() const {
    if (manifest_.size == 0) {
        return 0;
    }
    const uint64_t pct = (static_cast<uint64_t>(writtenOffset_) * 100ULL) / manifest_.size;
    return static_cast<uint8_t>(pct > 100ULL ? 100ULL : pct);
}

bool OtaManager::fail(OtaError err) {
    state_     = State::Failed;
    lastError_ = err;
    return false;
}

bool OtaManager::loadMatchingCheckpoint(const OtaManifest& manifest, uint32_t& outOffset) const {
    outOffset = 0;

    Preferences prefs;
    if (!prefs.begin(NVS_OTA_NS, true)) {
        return false;
    }

    const uint32_t savedFwId   = prefs.getUInt(NVS_KEY_FW_ID, 0);
    const uint16_t savedHwId   = prefs.getUShort(NVS_KEY_HW_ID, 0);
    const uint32_t savedFwVer  = prefs.getUInt(NVS_KEY_FW_VER, 0);
    const uint32_t savedSize   = prefs.getUInt(NVS_KEY_SIZE, 0);
    const uint32_t savedOffset = prefs.getUInt(NVS_KEY_OFFSET, 0);

    uint8_t savedSha[bleln::BLELNCrypto::SHA256_LEN]{};
    const size_t shaLen = prefs.getBytes(NVS_KEY_SHA256, savedSha, sizeof(savedSha));
    prefs.end();

    if (savedFwId != manifest.fwId ||
        savedHwId != manifest.hwId ||
        savedFwVer != manifest.fwVersion ||
        savedSize != manifest.size ||
        shaLen != sizeof(savedSha) ||
        !bleln::BLELNCrypto::constantTimeEqual(savedSha, manifest.sha256, sizeof(savedSha))) {
        return false;
    }

    if (savedOffset == 0 ||
        savedOffset >= manifest.size ||
        (savedOffset % FLASH_SECTOR_SIZE) != 0) {
        return false;
    }

    outOffset = savedOffset;
    return true;
}

void OtaManager::saveCheckpoint(uint32_t alignedOffset) const {
    Preferences prefs;
    if (!prefs.begin(NVS_OTA_NS, false)) {
        return;
    }

    prefs.putUInt(NVS_KEY_FW_ID, manifest_.fwId);
    prefs.putUShort(NVS_KEY_HW_ID, manifest_.hwId);
    prefs.putUInt(NVS_KEY_FW_VER, manifest_.fwVersion);
    prefs.putUInt(NVS_KEY_SIZE, manifest_.size);
    prefs.putBytes(NVS_KEY_SHA256, manifest_.sha256, sizeof(manifest_.sha256));
    prefs.putUInt(NVS_KEY_OFFSET, alignedOffset);
    prefs.end();
}

void OtaManager::clearCheckpoint() const {
    Preferences prefs;
    if (!prefs.begin(NVS_OTA_NS, false)) {
        return;
    }
    prefs.clear();
    prefs.end();
}

} // namespace ota