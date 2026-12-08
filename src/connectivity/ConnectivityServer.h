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

#ifndef MGLIGHTFW_CONNECTIVITYSERVER_H
#define MGLIGHTFW_CONNECTIVITYSERVER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "../bleln/BLELNIdentity.h"
#include "../bleln/BLELNRadio.h"
#include "../bleln/BLELNServerTransport.h"
#include "ConnectivityProtocol.h"
#include "HttpApiClient.h"
#include "WiFiManager.h"

namespace connectivity {

struct ServerConfig {
    std::string      serviceUuid;                     // np. BLELN_HTTP_REQUESTER_UUID
    std::string      advName;                         // Nazwa w Scan Response (pusta = domyślna z BLELNRadio)
    HttpClientConfig httpConfig{};
    bool             allowDemotion            = true; // true dla roli AUTO, false dla wymuszonego SERVER
    uint32_t initialOtherServerCheckMinMs = 15000;  // Pierwsze sprawdzenie po promocji
    uint32_t initialOtherServerCheckMaxMs = 25000;
    uint32_t         otherServerCheckIntervalMs = 300000; // 5 min
    uint32_t         otherServerScanDurationMs  = 5000;
    uint32_t         drainTimeoutMs             = 10000;  // Maksymalny czas na dokończenie bieżących requestów przed degradacją
};

struct ServerEvents {
    std::function<void(uint16_t requestId, ApiError err, uint16_t httpStatus, const std::string& body)> onLocalApiResponse;
    std::function<void()> onDemotionRequested; // Wykryto inny serwer o wyższym priorytecie (MAC) i opróżniono kolejki
    std::function<void()> onWifiUnavailable;   // WiFiManager zgłosił ConnectFailed
    // Opcjonalny hook pod przyszłe OTA (zwraca gotową odpowiedź na OtaChunkRequest)
    std::function<OtaChunkResponseMsg(const OtaChunkRequestMsg& req)> onOtaChunkRequest;
};

class ConnectivityServer {
public:
    enum class State : uint8_t {
        Stopped,
        Active,
        ScanningOtherServer,
        DrainingForDemotion
    };

    ConnectivityServer(bleln::BLELNRadio& radio,
                       const bleln::BLELNIdentity& identity,
                       WiFiManager& wifiManager,
                       HttpApiClient& httpClient);
    ~ConnectivityServer();

    ConnectivityServer(const ConnectivityServer&) = delete;
    ConnectivityServer& operator=(const ConnectivityServer&) = delete;
    ConnectivityServer(ConnectivityServer&&) = delete;
    ConnectivityServer& operator=(ConnectivityServer&&) = delete;

    bool start(const ServerConfig& config, ServerEvents events);
    void stop();
    void loop();

    uint16_t requestLocalApiTalk(HttpMethod method,
                                 const std::string& endpoint,
                                 const std::string& picklock,
                                 const std::string& payload);

    State getState() const;
    bool isRunning() const;

private:
    struct PeerRecord {
        std::string       macHex;
        bleln::DeviceType deviceType = bleln::DeviceType::Unknown;
        int32_t           userId     = bleln::BLELNIdentity::UNASSIGNED_USER_ID;
    };

    void onPeerAuthorised(const bleln::PeerInfo& peer);
    void onPeerDisconnected(uint16_t connHandle);
    void onBleMessage(uint16_t connHandle, const uint8_t* data, size_t len);
    void onHttpResponse(const HttpApiResponse& resp);

    void handleApiRequestPacket(uint16_t connHandle, const uint8_t* data, size_t len);
    void handleNtpRequestPacket(uint16_t connHandle);
    void handleOtaRequestPacket(uint16_t connHandle, const uint8_t* data, size_t len);

    void sendBleApiError(uint16_t connHandle, uint16_t requestId, ApiError err);
    void deliverLocalResponses();
    void startOtherServerScan(uint32_t now);
    uint32_t randomRangeMs(uint32_t minMs, uint32_t maxMs) const;

    static uint32_t nowMs();

    bleln::BLELNRadio&          radio_;
    const bleln::BLELNIdentity& identity_;
    WiFiManager&                wifiManager_;
    HttpApiClient&              httpClient_;
    bleln::BLELNServerTransport transport_;

    ServerConfig config_{};
    ServerEvents events_{};

    mutable SemaphoreHandle_t mutex_ = nullptr;

    // Dane współdzielone z wątkami BLELN_Srv / HttpApi / nimble_host
    std::map<uint16_t, PeerRecord> peers_;
    std::deque<HttpApiResponse>    localResponses_;
    bool                           scanFinished_             = false;
    bool                           higherPriorityServerFound_ = false;
    uint16_t                       nextLocalReqId_           = 1;

    // state machine
    std::atomic<State> state_{State::Stopped};
    uint32_t nextOtherServerCheckMs_ = 0;
    uint32_t           stateEnteredMs_         = 0;
    bool               wifiFailureReported_    = false;
};

} // namespace connectivity


#endif //MGLIGHTFW_CONNECTIVITYSERVER_H
