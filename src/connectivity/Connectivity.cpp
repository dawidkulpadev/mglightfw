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
#include "Connectivity.h"

#include <utility>

#include <esp_timer.h>

namespace connectivity {

// ============================================================================
// Cykl życia
// ============================================================================

Connectivity::Connectivity()
    : httpClient_(wifiManager_) {
    apiMtx_ = xSemaphoreCreateMutex();
}

Connectivity::~Connectivity() {
    stop(true);
    if (apiMtx_ != nullptr) {
        vSemaphoreDelete(apiMtx_);
        apiMtx_ = nullptr;
    }
}

bool Connectivity::start(const ConnectivityOptions& options, ConnectivityEvents events) {
    if (mode_.load() != OperatingMode::Stopped) {
        stop(false);
    }

    if (apiMtx_ == nullptr) {
        return false;
    }

    if (options.configMode) {
        if (options.configStorage == nullptr || options.configServiceUuid.empty()) {
            return false;
        }
    } else {
        if (options.httpServiceUuid.empty()) {
            return false;
        }
        if (options.role == DeviceRole::ForceServer &&
            (options.wifiSsid.empty() || options.httpConfig.baseUrl.empty())) {
            return false;
        }
    }

    if (!identity_.init(options.identity, options.verifySelfCert)) {
        return false;
    }

    if (!radio_.isInitialized()) {
        if (!radio_.init(options.bleDeviceName, options.preferredMtu)) {
            identity_.clear();
            return false;
        }
    }

    options_            = options;
    events_             = std::move(events);
    pendingAction_      = PendingAction::None;
    wifiRetryAfterMs_   = 0;
    wifiConnectPending_ = false;
    finalScanDone_.store(false);
    finalScanFoundServer_.store(false);

    if (options_.configMode) {
        enterConfigMode();
        return mode_.load() == OperatingMode::Config;
    }

    if (options_.role == DeviceRole::ForceServer) {
        enterServerWaitWifi(nowMs(), 0);
        return mode_.load() == OperatingMode::ServerWaitWifi ||
               mode_.load() == OperatingMode::Server;
    }

    enterClientMode();
    return mode_.load() == OperatingMode::Client;
}

void Connectivity::stop(bool deinitRadio) {
    if (mode_.load() == OperatingMode::Stopped) {
        if (deinitRadio && radio_.isInitialized()) {
            radio_.deinit();
        }
        return;
    }

    setMode(OperatingMode::Stopped, OperatingMode::Stopped);
    pendingAction_ = PendingAction::None;

    stopActiveRoleComponents();
    wifiManager_.stop();

    client_.reset();
    server_.reset();
    configMode_.reset();

    if (deinitRadio && radio_.isInitialized()) {
        radio_.deinit();
    }

    identity_.clear();
    events_ = ConnectivityEvents{};
}

// ============================================================================
// Publiczne API
// ============================================================================

uint16_t Connectivity::requestApiTalk(HttpMethod method,
                                      const std::string& endpoint,
                                      const std::string& picklock,
                                      const std::string& payload) {
    if (apiMtx_ == nullptr || endpoint.empty()) {
        return 0;
    }

    uint16_t reqId = 0;
    if (xSemaphoreTake(apiMtx_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (apiAcceptingMode_ == OperatingMode::Client && client_) {
            reqId = client_->requestApiTalk(method, endpoint, picklock, payload);
        } else if (apiAcceptingMode_ == OperatingMode::Server && server_) {
            reqId = server_->requestLocalApiTalk(method, endpoint, picklock, payload);
        }
        xSemaphoreGive(apiMtx_);
    }
    return reqId;
}

uint16_t Connectivity::requestApiTalk(char methodChar,
                                      const std::string& endpoint,
                                      const std::string& picklock,
                                      const std::string& payload) {
    HttpMethod method = HttpMethod::Get;
    if (!ConnectivityProtocol::charToHttpMethod(methodChar, method)) {
        return 0;
    }
    return requestApiTalk(method, endpoint, picklock, payload);
}

OperatingMode Connectivity::getMode() const {
    return mode_.load();
}

bool Connectivity::isRunning() const {
    return mode_.load() != OperatingMode::Stopped;
}

bool Connectivity::isReadyForApi() const {
    const OperatingMode cur = mode_.load();
    return cur == OperatingMode::Client || cur == OperatingMode::Server;
}

bool Connectivity::isTimeSynced() const {
    const OperatingMode cur = mode_.load();
    if (cur == OperatingMode::Server || cur == OperatingMode::ServerWaitWifi ||
        cur == OperatingMode::PromotingWaitWifi || cur == OperatingMode::PromotingFinalScan) {
        return wifiManager_.isTimeSynced();
    }
    if (cur == OperatingMode::Client && client_) {
        return client_->isTimeSynced();
    }
    return wifiManager_.isTimeSynced();
}

DeviceRole Connectivity::roleFromChar(char roleChar) {
    switch (roleChar) {
        case 'S': return DeviceRole::ForceServer;
        case 'C': return DeviceRole::ForceClient;
        default:  return DeviceRole::Auto;
    }
}

char Connectivity::roleToChar(DeviceRole role) {
    switch (role) {
        case DeviceRole::ForceServer: return 'S';
        case DeviceRole::ForceClient: return 'C';
        case DeviceRole::Auto:        return 'A';
    }
    return 'A';
}

// ============================================================================
// Główna pętla (nieblokująca, wywoływana z jednego wątku)
// ============================================================================

void Connectivity::loop() {
    const OperatingMode cur = mode_.load();
    if (cur == OperatingMode::Stopped) {
        return;
    }

    const uint32_t now = nowMs();

    switch (cur) {
        case OperatingMode::Config:
            if (configMode_) {
                configMode_->loop();
            }
            break;

        case OperatingMode::Client:
            if (client_) {
                client_->loop();
            }
            break;

        case OperatingMode::PromotingWaitWifi:
            tickPromotingWaitWifi(now);
            break;

        case OperatingMode::PromotingFinalScan:
            tickPromotingFinalScan(now);
            break;

        case OperatingMode::ServerWaitWifi:
            tickServerWaitWifi(now);
            break;

        case OperatingMode::Server:
            if (server_) {
                server_->loop();
            }
            break;

        case OperatingMode::Stopped:
            break;
    }

    if (pendingAction_ != PendingAction::None) {
        processPendingAction(now);
    }
}

// ============================================================================
// Obsługa odroczonych przejść ról
// ============================================================================

void Connectivity::processPendingAction(uint32_t now) {
    const PendingAction action = pendingAction_;
    pendingAction_ = PendingAction::None;

    if (action == PendingAction::PromoteToServer) {
        if (mode_.load() != OperatingMode::Client || options_.role != DeviceRole::Auto) {
            return;
        }
        if (options_.wifiSsid.empty() || options_.httpConfig.baseUrl.empty()) {
            return;
        }
        if (wifiRetryAfterMs_ != 0 && static_cast<int32_t>(now - wifiRetryAfterMs_) < 0) {
            return;
        }

        enterPromotingWaitWifi(now);
        return;
    }

    if (action == PendingAction::DemoteToClient) {
        if (mode_.load() != OperatingMode::Server || options_.role != DeviceRole::Auto) {
            return;
        }
        stopActiveRoleComponents();
        wifiManager_.stop();
        enterClientMode();
        return;
    }

    if (action == PendingAction::HandleServerWifiLost) {
        if (mode_.load() != OperatingMode::Server) {
            return;
        }
        stopActiveRoleComponents();
        wifiManager_.stop();

        if (options_.role == DeviceRole::ForceServer) {
            enterServerWaitWifi(now, options_.wifiRetryCooldownMs);
        } else {
            wifiRetryAfterMs_ = now + options_.wifiRetryCooldownMs;
            enterClientMode();
        }
    }
}

// ============================================================================
// Wejścia w poszczególne tryby pracy
// ============================================================================

void Connectivity::enterConfigMode() {
    stopActiveRoleComponents();
    wifiManager_.stop();

    if (!configMode_) {
        configMode_.reset(new ConnectivityConfig(radio_, identity_, *options_.configStorage));
    }

    ConfigModeOptions cfgOpts{};
    cfgOpts.serviceUuid    = options_.configServiceUuid;
    cfgOpts.advName        = options_.bleDeviceName;
    cfgOpts.enableWifiScan = options_.configWifiScan;

    if (!configMode_->start(cfgOpts)) {
        setMode(OperatingMode::Stopped, OperatingMode::Stopped);
        return;
    }

    setMode(OperatingMode::Config, OperatingMode::Stopped);
}

void Connectivity::enterClientMode() {
    stopActiveRoleComponents();

    if (!client_) {
        client_.reset(new ConnectivityClient(radio_, identity_));
    }

    ClientConfig cliCfg{};
    cliCfg.serviceUuid               = options_.httpServiceUuid;
    cliCfg.timezone                  = options_.timezone;
    cliCfg.enablePeriodicServerCheck = (options_.role == DeviceRole::Auto);
    cliCfg.initialCheckMinMs         = options_.initialCheckMinMs;
    cliCfg.initialCheckMaxMs         = options_.initialCheckMaxMs;
    cliCfg.serverCheckIntervalMs     = options_.serverCheckIntervalMs;

    ClientEvents cliEv{};
    cliEv.onApiResponse = [this](uint16_t reqId, ApiError err, uint16_t httpStatus, const std::string& body) {
        if (events_.onApiResponse) {
            events_.onApiResponse(reqId, err, httpStatus, body);
        }
    };
    cliEv.onTimeSynced = [this](uint64_t unixSec) {
        if (events_.onTimeSynced) {
            events_.onTimeSynced(unixSec);
        }
    };
    cliEv.onServerUnavailable = [this]() {
        if (options_.role == DeviceRole::Auto) {
            pendingAction_ = PendingAction::PromoteToServer;
        }
    };

    if (!client_->start(cliCfg, std::move(cliEv))) {
        setMode(OperatingMode::Stopped, OperatingMode::Stopped);
        return;
    }

    stateEnteredMs_ = nowMs();
    setMode(OperatingMode::Client, OperatingMode::Client);
}

void Connectivity::enterPromotingWaitWifi(uint32_t now) {
    stopActiveRoleComponents();

    stateEnteredMs_ = now;
    setMode(OperatingMode::PromotingWaitWifi, OperatingMode::Stopped);

    if (!wifiManager_.isRunning()) {
        const bool started = wifiManager_.startConnect(
            options_.timezone, options_.wifiSsid, options_.wifiPsk, options_.wifiTimeouts
        );
        if (!started) {
            wifiRetryAfterMs_ = now + options_.wifiRetryCooldownMs;
            enterClientMode();
        }
    }
}

void Connectivity::enterPromotingFinalScan(uint32_t now) {
    finalScanDone_.store(false);
    finalScanFoundServer_.store(false);
    stateEnteredMs_ = now;
    setMode(OperatingMode::PromotingFinalScan, OperatingMode::Stopped);

    bleln::ScanFilter filter{};
    filter.requireMeta     = true;
    filter.matchUserTag    = true;
    filter.expectedUserTag = bleln::AdvMetadata::computeUserTag(identity_.getMyUserId());

    const bool started = radio_.startServiceScan(
        options_.httpServiceUuid,
        options_.finalPrePromoteScanMs,
        [this](const bleln::DiscoveredDevice& res) {
            finalScanFoundServer_.store(res.found);
            finalScanDone_.store(true);
        },
        bleln::ScanSelectionMode::FirstMatch,
        filter
    );

    if (!started) {
        enterServerMode();
    }
}

void Connectivity::enterServerWaitWifi(uint32_t now, uint32_t initialDelayMs) {
    stopActiveRoleComponents();
    wifiManager_.stop();

    stateEnteredMs_     = now;
    wifiRetryAfterMs_   = now + initialDelayMs;
    wifiConnectPending_ = (initialDelayMs > 0);
    setMode(OperatingMode::ServerWaitWifi, OperatingMode::Stopped);

    if (!wifiConnectPending_) {
        if (!wifiManager_.startConnect(options_.timezone, options_.wifiSsid, options_.wifiPsk, options_.wifiTimeouts)) {
            wifiRetryAfterMs_   = now + options_.wifiRetryCooldownMs;
            wifiConnectPending_ = true;
        }
    }
}

void Connectivity::enterServerMode() {
    stopActiveRoleComponents();

    if (!server_) {
        server_.reset(new ConnectivityServer(radio_, identity_, wifiManager_, httpClient_));
    }

    ServerConfig srvCfg{};
    srvCfg.serviceUuid                = options_.httpServiceUuid;
    srvCfg.advName                    = options_.bleDeviceName;
    srvCfg.httpConfig                 = options_.httpConfig;
    srvCfg.allowDemotion              = (options_.role == DeviceRole::Auto);
    srvCfg.otherServerCheckIntervalMs = options_.otherServerCheckIntervalMs;
    srvCfg.initialOtherServerCheckMinMs = options_.initialOtherServerCheckMinMs;
    srvCfg.initialOtherServerCheckMaxMs = options_.initialOtherServerCheckMaxMs;

    ServerEvents srvEv{};
    srvEv.onLocalApiResponse = [this](uint16_t reqId, ApiError err, uint16_t httpStatus, const std::string& body) {
        if (events_.onApiResponse) {
            events_.onApiResponse(reqId, err, httpStatus, body);
        }
    };
    srvEv.onDemotionRequested = [this]() {
        pendingAction_ = PendingAction::DemoteToClient;
    };
    srvEv.onWifiUnavailable = [this]() {
        pendingAction_ = PendingAction::HandleServerWifiLost;
    };
    srvEv.onOtaChunkRequest = events_.onOtaChunkRequest;

    if (!server_->start(srvCfg, std::move(srvEv))) {
        wifiManager_.stop();
        if (options_.role == DeviceRole::ForceServer) {
            enterServerWaitWifi(nowMs(), options_.wifiRetryCooldownMs);
        } else {
            wifiRetryAfterMs_ = nowMs() + options_.wifiRetryCooldownMs;
            enterClientMode();
        }
        return;
    }

    stateEnteredMs_ = nowMs();
    setMode(OperatingMode::Server, OperatingMode::Server);

    if (events_.onTimeSynced) {
        uint64_t unixSec = 0;
        if (wifiManager_.getUnixTime(unixSec)) {
            events_.onTimeSynced(unixSec);
        }
    }
}

// ============================================================================
// Obsługa stanów przejściowych
// ============================================================================

void Connectivity::tickPromotingWaitWifi(uint32_t now) {
    if (wifiManager_.isConnected()) {
        enterPromotingFinalScan(now);
        return;
    }

    if (wifiManager_.hasFailed() || !wifiManager_.isRunning()) {
        wifiManager_.stop();
        wifiRetryAfterMs_ = now + options_.wifiRetryCooldownMs;
        enterClientMode();
    }
}

void Connectivity::tickPromotingFinalScan(uint32_t now) {
    if (wifiManager_.hasFailed() || !wifiManager_.isWifiLinkUp()) {
        radio_.stopScan();
        wifiManager_.stop();
        wifiRetryAfterMs_ = now + options_.wifiRetryCooldownMs;
        enterClientMode();
        return;
    }

    bool done = finalScanDone_.load();
    if (!done && (now - stateEnteredMs_) >= (options_.finalPrePromoteScanMs + 2000u)) {
        radio_.stopScan();
        done = true;
    }

    if (!done) {
        return;
    }

    if (finalScanFoundServer_.load()) {
        wifiManager_.stop();
        enterClientMode();
    } else {
        enterServerMode();
    }
}

void Connectivity::tickServerWaitWifi(uint32_t now) {
    if (wifiConnectPending_) {
        if (static_cast<int32_t>(now - wifiRetryAfterMs_) >= 0) {
            wifiConnectPending_ = false;
            if (!wifiManager_.startConnect(options_.timezone, options_.wifiSsid, options_.wifiPsk, options_.wifiTimeouts)) {
                wifiRetryAfterMs_   = now + options_.wifiRetryCooldownMs;
                wifiConnectPending_ = true;
            }
        }
        return;
    }

    if (wifiManager_.isConnected()) {
        enterServerMode();
        return;
    }

    if (wifiManager_.hasFailed() || !wifiManager_.isRunning()) {
        wifiManager_.stop();
        wifiRetryAfterMs_   = now + options_.wifiRetryCooldownMs;
        wifiConnectPending_ = true;
    }
}

// ============================================================================
// Metody pomocnicze
// ============================================================================

void Connectivity::stopActiveRoleComponents() {
    if (apiMtx_ != nullptr && xSemaphoreTake(apiMtx_, pdMS_TO_TICKS(500)) == pdTRUE) {
        apiAcceptingMode_ = OperatingMode::Stopped;
        xSemaphoreGive(apiMtx_);
    }

    radio_.stopScan();

    if (client_ && client_->isRunning()) {
        client_->stop();
    }
    if (server_ && server_->isRunning()) {
        server_->stop();
    }
    if (configMode_ && configMode_->isRunning()) {
        configMode_->stop();
    }
}

void Connectivity::setMode(OperatingMode newMode, OperatingMode apiMode) {
    if (apiMtx_ != nullptr && xSemaphoreTake(apiMtx_, pdMS_TO_TICKS(500)) == pdTRUE) {
        apiAcceptingMode_ = apiMode;
        xSemaphoreGive(apiMtx_);
    }

    const OperatingMode prevMode = mode_.exchange(newMode);
    if (prevMode != newMode && events_.onModeChanged) {
        events_.onModeChanged(newMode);
    }
}

uint32_t Connectivity::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity
