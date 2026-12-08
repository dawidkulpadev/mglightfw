//
// Created by dkulpa on 8.12.2026.
//

#ifndef MGLIGHTFW_OTAMANAGER_H
#define MGLIGHTFW_OTAMANAGER_H

#include <cstddef>
#include <cstdint>
#include <string>

#include <esp_partition.h>

#include "../bleln/BLELNCrypto.h"

namespace ota {

struct OtaManifest {
    uint32_t fwId      = 0;
    uint16_t hwId      = 0;
    uint32_t fwVersion = 0;
    uint32_t size      = 0;
    uint8_t  sha256[bleln::BLELNCrypto::SHA256_LEN]{};
    uint8_t  signature[bleln::BLELNCrypto::P256_SIG_LEN]{};
};

enum class OtaError : uint8_t {
    None = 0,
    NotInitialized,
    InvalidManifest,
    WrongHardware,
    NotNewerVersion,
    SignatureInvalid,
    NoOtaPartition,
    ImageTooLarge,
    OffsetMismatch,
    FlashEraseFailed,
    FlashWriteFailed,
    FlashReadFailed,
    BadImageMagic,
    HashMismatch,
    SetBootFailed
};

class OtaManager {
public:
    enum class State : uint8_t {
        Idle,
        Downloading,
        ReadyToReboot,
        Failed
    };

    static constexpr char     OTA_SIGN_DOMAIN[]    = "BLELN-OTA-v1";
    static constexpr size_t   OTA_SIGN_DOMAIN_LEN  = sizeof(OTA_SIGN_DOMAIN) - 1;
    static constexpr size_t   MANIFEST_TBS_LEN     = 2 + 4 + 4 + bleln::BLELNCrypto::SHA256_LEN; // 42 B
    static constexpr uint32_t FLASH_SECTOR_SIZE    = 4096;
    static constexpr uint32_t CHECKPOINT_INTERVAL  = 65536; // Zapis postępu do NVS co 64 KB
    static constexpr uint8_t  ESP_IMAGE_MAGIC_BYTE = 0xE9;

    OtaManager() = default;


    bool init(uint16_t localHwId,
              uint32_t localFwVersion,
              const uint8_t manufacturerPubKey64[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]);

    static bool confirmRunningAppIfPending();
    static bool parseManifestJson(const std::string& json, OtaManifest& outManifest);
    bool beginWithManifest(const OtaManifest& manifest);

    bool writeChunk(uint32_t offset, const uint8_t* data, size_t len);

    bool finalizeAndSetBoot();

    void abort(bool clearCheckpoint = false);

    // --- Stan i postęp ---
    State getState() const;
    OtaError getLastError() const;
    const OtaManifest& getActiveManifest() const;

    uint32_t getWrittenOffset() const;
    uint32_t getRemainingBytes() const;
    bool isDownloadComplete() const;
    uint8_t getProgressPercent() const;

    static bool verifyManifestSignature(const OtaManifest& manifest,
                                        const uint8_t manufacturerPubKey64[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]);

private:
    bool fail(OtaError err);
    bool loadMatchingCheckpoint(const OtaManifest& manifest, uint32_t& outOffset) const;
    void saveCheckpoint(uint32_t alignedOffset) const;
    void clearCheckpoint() const;

    bool                   initialized_ = false;
    uint16_t               localHwId_   = 0;
    uint32_t               localFwVer_  = 0;
    uint8_t                manuPubKey_[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};

    State                  state_                = State::Idle;
    OtaError               lastError_            = OtaError::None;
    OtaManifest            manifest_{};
    const esp_partition_t* updatePartition_      = nullptr;
    uint32_t               writtenOffset_        = 0;
    uint32_t               erasedUntil_          = 0;
    uint32_t               lastCheckpointOffset_ = 0;
};

} // namespace ota

#endif //MGLIGHTFW_OTAMANAGER_H
