//
// Created by dkulpa on 8.12.2026.
//

#ifndef MGLIGHTFW_OTAPROXY_H
#define MGLIGHTFW_OTAPROXY_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "ConnectivityProtocol.h"
#include "HttpApiClient.h"

namespace connectivity {

struct OtaProxyConfig {
    uint16_t cacheBlockBytes    = 8192;  // Rozmiar jednego pobrania HTTP Range do RAM (4 ramki BLE po 2 KB)
    uint32_t burstBudgetBytes   = 16384; // Maks. danych w jednej serii zanim klient zrobi pauzę
    uint16_t burstPauseMs       = 15000; // Normalna pauza po serii
    uint16_t congestedPauseMs   = 25000; // Pauza, gdy na serwerze jest ruch innych klientów / API
    uint16_t busyBackoffMs      = 15000; // Backoff dla 2. klienta, gdy inny właśnie pobiera serię
    uint16_t errorBackoffMs     = 20000; // Backoff przy chwilowym błędzie HTTP / Wi-Fi
    uint32_t sessionTimeoutMs   = 12000; // Zwolnienie slotu OTA po bezczynności klienta
    uint32_t cacheIdleFreeMs    = 60000; // Zwolnienie 8 KB bufora cache po bezczynności
};

class OtaProxy {
public:
    static constexpr uint16_t INVALID_HANDLE = 0xFFFFu;

    using SendResponseCallback = std::function<void(uint16_t connHandle, const OtaChunkResponseMsg& resp)>;
    using IsCongestedCallback  = std::function<bool()>;

    explicit OtaProxy(HttpApiClient& httpClient);
    ~OtaProxy();

    OtaProxy(const OtaProxy&) = delete;
    OtaProxy& operator=(const OtaProxy&) = delete;
    OtaProxy(OtaProxy&&) = delete;
    OtaProxy& operator=(OtaProxy&&) = delete;

    bool start(const OtaProxyConfig& config,
               const std::string& serverDeviceId,
               const std::string& serverPicklock,
               SendResponseCallback sendRespCb,
               IsCongestedCallback isCongestedCb);

    void stop();

    void tick(uint32_t nowMs);
    void handleChunkRequest(uint16_t connHandle,
                            const std::string& peerMacHex,
                            uint8_t peerDeviceType,
                            const OtaChunkRequestMsg& req);
    void onHttpRangeResponse(const HttpOtaRangeResponse& resp);
    void onPeerDisconnected(uint16_t connHandle);

    bool isBusy() const;

private:
    bool canServeFromCacheLocked(uint16_t connHandle, uint32_t fwId, uint32_t offset, uint16_t reqLen) const;
    void resetSessionLocked();
    void freeCacheLocked();
    static uint32_t nowMs();

    HttpApiClient&       httpClient_;
    mutable SemaphoreHandle_t mutex_ = nullptr;

    OtaProxyConfig       config_{};
    std::string          serverDeviceId_;
    std::string          serverPicklock_;
    SendResponseCallback sendRespCb_;
    IsCongestedCallback  isCongestedCb_;
    bool                 running_ = false;

    // Stan jedynej aktywnej sesji OTA
    uint16_t activeConnHandle_       = INVALID_HANDLE;
    uint32_t activeFwId_             = 0;
    bool     sessionBackendVerified_ = false;
    uint32_t sessionBytesServed_     = 0;
    uint32_t sessionLastActivityMs_  = 0;

    // Żądanie HTTP w locie dla aktywnej sesji
    bool     httpInFlight_    = false;
    uint32_t pendingOffset_   = 0;
    uint16_t pendingReqLen_   = 0;
    uint16_t pendingFetchLen_ = 0;

    // Dynamiczny cache 8 KB (alokowany leniwie, zwalniany po bezczynności)
    uint32_t             cacheFwId_        = 0;
    uint32_t             cacheStartOffset_ = 0;
    bool                 cacheReachedEof_  = false;
    uint32_t             cacheLastUsedMs_  = 0;
    std::vector<uint8_t> cacheData_;
};

} // namespace connectivity


#endif //MGLIGHTFW_OTAPROXY_H
