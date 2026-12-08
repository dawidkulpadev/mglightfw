//
// Created by dkulpa on 8.12.2026.
//

#include "OtaProxy.h"

#include <algorithm>
#include <utility>

#include <esp_timer.h>

namespace connectivity {

OtaProxy::OtaProxy(HttpApiClient& httpClient)
    : httpClient_(httpClient) {
    mutex_ = xSemaphoreCreateMutex();
}

OtaProxy::~OtaProxy() {
    stop();
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool OtaProxy::start(const OtaProxyConfig& config,
                     const std::string& serverDeviceId,
                     const std::string& serverPicklock,
                     SendResponseCallback sendRespCb,
                     IsCongestedCallback isCongestedCb) {
    if (mutex_ == nullptr || serverDeviceId.empty() || !sendRespCb) {
        return false;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) != pdTRUE) {
        return false;
    }

    config_         = config;
    if (config_.cacheBlockBytes < ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN) {
        config_.cacheBlockBytes = ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN;
    }
    if (config_.cacheBlockBytes > HttpOtaRangeRequest::MAX_RANGE_LEN) {
        config_.cacheBlockBytes = HttpOtaRangeRequest::MAX_RANGE_LEN;
    }

    serverDeviceId_ = serverDeviceId;
    serverPicklock_ = serverPicklock;
    sendRespCb_     = std::move(sendRespCb);
    isCongestedCb_  = std::move(isCongestedCb);
    running_        = true;

    resetSessionLocked();
    freeCacheLocked();

    xSemaphoreGive(mutex_);
    return true;
}

void OtaProxy::stop() {
    if (mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        running_       = false;
        sendRespCb_    = nullptr;
        isCongestedCb_ = nullptr;
        resetSessionLocked();
        freeCacheLocked();
        xSemaphoreGive(mutex_);
    }
}

void OtaProxy::tick(uint32_t now) {
    if (mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }

    if (running_) {
        if (activeConnHandle_ != INVALID_HANDLE && !httpInFlight_ &&
            (now - sessionLastActivityMs_) >= config_.sessionTimeoutMs) {
            resetSessionLocked();
        }

        if (!cacheData_.empty() && activeConnHandle_ == INVALID_HANDLE &&
            (now - cacheLastUsedMs_) >= config_.cacheIdleFreeMs) {
            freeCacheLocked();
        }
    }

    xSemaphoreGive(mutex_);
}

void OtaProxy::handleChunkRequest(uint16_t connHandle,
                                  const std::string& peerMacHex,
                                  uint8_t peerDeviceType,
                                  const OtaChunkRequestMsg& req) {
    if (mutex_ == nullptr) {
        return;
    }

    const bool congested = (isCongestedCb_ && isCongestedCb_());

    bool shouldSendImmediate = false;
    OtaChunkResponseMsg immediateResp{};
    immediateResp.fwId   = req.fwId;
    immediateResp.offset = req.offset;

    bool shouldEnqueueHttp = false;
    HttpOtaRangeRequest httpReq{};
    SendResponseCallback cbCopy;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }

    if (!running_ || !sendRespCb_) {
        xSemaphoreGive(mutex_);
        return;
    }

    cbCopy = sendRespCb_;
    const uint32_t now = nowMs();

    if (peerMacHex.empty() || req.fwId == 0 || req.reqLen == 0 ||
        req.reqLen > ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN) {
        immediateResp.status    = OtaStatus::Error;
        immediateResp.backoffMs = 0;
        shouldSendImmediate     = true;
    } else if (activeConnHandle_ != INVALID_HANDLE && activeConnHandle_ != connHandle) {
        immediateResp.status    = OtaStatus::Busy;
        immediateResp.backoffMs = config_.busyBackoffMs;
        shouldSendImmediate     = true;
    } else if (activeConnHandle_ == connHandle && httpInFlight_) {
        immediateResp.status    = OtaStatus::Busy;
        immediateResp.backoffMs = 1000;
        shouldSendImmediate     = true;
    } else {
        if (activeConnHandle_ == INVALID_HANDLE) {
            activeConnHandle_       = connHandle;
            activeFwId_             = req.fwId;
            sessionBackendVerified_ = false;
            sessionBytesServed_     = 0;
        } else if (activeFwId_ != req.fwId) {
            activeFwId_             = req.fwId;
            sessionBackendVerified_ = false;
        }
        sessionLastActivityMs_ = now;

        if (sessionBackendVerified_ &&
            canServeFromCacheLocked(connHandle, req.fwId, req.offset, req.reqLen)) {
            const size_t relOffset = static_cast<size_t>(req.offset - cacheStartOffset_);
            const size_t avail     = cacheData_.size() - relOffset;
            const size_t sliceLen  = std::min<size_t>(req.reqLen, avail);

            immediateResp.status = OtaStatus::Ok;
            immediateResp.data.assign(cacheData_.begin() + relOffset,
                                      cacheData_.begin() + relOffset + sliceLen);

            cacheLastUsedMs_     = now;
            sessionBytesServed_ += static_cast<uint32_t>(sliceLen);

            const bool reachedEof  = (sliceLen < req.reqLen);
            const bool burstEnded  = (sessionBytesServed_ >= config_.burstBudgetBytes);

            if (reachedEof) {
                immediateResp.backoffMs = 0;
                resetSessionLocked();
            } else if (burstEnded || congested) {
                immediateResp.backoffMs = congested ? config_.congestedPauseMs : config_.burstPauseMs;
                resetSessionLocked();
            } else {
                immediateResp.backoffMs = 0;
            }

            shouldSendImmediate = true;
        } else {
            httpInFlight_    = true;
            pendingOffset_   = req.offset;
            pendingReqLen_   = req.reqLen;
            pendingFetchLen_ = config_.cacheBlockBytes;

            httpReq.clientHandle     = connHandle;
            httpReq.fwId             = req.fwId;
            httpReq.offset           = req.offset;
            httpReq.length           = pendingFetchLen_;
            httpReq.serverDeviceId   = serverDeviceId_;
            httpReq.serverPicklock   = serverPicklock_;
            httpReq.targetDeviceId   = peerMacHex;
            httpReq.targetDeviceType = peerDeviceType;
            shouldEnqueueHttp        = true;
        }
    }

    xSemaphoreGive(mutex_);

    if (shouldSendImmediate && cbCopy) {
        cbCopy(connHandle, immediateResp);
        return;
    }

    if (shouldEnqueueHttp) {
        if (!httpClient_.enqueueOtaRangeRequest(httpReq)) {
            if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (activeConnHandle_ == connHandle) {
                    resetSessionLocked();
                }
                xSemaphoreGive(mutex_);
            }
            OtaChunkResponseMsg busyResp{};
            busyResp.fwId      = req.fwId;
            busyResp.offset    = req.offset;
            busyResp.status    = OtaStatus::Busy;
            busyResp.backoffMs = config_.busyBackoffMs;
            if (cbCopy) {
                cbCopy(connHandle, busyResp);
            }
        }
    }
}

void OtaProxy::onHttpRangeResponse(const HttpOtaRangeResponse& resp) {
    if (mutex_ == nullptr) {
        return;
    }

    const bool congested = (isCongestedCb_ && isCongestedCb_());

    bool shouldSend = false;
    uint16_t targetHandle = INVALID_HANDLE;
    OtaChunkResponseMsg outResp{};
    outResp.fwId   = resp.fwId;
    outResp.offset = resp.offset;
    SendResponseCallback cbCopy;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }

    if (!running_ || !sendRespCb_ ||
        !httpInFlight_ || activeConnHandle_ != resp.clientHandle ||
        activeFwId_ != resp.fwId || pendingOffset_ != resp.offset) {
        xSemaphoreGive(mutex_);
        return;
    }

    cbCopy                 = sendRespCb_;
    targetHandle           = activeConnHandle_;
    httpInFlight_          = false;
    const uint32_t now     = nowMs();
    sessionLastActivityMs_ = now;

    if (resp.error != ApiError::Ok) {
        outResp.status    = OtaStatus::Error;
        outResp.backoffMs = config_.errorBackoffMs;
        resetSessionLocked();
        shouldSend = true;
    } else if (resp.httpStatus == 401 || resp.httpStatus == 403) {
        outResp.status    = OtaStatus::Unauthorized;
        outResp.backoffMs = 0;
        resetSessionLocked();
        shouldSend = true;
    } else if (resp.httpStatus == 404 || resp.httpStatus == 416) {
        outResp.status    = OtaStatus::NotFound;
        outResp.backoffMs = 0;
        resetSessionLocked();
        shouldSend = true;
    } else if ((resp.httpStatus != 200 && resp.httpStatus != 206) || resp.data.empty()) {
        outResp.status    = OtaStatus::Error;
        outResp.backoffMs = config_.errorBackoffMs;
        resetSessionLocked();
        shouldSend = true;
    } else {
        sessionBackendVerified_ = true;
        cacheFwId_              = resp.fwId;
        cacheStartOffset_       = resp.offset;
        cacheData_              = resp.data;
        cacheReachedEof_        = (resp.data.size() < pendingFetchLen_);
        cacheLastUsedMs_        = now;

        const size_t sliceLen = std::min<size_t>(pendingReqLen_, cacheData_.size());
        outResp.status = OtaStatus::Ok;
        outResp.data.assign(cacheData_.begin(), cacheData_.begin() + sliceLen);

        sessionBytesServed_ += static_cast<uint32_t>(sliceLen);

        const bool reachedEof = (sliceLen < pendingReqLen_);
        const bool burstEnded = (sessionBytesServed_ >= config_.burstBudgetBytes);

        if (reachedEof) {
            outResp.backoffMs = 0;
            resetSessionLocked();
        } else if (burstEnded || congested) {
            outResp.backoffMs = congested ? config_.congestedPauseMs : config_.burstPauseMs;
            resetSessionLocked();
        } else {
            outResp.backoffMs = 0;
        }

        shouldSend = true;
    }

    xSemaphoreGive(mutex_);

    if (shouldSend && cbCopy) {
        cbCopy(targetHandle, outResp);
    }
}

void OtaProxy::onPeerDisconnected(uint16_t connHandle) {
    if (mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (activeConnHandle_ == connHandle) {
            resetSessionLocked();
        }
        xSemaphoreGive(mutex_);
    }
}

bool OtaProxy::isBusy() const {
    if (mutex_ == nullptr) {
        return false;
    }
    bool busy = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        busy = (activeConnHandle_ != INVALID_HANDLE) || httpInFlight_;
        xSemaphoreGive(mutex_);
    }
    return busy;
}

bool OtaProxy::canServeFromCacheLocked(uint16_t /*connHandle*/,
                                       uint32_t fwId,
                                       uint32_t offset,
                                       uint16_t reqLen) const {
    if (cacheData_.empty() || cacheFwId_ != fwId || offset < cacheStartOffset_) {
        return false;
    }

    const uint32_t rel = offset - cacheStartOffset_;
    if (rel >= cacheData_.size()) {
        return false;
    }

    const size_t avail = cacheData_.size() - static_cast<size_t>(rel);
    return (avail >= reqLen) || cacheReachedEof_;
}

void OtaProxy::resetSessionLocked() {
    activeConnHandle_       = INVALID_HANDLE;
    activeFwId_             = 0;
    sessionBackendVerified_ = false;
    sessionBytesServed_     = 0;
    sessionLastActivityMs_  = 0;
    httpInFlight_           = false;
    pendingOffset_          = 0;
    pendingReqLen_          = 0;
    pendingFetchLen_        = 0;
}

void OtaProxy::freeCacheLocked() {
    cacheFwId_        = 0;
    cacheStartOffset_ = 0;
    cacheReachedEof_  = false;
    cacheLastUsedMs_  = 0;
    std::vector<uint8_t>().swap(cacheData_);
}

uint32_t OtaProxy::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity