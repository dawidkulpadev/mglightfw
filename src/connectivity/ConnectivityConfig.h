/**
    MioGiapicco Light Firmware - Firmware for Light Device of MioGiapicco system
    Copyright (C) 2026  Dawid Kulpa

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

    Please feel free to contact me at any time by email <dawidkulpadev@gmail.com>
*/

#ifndef MGLIGHTFW_CONNECTIVITYCONFIG_H
#define MGLIGHTFW_CONNECTIVITYCONFIG_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "../bleln/BLELNCrypto.h"
#include "../bleln/BLELNIdentity.h"
#include "../bleln/BLELNRadio.h"
#include "../bleln/BLELNServerTransport.h"
#include "ConnectivityProtocol.h"

namespace connectivity {

/**
 * Adapter odsprzęgający ConnectivityConfig od konkretnej klasy DeviceConfig.
 * Implementujesz go cienkim wrapperem nad swoim DeviceConfig (na lampie i na sensorach).
 */
class IConfigStorage {
public:
    virtual ~IConfigStorage() = default;

    virtual std::string getWifiSsid() const = 0;
    virtual bool setWifiSsid(const std::string& ssid) = 0;
    virtual bool setWifiPsk(const std::string& psk) = 0;

    virtual std::string getPicklock() const = 0;
    virtual bool setPicklock(const std::string& picklock) = 0;

    virtual std::string getTimezone() const = 0;
    virtual bool setTimezone(const std::string& tz) = 0;

    virtual char getRole() const = 0;
    virtual bool setRole(char role) = 0;

    virtual bool setUserIdAndCertSign(int32_t userId,
                                      const uint8_t certSign[bleln::BLELNCrypto::P256_SIG_LEN]) = 0;

    virtual bool commit() = 0;
};

struct ConfigModeOptions {
    std::string serviceUuid;                  // np. BLELN_CONFIG_UUID
    std::string advName;                      // Pusta = domyślna nazwa z BLELNRadio
    bool        enableWifiScan      = true;   // true dla lampy, false dla sensorów bez Wi-Fi
    uint32_t    wifiScanIntervalMs  = 7000;   // Przerwa między skanami, by nie zrywać BLE na ESP32-C3
    uint16_t    minRebootDelayMs    = 300;
    uint16_t    maxRebootDelayMs    = 10000;
};

class ConnectivityConfig {
public:
    ConnectivityConfig(bleln::BLELNRadio& radio,
                       bleln::BLELNIdentity& identity,
                       IConfigStorage& storage);
    ~ConnectivityConfig();

    ConnectivityConfig(const ConnectivityConfig&) = delete;
    ConnectivityConfig& operator=(const ConnectivityConfig&) = delete;
    ConnectivityConfig(ConnectivityConfig&&) = delete;
    ConnectivityConfig& operator=(ConnectivityConfig&&) = delete;

    bool start(const ConfigModeOptions& options);
    void stop();
    void loop();

    bool isRunning() const;

private:
    struct IncomingPacket {
        uint16_t             connHandle = 0;
        std::vector<uint8_t> data;
    };

    void enqueuePacket(uint16_t connHandle, const uint8_t* data, size_t len);
    void processIncomingPackets(uint32_t now);
    void handleConfigGet(uint16_t connHandle, const ConfigGetMsg& req);
    void handleConfigSet(uint16_t connHandle, const ConfigSetMsg& req);
    void handleRebootRequest(uint16_t connHandle, const RebootRequestMsg& req, uint32_t now);

    void sendConfigResponse(uint16_t connHandle,
                            ConfigKey key,
                            ConfigStatus status,
                            const std::vector<uint8_t>& value = {});

    void tickWifiScan(uint32_t now);
    void stopWifiScan();
    static bool isValidRoleChar(char role);
    static uint32_t nowMs();

    bleln::BLELNRadio&          radio_;
    bleln::BLELNIdentity&       identity_;
    IConfigStorage&             storage_;
    bleln::BLELNServerTransport transport_;

    ConfigModeOptions options_{};
    SemaphoreHandle_t mutex_   = nullptr;
    bool              running_ = false;

    // Kolejka przychodzących pakietów
    std::deque<IncomingPacket> rxQueue_;

    // Bufor stagingowy dla pary (UserId, CertSign)
    bool    hasPendingUid_ = false;
    int32_t pendingUid_    = bleln::BLELNIdentity::UNASSIGNED_USER_ID;
    bool    hasPendingSig_ = false;
    uint8_t pendingSig_[bleln::BLELNCrypto::P256_SIG_LEN]{};

    // Stan okresowego skanowania Wi-Fi
    bool     wifiScanInProgress_ = false;
    uint32_t nextWifiScanMs_     = 0;

    // Stan zaplanowanego restartu
    bool     rebootScheduled_   = false;
    uint32_t rebootScheduledMs_ = 0;
    uint32_t rebootDelayMs_     = 2000;
};

} // namespace connectivity

#endif //MGLIGHTFW_CONNECTIVITYCONFIG_H
