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

#include <algorithm>
#include <cstdio>
#include <utility>

#include <esp_system.h>
#include <esp_timer.h>

namespace connectivity {

namespace {

constexpr uint32_t OTA_META_TIMEOUT_MS    = 30000;
constexpr uint16_t SELF_OTA_CHUNK_BYTES   = 8192;
constexpr uint32_t SELF_OTA_RETRY_WAIT_MS = 2500;
constexpr uint8_t  SELF_OTA_MAX_RETRIES   = 5;

} // namespace

// ============================================================================
// Cykl życia
// ============================================================================

Connectivity::Connectivity()
    : httpClient_(wifiManager_) {
    apiMtx_ = xSemaphoreCreateMutex();
    otaMtx_ = xSemaphoreCreateMutex();
}

Connectivity::~Connectivity() {
    stop(true);
    if (apiMtx_ != nullptr) {
        vSemaphoreDelete(apiMtx_);
        apiMtx_ = nullptr;
    }
    if (otaMtx_ != nullptr) {
        vSemaphoreDelete(otaMtx_);
        otaMtx_ = nullptr;
    }
}

bool Connectivity::start(const ConnectivityOptions& options, ConnectivityEvents events) {
    if (mode_.load() != OperatingMode::Stopped) {
        stop(false);
    }

    if (apiMtx_ == nullptr || otaMtx_ == nullptr) {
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

    options_              = options;
    events_               = std::move(events);
    pendingAction_        = PendingAction::None;
    wifiRetryAfterMs_     = 0;
    wifiConnectPending_   = false;
    finalScanDone_.store(false);
    finalScanFoundServer_.store(false);

    otaRequested_.store(false);
    otaFlowState_.store(OtaFlowState::Idle);
    otaProgressPct_.store(0);
    otaMetaReqId_         = 0;
    otaMetaSentMs_        = 0;
    selfOtaReqInFlight_   = false;
    selfOtaRespReady_     = false;
    selfOtaRetries_       = 0;

    if (options_.hwId != 0) {
        otaManager_.init(options_.hwId, options_.fwVersion, options_.identity.manufacturerPubKey);
    }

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
    otaRequested_.store(false);
    otaFlowState_.store(OtaFlowState::Idle);
    otaProgressPct_.store(0);
    otaMetaReqId_ = 0;

    stopActiveRoleComponents();
    httpClient_.stop();
    wifiManager_.stop();
    otaManager_.abort(false);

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

void Connectivity::notifyUpdateAvailable() {
    if (options_.configMode || options_.hwId == 0) {
        return;
    }
    if (otaFlowState_.load() == OtaFlowState::Idle) {
        otaRequested_.store(true);
    }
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
        cur == OperatingMode::PromotingWaitWifi || cur == OperatingMode::PromotingFinalScan ||
        cur == OperatingMode::SelfOta) {
        return wifiManager_.isTimeSynced();
    }
    if (cur == OperatingMode::Client && client_) {
        return client_->isTimeSynced();
    }
    return wifiManager_.isTimeSynced();
}

bool Connectivity::isOtaActive() const {
    return otaFlowState_.load() != OtaFlowState::Idle;
}

uint8_t Connectivity::getOtaProgressPercent() const {
    return otaProgressPct_.load();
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
            tickOtaFlow(now);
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
            tickOtaFlow(now);
            break;

        case OperatingMode::SelfOta:
            tickSelfOta(now);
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

    if (action == PendingAction::StartSelfOta) {
        if (mode_.load() != OperatingMode::Server ||
            otaManager_.getState() != ota::OtaManager::State::Downloading) {
            return;
        }
        enterSelfOtaMode(now);
        return;
    }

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

        if (otaFlowState_.load() != OtaFlowState::Idle) {
            otaManager_.abort(false);
            otaFlowState_.store(OtaFlowState::Idle);
            otaMetaReqId_ = 0;
            otaRequested_.store(true);
        }

        enterPromotingWaitWifi(now);
        return;
    }

    if (action == PendingAction::DemoteToClient) {
        if (mode_.load() != OperatingMode::Server || options_.role != DeviceRole::Auto) {
            return;
        }
        if (otaFlowState_.load() != OtaFlowState::Idle) {
            otaManager_.abort(false);
            otaFlowState_.store(OtaFlowState::Idle);
            otaMetaReqId_ = 0;
            otaRequested_.store(true);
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
        if (otaFlowState_.load() != OtaFlowState::Idle) {
            otaManager_.abort(false);
            otaFlowState_.store(OtaFlowState::Idle);
            otaMetaReqId_ = 0;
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
        this->handleInternalApiResponse(reqId, err, httpStatus, body);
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
    cliEv.onOtaChunkReceived = [this](uint32_t /*fwId*/, uint32_t offset, const uint8_t* data, size_t len) -> bool {
        if (!otaManager_.writeChunk(offset, data, len)) {
            return false;
        }
        const uint8_t pct = otaManager_.getProgressPercent();
        if (pct != otaProgressPct_.exchange(pct) && events_.onOtaProgress) {
            events_.onOtaProgress(pct);
        }
        return true;
    };
    cliEv.onOtaFinished = [this](bool success, OtaStatus status) {
        if (success && otaManager_.isDownloadComplete()) {
            finalizeAndRebootOta();
            return;
        }

        const bool clearCheckpoint = (status == OtaStatus::Unauthorized || status == OtaStatus::NotFound);
        const ota::OtaError err    = otaManager_.getLastError();
        otaManager_.abort(clearCheckpoint);
        otaFlowState_.store(OtaFlowState::Idle);
        otaProgressPct_.store(0);

        if (events_.onOtaCompleted) {
            events_.onOtaCompleted(false, err);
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
    srvCfg.serviceUuid                  = options_.httpServiceUuid;
    srvCfg.advName                      = options_.bleDeviceName;
    srvCfg.ownPicklock                  = options_.ownPicklock;
    srvCfg.httpConfig                   = options_.httpConfig;
    srvCfg.otaProxyConfig               = options_.otaProxyConfig;
    srvCfg.allowDemotion                = (options_.role == DeviceRole::Auto);
    srvCfg.initialOtherServerCheckMinMs = options_.initialOtherServerCheckMinMs;
    srvCfg.initialOtherServerCheckMaxMs = options_.initialOtherServerCheckMaxMs;
    srvCfg.otherServerCheckIntervalMs   = options_.otherServerCheckIntervalMs;

    ServerEvents srvEv{};
    srvEv.onLocalApiResponse = [this](uint16_t reqId, ApiError err, uint16_t httpStatus, const std::string& body) {
        this->handleInternalApiResponse(reqId, err, httpStatus, body);
    };
    srvEv.onDemotionRequested = [this]() {
        pendingAction_ = PendingAction::DemoteToClient;
    };
    srvEv.onWifiUnavailable = [this]() {
        pendingAction_ = PendingAction::HandleServerWifiLost;
    };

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

void Connectivity::enterSelfOtaMode(uint32_t now) {
    stopActiveRoleComponents();

    if (xSemaphoreTake(otaMtx_, pdMS_TO_TICKS(200)) == pdTRUE) {
        selfOtaReqInFlight_   = false;
        selfOtaRespReady_     = false;
        selfOtaResp_          = HttpOtaRangeResponse{};
        selfOtaRetries_       = 0;
        selfOtaNextAttemptMs_ = now;
        xSemaphoreGive(otaMtx_);
    }

    const bool httpOk = httpClient_.start(
        options_.httpConfig,
        nullptr,
        [this](const HttpOtaRangeResponse& resp) {
            this->handleSelfOtaHttpResponse(resp);
        }
    );

    if (!httpOk) {
        exitSelfOtaToNormalMode(now, false, ota::OtaError::FlashWriteFailed);
        return;
    }

    stateEnteredMs_ = now;
    otaFlowState_.store(OtaFlowState::DownloadingHttps);
    setMode(OperatingMode::SelfOta, OperatingMode::Stopped);
}

// ============================================================================
// Przepływ OTA (manifest + Self-OTA po HTTPS)
// ============================================================================

void Connectivity::tickOtaFlow(uint32_t now) {
    const OtaFlowState st = otaFlowState_.load();

    if (st == OtaFlowState::Idle && otaRequested_.exchange(false)) {
        if (options_.hwId == 0 || options_.ownPicklock.empty()) {
            return;
        }

        char payload[64]{};
        std::snprintf(payload, sizeof(payload), R"({"hw":%u,"fv":%lu})",
                      static_cast<unsigned>(options_.hwId),
                      static_cast<unsigned long>(options_.fwVersion));

        const uint16_t reqId = requestApiTalk(
            HttpMethod::Post,
            "device/ota/meta",
            options_.ownPicklock,
            payload
        );

        if (reqId != 0) {
            otaMetaReqId_  = reqId;
            otaMetaSentMs_ = now;
            otaFlowState_.store(OtaFlowState::FetchingMeta);
        }
        return;
    }

    if (st == OtaFlowState::FetchingMeta &&
        (now - otaMetaSentMs_) >= OTA_META_TIMEOUT_MS) {
        otaMetaReqId_ = 0;
        otaFlowState_.store(OtaFlowState::Idle);
    }
}

void Connectivity::handleInternalApiResponse(uint16_t reqId,
                                             ApiError err,
                                             uint16_t httpStatus,
                                             const std::string& body) {
    if (otaFlowState_.load() == OtaFlowState::FetchingMeta &&
        otaMetaReqId_ != 0 && reqId == otaMetaReqId_) {
        otaMetaReqId_ = 0;
        handleOtaMetaResponse(err, httpStatus, body);
        return;
    }

    if (events_.onApiResponse) {
        events_.onApiResponse(reqId, err, httpStatus, body);
    }
}

void Connectivity::handleOtaMetaResponse(ApiError err, uint16_t httpStatus, const std::string& body) {
    if (err != ApiError::Ok || httpStatus != 200) {
        otaFlowState_.store(OtaFlowState::Idle);
        return;
    }

    ota::OtaManifest manifest{};
    if (!ota::OtaManager::parseManifestJson(body, manifest) ||
        !otaManager_.beginWithManifest(manifest)) {
        const ota::OtaError otaErr = otaManager_.getLastError();
        otaManager_.abort(false);
        otaFlowState_.store(OtaFlowState::Idle);
        if (events_.onOtaCompleted) {
            events_.onOtaCompleted(false, otaErr);
        }
        return;
    }

    otaProgressPct_.store(otaManager_.getProgressPercent());

    const OperatingMode curMode = mode_.load();
    if (curMode == OperatingMode::Client && client_) {
        if (client_->startOtaTransfer(manifest.fwId,
                                      otaManager_.getWrittenOffset(),
                                      manifest.size)) {
            otaFlowState_.store(OtaFlowState::DownloadingBle);
            return;
        }
    } else if (curMode == OperatingMode::Server) {
        pendingAction_ = PendingAction::StartSelfOta;
        return;
    }

    otaManager_.abort(false);
    otaFlowState_.store(OtaFlowState::Idle);
}

void Connectivity::handleSelfOtaHttpResponse(const HttpOtaRangeResponse& resp) {
    if (otaMtx_ == nullptr || mode_.load() != OperatingMode::SelfOta) {
        return;
    }
    if (xSemaphoreTake(otaMtx_, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (selfOtaReqInFlight_) {
            selfOtaResp_      = resp;
            selfOtaRespReady_ = true;
        }
        xSemaphoreGive(otaMtx_);
    }
}

void Connectivity::tickSelfOta(uint32_t now) {
    if (wifiManager_.hasFailed() || !wifiManager_.isWifiLinkUp()) {
        exitSelfOtaToNormalMode(now, false, ota::OtaError::FlashReadFailed);
        return;
    }

    bool hasResp = false;
    HttpOtaRangeResponse resp{};
    bool inFlight = false;

    if (xSemaphoreTake(otaMtx_, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (selfOtaRespReady_) {
            resp              = std::move(selfOtaResp_);
            selfOtaRespReady_ = false;
            selfOtaReqInFlight_ = false;
            hasResp           = true;
        }
        inFlight = selfOtaReqInFlight_;
        xSemaphoreGive(otaMtx_);
    }

    if (hasResp) {
        if (resp.error == ApiError::Ok &&
            (resp.httpStatus == 200 || resp.httpStatus == 206) &&
            !resp.data.empty()) {
            selfOtaRetries_ = 0;

            if (!otaManager_.writeChunk(resp.offset, resp.data.data(), resp.data.size())) {
                exitSelfOtaToNormalMode(now, true, otaManager_.getLastError());
                return;
            }

            const uint8_t pct = otaManager_.getProgressPercent();
            if (pct != otaProgressPct_.exchange(pct) && events_.onOtaProgress) {
                events_.onOtaProgress(pct);
            }

            if (otaManager_.isDownloadComplete()) {
                finalizeAndRebootOta();
                return;
            }
            selfOtaNextAttemptMs_ = now;
        } else if (resp.httpStatus == 401 || resp.httpStatus == 403 || resp.httpStatus == 404) {
            exitSelfOtaToNormalMode(now, true, ota::OtaError::InvalidManifest);
            return;
        } else {
            ++selfOtaRetries_;
            if (selfOtaRetries_ >= SELF_OTA_MAX_RETRIES) {
                exitSelfOtaToNormalMode(now, false, ota::OtaError::FlashReadFailed);
                return;
            }
            selfOtaNextAttemptMs_ = now + SELF_OTA_RETRY_WAIT_MS;
        }
    }

    if (!inFlight && static_cast<int32_t>(now - selfOtaNextAttemptMs_) >= 0) {
        const uint32_t remaining = otaManager_.getRemainingBytes();
        if (remaining == 0) {
            finalizeAndRebootOta();
            return;
        }

        const auto& manifest = otaManager_.getActiveManifest();
        HttpOtaRangeRequest req{};
        req.clientHandle   = HttpOtaRangeRequest::LOCAL_HANDLE;
        req.fwId           = manifest.fwId;
        req.offset         = otaManager_.getWrittenOffset();
        req.length         = static_cast<uint16_t>(std::min<uint32_t>(SELF_OTA_CHUNK_BYTES, remaining));
        req.serverDeviceId = HttpApiClient::formatMacHex(identity_.getSelfCertificate().mac);
        req.serverPicklock = options_.ownPicklock;

        if (xSemaphoreTake(otaMtx_, pdMS_TO_TICKS(20)) == pdTRUE) {
            selfOtaReqInFlight_ = true;
            xSemaphoreGive(otaMtx_);
        }

        if (!httpClient_.enqueueOtaRangeRequest(req)) {
            if (xSemaphoreTake(otaMtx_, pdMS_TO_TICKS(20)) == pdTRUE) {
                selfOtaReqInFlight_ = false;
                xSemaphoreGive(otaMtx_);
            }
            selfOtaNextAttemptMs_ = now + SELF_OTA_RETRY_WAIT_MS;
        }
    }
}

void Connectivity::exitSelfOtaToNormalMode(uint32_t now, bool clearCheckpoint, ota::OtaError err) {
    httpClient_.stop();
    otaManager_.abort(clearCheckpoint);
    otaFlowState_.store(OtaFlowState::Idle);
    otaProgressPct_.store(0);

    if (events_.onOtaCompleted) {
        events_.onOtaCompleted(false, err);
    }

    if (wifiManager_.isConnected()) {
        enterServerMode();
    } else {
        wifiManager_.stop();
        if (options_.role == DeviceRole::ForceServer) {
            enterServerWaitWifi(now, options_.wifiRetryCooldownMs);
        } else {
            wifiRetryAfterMs_ = now + options_.wifiRetryCooldownMs;
            enterClientMode();
        }
    }
}

void Connectivity::finalizeAndRebootOta() {
    if (!otaManager_.finalizeAndSetBoot()) {
        const ota::OtaError err = otaManager_.getLastError();
        if (mode_.load() == OperatingMode::SelfOta) {
            exitSelfOtaToNormalMode(nowMs(), true, err);
        } else {
            otaManager_.abort(true);
            otaFlowState_.store(OtaFlowState::Idle);
            otaProgressPct_.store(0);
            if (events_.onOtaCompleted) {
                events_.onOtaCompleted(false, err);
            }
        }
        return;
    }

    otaProgressPct_.store(100);
    const auto completedCb = events_.onOtaCompleted;
    const auto rebootCb    = events_.onBeforeOtaReboot;

    if (completedCb) {
        completedCb(true, ota::OtaError::None);
    }
    if (rebootCb) {
        rebootCb();
    }

    stop(true);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

// ============================================================================
// Obsługa stanów przejściowych Wi-Fi / promocji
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