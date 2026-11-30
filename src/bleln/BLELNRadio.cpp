//
// Created by dkulpa on 29.11.2026.
//
#include "BLELNRadio.h"

#include <utility>

namespace bleln {

namespace {

// LE General Discoverable Mode (0x02) | BR/EDR Not Supported (0x04)
constexpr uint8_t ADV_FLAGS_LE_GENERAL_NO_BREDR = 0x06;

} // namespace

// ============================================================================
// ScopedLock
// ============================================================================

BLELNRadio::ScopedLock::ScopedLock(SemaphoreHandle_t mtx) : mtx_(mtx) {
    if (mtx_ != nullptr) {
        xSemaphoreTake(mtx_, portMAX_DELAY);
    }
}

BLELNRadio::ScopedLock::~ScopedLock() {
    if (mtx_ != nullptr) {
        xSemaphoreGive(mtx_);
    }
}

// ============================================================================
// Cykl życia
// ============================================================================

BLELNRadio::BLELNRadio() {
    mutex_ = xSemaphoreCreateMutex();
}

BLELNRadio::~BLELNRadio() {
    deinit();
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool BLELNRadio::init(const std::string& deviceName, uint16_t preferredMtu) {
    if (mutex_ == nullptr) {
        return false;
    }

    ScopedLock lock(mutex_);
    if (initialized_) {
        return true;
    }

    deviceName_   = deviceName;
    preferredMtu_ = (preferredMtu >= 23 && preferredMtu <= 517) ? preferredMtu : DEFAULT_ATT_MTU;

    NimBLEDevice::init(deviceName_);
    NimBLEDevice::setMTU(preferredMtu_);
    NimBLEDevice::setSecurityAuth(false, false, false);

    ownAddress_ = NimBLEDevice::getAddress();

    NimBLEScan* scan = NimBLEDevice::getScan();
    if (scan != nullptr) {
        scan->setScanCallbacks(this, false);
        scan->setActiveScan(true);
        scan->setMaxResults(0);
    }

    initialized_ = true;
    return true;
}

void BLELNRadio::deinit() {
    if (mutex_ == nullptr) {
        return;
    }

    bool wasInitialized = false;
    {
        ScopedLock lock(mutex_);
        wasInitialized = initialized_;
        if (!wasInitialized) {
            return;
        }

        scanActive_   = false;
        scanCallback_ = nullptr;
        ++scanGeneration_;
        bestDevice_   = DiscoveredDevice{};

        advEnabled_ = false;
        advServiceUuid_.clear();
        advName_.clear();
        initialized_ = false;
    }

    NimBLEScan* scan = NimBLEDevice::getScan();
    if (scan != nullptr) {
        if (scan->isScanning()) {
            scan->stop();
        }
        scan->setScanCallbacks(nullptr);
    }

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (adv != nullptr && adv->isAdvertising()) {
        adv->stop();
    }

    NimBLEDevice::deinit(true);
}

bool BLELNRadio::isInitialized() const {
    ScopedLock lock(mutex_);
    return initialized_;
}

uint16_t BLELNRadio::getPreferredMtu() const {
    ScopedLock lock(mutex_);
    return preferredMtu_;
}

const std::string& BLELNRadio::getDeviceName() const {
    return deviceName_;
}

NimBLEAddress BLELNRadio::getOwnAddress() const {
    ScopedLock lock(mutex_);
    return ownAddress_;
}

// ============================================================================
// Skanowanie
// ============================================================================

bool BLELNRadio::startServiceScan(const std::string& serviceUuid,
                                  uint32_t durationMs,
                                  ScanCallback onDone,
                                  bool stopOnFirstMatch) {
    if (mutex_ == nullptr || serviceUuid.empty() || durationMs == 0) {
        return false;
    }

    uint32_t myGeneration = 0;
    {
        ScopedLock lock(mutex_);
        if (!initialized_ || scanActive_) {
            return false;
        }

        targetUuid_       = NimBLEUUID(serviceUuid);
        stopOnFirstMatch_ = stopOnFirstMatch;
        bestDevice_       = DiscoveredDevice{};
        scanCallback_     = std::move(onDone);
        scanActive_       = true;
        myGeneration      = ++scanGeneration_;
    }

    NimBLEScan* scan = NimBLEDevice::getScan();
    if (scan == nullptr) {
        ScopedLock lock(mutex_);
        if (scanGeneration_ == myGeneration) {
            scanActive_   = false;
            scanCallback_ = nullptr;
        }
        return false;
    }

    scan->setScanCallbacks(this, false);
    scan->setActiveScan(true);
    scan->setMaxResults(0);

    const bool started = scan->start(durationMs, false, false);
    if (!started) {
        ScopedLock lock(mutex_);
        if (scanGeneration_ == myGeneration) {
            scanActive_   = false;
            scanCallback_ = nullptr;
        }
        return false;
    }

    return true;
}

void BLELNRadio::stopScan() {
    if (mutex_ == nullptr) {
        return;
    }

    bool shouldStop = false;
    {
        ScopedLock lock(mutex_);
        if (!initialized_) {
            return;
        }
        shouldStop    = scanActive_;
        scanActive_   = false;
        scanCallback_ = nullptr;
        ++scanGeneration_;
        bestDevice_   = DiscoveredDevice{};
    }

    if (shouldStop) {
        NimBLEScan* scan = NimBLEDevice::getScan();
        if (scan != nullptr && scan->isScanning()) {
            scan->stop();
        }
    }
}

bool BLELNRadio::isScanning() const {
    ScopedLock lock(mutex_);
    return scanActive_;
}

void BLELNRadio::onResult(const NimBLEAdvertisedDevice* advertisedDevice) {
    if (advertisedDevice == nullptr || mutex_ == nullptr) {
        return;
    }

    ScanCallback callbackToInvoke;
    DiscoveredDevice matchedDevice{};
    bool needStopScan = false;

    {
        ScopedLock lock(mutex_);
        if (!initialized_ || !scanActive_) {
            return;
        }

        const NimBLEAddress addr = advertisedDevice->getAddress();
        if (addr == ownAddress_) {
            return;
        }

        if (!advertisedDevice->isAdvertisingService(targetUuid_)) {
            return;
        }

        const int8_t rssi = static_cast<int8_t>(advertisedDevice->getRSSI());
        DiscoveredDevice candidate{};
        candidate.found   = true;
        candidate.address = addr;
        candidate.rssi    = rssi;
        candidate.name    = advertisedDevice->getName();

        if (stopOnFirstMatch_) {
            scanActive_      = false;
            ++scanGeneration_;
            matchedDevice    = std::move(candidate);
            callbackToInvoke = std::move(scanCallback_);
            scanCallback_    = nullptr;
            needStopScan     = true;
        } else {
            if (!bestDevice_.found || candidate.rssi > bestDevice_.rssi) {
                bestDevice_ = std::move(candidate);
            }
        }
    }

    if (needStopScan) {
        NimBLEScan* scan = NimBLEDevice::getScan();
        if (scan != nullptr && scan->isScanning()) {
            scan->stop();
        }

        if (callbackToInvoke) {
            callbackToInvoke(matchedDevice);
        }
    }
}

void BLELNRadio::onScanEnd(const NimBLEScanResults& /*scanResults*/, int /*reason*/) {
    if (mutex_ == nullptr) {
        return;
    }

    ScanCallback callbackToInvoke;
    DiscoveredDevice finalResult{};

    {
        ScopedLock lock(mutex_);
        if (!initialized_ || !scanActive_) {
            return;
        }

        scanActive_      = false;
        ++scanGeneration_;
        finalResult      = std::move(bestDevice_);
        bestDevice_      = DiscoveredDevice{};
        callbackToInvoke = std::move(scanCallback_);
        scanCallback_    = nullptr;
    }

    if (callbackToInvoke) {
        callbackToInvoke(finalResult);
    }
}

// ============================================================================
// Advertising
// ============================================================================

bool BLELNRadio::startAdvertising(const std::string& serviceUuid, const std::string& advName) {
    if (mutex_ == nullptr || serviceUuid.empty()) {
        return false;
    }

    std::string effectiveName;
    {
        ScopedLock lock(mutex_);
        if (!initialized_) {
            return false;
        }
        effectiveName   = advName.empty() ? deviceName_ : advName;
        advServiceUuid_ = serviceUuid;
        advName_        = effectiveName;
        advEnabled_     = true;
    }

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (adv == nullptr) {
        ScopedLock lock(mutex_);
        advEnabled_ = false;
        return false;
    }

    if (adv->isAdvertising()) {
        adv->stop();
    }

    // 128-bitowy UUID w głównym pakiecie ADV (21 B <= 31 B), nazwa urządzenia w Scan Response
    NimBLEAdvertisementData advData;
    advData.setFlags(ADV_FLAGS_LE_GENERAL_NO_BREDR);
    advData.addServiceUUID(NimBLEUUID(serviceUuid));

    NimBLEAdvertisementData scanRespData;
    if (!effectiveName.empty()) {
        scanRespData.setName(effectiveName);
    }

    adv->setAdvertisementData(advData);
    adv->setScanResponseData(scanRespData);

    const bool started = adv->start();
    if (!started) {
        ScopedLock lock(mutex_);
        advEnabled_ = false;
    }
    return started;
}

bool BLELNRadio::resumeAdvertising() {
    if (mutex_ == nullptr) {
        return false;
    }

    {
        ScopedLock lock(mutex_);
        if (!initialized_ || !advEnabled_) {
            return false;
        }
    }

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (adv == nullptr) {
        return false;
    }

    if (adv->isAdvertising()) {
        return true;
    }
    return adv->start();
}

void BLELNRadio::stopAdvertising() {
    if (mutex_ == nullptr) {
        return;
    }

    {
        ScopedLock lock(mutex_);
        if (!initialized_) {
            return;
        }
        advEnabled_ = false;
    }

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (adv != nullptr && adv->isAdvertising()) {
        adv->stop();
    }
}

bool BLELNRadio::isAdvertising() const {
    ScopedLock lock(mutex_);
    if (!initialized_ || !advEnabled_) {
        return false;
    }
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    return adv != nullptr && adv->isAdvertising();
}

} // namespace bleln