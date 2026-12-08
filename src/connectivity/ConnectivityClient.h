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

#ifndef MGLIGHTFW_CONNECTIVITYCLIENT_H
#define MGLIGHTFW_CONNECTIVITYCLIENT_H
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "../bleln/BLELNClientTransport.h"
#include "../bleln/BLELNIdentity.h"
#include "../bleln/BLELNRadio.h"
#include "ConnectivityProtocol.h"

namespace connectivity {

struct ClientConfig {
    std::string serviceUuid;
    std::string timezone                  = "UTC0";
    bool        enablePeriodicServerCheck = true;
    uint32_t    initialCheckMinMs         = 1500;
    uint32_t    initialCheckMaxMs         = 18000;
    uint32_t    serverCheckIntervalMs     = 300000;
    uint32_t    timeSyncIntervalMs        = 600000;
    uint32_t    timeSyncRetryMs           = 15000;
    uint32_t    scanDurationMs            = 5000;
    uint32_t    connectTimeoutMs          = 12000;
    uint32_t    responseTimeoutMs         = 15000;
    uint32_t    disconnectTimeoutMs       = 2000;
    uint32_t    retryBackoffMs            = 400;
    uint8_t     maxConnectRetries         = 2;
    size_t      maxQueuedRequests         = 8;

    // Parametry porcjowania BLE OTA (chronią przed zapchaniem serwera)
    uint32_t    otaMaxBurstBytes          = 16384;
    uint32_t    otaDefaultPauseMs         = 15000;
    uint32_t    otaBusyPauseMs            = 15000;
    uint32_t    otaErrorPauseMs           = 20000;
    uint8_t     otaMaxConsecutiveErrors   = 10;
};

struct ClientEvents {
    std::function<void(uint16_t requestId, ApiError err, uint16_t httpStatus, const std::string& body)> onApiResponse;
    std::function<void(uint64_t unixTimeSec)> onTimeSynced;
    std::function<void()> onServerUnavailable;

    // Zwraca false, jeśli zapis do Flasha nie powiódł się (przerywa transfer)
    std::function<bool(uint32_t fwId, uint32_t offset, const uint8_t* data, size_t len)> onOtaChunkReceived;
    std::function<void(bool success, OtaStatus reason)> onOtaFinished;
};

class ConnectivityClient {
public:
    enum class State : uint8_t {
        Stopped,
        Idle,
        Scanning,
        Connecting,
        WaitingResponse,
        RetryBackoff,
        Disconnecting
    };

    ConnectivityClient(bleln::BLELNRadio& radio, const bleln::BLELNIdentity& identity);
    ~ConnectivityClient();

    ConnectivityClient(const ConnectivityClient&) = delete;
    ConnectivityClient& operator=(const ConnectivityClient&) = delete;
    ConnectivityClient(ConnectivityClient&&) = delete;
    ConnectivityClient& operator=(ConnectivityClient&&) = delete;

    bool start(const ClientConfig& config, ClientEvents events);
    void stop();
    void loop();

    uint16_t requestApiTalk(HttpMethod method,
                            const std::string& endpoint,
                            const std::string& picklock,
                            const std::string& payload);

    void requestTimeSync();

    /**
     * Uruchamia cykliczne pobieranie obrazu OTA porcjami przez BLELNServer.
     */
    bool startOtaTransfer(uint32_t fwId,
                          uint32_t startOffset,
                          uint32_t totalSize,
                          uint16_t chunkSize = ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN);

    void cancelOtaTransfer();
    bool isOtaTransferActive() const;

    State getState() const;
    bool isRunning() const;
    bool isTimeSynced() const;
    size_t getPendingApiCount() const;

private:
    enum class ActiveJob : uint8_t {
        None,
        ServerCheck,
        ApiTalk,
        TimeSync,
        OtaBurst
    };

    enum class AsyncEventType : uint8_t {
        ScanDone,
        Authorised,
        MessageRx,
        Disconnected,
        AuthFailed
    };

    struct AsyncEvent {
        AsyncEventType           type = AsyncEventType::Disconnected;
        bleln::DiscoveredDevice  scanResult{};
        std::vector<uint8_t>     payload;
        int                      reason = 0;
        bool                     wasAuthorised = false;
        bleln::SessionFailReason failReason = bleln::SessionFailReason::None;
    };

    void pushAsyncEvent(AsyncEvent&& ev);
    void processAsyncEvents(uint32_t nowMs);
    void handleScanDone(const bleln::DiscoveredDevice& res, uint32_t nowMs);
    void handleAuthorised(uint32_t nowMs);
    void handleMessageRx(const std::vector<uint8_t>& data, uint32_t nowMs);
    void handleOtaChunkResponse(const OtaChunkResponseMsg& resp, uint32_t nowMs);
    void handleDisconnected(int reason, bool wasAuthorised, uint32_t nowMs);
    void handleAuthFailed(bleln::SessionFailReason reason, uint32_t nowMs);

    void tickIdle(uint32_t nowMs);
    void tickTimeouts(uint32_t nowMs);

    bool beginScan(ActiveJob job, uint32_t nowMs);
    bool sendNextOtaChunkRequest(uint32_t nowMs);
    bool hasPendingApiRequests() const;
    void beginDisconnect(uint32_t nowMs);
    void scheduleRetryOrFail(ApiError err, uint32_t nowMs);
    void finishActiveJobWithError(ApiError err, uint32_t nowMs);
    void finishActiveJobSuccess(uint32_t nowMs);
    void applySyncedTime(uint64_t unixTimeSec, uint32_t nowMs);

    uint32_t randomRangeMs(uint32_t minMs, uint32_t maxMs) const;
    static uint32_t nowMs();

    bleln::BLELNRadio&          radio_;
    const bleln::BLELNIdentity& identity_;
    bleln::BLELNClientTransport transport_;

    ClientConfig config_{};
    ClientEvents events_{};

    mutable SemaphoreHandle_t mutex_ = nullptr;

    std::deque<ApiRequestMsg> apiQueue_;
    std::deque<AsyncEvent>    asyncEvents_;
    uint16_t                  nextRequestId_ = 1;
    bool                      forceTimeSync_ = false;

    State          state_             = State::Stopped;
    ActiveJob      activeJob_         = ActiveJob::None;
    ApiRequestMsg  activeApiReq_{};
    uint32_t       stateEnteredMs_    = 0;
    uint32_t       nextServerCheckMs_ = 0;
    uint32_t       nextTimeSyncMs_    = 0;
    bool           firstCheckDone_    = false;
    bool           timeSynced_        = false;
    uint8_t        retryCount_        = 0;
    bool           responseHandled_   = false;

    // Stan transferu BLE OTA (wyłącznie z wątku loop())
    bool     otaActive_            = false;
    uint32_t otaFwId_              = 0;
    uint32_t otaOffset_            = 0;
    uint32_t otaTotalSize_         = 0;
    uint16_t otaChunkSize_         = ConnectivityProtocol::MAX_OTA_CHUNK_DATA_LEN;
    uint32_t otaBurstBytes_        = 0;
    uint32_t nextOtaBurstMs_       = 0;
    uint8_t  otaConsecutiveErrors_ = 0;
};

} // namespace connectivity

#endif //MGLIGHTFW_CONNECTIVITYCLIENT_H
