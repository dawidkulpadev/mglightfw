//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNRADIO_H
#define MGLIGHTFW_BLELNRADIO_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "BLELNIdentity.h"

namespace bleln {

struct AdvMetadata {
    static constexpr uint16_t COMPANY_ID        = 0xFFFFu;
    static constexpr uint8_t  FORMAT_VERSION    = 0x01u;
    static constexpr size_t   WIRE_LEN          = 8; // 2(companyId) + 1(ver) + 4(userTag) + 1(flags)

    static constexpr uint8_t  FLAG_FORCE_SERVER = 0x01u;
    static constexpr uint8_t  FLAG_UNASSIGNED   = 0x02u;
    static constexpr uint8_t  DEV_TYPE_SHIFT    = 2u;
    static constexpr uint8_t  DEV_TYPE_MASK     = 0x1Cu; // 3 bity (DeviceType 0..7)

    uint32_t   userTag       = 0;
    DeviceType deviceType    = DeviceType::Unknown;
    bool       isForceServer = false;
    bool       isUnassigned  = false;
    bool       valid         = false;

    static uint32_t computeUserTag(int32_t userId);
    static AdvMetadata fromIdentity(const BLELNIdentity& identity, bool isForceServer);

    bool encode(uint8_t out[WIRE_LEN]) const;
    static bool decode(const uint8_t* data, size_t len, AdvMetadata& out);
};

enum class ScanSelectionMode : uint8_t {
    FirstMatch,      // Zatrzymaj natychmiast po pierwszym pasującym urządzeniu
    StrongestRssi,   // Skanuj pełny czas i wybierz pasujące urządzenie o najwyższym RSSI
    HighestPriority  // Skanuj pełny czas i wybierz najwyższy priorytet: ForceServer > Auto, potem wyższy MAC
};

struct ScanFilter {
    bool     requireMeta     = false; // Wymagaj poprawnego 8-bajtowego ManufacturerData
    bool     matchUserTag    = false; // Odrzucaj urządzenia z innym userTag lub isUnassigned == true
    uint32_t expectedUserTag = 0;
};

struct DiscoveredDevice {
    bool          found   = false;
    NimBLEAddress address{};
    int8_t        rssi    = -127;
    std::string   name;
    AdvMetadata   meta{};
};

class BLELNRadio : private NimBLEScanCallbacks {
public:
    static constexpr uint16_t DEFAULT_ATT_MTU = 247;

    using ScanCallback = std::function<void(const DiscoveredDevice& result)>;

    BLELNRadio();
    ~BLELNRadio() override;

    BLELNRadio(const BLELNRadio&) = delete;
    BLELNRadio& operator=(const BLELNRadio&) = delete;
    BLELNRadio(BLELNRadio&&) = delete;
    BLELNRadio& operator=(BLELNRadio&&) = delete;

    bool init(const std::string& deviceName, uint16_t preferredMtu = DEFAULT_ATT_MTU);
    void deinit();

    bool isInitialized() const;
    uint16_t getPreferredMtu() const;
    const std::string& getDeviceName() const;
    NimBLEAddress getOwnAddress() const;

    bool startServiceScan(const std::string& serviceUuid,
                          uint32_t durationMs,
                          ScanCallback onDone,
                          ScanSelectionMode selectionMode = ScanSelectionMode::FirstMatch,
                          const ScanFilter& filter = ScanFilter{});

    void stopScan();
    bool isScanning() const;

    bool startAdvertising(const std::string& serviceUuid,
                          const std::string& advName = "",
                          const AdvMetadata* meta = nullptr);

    bool resumeAdvertising();
    void stopAdvertising();
    bool isAdvertising() const;

    static bool hasHigherServerPriority(bool aForceServer, const NimBLEAddress& aAddr,
                                        bool bForceServer, const NimBLEAddress& bAddr);

private:
    void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override;
    void onScanEnd(const NimBLEScanResults& scanResults, int reason) override;

    class ScopedLock {
    public:
        explicit ScopedLock(SemaphoreHandle_t mtx);
        ~ScopedLock();

        ScopedLock(const ScopedLock&) = delete;
        ScopedLock& operator=(const ScopedLock&) = delete;

    private:
        SemaphoreHandle_t mtx_;
    };

    mutable SemaphoreHandle_t mutex_ = nullptr;

    bool          initialized_  = false;
    uint16_t      preferredMtu_ = DEFAULT_ATT_MTU;
    std::string   deviceName_;
    NimBLEAddress ownAddress_{};

    // scan
    bool              scanActive_     = false;
    ScanSelectionMode selectionMode_  = ScanSelectionMode::FirstMatch;
    ScanFilter        scanFilter_{};
    uint32_t          scanGeneration_ = 0;
    NimBLEUUID        targetUuid_{};
    DiscoveredDevice  bestDevice_{};
    ScanCallback      scanCallback_;

    // advertising
    bool        advEnabled_ = false;
    std::string advServiceUuid_;
    std::string advName_;
};

} // namespace bleln

#endif // MGLIGHTFW_BLELNRADIO_H