//
// Created by dkulpa on 29.11.2026.
//
#include "HttpApiClient.h"

#include <cstdio>
#include <memory>
#include <new>
#include <utility>

#include <HTTPClient.h>
#include <Stream.h>
#include <WiFiClientSecure.h>
#include <esp_timer.h>

namespace connectivity {

namespace {

class BoundedStringStream : public Stream {
public:
    explicit BoundedStringStream(size_t maxBytes) : maxBytes_(maxBytes) {}

    size_t write(uint8_t b) override {
        return write(&b, 1);
    }

    size_t write(const uint8_t* buffer, size_t size) override {
        if (size == 0) {
            return 0;
        }
        if (buffer == nullptr || overflowed_) {
            overflowed_ = true;
            return 0;
        }
        if (size > (maxBytes_ - data_.size())) {
            overflowed_ = true;
            data_.clear();
            return 0;
        }
        data_.append(reinterpret_cast<const char*>(buffer), size);
        return size;
    }

    int available() override { return 0; }
    int read() override      { return -1; }
    int peek() override      { return -1; }

    bool overflowed() const { return overflowed_; }

    std::string take() { return std::move(data_); }

private:
    size_t      maxBytes_;
    bool        overflowed_ = false;
    std::string data_;
};

class BoundedVectorStream : public Stream {
public:
    explicit BoundedVectorStream(size_t maxBytes) : maxBytes_(maxBytes) {
        data_.reserve(maxBytes);
    }

    size_t write(uint8_t b) override {
        return write(&b, 1);
    }

    size_t write(const uint8_t* buffer, size_t size) override {
        if (size == 0) {
            return 0;
        }
        if (buffer == nullptr || overflowed_) {
            overflowed_ = true;
            return 0;
        }
        if (size > (maxBytes_ - data_.size())) {
            overflowed_ = true;
            data_.clear();
            return 0;
        }
        data_.insert(data_.end(), buffer, buffer + size);
        return size;
    }

    int available() override { return 0; }
    int read() override      { return -1; }
    int peek() override      { return -1; }

    bool overflowed() const { return overflowed_; }

    std::vector<uint8_t> take() { return std::move(data_); }

private:
    size_t               maxBytes_;
    bool                 overflowed_ = false;
    std::vector<uint8_t> data_;
};

ApiError mapHttpClientError(int httpCode) {
    if (httpCode == HTTPC_ERROR_READ_TIMEOUT) {
        return ApiError::Timeout;
    }
    if (httpCode == HTTPC_ERROR_CONNECTION_REFUSED ||
        httpCode == HTTPC_ERROR_CONNECTION_LOST) {
        return ApiError::HttpConnectFailed;
    }
    return ApiError::HttpRequestFailed;
}

} // namespace

// ============================================================================
// Cykl życia
// ============================================================================

HttpApiClient::HttpApiClient(WiFiManager& wifiManager)
    : wifiManager_(wifiManager) {
    wakeSem_ = xSemaphoreCreateBinary();
}

HttpApiClient::~HttpApiClient() {
    stop();
    if (wakeSem_ != nullptr) {
        vSemaphoreDelete(wakeSem_);
        wakeSem_ = nullptr;
    }
}

bool HttpApiClient::start(const HttpClientConfig& config,
                          ResponseCallback onResponse,
                          OtaRangeResponseCallback onOtaResponse) {
    if (running_.load()) {
        stop();
    }

    if (config.baseUrl.empty() || wakeSem_ == nullptr) {
        return false;
    }

    config_        = config;
    onResponse_    = std::move(onResponse);
    onOtaResponse_ = std::move(onOtaResponse);

    requestQueue_ = xQueueCreate(REQUEST_QUEUE_LEN, sizeof(HttpApiRequest*));
    otaQueue_     = xQueueCreate(OTA_QUEUE_LEN, sizeof(HttpOtaRangeRequest*));
    if (requestQueue_ == nullptr || otaQueue_ == nullptr) {
        if (requestQueue_ != nullptr) { vQueueDelete(requestQueue_); requestQueue_ = nullptr; }
        if (otaQueue_ != nullptr)     { vQueueDelete(otaQueue_);     otaQueue_ = nullptr; }
        return false;
    }

    xSemaphoreTake(wakeSem_, 0); // Zerujemy ewentualny zaległy sygnał
    pendingApiCount_.store(0);
    pendingOtaCount_.store(0);
    workerExited_.store(false);
    running_.store(true);
    accepting_.store(true);

    const BaseType_t taskOk = xTaskCreatePinnedToCore(
        &HttpApiClient::workerTaskEntry,
        "HttpApi",
        WORKER_STACK_BYTES,
        this,
        WORKER_PRIORITY,
        &workerTaskHandle_,
        WORKER_CORE
    );

    if (taskOk != pdPASS) {
        accepting_.store(false);
        running_.store(false);
        workerExited_.store(true);
        vQueueDelete(requestQueue_);
        vQueueDelete(otaQueue_);
        requestQueue_ = nullptr;
        otaQueue_     = nullptr;
        return false;
    }

    return true;
}

void HttpApiClient::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    accepting_.store(false);
    if (wakeSem_ != nullptr) {
        xSemaphoreGive(wakeSem_);
    }

    const uint32_t maxWaitMs =
        static_cast<uint32_t>(config_.connectTimeoutMs) +
        static_cast<uint32_t>(config_.readTimeoutMs) + 2000u;

    const uint32_t startWait = nowMs();
    while (!workerExited_.load() && (nowMs() - startWait) < maxWaitMs) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (!workerExited_.load() && workerTaskHandle_ != nullptr) {
        vTaskDelete(workerTaskHandle_);
        workerTaskHandle_ = nullptr;
        workerExited_.store(true);
    }

    if (requestQueue_ != nullptr) {
        HttpApiRequest* leftover = nullptr;
        while (xQueueReceive(requestQueue_, &leftover, 0) == pdTRUE) {
            delete leftover;
        }
        vQueueDelete(requestQueue_);
        requestQueue_ = nullptr;
    }

    if (otaQueue_ != nullptr) {
        HttpOtaRangeRequest* leftoverOta = nullptr;
        while (xQueueReceive(otaQueue_, &leftoverOta, 0) == pdTRUE) {
            delete leftoverOta;
        }
        vQueueDelete(otaQueue_);
        otaQueue_ = nullptr;
    }

    pendingApiCount_.store(0);
    pendingOtaCount_.store(0);
    onResponse_    = nullptr;
    onOtaResponse_ = nullptr;
}

// ============================================================================
// Publiczne API
// ============================================================================

bool HttpApiClient::enqueueRequest(const HttpApiRequest& req) {
    if (!accepting_.load() || requestQueue_ == nullptr || req.endpoint.empty()) {
        return false;
    }

    auto* job = new (std::nothrow) HttpApiRequest(req);
    if (job == nullptr) {
        return false;
    }

    pendingApiCount_.fetch_add(1);
    if (xQueueSend(requestQueue_, &job, pdMS_TO_TICKS(QUEUE_SEND_TIMEOUT_MS)) != pdPASS) {
        pendingApiCount_.fetch_sub(1);
        delete job;
        return false;
    }

    if (wakeSem_ != nullptr) {
        xSemaphoreGive(wakeSem_);
    }
    return true;
}

bool HttpApiClient::enqueueOtaRangeRequest(const HttpOtaRangeRequest& req) {
    if (!accepting_.load() || otaQueue_ == nullptr ||
        req.fwId == 0 || req.length == 0 || req.length > HttpOtaRangeRequest::MAX_RANGE_LEN) {
        return false;
    }

    auto* job = new (std::nothrow) HttpOtaRangeRequest(req);
    if (job == nullptr) {
        return false;
    }

    pendingOtaCount_.fetch_add(1);
    if (xQueueSend(otaQueue_, &job, pdMS_TO_TICKS(QUEUE_SEND_TIMEOUT_MS)) != pdPASS) {
        pendingOtaCount_.fetch_sub(1);
        delete job;
        return false;
    }

    if (wakeSem_ != nullptr) {
        xSemaphoreGive(wakeSem_);
    }
    return true;
}

bool HttpApiClient::isRunning() const {
    return running_.load();
}

size_t HttpApiClient::getPendingCount() const {
    return pendingApiCount_.load() + pendingOtaCount_.load();
}

size_t HttpApiClient::getPendingApiCount() const {
    return pendingApiCount_.load();
}

size_t HttpApiClient::getPendingOtaCount() const {
    return pendingOtaCount_.load();
}

std::string HttpApiClient::formatMacHex(const uint8_t mac[6]) {
    if (mac == nullptr) {
        return {};
    }
    char buf[13]{};
    std::snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(buf, 12);
}

// ============================================================================
// Wątek workera HTTPS (API zawsze przed OTA)
// ============================================================================

void HttpApiClient::workerTaskEntry(void* arg) {
    auto* self = static_cast<HttpApiClient*>(arg);
    self->workerLoop();
    self->workerTaskHandle_ = nullptr;
    self->workerExited_.store(true);
    vTaskDelete(nullptr);
}

void HttpApiClient::workerLoop() {
    while (running_.load()) {
        // 1. Najpierw opróżniamy kolejkę wysokiego priorytetu (API)
        HttpApiRequest* rawApiJob = nullptr;
        if (requestQueue_ != nullptr && xQueueReceive(requestQueue_, &rawApiJob, 0) == pdTRUE) {
            std::unique_ptr<HttpApiRequest> job(rawApiJob);
            if (job) {
                const HttpApiResponse resp = executeRequest(*job);
                if (accepting_.load() && onResponse_) {
                    onResponse_(resp);
                }
                pendingApiCount_.fetch_sub(1);
            }
            continue;
        }

        // 2. Dopiero gdy kolejka API jest pusta, obsługujemy 1 żądanie OTA Range
        HttpOtaRangeRequest* rawOtaJob = nullptr;
        if (otaQueue_ != nullptr && xQueueReceive(otaQueue_, &rawOtaJob, 0) == pdTRUE) {
            std::unique_ptr<HttpOtaRangeRequest> job(rawOtaJob);
            if (job) {
                const HttpOtaRangeResponse resp = executeOtaRangeRequest(*job);
                if (accepting_.load() && onOtaResponse_) {
                    onOtaResponse_(resp);
                }
                pendingOtaCount_.fetch_sub(1);
            }
            continue;
        }

        // 3. Obie kolejki puste — śpimy do nowego zadania lub stop()
        xSemaphoreTake(wakeSem_, pdMS_TO_TICKS(POLL_TIMEOUT_MS));
    }

    // Sprzątanie zaległych zadań na wyjściu
    HttpApiRequest* leftoverApi = nullptr;
    while (requestQueue_ != nullptr && xQueueReceive(requestQueue_, &leftoverApi, 0) == pdTRUE) {
        delete leftoverApi;
        pendingApiCount_.fetch_sub(1);
    }

    HttpOtaRangeRequest* leftoverOta = nullptr;
    while (otaQueue_ != nullptr && xQueueReceive(otaQueue_, &leftoverOta, 0) == pdTRUE) {
        delete leftoverOta;
        pendingOtaCount_.fetch_sub(1);
    }
}

HttpApiResponse HttpApiClient::executeRequest(const HttpApiRequest& req) {
    HttpApiResponse resp{};
    resp.clientHandle = req.clientHandle;
    resp.requestId    = req.requestId;

    if (!wifiManager_.isWifiLinkUp()) {
        resp.error = ApiError::NoWifi;
        return resp;
    }

    std::unique_ptr<WiFiClientSecure> tlsClient(new (std::nothrow) WiFiClientSecure());
    if (!tlsClient) {
        resp.error = ApiError::HttpConnectFailed;
        return resp;
    }

    if (config_.caCertBundle != nullptr && config_.caCertBundleSize > 0) {
        tlsClient->setCACertBundle(config_.caCertBundle, config_.caCertBundleSize);
    }

    HTTPClient https;
    https.setReuse(false);
    https.setConnectTimeout(config_.connectTimeoutMs);
    https.setTimeout(config_.readTimeoutMs);

    const std::string url = buildUrl(req.endpoint, req.method, req.payload);
    if (!https.begin(*tlsClient, url.c_str())) {
        resp.error = ApiError::HttpConnectFailed;
        tlsClient->stop();
        return resp;
    }

    if (!req.deviceId.empty()) {
        https.addHeader("x-device-id", req.deviceId.c_str());
    }
    if (!req.picklock.empty()) {
        https.addHeader("x-device-picklock", req.picklock.c_str());
    }
    https.addHeader("Content-Type", "application/json");

    int httpCode = 0;
    std::string mutableBody;

    switch (req.method) {
        case HttpMethod::Get:
            httpCode = https.GET();
            break;

        case HttpMethod::Post:
            mutableBody = req.payload;
            httpCode = mutableBody.empty()
                           ? https.POST("")
                           : https.POST(reinterpret_cast<uint8_t*>(&mutableBody[0]), mutableBody.size());
            break;

        case HttpMethod::Put:
            mutableBody = req.payload;
            httpCode = mutableBody.empty()
                           ? https.PUT("")
                           : https.PUT(reinterpret_cast<uint8_t*>(&mutableBody[0]), mutableBody.size());
            break;

        case HttpMethod::Delete:
            mutableBody = req.payload;
            httpCode = mutableBody.empty()
                           ? https.sendRequest("DELETE")
                           : https.sendRequest("DELETE",
                                               reinterpret_cast<uint8_t*>(&mutableBody[0]),
                                               mutableBody.size());
            break;
    }

    if (httpCode <= 0) {
        resp.error      = mapHttpClientError(httpCode);
        resp.httpStatus = 0;
    } else {
        resp.httpStatus = static_cast<uint16_t>(httpCode);

        const int contentLen = https.getSize();
        if (contentLen > 0 && static_cast<size_t>(contentLen) > config_.maxResponseBodyLen) {
            resp.error = ApiError::ResponseTooLarge;
        } else {
            BoundedStringStream bodyCollector(config_.maxResponseBodyLen);
            const int written = https.writeToStream(&bodyCollector);

            if (bodyCollector.overflowed()) {
                resp.error = ApiError::ResponseTooLarge;
            } else if (written < 0) {
                resp.error = mapHttpClientError(written);
            } else {
                resp.error = ApiError::Ok;
                resp.body  = bodyCollector.take();
            }
        }
    }

    https.end();
    tlsClient->stop();
    return resp;
}

HttpOtaRangeResponse HttpApiClient::executeOtaRangeRequest(const HttpOtaRangeRequest& req) {
    HttpOtaRangeResponse resp{};
    resp.clientHandle = req.clientHandle;
    resp.fwId         = req.fwId;
    resp.offset       = req.offset;

    if (!wifiManager_.isWifiLinkUp()) {
        resp.error = ApiError::NoWifi;
        return resp;
    }

    std::unique_ptr<WiFiClientSecure> tlsClient(new (std::nothrow) WiFiClientSecure());
    if (!tlsClient) {
        resp.error = ApiError::HttpConnectFailed;
        return resp;
    }

    if (config_.caCertBundle != nullptr && config_.caCertBundleSize > 0) {
        tlsClient->setCACertBundle(config_.caCertBundle, config_.caCertBundleSize);
    }

    HTTPClient https;
    https.setReuse(false);
    https.setConnectTimeout(config_.connectTimeoutMs);
    https.setTimeout(config_.readTimeoutMs);

    const std::string endpoint = "device/ota/chunk/" + std::to_string(req.fwId);
    const std::string url      = buildUrl(endpoint, HttpMethod::Get, "");
    if (!https.begin(*tlsClient, url.c_str())) {
        resp.error = ApiError::HttpConnectFailed;
        tlsClient->stop();
        return resp;
    }

    if (!req.serverDeviceId.empty()) {
        https.addHeader("x-device-id", req.serverDeviceId.c_str());
    }
    if (!req.serverPicklock.empty()) {
        https.addHeader("x-device-picklock", req.serverPicklock.c_str());
    }
    if (!req.targetDeviceId.empty()) {
        https.addHeader("x-ota-target-id", req.targetDeviceId.c_str());
        if (req.targetDeviceType != 0) {
            https.addHeader("x-ota-target-type", std::to_string(req.targetDeviceType).c_str());
        }
    }

    const uint32_t rangeEnd = req.offset + static_cast<uint32_t>(req.length) - 1u;
    char rangeHdr[48]{};
    std::snprintf(rangeHdr, sizeof(rangeHdr), "bytes=%lu-%lu",
                  static_cast<unsigned long>(req.offset),
                  static_cast<unsigned long>(rangeEnd));
    https.addHeader("Range", rangeHdr);

    const int httpCode = https.GET();

    if (httpCode <= 0) {
        resp.error      = mapHttpClientError(httpCode);
        resp.httpStatus = 0;
    } else if (httpCode == 206 || httpCode == 200) {
        resp.httpStatus = static_cast<uint16_t>(httpCode);

        const int contentLen = https.getSize();
        if (contentLen > 0 && static_cast<size_t>(contentLen) > req.length) {
            resp.error = ApiError::ResponseTooLarge;
        } else {
            BoundedVectorStream bodyCollector(req.length);
            const int written = https.writeToStream(&bodyCollector);

            if (bodyCollector.overflowed()) {
                resp.error = ApiError::ResponseTooLarge;
            } else if (written < 0) {
                resp.error = mapHttpClientError(written);
            } else {
                resp.error = ApiError::Ok;
                resp.data  = bodyCollector.take();
            }
        }
    } else {
        // 401 / 403 / 404 / 416 / 5xx — przekazujemy status do OtaProxy / SelfOta
        resp.httpStatus = static_cast<uint16_t>(httpCode);
        resp.error      = ApiError::Ok;
    }

    https.end();
    tlsClient->stop();
    return resp;
}

std::string HttpApiClient::buildUrl(const std::string& endpoint,
                                    HttpMethod method,
                                    const std::string& payload) const {
    std::string url = config_.baseUrl;

    if (!url.empty() && url.back() == '/' && !endpoint.empty() && endpoint.front() == '/') {
        url.pop_back();
    } else if (!url.empty() && url.back() != '/' && !endpoint.empty() && endpoint.front() != '/') {
        url.push_back('/');
    }

    url.append(endpoint);

    if (method == HttpMethod::Get && !payload.empty()) {
        url.push_back(url.find('?') == std::string::npos ? '?' : '&');
        url.append(payload);
    }

    return url;
}

uint32_t HttpApiClient::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity