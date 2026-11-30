//
// Created by dkulpa on 1.10.2025.
//
#include "ConnectivityConfig.h"

#include <algorithm>
#include <cstring>

#include <WiFi.h>
#include <esp_system.h>
#include <esp_timer.h>

namespace connectivity {

// ============================================================================
// Cykl życia
// ============================================================================

ConnectivityConfig::ConnectivityConfig(bleln::BLELNRadio& radio,
                                       bleln::BLELNIdentity& identity,
                                       IConfigStorage& storage)
    : radio_(radio),
      identity_(identity),
      storage_(storage),
      transport_(radio, identity) {
    mutex_ = xSemaphoreCreateMutex();
}

ConnectivityConfig::~ConnectivityConfig() {
    stop();
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool ConnectivityConfig::start(const ConfigModeOptions& options) {
    if (running_) {
        stop();
    }

    if (mutex_ == nullptr || options.serviceUuid.empty() || !identity_.isInitialized()) {
        return false;
    }

    options_ = options;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        rxQueue_.clear();
        xSemaphoreGive(mutex_);
    }

    hasPendingUid_      = false;
    pendingUid_         = bleln::BLELNIdentity::UNASSIGNED_USER_ID;
    hasPendingSig_      = false;
    bleln::BLELNCrypto::zeroize(pendingSig_, sizeof(pendingSig_));
    wifiScanInProgress_ = false;
    nextWifiScanMs_     = nowMs();
    rebootScheduled_    = false;

    // Nowe urządzenie (-1) wpuszcza dowolnego zarejestrowanego użytkownika; przypisane — tylko właściciela
    const bleln::UserMatchPolicy policy =
        (identity_.getMyUserId() == bleln::BLELNIdentity::UNASSIGNED_USER_ID)
            ? bleln::UserMatchPolicy::OnboardingServer
            : bleln::UserMatchPolicy::SameUserOnly;

    bleln::ServerCallbacks cbs{};
    cbs.onMessage = [this](uint16_t connHandle, const uint8_t* data, size_t len) {
        this->enqueuePacket(connHandle, data, len);
    };

    if (!transport_.start(options_.serviceUuid, policy, std::move(cbs), options_.advName)) {
        return false;
    }

    running_ = true;
    return true;
}

void ConnectivityConfig::stop() {
    if (!running_) {
        return;
    }

    running_ = false;
    transport_.stop();
    stopWifiScan();

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        rxQueue_.clear();
        xSemaphoreGive(mutex_);
    }

    bleln::BLELNCrypto::zeroize(pendingSig_, sizeof(pendingSig_));
    hasPendingUid_ = false;
    hasPendingSig_ = false;
}

bool ConnectivityConfig::isRunning() const {
    return running_;
}

// ============================================================================
// Pętla główna (jeden wątek)
// ============================================================================

void ConnectivityConfig::loop() {
    if (!running_) {
        return;
    }

    const uint32_t now = nowMs();

    processIncomingPackets(now);

    if (rebootScheduled_) {
        if ((now - rebootScheduledMs_) >= rebootDelayMs_) {
            stopWifiScan();
            storage_.commit();
            transport_.stop();
            esp_restart();
        }
        return;
    }

    if (options_.enableWifiScan) {
        tickWifiScan(now);
    }
}

void ConnectivityConfig::enqueuePacket(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (mutex_ == nullptr || data == nullptr || len == 0) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (rxQueue_.size() < 16) {
            IncomingPacket pkt{};
            pkt.connHandle = connHandle;
            pkt.data.assign(data, data + len);
            rxQueue_.push_back(std::move(pkt));
        }
        xSemaphoreGive(mutex_);
    }
}

void ConnectivityConfig::processIncomingPackets(uint32_t now) {
    std::deque<IncomingPacket> localQueue;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) == pdTRUE) {
        localQueue.swap(rxQueue_);
        xSemaphoreGive(mutex_);
    }

    for (const auto& pkt : localQueue) {
        MsgType type = MsgType::Unknown;
        if (!ConnectivityProtocol::peekType(pkt.data.data(), pkt.data.size(), type)) {
            continue;
        }

        if (type == MsgType::ConfigGetRequest) {
            ConfigGetMsg req{};
            if (ConnectivityProtocol::decodeConfigGet(pkt.data.data(), pkt.data.size(), req)) {
                handleConfigGet(pkt.connHandle, req);
            }
        } else if (type == MsgType::ConfigSetRequest) {
            ConfigSetMsg req{};
            if (ConnectivityProtocol::decodeConfigSet(pkt.data.data(), pkt.data.size(), req)) {
                handleConfigSet(pkt.connHandle, req);
            }
        } else if (type == MsgType::RebootRequest) {
            RebootRequestMsg req{};
            if (ConnectivityProtocol::decodeRebootRequest(pkt.data.data(), pkt.data.size(), req)) {
                handleRebootRequest(pkt.connHandle, req, now);
            }
        }
    }
}

// ============================================================================
// Obsługa komend GET / SET / REBOOT
// ============================================================================

void ConnectivityConfig::handleConfigGet(uint16_t connHandle, const ConfigGetMsg& req) {
    switch (req.key) {
        case ConfigKey::WifiSsid:
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok,
                               ConnectivityProtocol::stringToBytes(storage_.getWifiSsid()));
            return;

        case ConfigKey::WifiPsk:
        case ConfigKey::CertSign:
            sendConfigResponse(connHandle, req.key, ConfigStatus::WriteOnly);
            return;

        case ConfigKey::Picklock:
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok,
                               ConnectivityProtocol::stringToBytes(storage_.getPicklock()));
            return;

        case ConfigKey::Timezone:
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok,
                               ConnectivityProtocol::stringToBytes(storage_.getTimezone()));
            return;

        case ConfigKey::UserId: {
            const int32_t uid = hasPendingUid_ ? pendingUid_ : identity_.getMyUserId();
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok,
                               ConnectivityProtocol::int32ToBytes(uid));
            return;
        }

        case ConfigKey::Role: {
            const std::vector<uint8_t> roleByte{static_cast<uint8_t>(storage_.getRole())};
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok, roleByte);
            return;
        }

        case ConfigKey::MacAddress: {
            const auto& cert = identity_.getSelfCertificate();
            const std::vector<uint8_t> macBytes(cert.mac, cert.mac + bleln::BLELNIdentity::MAC_LEN);
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok, macBytes);
            return;
        }
    }

    sendConfigResponse(connHandle, req.key, ConfigStatus::UnknownKey);
}

void ConnectivityConfig::handleConfigSet(uint16_t connHandle, const ConfigSetMsg& req) {
    switch (req.key) {
        case ConfigKey::WifiSsid: {
            const std::string ssid = ConnectivityProtocol::bytesToString(req.value);
            if (ssid.size() > 32) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }
            const bool ok = storage_.setWifiSsid(ssid);
            sendConfigResponse(connHandle, req.key, ok ? ConfigStatus::Ok : ConfigStatus::ApplyFailed);
            return;
        }

        case ConfigKey::WifiPsk: {
            const std::string psk = ConnectivityProtocol::bytesToString(req.value);
            if (psk.size() > 64) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }
            const bool ok = storage_.setWifiPsk(psk);
            sendConfigResponse(connHandle, req.key, ok ? ConfigStatus::Ok : ConfigStatus::ApplyFailed);
            return;
        }

        case ConfigKey::Picklock: {
            const std::string picklock = ConnectivityProtocol::bytesToString(req.value);
            if (picklock.empty() || picklock.size() > 128) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }
            const bool ok = storage_.setPicklock(picklock);
            sendConfigResponse(connHandle, req.key, ok ? ConfigStatus::Ok : ConfigStatus::ApplyFailed);
            return;
        }

        case ConfigKey::Timezone: {
            const std::string tz = ConnectivityProtocol::bytesToString(req.value);
            if (tz.empty() || tz.size() > 64) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }
            const bool ok = storage_.setTimezone(tz);
            sendConfigResponse(connHandle, req.key, ok ? ConfigStatus::Ok : ConfigStatus::ApplyFailed);
            return;
        }

        case ConfigKey::Role: {
            if (req.value.size() != 1 || !isValidRoleChar(static_cast<char>(req.value[0]))) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }
            const bool ok = storage_.setRole(static_cast<char>(req.value[0]));
            sendConfigResponse(connHandle, req.key, ok ? ConfigStatus::Ok : ConfigStatus::ApplyFailed);
            return;
        }

        case ConfigKey::UserId: {
            int32_t newUid = bleln::BLELNIdentity::UNASSIGNED_USER_ID;
            if (!ConnectivityProtocol::bytesToInt32(req.value, newUid) ||
                (newUid != bleln::BLELNIdentity::UNASSIGNED_USER_ID && newUid < 0)) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }

            pendingUid_    = newUid;
            hasPendingUid_ = true;

            if (hasPendingSig_) {
                const bool verified = identity_.updateUserAssignment(pendingUid_, pendingSig_);
                if (!verified || !storage_.setUserIdAndCertSign(pendingUid_, pendingSig_)) {
                    hasPendingSig_ = false;
                    bleln::BLELNCrypto::zeroize(pendingSig_, sizeof(pendingSig_));
                    sendConfigResponse(connHandle, req.key, ConfigStatus::ApplyFailed);
                    return;
                }
                hasPendingUid_ = false;
                hasPendingSig_ = false;
                bleln::BLELNCrypto::zeroize(pendingSig_, sizeof(pendingSig_));
            }

            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok);
            return;
        }

        case ConfigKey::CertSign: {
            if (req.value.size() != bleln::BLELNCrypto::P256_SIG_LEN) {
                sendConfigResponse(connHandle, req.key, ConfigStatus::InvalidValue);
                return;
            }

            // Jeśli UserId jest już podany (albo przypisany wcześniej), od razu weryfikujemy ECDSA producenta
            if (hasPendingUid_) {
                const bool verified = identity_.updateUserAssignment(pendingUid_, req.value.data());
                if (!verified || !storage_.setUserIdAndCertSign(pendingUid_, req.value.data())) {
                    sendConfigResponse(connHandle, req.key, ConfigStatus::ApplyFailed);
                    return;
                }
                hasPendingUid_ = false;
                hasPendingSig_ = false;
                bleln::BLELNCrypto::zeroize(pendingSig_, sizeof(pendingSig_));
                sendConfigResponse(connHandle, req.key, ConfigStatus::Ok);
                return;
            }

            // Możliwa sytuacja: aplikacja wysyła CertSign przed UserId — buforujemy do weryfikacji
            std::memcpy(pendingSig_, req.value.data(), bleln::BLELNCrypto::P256_SIG_LEN);
            hasPendingSig_ = true;
            sendConfigResponse(connHandle, req.key, ConfigStatus::Ok);
            return;
        }

        case ConfigKey::MacAddress:
            sendConfigResponse(connHandle, req.key, ConfigStatus::ReadOnly);
            return;
    }

    sendConfigResponse(connHandle, req.key, ConfigStatus::UnknownKey);
}

void ConnectivityConfig::handleRebootRequest(uint16_t connHandle, const RebootRequestMsg& req, uint32_t now) {
    uint16_t clampedDelay = req.delayMs;
    if (clampedDelay < options_.minRebootDelayMs) {
        clampedDelay = options_.minRebootDelayMs;
    } else if (clampedDelay > options_.maxRebootDelayMs) {
        clampedDelay = options_.maxRebootDelayMs;
    }

    rebootScheduled_   = true;
    rebootScheduledMs_ = now;
    rebootDelayMs_     = clampedDelay;

    RebootAckMsg ack{};
    ack.status = 0;
    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeRebootAck(ack, wire)) {
        transport_.sendData(connHandle, wire.data(), wire.size());
    }
}

void ConnectivityConfig::sendConfigResponse(uint16_t connHandle,
                                            ConfigKey key,
                                            ConfigStatus status,
                                            const std::vector<uint8_t>& value) {
    ConfigResponseMsg resp{};
    resp.key    = key;
    resp.status = status;
    resp.value  = value;

    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeConfigResponse(resp, wire)) {
        transport_.sendData(connHandle, wire.data(), wire.size());
    }
}

// ============================================================================
// Okresowe skanowanie Wi-Fi (tylko gdy jest zautoryzowany klient)
// ============================================================================

void ConnectivityConfig::tickWifiScan(uint32_t now) {
    const bool hasClient = (transport_.getAuthorisedCount() > 0);

    if (!hasClient) {
        if (wifiScanInProgress_) {
            stopWifiScan();
        }
        return;
    }

    if (!wifiScanInProgress_) {
        if (static_cast<int32_t>(now - nextWifiScanMs_) >= 0) {
            WiFi.persistent(false);
            WiFi.mode(WIFI_STA);
            WiFi.disconnect(false, false);
            if (WiFi.scanNetworks(true, false, false, 200) == WIFI_SCAN_RUNNING) {
                wifiScanInProgress_ = true;
            } else {
                nextWifiScanMs_ = now + options_.wifiScanIntervalMs;
            }
        }
        return;
    }

    const int16_t count = WiFi.scanComplete();
    if (count == WIFI_SCAN_RUNNING) {
        return;
    }

    wifiScanInProgress_ = false;
    nextWifiScanMs_     = now + options_.wifiScanIntervalMs;

    if (count >= 0) {
        std::vector<WifiApEntry> aps;
        aps.reserve(static_cast<size_t>(count));

        for (int16_t i = 0; i < count; ++i) {
            const String ssidStr = WiFi.SSID(i);
            if (ssidStr.isEmpty()) {
                continue;
            }
            WifiApEntry entry{};
            entry.ssid    = ssidStr.c_str();
            entry.rssi    = static_cast<int8_t>(WiFi.RSSI(i));
            entry.secured = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
            aps.push_back(std::move(entry));
        }

        WiFi.scanDelete();

        std::sort(aps.begin(), aps.end(),
                  [](const WifiApEntry& a, const WifiApEntry& b) {
                      return a.rssi > b.rssi;
                  });
        if (aps.size() > ConnectivityProtocol::MAX_WIFI_LIST_ENTRIES) {
            aps.resize(ConnectivityProtocol::MAX_WIFI_LIST_ENTRIES);
        }

        WifiListMsg listMsg{};
        listMsg.networks = std::move(aps);

        std::vector<uint8_t> wire;
        if (ConnectivityProtocol::encodeWifiList(listMsg, wire)) {
            transport_.sendDataToAll(wire.data(), wire.size());
        }
    } else {
        WiFi.scanDelete();
    }
}

void ConnectivityConfig::stopWifiScan() {
    if (wifiScanInProgress_) {
        WiFi.scanDelete();
        wifiScanInProgress_ = false;
    }
    if (options_.enableWifiScan) {
        WiFi.disconnect(true, false);
        WiFi.mode(WIFI_OFF);
    }
}

bool ConnectivityConfig::isValidRoleChar(char role) {
    return role == 'A' || role == 'S' || role == 'C';
}

uint32_t ConnectivityConfig::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity