//
// Created by dkulpa on 29.11.2026.
//
#include "BLELNRadio.h"
#include <utility>
#include "BLELNCrypto.h"

namespace bleln {

namespace {

// LE General Discoverable Mode (0x02) | BR/EDR Not Supported (0x04)
constexpr uint8_t ADV_FLAGS_LE_GENERAL_NO_BREDR = 0x06;

constexpr char   ADV_TAG_DOMAIN[]   = "BLELN-ADV-v1";
constexpr size_t ADV_TAG_DOMAIN_LEN = sizeof(ADV_TAG_DOMAIN) - 1;

void writeLe16(uint8_t* dst, uint16_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

uint16_t readLe16(const uint8_t* src) {
    return static_cast<uint16_t>(static_cast<uint16_t>(src[0]) |
                                 (static_cast<uint16_t>(src[1]) << 8));
}

void writeLe32(uint8_t* dst, uint32_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

uint32_t readLe32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0])) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

} // namespace

// ============================================================================
// AdvMetadata
// ============================================================================

uint32_t AdvMetadata::computeUserTag(int32_t userId) {
    if (userId == BLELNIdentity::UNASSIGNED_USER_ID || userId < 0) {
        return 0;
    }

    uint8_t uidLe[4]{};
    writeLe32(uidLe, static_cast<uint32_t>(userId));

    const ByteSpan parts[2] = {
        {reinterpret_cast<const uint8_t*>(ADV_TAG_DOMAIN), ADV_TAG_DOMAIN_LEN},
        {uidLe, sizeof(uidLe)}
    };

    uint8_t hash[BLELNCrypto::SHA256_LEN]{};
    if (!BLELNCrypto::sha256Multi(parts, 2, hash)) {
        return 0;
    }
    return readLe32(hash);
}

AdvMetadata AdvMetadata::fromIdentity(const BLELNIdentity& identity, bool isForceServer) {
    AdvMetadata meta{};
    if (!identity.isInitialized()) {
        return meta;
    }

    const CertificateData& cert = identity.getSelfCertificate();
    meta.deviceType    = cert.deviceType;
    meta.isForceServer = isForceServer;
    meta.isUnassigned  = (cert.userId == BLELNIdentity::UNASSIGNED_USER_ID);
    meta.userTag       = meta.isUnassigned ? 0u : computeUserTag(cert.userId);
    meta.valid         = true;
    return meta;
}

bool AdvMetadata::encode(uint8_t out[WIRE_LEN]) const {
    if (out == nullptr || !valid) {
        return false;
    }

    writeLe16(out, COMPANY_ID);
    out[2] = FORMAT_VERSION;
    writeLe32(out + 3, userTag);

    uint8_t flags = 0;
    if (isForceServer) {
        flags |= FLAG_FORCE_SERVER;
    }
    if (isUnassigned) {
        flags |= FLAG_UNASSIGNED;
    }
    flags |= static_cast<uint8_t>((static_cast<uint8_t>(deviceType) & 0x07u) << DEV_TYPE_SHIFT);
    out[7] = flags;
    return true;
}

bool AdvMetadata::decode(const uint8_t* data, size_t len, AdvMetadata& out) {
    out = AdvMetadata{};
    if (data == nullptr || len != WIRE_LEN) {
        return false;
    }
    if (readLe16(data) != COMPANY_ID || data[2] != FORMAT_VERSION) {
        return false;
    }

    out.userTag       = readLe32(data + 3);
    const uint8_t fl  = data[7];
    out.isForceServer = (fl & FLAG_FORCE_SERVER) != 0;
    out.isUnassigned  = (fl & FLAG_UNASSIGNED) != 0;
    out.deviceType    = static_cast<DeviceType>((fl & DEV_TYPE_MASK) >> DEV_TYPE_SHIFT);
    out.valid         = true;
    return true;
}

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
// Lifetime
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

    {
        ScopedLock lock(mutex_);
        if (!initialized_) {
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

bool BLELNRadio::hasHigherServerPriority(bool aForceServer, const NimBLEAddress& aAddr,
                                         bool bForceServer, const NimBLEAddress& bAddr) {
    if (aForceServer != bForceServer) {
        return aForceServer;
    }
    return aAddr.toString() > bAddr.toString();
}

// ============================================================================
// Skanowanie z filtrowaniem po userTag i wyborem priorytetu
// ============================================================================

bool BLELNRadio::startServiceScan(const std::string& serviceUuid,
                                  uint32_t durationMs,
                                  ScanCallback onDone,
                                  ScanSelectionMode selectionMode,
                                  const ScanFilter& filter) {
    if (mutex_ == nullptr || serviceUuid.empty() || durationMs == 0) {
        return false;
    }

    uint32_t myGeneration = 0;
    {
        ScopedLock lock(mutex_);
        if (!initialized_ || scanActive_) {
            return false;
        }

        targetUuid_    = NimBLEUUID(serviceUuid);
        selectionMode_ = selectionMode;
        scanFilter_    = filter;
        bestDevice_    = DiscoveredDevice{};
        scanCallback_  = std::move(onDone);
        scanActive_    = true;
        myGeneration   = ++scanGeneration_;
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

        AdvMetadata meta{};
        bool hasValidMeta = false;
        if (advertisedDevice->haveManufacturerData()) {
            const std::string mfg = advertisedDevice->getManufacturerData();
            hasValidMeta = AdvMetadata::decode(
                reinterpret_cast<const uint8_t*>(mfg.data()),
                mfg.size(),
                meta
            );
        }

        if (scanFilter_.requireMeta && !hasValidMeta) {
            return;
        }
        if (scanFilter_.matchUserTag) {
            if (!hasValidMeta || meta.isUnassigned || meta.userTag != scanFilter_.expectedUserTag) {
                return;
            }
        }

        DiscoveredDevice candidate{};
        candidate.found   = true;
        candidate.address = addr;
        candidate.rssi    = static_cast<int8_t>(advertisedDevice->getRSSI());
        candidate.name    = advertisedDevice->getName();
        candidate.meta    = meta;

        if (selectionMode_ == ScanSelectionMode::FirstMatch) {
            scanActive_      = false;
            ++scanGeneration_;
            matchedDevice    = std::move(candidate);
            callbackToInvoke = std::move(scanCallback_);
            scanCallback_    = nullptr;
            needStopScan     = true;
        } else if (selectionMode_ == ScanSelectionMode::StrongestRssi) {
            if (!bestDevice_.found || candidate.rssi > bestDevice_.rssi) {
                bestDevice_ = std::move(candidate);
            }
        } else if (selectionMode_ == ScanSelectionMode::HighestPriority) {
            if (!bestDevice_.found ||
                hasHigherServerPriority(candidate.meta.isForceServer, candidate.address,
                                        bestDevice_.meta.isForceServer, bestDevice_.address)) {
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
// Advertising (31 B primary ADV + Scan Response z nazwą)
// ============================================================================

bool BLELNRadio::startAdvertising(const std::string& serviceUuid,
                                  const std::string& advName,
                                  const AdvMetadata* meta) {
    if (mutex_ == nullptr || serviceUuid.empty()) {
        return false;
    }

    std::string effectiveName;
    AdvMetadata metaCopy{};
    const bool hasMeta = (meta != nullptr && meta->valid);
    if (hasMeta) {
        metaCopy = *meta;
    }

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

    // 3 B (Flags) + 18 B (128-bit UUID) + 10 B (2 B AD hdr + 8 B ManufacturerData) = 31 B
    NimBLEAdvertisementData advData;
    advData.setFlags(ADV_FLAGS_LE_GENERAL_NO_BREDR);
    advData.addServiceUUID(NimBLEUUID(serviceUuid));
    if (hasMeta) {
        uint8_t mfgBuf[AdvMetadata::WIRE_LEN]{};
        if (metaCopy.encode(mfgBuf)) {
            advData.setManufacturerData(
                std::string(reinterpret_cast<const char*>(mfgBuf), sizeof(mfgBuf))
            );
        }
    }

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