//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNRADIO_H
#define MGLIGHTFW_BLELNRADIO_H

#include <cstdint>
#include <functional>
#include <string>

#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace bleln {

struct DiscoveredDevice {
    bool          found   = false;
    NimBLEAddress address{};
    int8_t        rssi    = -127;
    std::string   name;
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
                          bool stopOnFirstMatch = true);

    void stopScan();

    bool isScanning() const;



    bool startAdvertising(const std::string& serviceUuid, const std::string& advName = "");

    bool resumeAdvertising();

    void stopAdvertising();
    bool isAdvertising() const;

private:
    // NimBLEScanCallbacks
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

    bool          initialized_      = false;
    uint16_t      preferredMtu_     = DEFAULT_ATT_MTU;
    std::string   deviceName_;
    NimBLEAddress ownAddress_{};

    // Stan skanowania
    bool             scanActive_       = false;
    bool             stopOnFirstMatch_ = true;
    uint32_t         scanGeneration_   = 0;
    NimBLEUUID       targetUuid_{};
    DiscoveredDevice bestDevice_{};
    ScanCallback     scanCallback_;

    // Stan advertisingu
    bool        advEnabled_ = false;
    std::string advServiceUuid_;
    std::string advName_;
};

} // namespace bleln


#endif //MGLIGHTFW_BLELNRADIO_H
