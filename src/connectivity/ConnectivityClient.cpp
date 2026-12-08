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
#include "ConnectivityClient.h"

#include <algorithm>
#include <ctime>
#include <sys/time.h>
#include <utility>

#include <esp_timer.h>
#if __has_include(<esp_random.h>)
    #include <esp_random.h>
#else
    #include <esp_system.h>
#endif

#include "WiFiManager.h"

namespace connectivity {

// ============================================================================
// Cykl życia
// ============================================================================

ConnectivityClient::ConnectivityClient(bleln::BLELNRadio& radio, const bleln::BLELNIdentity& identity)
    : radio_(radio),
      identity_(identity),
      transport_(radio, identity) {
    mutex_ = xSemaphoreCreateMutex();
}

ConnectivityClient::~ConnectivityClient() {
    stop();
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool ConnectivityClient::start(const ClientConfig& config, ClientEvents events) {
    if (state_ != State::Stopped) {
        stop();
    }

    if (mutex_ == nullptr || config.serviceUuid.empty()) {
        return false;
    }

    config_ = config;
    events_ = std::move(events);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        asyncEvents_.clear();
        forceTimeSync_ = false;
        xSemaphoreGive(mutex_);
    }

    bleln::ClientCallbacks cbs{};
    cbs.onAuthorised = [this](const bleln::PeerInfo& /*serverPeer*/) {
        AsyncEvent ev{};
        ev.type = AsyncEventType::Authorised;
        pushAsyncEvent(std::move(ev));
    };
    cbs.onMessage = [this](const uint8_t* data, size_t len) {
        AsyncEvent ev{};
        ev.type = AsyncEventType::MessageRx;
        ev.payload.assign(data, data + len);
        pushAsyncEvent(std::move(ev));
    };
    cbs.onDisconnected = [this](int reason, bool wasAuthorised) {
        AsyncEvent ev{};
        ev.type = AsyncEventType::Disconnected;
        ev.reason = reason;
        ev.wasAuthorised = wasAuthorised;
        pushAsyncEvent(std::move(ev));
    };
    cbs.onAuthFailed = [this](bleln::SessionFailReason reason) {
        AsyncEvent ev{};
        ev.type = AsyncEventType::AuthFailed;
        ev.failReason = reason;
        pushAsyncEvent(std::move(ev));
    };

    if (!transport_.start(bleln::UserMatchPolicy::SameUserOnly, std::move(cbs))) {
        return false;
    }

    const uint32_t now = nowMs();
    activeJob_         = ActiveJob::None;
    activeApiReq_      = ApiRequestMsg{};
    retryCount_        = 0;
    responseHandled_   = false;
    firstCheckDone_    = !config_.enablePeriodicServerCheck;

    otaActive_            = false;
    otaFwId_              = 0;
    otaOffset_            = 0;
    otaTotalSize_         = 0;
    otaBurstBytes_        = 0;
    nextOtaBurstMs_       = now;
    otaConsecutiveErrors_ = 0;

    const uint32_t initialDelay = randomRangeMs(config_.initialCheckMinMs, config_.initialCheckMaxMs);
    nextServerCheckMs_ = now + initialDelay;
    nextTimeSyncMs_    = now + initialDelay + 2000u;

    state_          = State::Idle;
    stateEnteredMs_ = now;
    return true;
}

void ConnectivityClient::stop() {
    if (state_ == State::Stopped) {
        return;
    }

    radio_.stopScan();
    transport_.stop();

    std::deque<ApiRequestMsg> cancelled;
    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        cancelled.swap(apiQueue_);
        asyncEvents_.clear();
        forceTimeSync_ = false;
        xSemaphoreGive(mutex_);
    }

    if (activeJob_ == ActiveJob::ApiTalk && activeApiReq_.requestId != 0 && !responseHandled_) {
        cancelled.push_front(activeApiReq_);
    }

    const auto respCb = events_.onApiResponse;

    state_                = State::Stopped;
    activeJob_            = ActiveJob::None;
    activeApiReq_         = ApiRequestMsg{};
    retryCount_           = 0;
    responseHandled_      = false;
    otaActive_            = false;
    otaFwId_              = 0;
    otaOffset_            = 0;
    otaTotalSize_         = 0;
    otaBurstBytes_        = 0;
    otaConsecutiveErrors_ = 0;
    events_               = ClientEvents{};

    if (respCb) {
        for (const auto& req : cancelled) {
            respCb(req.requestId, ApiError::ServerUnavailable, 0, "");
        }
    }
}

// ============================================================================
// Publiczne API
// ============================================================================

uint16_t ConnectivityClient::requestApiTalk(HttpMethod method,
                                            const std::string& endpoint,
                                            const std::string& picklock,
                                            const std::string& payload) {
    if (state_ == State::Stopped || mutex_ == nullptr || endpoint.empty()) {
        return 0;
    }

    uint16_t assignedId = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (apiQueue_.size() < config_.maxQueuedRequests) {
            assignedId = nextRequestId_++;
            if (nextRequestId_ == 0) {
                nextRequestId_ = 1;
            }

            ApiRequestMsg req{};
            req.requestId = assignedId;
            req.method    = method;
            req.endpoint  = endpoint;
            req.picklock  = picklock;
            req.payload   = payload;

            apiQueue_.push_back(std::move(req));
        }
        xSemaphoreGive(mutex_);
    }
    return assignedId;
}

void ConnectivityClient::requestTimeSync() {
    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        forceTimeSync_ = true;
        xSemaphoreGive(mutex_);
    }
}

bool ConnectivityClient::startOtaTransfer(uint32_t fwId,
                                          uint32_t startOffset,
                                          uint32_t totalSize,
                                          uint16_t chunkSize) {
    if (state_ == State::Stopped || fwId == 0 || totalSize == 0 || startOffset >= totalSize) {
        return false;
    }

    otaFwId_              = fwId;
    otaOffset_            = startOffset;
    otaTotalSize_         = totalSize;
    otaChunkSize_         = (chunkSize > 0 && chunkSize <= ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN)
                                ? chunkSize
                                : ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN;
    otaBurstBytes_        = 0;
    otaConsecutiveErrors_ = 0;
    nextOtaBurstMs_       = nowMs() + 1000u;
    otaActive_            = true;
    return true;
}

void ConnectivityClient::cancelOtaTransfer() {
    otaActive_            = false;
    otaFwId_              = 0;
    otaOffset_            = 0;
    otaTotalSize_         = 0;
    otaBurstBytes_        = 0;
    otaConsecutiveErrors_ = 0;
}

bool ConnectivityClient::isOtaTransferActive() const {
    return otaActive_;
}

ConnectivityClient::State ConnectivityClient::getState() const {
    return state_;
}

bool ConnectivityClient::isRunning() const {
    return state_ != State::Stopped;
}

bool ConnectivityClient::isTimeSynced() const {
    return timeSynced_;
}

size_t ConnectivityClient::getPendingApiCount() const {
    size_t cnt = (activeJob_ == ActiveJob::ApiTalk) ? 1 : 0;
    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        cnt += apiQueue_.size();
        xSemaphoreGive(mutex_);
    }
    return cnt;
}

// ============================================================================
// Główna pętla maszyny stanów (wywoływana z jednego wątku)
// ============================================================================

void ConnectivityClient::loop() {
    if (state_ == State::Stopped) {
        return;
    }

    const uint32_t now = nowMs();

    processAsyncEvents(now);
    if (state_ == State::Stopped) {
        return;
    }

    tickTimeouts(now);
    if (state_ == State::Stopped) {
        return;
    }

    if (state_ == State::Idle) {
        tickIdle(now);
    }
}

void ConnectivityClient::pushAsyncEvent(AsyncEvent&& ev) {
    if (mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        asyncEvents_.push_back(std::move(ev));
        xSemaphoreGive(mutex_);
    }
}

void ConnectivityClient::processAsyncEvents(uint32_t now) {
    std::deque<AsyncEvent> localEvents;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) == pdTRUE) {
        localEvents.swap(asyncEvents_);
        xSemaphoreGive(mutex_);
    }

    for (const auto& ev : localEvents) {
        if (state_ == State::Stopped) {
            return;
        }

        switch (ev.type) {
            case AsyncEventType::ScanDone:
                handleScanDone(ev.scanResult, now);
                break;

            case AsyncEventType::Authorised:
                handleAuthorised(now);
                break;

            case AsyncEventType::MessageRx:
                handleMessageRx(ev.payload, now);
                break;

            case AsyncEventType::Disconnected:
                handleDisconnected(ev.reason, ev.wasAuthorised, now);
                break;

            case AsyncEventType::AuthFailed:
                handleAuthFailed(ev.failReason, now);
                break;
        }
    }
}

// ============================================================================
// Obsługa zdarzeń asynchronicznych w kontekście loop()
// ============================================================================

void ConnectivityClient::handleScanDone(const bleln::DiscoveredDevice& res, uint32_t now) {
    if (state_ != State::Scanning) {
        return;
    }

    if (!res.found) {
        if (activeJob_ == ActiveJob::ServerCheck) {
            firstCheckDone_    = true;
            nextServerCheckMs_ = now + config_.serverCheckIntervalMs;
            activeJob_         = ActiveJob::None;
            state_             = State::Idle;
            stateEnteredMs_    = now;

            if (events_.onServerUnavailable) {
                events_.onServerUnavailable();
            }
            return;
        }

        finishActiveJobWithError(ApiError::ServerUnavailable, now);
        if (events_.onServerUnavailable) {
            events_.onServerUnavailable();
        }
        return;
    }

    if (activeJob_ == ActiveJob::ServerCheck) {
        firstCheckDone_    = true;
        nextServerCheckMs_ = now + config_.serverCheckIntervalMs;
        activeJob_         = ActiveJob::None;
        state_             = State::Idle;
        stateEnteredMs_    = now;
        return;
    }

    if (!transport_.connect(res.address, config_.serviceUuid)) {
        scheduleRetryOrFail(ApiError::ServerUnavailable, now);
        return;
    }

    state_          = State::Connecting;
    stateEnteredMs_ = now;
}

void ConnectivityClient::handleAuthorised(uint32_t now) {
    if (state_ != State::Connecting) {
        return;
    }

    if (activeJob_ == ActiveJob::OtaBurst) {
        if (!otaActive_ || otaOffset_ >= otaTotalSize_) {
            responseHandled_ = true;
            finishActiveJobSuccess(now);
            beginDisconnect(now);
            return;
        }
        otaBurstBytes_ = 0;
        if (!sendNextOtaChunkRequest(now)) {
            finishActiveJobWithError(ApiError::InvalidRequest, now);
            beginDisconnect(now);
        }
        return;
    }

    std::vector<uint8_t> packet;
    bool encoded = false;

    if (activeJob_ == ActiveJob::ApiTalk) {
        encoded = ConnectivityProtocol::encodeApiRequest(activeApiReq_, packet);
    } else if (activeJob_ == ActiveJob::TimeSync) {
        encoded = ConnectivityProtocol::encodeNtpRequest(packet);
    }

    if (!encoded || !transport_.sendData(packet.data(), packet.size())) {
        finishActiveJobWithError(ApiError::InvalidRequest, now);
        beginDisconnect(now);
        return;
    }

    state_          = State::WaitingResponse;
    stateEnteredMs_ = now;
}

void ConnectivityClient::handleMessageRx(const std::vector<uint8_t>& data, uint32_t now) {
    if (state_ != State::WaitingResponse) {
        return;
    }

    MsgType msgType = MsgType::Unknown;
    if (!ConnectivityProtocol::peekType(data.data(), data.size(), msgType)) {
        return;
    }

    if (activeJob_ == ActiveJob::ApiTalk && msgType == MsgType::ApiResponse) {
        ApiResponseMsg resp{};
        if (!ConnectivityProtocol::decodeApiResponse(data.data(), data.size(), resp)) {
            return;
        }
        if (resp.requestId != activeApiReq_.requestId) {
            return;
        }

        responseHandled_ = true;
        const auto cb    = events_.onApiResponse;
        finishActiveJobSuccess(now);
        beginDisconnect(now);

        if (cb) {
            cb(resp.requestId, resp.error, resp.httpStatus, resp.body);
        }
        return;
    }

    if (activeJob_ == ActiveJob::TimeSync && msgType == MsgType::NtpResponse) {
        NtpResponseMsg ntp{};
        if (!ConnectivityProtocol::decodeNtpResponse(data.data(), data.size(), ntp)) {
            return;
        }

        responseHandled_ = true;
        if (ntp.synced && ntp.unixTimeSec >= static_cast<uint64_t>(WiFiManager::MIN_VALID_UNIX_SEC)) {
            applySyncedTime(ntp.unixTimeSec, now);
        } else {
            nextTimeSyncMs_ = now + config_.timeSyncRetryMs;
        }

        finishActiveJobSuccess(now);
        beginDisconnect(now);
        return;
    }

    if (activeJob_ == ActiveJob::OtaBurst && msgType == MsgType::OtaChunkResponse) {
        OtaChunkResponseMsg otaResp{};
        if (!ConnectivityProtocol::decodeOtaChunkResponse(data.data(), data.size(), otaResp)) {
            return;
        }
        handleOtaChunkResponse(otaResp, now);
    }
}

void ConnectivityClient::handleOtaChunkResponse(const OtaChunkResponseMsg& resp, uint32_t now) {
    if (!otaActive_ || resp.fwId != otaFwId_ || resp.offset != otaOffset_) {
        return;
    }

    if (resp.status == OtaStatus::Ok) {
        const uint32_t remaining = otaTotalSize_ - otaOffset_;
        if (resp.data.empty() || resp.data.size() > remaining) {
            finishActiveJobWithError(ApiError::InvalidRequest, now);
            beginDisconnect(now);
            return;
        }

        const bool writtenOk =
            events_.onOtaChunkReceived &&
            events_.onOtaChunkReceived(resp.fwId, resp.offset, resp.data.data(), resp.data.size());

        if (!writtenOk) {
            const auto finCb = events_.onOtaFinished;
            cancelOtaTransfer();
            responseHandled_ = true;
            finishActiveJobSuccess(now);
            beginDisconnect(now);
            if (finCb) {
                finCb(false, OtaStatus::Error);
            }
            return;
        }

        otaOffset_            += static_cast<uint32_t>(resp.data.size());
        otaBurstBytes_        += static_cast<uint32_t>(resp.data.size());
        otaConsecutiveErrors_  = 0;
        nextServerCheckMs_     = now + config_.serverCheckIntervalMs;

        // 1. Pobieranie całego obrazu zakończone
        if (otaOffset_ >= otaTotalSize_) {
            const auto finCb = events_.onOtaFinished;
            cancelOtaTransfer();
            responseHandled_ = true;
            finishActiveJobSuccess(now);
            beginDisconnect(now);
            if (finCb) {
                finCb(true, OtaStatus::Ok);
            }
            return;
        }

        // 2. Koniec serii (sugestia backoffMs z serwera, limit bajtów lub oczekujące zapytanie API)
        if (resp.backoffMs > 0 ||
            otaBurstBytes_ >= config_.otaMaxBurstBytes ||
            hasPendingApiRequests()) {
            const uint32_t pause = (resp.backoffMs > 0) ? resp.backoffMs : config_.otaDefaultPauseMs;
            nextOtaBurstMs_  = now + pause;
            responseHandled_ = true;
            finishActiveJobSuccess(now);
            beginDisconnect(now);
            return;
        }

        // 3. Kontynuacja serii na tym samym, już zautoryzowanym połączeniu BLE
        if (!sendNextOtaChunkRequest(now)) {
            nextOtaBurstMs_  = now + config_.otaErrorPauseMs;
            responseHandled_ = true;
            finishActiveJobSuccess(now);
            beginDisconnect(now);
        }
        return;
    }

    if (resp.status == OtaStatus::Busy) {
        nextOtaBurstMs_  = now + ((resp.backoffMs > 0) ? resp.backoffMs : config_.otaBusyPauseMs);
        responseHandled_ = true;
        finishActiveJobSuccess(now);
        beginDisconnect(now);
        return;
    }

    if (resp.status == OtaStatus::Unauthorized || resp.status == OtaStatus::NotFound) {
        const auto finCb = events_.onOtaFinished;
        cancelOtaTransfer();
        responseHandled_ = true;
        finishActiveJobSuccess(now);
        beginDisconnect(now);
        if (finCb) {
            finCb(false, resp.status);
        }
        return;
    }

    // Tymczasowy błąd OtaStatus::Error
    ++otaConsecutiveErrors_;
    if (otaConsecutiveErrors_ >= config_.otaMaxConsecutiveErrors) {
        const auto finCb = events_.onOtaFinished;
        cancelOtaTransfer();
        responseHandled_ = true;
        finishActiveJobSuccess(now);
        beginDisconnect(now);
        if (finCb) {
            finCb(false, OtaStatus::Error);
        }
        return;
    }

    nextOtaBurstMs_  = now + ((resp.backoffMs > 0) ? resp.backoffMs : config_.otaErrorPauseMs);
    responseHandled_ = true;
    finishActiveJobSuccess(now);
    beginDisconnect(now);
}

void ConnectivityClient::handleDisconnected(int /*reason*/, bool /*wasAuthorised*/, uint32_t now) {
    if (state_ == State::Disconnecting) {
        state_          = State::Idle;
        stateEnteredMs_ = now;
        return;
    }

    if (state_ == State::Connecting) {
        scheduleRetryOrFail(ApiError::ServerUnavailable, now);
        return;
    }

    if (state_ == State::WaitingResponse) {
        if (responseHandled_) {
            state_          = State::Idle;
            stateEnteredMs_ = now;
        } else {
            scheduleRetryOrFail(ApiError::Timeout, now);
        }
    }
}

void ConnectivityClient::handleAuthFailed(bleln::SessionFailReason /*reason*/, uint32_t now) {
    if (state_ == State::Connecting || state_ == State::WaitingResponse) {
        finishActiveJobWithError(ApiError::ServerUnavailable, now);
        beginDisconnect(now);
    }
}

// ============================================================================
// Harmonogram w Idle (API -> TimeSync -> ServerCheck -> OtaBurst) i timeouty
// ============================================================================

void ConnectivityClient::tickIdle(uint32_t now) {
    if (config_.enablePeriodicServerCheck && !firstCheckDone_) {
        if (static_cast<int32_t>(now - nextServerCheckMs_) >= 0) {
            beginScan(ActiveJob::ServerCheck, now);
        }
        return;
    }

    bool hasApiJob = false;
    bool needForceTimeSync = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (!apiQueue_.empty()) {
            activeApiReq_ = std::move(apiQueue_.front());
            apiQueue_.pop_front();
            hasApiJob = true;
        }
        needForceTimeSync = forceTimeSync_;
        if (!hasApiJob && needForceTimeSync) {
            forceTimeSync_ = false;
        }
        xSemaphoreGive(mutex_);
    }

    // 1. Zapytania API (najwyższy priorytet)
    if (hasApiJob) {
        retryCount_      = 0;
        responseHandled_ = false;
        if (!beginScan(ActiveJob::ApiTalk, now)) {
            finishActiveJobWithError(ApiError::ServerUnavailable, now);
        }
        return;
    }

    // 2. Synchronizacja czasu NTP
    if (needForceTimeSync || static_cast<int32_t>(now - nextTimeSyncMs_) >= 0) {
        retryCount_      = 0;
        responseHandled_ = false;
        if (!beginScan(ActiveJob::TimeSync, now)) {
            nextTimeSyncMs_ = now + config_.timeSyncRetryMs;
        }
        return;
    }

    // 3. Okresowe sprawdzenie obecności serwera
    if (config_.enablePeriodicServerCheck &&
        static_cast<int32_t>(now - nextServerCheckMs_) >= 0) {
        beginScan(ActiveJob::ServerCheck, now);
        return;
    }

    // 4. Kolejna seria BLE OTA (najniższy priorytet — nie blokuje reszty ruchu)
    if (otaActive_ && static_cast<int32_t>(now - nextOtaBurstMs_) >= 0) {
        retryCount_      = 0;
        responseHandled_ = false;
        otaBurstBytes_   = 0;
        if (!beginScan(ActiveJob::OtaBurst, now)) {
            nextOtaBurstMs_ = now + config_.otaErrorPauseMs;
        }
    }
}

void ConnectivityClient::tickTimeouts(uint32_t now) {
    const uint32_t elapsed = static_cast<uint32_t>(now - stateEnteredMs_);

    switch (state_) {
        case State::Scanning:
            if (elapsed >= (config_.scanDurationMs + 2000u)) {
                radio_.stopScan();
                bleln::DiscoveredDevice empty{};
                handleScanDone(empty, now);
            }
            break;

        case State::Connecting:
            if (elapsed >= config_.connectTimeoutMs) {
                transport_.disconnect();
                scheduleRetryOrFail(ApiError::Timeout, now);
            }
            break;

        case State::WaitingResponse:
            if (elapsed >= config_.responseTimeoutMs) {
                finishActiveJobWithError(ApiError::Timeout, now);
                beginDisconnect(now);
            }
            break;

        case State::RetryBackoff:
            if (elapsed >= config_.retryBackoffMs) {
                if (!beginScan(activeJob_, now)) {
                    finishActiveJobWithError(ApiError::ServerUnavailable, now);
                }
            }
            break;

        case State::Disconnecting:
            if (elapsed >= config_.disconnectTimeoutMs ||
                transport_.getState() == bleln::ClientState::Idle) {
                state_          = State::Idle;
                stateEnteredMs_ = now;
            }
            break;

        default:
            break;
    }
}

// ============================================================================
// Metody pomocnicze
// ============================================================================

bool ConnectivityClient::beginScan(ActiveJob job, uint32_t now) {
    activeJob_ = job;

    const bleln::ScanSelectionMode mode =
        (job == ActiveJob::ServerCheck)
            ? bleln::ScanSelectionMode::FirstMatch
            : bleln::ScanSelectionMode::StrongestRssi;

    bleln::ScanFilter filter{};
    filter.requireMeta     = true;
    filter.matchUserTag    = true;
    filter.expectedUserTag = bleln::AdvMetadata::computeUserTag(identity_.getMyUserId());

    const bool started = radio_.startServiceScan(
        config_.serviceUuid,
        config_.scanDurationMs,
        [this](const bleln::DiscoveredDevice& res) {
            AsyncEvent ev{};
            ev.type       = AsyncEventType::ScanDone;
            ev.scanResult = res;
            pushAsyncEvent(std::move(ev));
        },
        mode,
        filter
    );

    if (!started) {
        activeJob_ = ActiveJob::None;
        return false;
    }

    state_          = State::Scanning;
    stateEnteredMs_ = now;
    return true;
}

bool ConnectivityClient::sendNextOtaChunkRequest(uint32_t now) {
    if (!otaActive_ || otaOffset_ >= otaTotalSize_) {
        return false;
    }

    const uint32_t remaining = otaTotalSize_ - otaOffset_;
    const uint16_t reqLen    = static_cast<uint16_t>(
        std::min<uint32_t>(otaChunkSize_, remaining)
    );

    OtaChunkRequestMsg req{};
    req.fwId   = otaFwId_;
    req.offset = otaOffset_;
    req.reqLen = reqLen;

    std::vector<uint8_t> packet;
    if (!ConnectivityProtocol::encodeOtaChunkRequest(req, packet) ||
        !transport_.sendData(packet.data(), packet.size())) {
        return false;
    }

    state_          = State::WaitingResponse;
    stateEnteredMs_ = now;
    return true;
}

bool ConnectivityClient::hasPendingApiRequests() const {
    if (mutex_ == nullptr) {
        return false;
    }
    bool pending = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(5)) == pdTRUE) {
        pending = !apiQueue_.empty();
        xSemaphoreGive(mutex_);
    }
    return pending;
}

void ConnectivityClient::beginDisconnect(uint32_t now) {
    if (transport_.isConnected() || transport_.getState() == bleln::ClientState::Connecting) {
        transport_.disconnect();
        state_          = State::Disconnecting;
        stateEnteredMs_ = now;
    } else {
        state_          = State::Idle;
        stateEnteredMs_ = now;
    }
}

void ConnectivityClient::scheduleRetryOrFail(ApiError err, uint32_t now) {
    if (retryCount_ < config_.maxConnectRetries &&
        (activeJob_ == ActiveJob::ApiTalk || activeJob_ == ActiveJob::TimeSync)) {
        ++retryCount_;
        state_          = State::RetryBackoff;
        stateEnteredMs_ = now;
        return;
    }
    finishActiveJobWithError(err, now);
}

void ConnectivityClient::finishActiveJobWithError(ApiError err, uint32_t now) {
    const ActiveJob finishedJob = activeJob_;
    const uint16_t  reqId       = activeApiReq_.requestId;
    const bool      hadResponse = responseHandled_;

    activeJob_       = ActiveJob::None;
    activeApiReq_    = ApiRequestMsg{};
    retryCount_      = 0;
    responseHandled_ = false;

    if (finishedJob == ActiveJob::TimeSync) {
        nextTimeSyncMs_ = now + config_.timeSyncRetryMs;
    } else if (finishedJob == ActiveJob::OtaBurst && otaActive_) {
        ++otaConsecutiveErrors_;
        nextOtaBurstMs_ = now + config_.otaErrorPauseMs;
        if (otaConsecutiveErrors_ >= config_.otaMaxConsecutiveErrors) {
            const auto finCb = events_.onOtaFinished;
            cancelOtaTransfer();
            state_          = State::Idle;
            stateEnteredMs_ = now;
            if (finCb) {
                finCb(false, OtaStatus::Error);
            }
            return;
        }
    }

    state_          = State::Idle;
    stateEnteredMs_ = now;

    if (finishedJob == ActiveJob::ApiTalk && reqId != 0 && !hadResponse && events_.onApiResponse) {
        events_.onApiResponse(reqId, err, 0, "");
    }
}

void ConnectivityClient::finishActiveJobSuccess(uint32_t now) {
    activeJob_         = ActiveJob::None;
    activeApiReq_      = ApiRequestMsg{};
    retryCount_        = 0;
    nextServerCheckMs_ = now + config_.serverCheckIntervalMs;
}

void ConnectivityClient::applySyncedTime(uint64_t unixTimeSec, uint32_t now) {
    setenv("TZ", config_.timezone.c_str(), 1);
    tzset();

    struct timeval tv{};
    tv.tv_sec  = static_cast<time_t>(unixTimeSec);
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);

    timeSynced_     = true;
    nextTimeSyncMs_ = now + config_.timeSyncIntervalMs;

    if (events_.onTimeSynced) {
        events_.onTimeSynced(unixTimeSec);
    }
}

uint32_t ConnectivityClient::randomRangeMs(uint32_t minMs, uint32_t maxMs) const {
    if (maxMs <= minMs) {
        return minMs;
    }
    const uint32_t span = maxMs - minMs;
    return minMs + (esp_random() % (span + 1u));
}

uint32_t ConnectivityClient::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity