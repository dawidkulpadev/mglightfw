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
#include "../ota/OtaManager.h"
#include "ConnectivityClient.h"
#include "ConnectivityConfig.h"
#include "ConnectivityProtocol.h"
#include "ConnectivityServer.h"
#include "HttpApiClient.h"
#include "OtaProxy.h"
#include "WiFiManager.h"

namespace connectivity {

enum class DeviceRole : uint8_t {
    Auto,
    ForceServer,
    ForceClient
};

enum class OperatingMode : uint8_t {
    Stopped,
    Config,
    Client,
    PromotingWaitWifi,
    PromotingFinalScan,
    ServerWaitWifi,
    Server,
    SelfOta
};

struct ConnectivityOptions {
    bool                  configMode     = false;
    DeviceRole            role           = DeviceRole::Auto;

    // Identyfikacja sprzętu i oprogramowania (do OTA)
    uint16_t              hwId           = 0;
    uint32_t              fwVersion      = 0;
    std::string           ownPicklock;

    // Tożsamość BLELN i parametry radia
    std::string           bleDeviceName  = "BLELN-Dev";
    uint16_t              preferredMtu   = bleln::BLELNRadio::DEFAULT_ATT_MTU;
    bleln::IdentityConfig identity{};
    bool                  verifySelfCert = true;

    // UUID serwisów BLE
    std::string           httpServiceUuid;
    std::string           configServiceUuid;

    // Konfiguracja Wi-Fi, HTTPS i proxy OTA
    std::string           wifiSsid;
    std::string           wifiPsk;
    std::string           timezone       = "UTC0";
    WiFiTimeouts          wifiTimeouts{};
    HttpClientConfig      httpConfig{};
    OtaProxyConfig        otaProxyConfig{};

    // Tryb konfiguracji
    IConfigStorage*       configStorage  = nullptr;
    bool                  configWifiScan = true;

    // Parametry przełączania ról i ochrony przed split-brain
    uint32_t              initialCheckMinMs            = 1500;
    uint32_t              initialCheckMaxMs            = 18000;
    uint32_t              serverCheckIntervalMs        = 300000;
    uint32_t              initialOtherServerCheckMinMs = 15000;
    uint32_t              initialOtherServerCheckMaxMs = 25000;
    uint32_t              otherServerCheckIntervalMs   = 300000;
    uint32_t              finalPrePromoteScanMs        = 2500;
    uint32_t              wifiRetryCooldownMs          = 30000;
};

struct ConnectivityEvents {
    std::function<void(uint16_t requestId, ApiError err, uint16_t httpStatus, const std::string& body)> onApiResponse;
    std::function<void(OperatingMode newMode)> onModeChanged;
    std::function<void(uint64_t unixTimeSec)> onTimeSynced;

    // Zdarzenia OTA
    std::function<void(uint8_t percent)> onOtaProgress;
    std::function<void(bool success, ota::OtaError err)> onOtaCompleted;
    std::function<void()> onBeforeOtaReboot;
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

    /**
     * Sygnalizuje dostępność aktualizacji (wywoływane po odebraniu "UA": 1 z backendu).
     * Bezpieczne wielowątkowo — właściwy start następuje w loop().
     */
    void notifyUpdateAvailable();

    OperatingMode getMode() const;
    bool isRunning() const;
    bool isReadyForApi() const;
    bool isTimeSynced() const;
    bool isOtaActive() const;
    uint8_t getOtaProgressPercent() const;

    static DeviceRole roleFromChar(char roleChar);
    static char roleToChar(DeviceRole role);

private:
    enum class PendingAction : uint8_t {
        None,
        PromoteToServer,
        DemoteToClient,
        HandleServerWifiLost,
        StartSelfOta
    };

    enum class OtaFlowState : uint8_t {
        Idle,
        FetchingMeta,
        DownloadingBle,
        DownloadingHttps
    };

    void enterConfigMode();
    void enterClientMode();
    void enterPromotingWaitWifi(uint32_t now);
    void enterPromotingFinalScan(uint32_t now);
    void enterServerWaitWifi(uint32_t now, uint32_t initialDelayMs);
    void enterServerMode();
    void enterSelfOtaMode(uint32_t now);

    void stopActiveRoleComponents();
    void setMode(OperatingMode newMode, OperatingMode apiMode);
    void processPendingAction(uint32_t now);

    void tickPromotingWaitWifi(uint32_t now);
    void tickPromotingFinalScan(uint32_t now);
    void tickServerWaitWifi(uint32_t now);
    void tickOtaFlow(uint32_t now);
    void tickSelfOta(uint32_t now);

    void handleInternalApiResponse(uint16_t reqId, ApiError err, uint16_t httpStatus, const std::string& body);
    void handleOtaMetaResponse(ApiError err, uint16_t httpStatus, const std::string& body);
    void handleSelfOtaHttpResponse(const HttpOtaRangeResponse& resp);
    void exitSelfOtaToNormalMode(uint32_t now, bool clearCheckpoint, ota::OtaError err);
    void finalizeAndRebootOta();

    static uint32_t nowMs();

    bleln::BLELNRadio     radio_;
    bleln::BLELNIdentity  identity_;
    WiFiManager           wifiManager_;
    HttpApiClient         httpClient_;
    ota::OtaManager       otaManager_;

    std::unique_ptr<ConnectivityClient> client_;
    std::unique_ptr<ConnectivityServer> server_;
    std::unique_ptr<ConnectivityConfig> configMode_;

    ConnectivityOptions options_{};
    ConnectivityEvents  events_{};

    SemaphoreHandle_t apiMtx_ = nullptr;
    SemaphoreHandle_t otaMtx_ = nullptr;

    std::atomic<OperatingMode> mode_{OperatingMode::Stopped};
    OperatingMode              apiAcceptingMode_ = OperatingMode::Stopped;

    std::atomic<bool> finalScanDone_{false};
    std::atomic<bool> finalScanFoundServer_{false};

    PendingAction pendingAction_      = PendingAction::None;
    uint32_t      stateEnteredMs_     = 0;
    uint32_t      wifiRetryAfterMs_   = 0;
    bool          wifiConnectPending_ = false;

    // Stan przepływu OTA
    std::atomic<bool>         otaRequested_{false};
    std::atomic<OtaFlowState> otaFlowState_{OtaFlowState::Idle};
    std::atomic<uint8_t>      otaProgressPct_{0};
    uint16_t                  otaMetaReqId_       = 0;
    uint32_t                  otaMetaSentMs_      = 0;

    // Stan pobierania Self-OTA po HTTPS (współdzielony z wątkiem HttpApi przez otaMtx_)
    bool                 selfOtaReqInFlight_  = false;
    bool                 selfOtaRespReady_    = false;
    HttpOtaRangeResponse selfOtaResp_{};
    uint32_t             selfOtaNextAttemptMs_ = 0;
    uint8_t              selfOtaRetries_       = 0;
};

} // namespace connectivity

#endif //MGLIGHTFW_G2_CONNECTIVITY_H
