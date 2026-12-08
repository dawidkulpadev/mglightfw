//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_HTTPAPICLIENT_H
#define MGLIGHTFW_HTTPAPICLIENT_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "ConnectivityProtocol.h"
#include "WiFiManager.h"

namespace connectivity {

struct HttpClientConfig {
    std::string    baseUrl;                                            // np. "https://api.domena.pl/"
    const uint8_t* caCertBundle       = nullptr;                       // np. rootca_crt_bundle_start
    size_t         caCertBundleSize   = 0;
    uint16_t       connectTimeoutMs   = 5000;
    uint16_t       readTimeoutMs      = 8000;
    size_t         maxResponseBodyLen = ConnectivityProtocol::MAX_API_BODY_LEN;
};

struct HttpApiRequest {
    static constexpr uint16_t LOCAL_HANDLE = 0xFFFFu;

    uint16_t    clientHandle = LOCAL_HANDLE;
    uint16_t    requestId    = 0;
    HttpMethod  method       = HttpMethod::Get;
    std::string deviceId;  // 12 znaków HEX ze zweryfikowanego certyfikatu
    std::string picklock;
    std::string endpoint;  // np. "device/light/request-config"
    std::string payload;   // query string (GET) lub JSON body (POST/PUT/DELETE)
};

struct HttpApiResponse {
    uint16_t    clientHandle = HttpApiRequest::LOCAL_HANDLE;
    uint16_t    requestId    = 0;
    ApiError    error        = ApiError::Ok;
    uint16_t    httpStatus   = 0;
    std::string body;
};

struct HttpOtaRangeRequest {
    static constexpr uint16_t LOCAL_HANDLE      = 0xFFFFu;
    static constexpr uint16_t MAX_RANGE_LEN     = 16384; // Max 16 KB na jedno żądanie HTTP Range

    uint16_t    clientHandle     = LOCAL_HANDLE;
    uint32_t    fwId             = 0;
    uint32_t    offset           = 0;
    uint16_t    length           = 0;
    std::string serverDeviceId;   // x-device-id bramki (12 HEX)
    std::string serverPicklock;   // x-device-picklock bramki
    std::string targetDeviceId;   // Puste dla Self-OTA; 12 HEX klienta dla Proxy-OTA
    uint8_t     targetDeviceType = 0; // 0 dla Self-OTA; DeviceType klienta dla Proxy-OTA
};

struct HttpOtaRangeResponse {
    uint16_t             clientHandle = HttpOtaRangeRequest::LOCAL_HANDLE;
    uint32_t             fwId         = 0;
    uint32_t             offset       = 0;
    ApiError             error        = ApiError::Ok;
    uint16_t             httpStatus   = 0;
    std::vector<uint8_t> data;
};

class HttpApiClient {
public:
    static constexpr uint32_t    WORKER_STACK_BYTES    = 8192;
    static constexpr UBaseType_t WORKER_PRIORITY       = 5;
    static constexpr BaseType_t  WORKER_CORE           = (portNUM_PROCESSORS > 1) ? 1 : 0;
    static constexpr size_t      REQUEST_QUEUE_LEN     = 20;
    static constexpr size_t      OTA_QUEUE_LEN         = 4;
    static constexpr uint32_t    POLL_TIMEOUT_MS       = 100;
    static constexpr uint32_t    QUEUE_SEND_TIMEOUT_MS = 50;

    using ResponseCallback         = std::function<void(const HttpApiResponse& resp)>;
    using OtaRangeResponseCallback = std::function<void(const HttpOtaRangeResponse& resp)>;

    explicit HttpApiClient(WiFiManager& wifiManager);
    ~HttpApiClient();

    HttpApiClient(const HttpApiClient&) = delete;
    HttpApiClient& operator=(const HttpApiClient&) = delete;
    HttpApiClient(HttpApiClient&&) = delete;
    HttpApiClient& operator=(HttpApiClient&&) = delete;

    bool start(const HttpClientConfig& config,
               ResponseCallback onResponse,
               OtaRangeResponseCallback onOtaResponse = nullptr);
    void stop();

    /**
     * Kolejka wysokiego priorytetu (telemetria, konfiguracje, manifest OTA).
     */
    bool enqueueRequest(const HttpApiRequest& req);

    /**
     * Kolejka niskiego priorytetu (binarne bloki GET /device/ota/chunk/:fwId z nagłówkiem Range).
     */
    bool enqueueOtaRangeRequest(const HttpOtaRangeRequest& req);

    bool isRunning() const;

    size_t getPendingCount() const;    // Łącznie API + OTA
    size_t getPendingApiCount() const; // Tylko kolejka API
    size_t getPendingOtaCount() const; // Tylko kolejka OTA

    static std::string formatMacHex(const uint8_t mac[6]);

private:
    static void workerTaskEntry(void* arg);
    void workerLoop();
    HttpApiResponse executeRequest(const HttpApiRequest& req);
    HttpOtaRangeResponse executeOtaRangeRequest(const HttpOtaRangeRequest& req);
    std::string buildUrl(const std::string& endpoint, HttpMethod method, const std::string& payload) const;
    static uint32_t nowMs();

    WiFiManager&             wifiManager_;
    HttpClientConfig         config_{};
    ResponseCallback         onResponse_;
    OtaRangeResponseCallback onOtaResponse_;

    QueueHandle_t       requestQueue_     = nullptr;
    QueueHandle_t       otaQueue_         = nullptr;
    SemaphoreHandle_t   wakeSem_          = nullptr;
    TaskHandle_t        workerTaskHandle_ = nullptr;
    std::atomic<bool>   running_{false};
    std::atomic<bool>   accepting_{false};
    std::atomic<bool>   workerExited_{true};
    std::atomic<size_t> pendingApiCount_{0};
    std::atomic<size_t> pendingOtaCount_{0};
};

} // namespace connectivity

#endif //MGLIGHTFW_HTTPAPICLIENT_H
