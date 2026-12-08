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
#include "ConnectivityServer.h"

#include <utility>

#include <esp_timer.h>
#if __has_include(<esp_random.h>)
    #include <esp_random.h>
#else
    #include <esp_system.h>
#endif

namespace connectivity {

// ============================================================================
// Cykl życia
// ============================================================================

ConnectivityServer::ConnectivityServer(bleln::BLELNRadio& radio,
                                       const bleln::BLELNIdentity& identity,
                                       WiFiManager& wifiManager,
                                       HttpApiClient& httpClient)
    : radio_(radio),
      identity_(identity),
      wifiManager_(wifiManager),
      httpClient_(httpClient),
      transport_(radio, identity),
      otaProxy_(httpClient) {
    mutex_ = xSemaphoreCreateMutex();
}

ConnectivityServer::~ConnectivityServer() {
    stop();
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool ConnectivityServer::start(const ServerConfig& config, ServerEvents events) {
    if (state_.load() != State::Stopped) {
        stop();
    }

    if (mutex_ == nullptr || config.serviceUuid.empty() || config.httpConfig.baseUrl.empty()) {
        return false;
    }

    config_ = config;
    events_ = std::move(events);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        peers_.clear();
        localResponses_.clear();
        scanFinished_              = false;
        higherPriorityServerFound_ = false;
        xSemaphoreGive(mutex_);
    }

    const std::string ownMacHex = HttpApiClient::formatMacHex(identity_.getSelfCertificate().mac);

    const bool proxyStarted = otaProxy_.start(
        config_.otaProxyConfig,
        ownMacHex,
        config_.ownPicklock,
        [this](uint16_t connHandle, const OtaChunkResponseMsg& resp) {
            this->sendBleOtaResponse(connHandle, resp);
        },
        [this]() {
            return transport_.getConnectedCount() > 1 || httpClient_.getPendingApiCount() > 0;
        }
    );
    if (!proxyStarted) {
        return false;
    }

    const bool httpStarted = httpClient_.start(
        config_.httpConfig,
        [this](const HttpApiResponse& resp) {
            this->onHttpResponse(resp);
        },
        [this](const HttpOtaRangeResponse& resp) {
            if (resp.clientHandle != HttpOtaRangeRequest::LOCAL_HANDLE) {
                this->otaProxy_.onHttpRangeResponse(resp);
            }
        }
    );
    if (!httpStarted) {
        otaProxy_.stop();
        return false;
    }

    bleln::ServerCallbacks cbs{};
    cbs.onPeerAuthorised = [this](const bleln::PeerInfo& peer) {
        this->onPeerAuthorised(peer);
    };
    cbs.onMessage = [this](uint16_t connHandle, const uint8_t* data, size_t len) {
        this->onBleMessage(connHandle, data, len);
    };
    cbs.onPeerDisconnected = [this](uint16_t connHandle, int /*reason*/, bool /*wasAuthorised*/) {
        this->onPeerDisconnected(connHandle);
    };

    const bool bleStarted = transport_.start(
        config_.serviceUuid,
        bleln::UserMatchPolicy::SameUserOnly,
        std::move(cbs),
        config_.advName,
        !config_.allowDemotion
    );
    if (!bleStarted) {
        httpClient_.stop();
        otaProxy_.stop();
        return false;
    }

    const uint32_t now      = nowMs();
    nextOtherServerCheckMs_ = now + randomRangeMs(
        config_.initialOtherServerCheckMinMs,
        config_.initialOtherServerCheckMaxMs
    );
    stateEnteredMs_         = now;
    wifiFailureReported_    = false;
    state_.store(State::Active);
    return true;
}

void ConnectivityServer::stop() {
    if (state_.exchange(State::Stopped) == State::Stopped) {
        return;
    }

    radio_.stopScan();
    transport_.stop();
    otaProxy_.stop();
    httpClient_.stop();

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        peers_.clear();
        localResponses_.clear();
        scanFinished_              = false;
        higherPriorityServerFound_ = false;
        xSemaphoreGive(mutex_);
    }

    wifiFailureReported_ = false;
    events_              = ServerEvents{};
}

// ============================================================================
// Publiczne API
// ============================================================================

uint16_t ConnectivityServer::requestLocalApiTalk(HttpMethod method,
                                                 const std::string& endpoint,
                                                 const std::string& picklock,
                                                 const std::string& payload) {
    const State cur = state_.load();
    if (cur == State::Stopped || cur == State::DrainingForDemotion ||
        mutex_ == nullptr || endpoint.empty()) {
        return 0;
    }

    uint16_t reqId = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        reqId = nextLocalReqId_++;
        if (nextLocalReqId_ == 0) {
            nextLocalReqId_ = 1;
        }
        xSemaphoreGive(mutex_);
    }
    if (reqId == 0) {
        return 0;
    }

    HttpApiRequest req{};
    req.clientHandle = HttpApiRequest::LOCAL_HANDLE;
    req.requestId    = reqId;
    req.method       = method;
    req.deviceId     = HttpApiClient::formatMacHex(identity_.getSelfCertificate().mac);
    req.picklock     = picklock;
    req.endpoint     = endpoint;
    req.payload      = payload;

    if (!httpClient_.enqueueRequest(req)) {
        return 0;
    }
    return reqId;
}

ConnectivityServer::State ConnectivityServer::getState() const {
    return state_.load();
}

bool ConnectivityServer::isRunning() const {
    return state_.load() != State::Stopped;
}

// ============================================================================
// Pętla główna (jeden wątek)
// ============================================================================

void ConnectivityServer::loop() {
    const State curState = state_.load();
    if (curState == State::Stopped) {
        return;
    }

    const uint32_t now = nowMs();

    otaProxy_.tick(now);
    deliverLocalResponses();
    if (state_.load() == State::Stopped) {
        return;
    }

    if (wifiManager_.hasFailed()) {
        if (!wifiFailureReported_) {
            wifiFailureReported_ = true;
            radio_.stopAdvertising();
            if (events_.onWifiUnavailable) {
                events_.onWifiUnavailable();
            }
        }
        return;
    }

    if (curState == State::Active) {
        if (config_.allowDemotion &&
            wifiManager_.isConnected() &&
            !transport_.hasConnectedPeers() &&
            !otaProxy_.isBusy() &&
            httpClient_.getPendingCount() == 0 &&
            static_cast<int32_t>(now - nextOtherServerCheckMs_) >= 0) {
            startOtherServerScan(now);
        }
        return;
    }

    if (curState == State::ScanningOtherServer) {
        bool done = false;
        bool higherFound = false;

        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(10)) == pdTRUE) {
            done        = scanFinished_;
            higherFound = higherPriorityServerFound_;
            if (done) {
                scanFinished_              = false;
                higherPriorityServerFound_ = false;
            }
            xSemaphoreGive(mutex_);
        }

        if (!done && (now - stateEnteredMs_) >= (config_.otherServerScanDurationMs + 2000u)) {
            radio_.stopScan();
            done = true;
            higherFound = false;
        }

        if (done) {
            nextOtherServerCheckMs_ = now + config_.otherServerCheckIntervalMs;
            if (higherFound) {
                radio_.stopAdvertising();
                stateEnteredMs_ = now;
                state_.store(State::DrainingForDemotion);
            } else {
                state_.store(State::Active);
            }
        }
        return;
    }

    if (curState == State::DrainingForDemotion) {
        const bool queuesEmpty = (httpClient_.getPendingCount() == 0) && !otaProxy_.isBusy();
        const bool noClients   = !transport_.hasConnectedPeers();
        const bool timedOut    = (now - stateEnteredMs_) >= config_.drainTimeoutMs;

        if ((queuesEmpty && noClients) || timedOut) {
            if (events_.onDemotionRequested) {
                events_.onDemotionRequested();
            }
        }
    }
}

// ============================================================================
// Callbacki z wątków BLELN_Srv i HttpApi
// ============================================================================

void ConnectivityServer::onPeerAuthorised(const bleln::PeerInfo& peer) {
    if (mutex_ == nullptr) {
        return;
    }
    PeerRecord rec{};
    rec.macHex     = HttpApiClient::formatMacHex(peer.cert.mac);
    rec.deviceType = peer.cert.deviceType;
    rec.userId     = peer.cert.userId;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        peers_[peer.connHandle] = std::move(rec);
        xSemaphoreGive(mutex_);
    }
}

void ConnectivityServer::onPeerDisconnected(uint16_t connHandle) {
    otaProxy_.onPeerDisconnected(connHandle);

    if (mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        peers_.erase(connHandle);
        xSemaphoreGive(mutex_);
    }
}

void ConnectivityServer::onBleMessage(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (state_.load() == State::Stopped) {
        return;
    }

    MsgType type = MsgType::Unknown;
    if (!ConnectivityProtocol::peekType(data, len, type)) {
        return;
    }

    switch (type) {
        case MsgType::ApiRequest:
            handleApiRequestPacket(connHandle, data, len);
            break;

        case MsgType::NtpRequest:
            if (ConnectivityProtocol::decodeNtpRequest(data, len)) {
                handleNtpRequestPacket(connHandle);
            }
            break;

        case MsgType::OtaChunkRequest:
            handleOtaRequestPacket(connHandle, data, len);
            break;

        default:
            break;
    }
}

void ConnectivityServer::handleApiRequestPacket(uint16_t connHandle, const uint8_t* data, size_t len) {
    ApiRequestMsg msg{};
    if (!ConnectivityProtocol::decodeApiRequest(data, len, msg)) {
        return;
    }

    std::string verifiedMacHex;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        const auto it = peers_.find(connHandle);
        if (it != peers_.end()) {
            verifiedMacHex = it->second.macHex;
        }
        xSemaphoreGive(mutex_);
    }

    if (verifiedMacHex.empty()) {
        sendBleApiError(connHandle, msg.requestId, ApiError::InvalidRequest);
        return;
    }

    if (!wifiManager_.isWifiLinkUp()) {
        sendBleApiError(connHandle, msg.requestId, ApiError::NoWifi);
        return;
    }

    HttpApiRequest httpReq{};
    httpReq.clientHandle = connHandle;
    httpReq.requestId    = msg.requestId;
    httpReq.method       = msg.method;
    httpReq.deviceId     = std::move(verifiedMacHex);
    httpReq.picklock     = std::move(msg.picklock);
    httpReq.endpoint     = std::move(msg.endpoint);
    httpReq.payload      = std::move(msg.payload);

    if (!httpClient_.enqueueRequest(httpReq)) {
        sendBleApiError(connHandle, msg.requestId, ApiError::QueueFull);
    }
}

void ConnectivityServer::handleNtpRequestPacket(uint16_t connHandle) {
    NtpResponseMsg ntp{};
    uint64_t unixSec = 0;
    ntp.synced      = wifiManager_.getUnixTime(unixSec);
    ntp.unixTimeSec = ntp.synced ? unixSec : 0;

    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeNtpResponse(ntp, wire)) {
        transport_.sendData(connHandle, wire.data(), wire.size());
    }
}

void ConnectivityServer::handleOtaRequestPacket(uint16_t connHandle, const uint8_t* data, size_t len) {
    OtaChunkRequestMsg req{};
    if (!ConnectivityProtocol::decodeOtaChunkRequest(data, len, req)) {
        return;
    }

    if (state_.load() == State::DrainingForDemotion) {
        OtaChunkResponseMsg busy{};
        busy.fwId      = req.fwId;
        busy.offset    = req.offset;
        busy.status    = OtaStatus::Busy;
        busy.backoffMs = config_.otaProxyConfig.busyBackoffMs;
        sendBleOtaResponse(connHandle, busy);
        return;
    }

    PeerRecord peer{};
    bool foundPeer = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        const auto it = peers_.find(connHandle);
        if (it != peers_.end()) {
            peer      = it->second;
            foundPeer = true;
        }
        xSemaphoreGive(mutex_);
    }

    if (!foundPeer || peer.macHex.empty()) {
        OtaChunkResponseMsg errResp{};
        errResp.fwId   = req.fwId;
        errResp.offset = req.offset;
        errResp.status = OtaStatus::Unauthorized;
        sendBleOtaResponse(connHandle, errResp);
        return;
    }

    otaProxy_.handleChunkRequest(
        connHandle,
        peer.macHex,
        static_cast<uint8_t>(peer.deviceType),
        req
    );
}

void ConnectivityServer::onHttpResponse(const HttpApiResponse& resp) {
    if (state_.load() == State::Stopped) {
        return;
    }

    if (resp.clientHandle == HttpApiRequest::LOCAL_HANDLE) {
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
            localResponses_.push_back(resp);
            xSemaphoreGive(mutex_);
        }
        return;
    }

    ApiResponseMsg msg{};
    msg.requestId  = resp.requestId;
    msg.error      = resp.error;
    msg.httpStatus = resp.httpStatus;
    msg.body       = resp.body;

    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeApiResponse(msg, wire)) {
        transport_.sendData(resp.clientHandle, wire.data(), wire.size());
    }
}

void ConnectivityServer::sendBleApiError(uint16_t connHandle, uint16_t requestId, ApiError err) {
    ApiResponseMsg msg{};
    msg.requestId  = requestId;
    msg.error      = err;
    msg.httpStatus = 0;

    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeApiResponse(msg, wire)) {
        transport_.sendData(connHandle, wire.data(), wire.size());
    }
}

void ConnectivityServer::sendBleOtaResponse(uint16_t connHandle, const OtaChunkResponseMsg& resp) {
    if (state_.load() == State::Stopped) {
        return;
    }
    std::vector<uint8_t> wire;
    if (ConnectivityProtocol::encodeOtaChunkResponse(resp, wire)) {
        transport_.sendData(connHandle, wire.data(), wire.size());
    }
}

void ConnectivityServer::deliverLocalResponses() {
    std::deque<HttpApiResponse> ready;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(10)) == pdTRUE) {
        ready.swap(localResponses_);
        xSemaphoreGive(mutex_);
    }

    if (!events_.onLocalApiResponse) {
        return;
    }

    for (const auto& resp : ready) {
        events_.onLocalApiResponse(resp.requestId, resp.error, resp.httpStatus, resp.body);
        if (state_.load() == State::Stopped) {
            return;
        }
    }
}

// ============================================================================
// Elekcja innego serwera (ForceServer > Auto, potem wyższy MAC + filtr userTag)
// ============================================================================

void ConnectivityServer::startOtherServerScan(uint32_t now) {
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        scanFinished_              = false;
        higherPriorityServerFound_ = false;
        xSemaphoreGive(mutex_);
    }

    stateEnteredMs_ = now;
    state_.store(State::ScanningOtherServer);

    bleln::ScanFilter filter{};
    filter.requireMeta     = true;
    filter.matchUserTag    = true;
    filter.expectedUserTag = bleln::AdvMetadata::computeUserTag(identity_.getMyUserId());

    const bool ownForceServer = !config_.allowDemotion;

    const bool started = radio_.startServiceScan(
        config_.serviceUuid,
        config_.otherServerScanDurationMs,
        [this, ownForceServer](const bleln::DiscoveredDevice& res) {
            const bool higher = res.found && bleln::BLELNRadio::hasHigherServerPriority(
                res.meta.isForceServer, res.address,
                ownForceServer, radio_.getOwnAddress()
            );
            if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
                scanFinished_              = true;
                higherPriorityServerFound_ = higher;
                xSemaphoreGive(mutex_);
            }
        },
        bleln::ScanSelectionMode::HighestPriority,
        filter
    );

    if (!started) {
        nextOtherServerCheckMs_ = now + config_.otherServerCheckIntervalMs;
        state_.store(State::Active);
    }
}

uint32_t ConnectivityServer::randomRangeMs(uint32_t minMs, uint32_t maxMs) const {
    if (maxMs <= minMs) {
        return minMs;
    }
    const uint32_t span = maxMs - minMs;
    return minMs + (esp_random() % (span + 1u));
}

uint32_t ConnectivityServer::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity