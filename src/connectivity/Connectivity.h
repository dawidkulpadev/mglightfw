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

#ifndef MGLIGHTFW_G2_CONNECTIVITY_H
#define MGLIGHTFW_G2_CONNECTIVITY_H


#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "../bleln/BLELNIdentity.h"
#include "../bleln/BLELNRadio.h"
#include "ConnectivityClient.h"
#include "ConnectivityConfig.h"
#include "ConnectivityProtocol.h"
#include "ConnectivityServer.h"
#include "HttpApiClient.h"
#include "WiFiManager.h"

namespace connectivity {

enum class DeviceRole : uint8_t {
    Auto,        // 'A' — start jako klient, awans na serwer przy braku innego serwera
    ForceServer, // 'S' — zawsze serwer (z retry Wi-Fi, bez degradacji)
    ForceClient  // 'C' — zawsze klient (nigdy nie włącza Wi-Fi ani serwera)
};

enum class OperatingMode : uint8_t {
    Stopped,
    Config,
    Client,
    PromotingWaitWifi,
    PromotingFinalScan,
    ServerWaitWifi,
    Server
};

struct ConnectivityOptions {
    bool                  configMode     = false;
    DeviceRole            role           = DeviceRole::Auto;

    // Tożsamość BLELN i parametry radia
    std::string           bleDeviceName  = "BLELN-Dev";
    uint16_t              preferredMtu   = bleln::BLELNRadio::DEFAULT_ATT_MTU;
    bleln::IdentityConfig identity{};
    bool                  verifySelfCert = true;

    // UUID serwisów BLE
    std::string           httpServiceUuid;   // np. BLELN_HTTP_REQUESTER_UUID
    std::string           configServiceUuid; // np. BLELN_CONFIG_UUID

    // Konfiguracja Wi-Fi i backendu HTTPS (wymagane dla Auto / ForceServer)
    std::string           wifiSsid;
    std::string           wifiPsk;
    std::string           timezone       = "UTC0";
    WiFiTimeouts          wifiTimeouts{};
    HttpClientConfig      httpConfig{};

    // Tryb konfiguracji (configStorage wymagany wyłącznie gdy configMode == true)
    IConfigStorage*       configStorage    = nullptr;
    bool                  configWifiScan   = true;

    // Parametry przełączania ról i ochrony przed split-brain
    uint32_t initialCheckMinMs            = 1500;
    uint32_t initialCheckMaxMs            = 18000;  // Rozrzut startowy dla grupy lamp po powrocie zasilania
    uint32_t serverCheckIntervalMs        = 300000; // 5 min
    uint32_t initialOtherServerCheckMinMs = 15000;  // Pierwsze sprawdzenie kolizji po promocji
    uint32_t initialOtherServerCheckMaxMs = 25000;
    uint32_t otherServerCheckIntervalMs   = 300000; // 5 min
    uint32_t finalPrePromoteScanMs        = 2500;
    uint32_t wifiRetryCooldownMs          = 30000;
};

struct ConnectivityEvents {
    std::function<void(uint16_t requestId, ApiError err, uint16_t httpStatus, const std::string& body)> onApiResponse;
    std::function<void(OperatingMode newMode)> onModeChanged;
    std::function<void(uint64_t unixTimeSec)> onTimeSynced;
    std::function<OtaChunkResponseMsg(const OtaChunkRequestMsg& req)> onOtaChunkRequest;
};

class Connectivity {
public:
    Connectivity();
    ~Connectivity();

    Connectivity(const Connectivity&) = delete;
    Connectivity& operator=(const Connectivity&) = delete;
    Connectivity(Connectivity&&) = delete;
    Connectivity& operator=(Connectivity&&) = delete;


    bool start(const ConnectivityOptions& options, ConnectivityEvents events);
    void stop(bool deinitRadio = false);
    void loop();

    uint16_t requestApiTalk(HttpMethod method,
                            const std::string& endpoint,
                            const std::string& picklock,
                            const std::string& payload);


    uint16_t requestApiTalk(char methodChar,
                            const std::string& endpoint,
                            const std::string& picklock,
                            const std::string& payload);

    // --- Stan i diagnostyka ---

    OperatingMode getMode() const;
    bool isRunning() const;
    bool isReadyForApi() const;
    bool isTimeSynced() const;

    static DeviceRole roleFromChar(char roleChar);
    static char roleToChar(DeviceRole role);

private:
    enum class PendingAction : uint8_t {
        None,
        PromoteToServer,
        DemoteToClient,
        HandleServerWifiLost
    };

    void enterConfigMode();
    void enterClientMode();
    void enterPromotingWaitWifi(uint32_t now);
    void enterPromotingFinalScan(uint32_t now);
    void enterServerWaitWifi(uint32_t now, uint32_t initialDelayMs);
    void enterServerMode();

    void stopActiveRoleComponents();
    void setMode(OperatingMode newMode, OperatingMode apiMode);
    void processPendingAction(uint32_t now);

    void tickPromotingWaitWifi(uint32_t now);
    void tickPromotingFinalScan(uint32_t now);
    void tickServerWaitWifi(uint32_t now);

    static uint32_t nowMs();

    // Rdzeń współdzielony przez wszystkie tryby
    bleln::BLELNRadio     radio_;
    bleln::BLELNIdentity  identity_;
    WiFiManager           wifiManager_;
    HttpApiClient         httpClient_;

    // Komponenty trybów
    std::unique_ptr<ConnectivityClient> client_;
    std::unique_ptr<ConnectivityServer> server_;
    std::unique_ptr<ConnectivityConfig> configMode_;

    ConnectivityOptions options_{};
    ConnectivityEvents  events_{};

    SemaphoreHandle_t apiMtx_ = nullptr;

    // Stan widoczny wielowątkowo
    std::atomic<OperatingMode> mode_{OperatingMode::Stopped};
    OperatingMode              apiAcceptingMode_ = OperatingMode::Stopped; // apiMtx_

    // Wynik ostatecznego skanu przed promocją
    std::atomic<bool> finalScanDone_{false};
    std::atomic<bool> finalScanFoundServer_{false};

    // Stan wyłącznie wątku loop()
    PendingAction pendingAction_      = PendingAction::None;
    uint32_t      stateEnteredMs_     = 0;
    uint32_t      wifiRetryAfterMs_   = 0;
    bool          wifiConnectPending_ = false;
};

} // namespace connectivity


#endif //MGLIGHTFW_G2_CONNECTIVITY_H
