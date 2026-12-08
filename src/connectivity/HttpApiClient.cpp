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

        bool overflowed() const {
            return overflowed_;
        }

        std::string take() {
            return std::move(data_);
        }

    private:
        size_t      maxBytes_;
        bool        overflowed_ = false;
        std::string data_;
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
    : wifiManager_(wifiManager) {}

HttpApiClient::~HttpApiClient() {
    stop();
}

bool HttpApiClient::start(const HttpClientConfig& config, ResponseCallback onResponse) {
    if (running_.load()) {
        stop();
    }

    if (config.baseUrl.empty()) {
        return false;
    }

    config_     = config;
    onResponse_ = std::move(onResponse);

    requestQueue_ = xQueueCreate(REQUEST_QUEUE_LEN, sizeof(HttpApiRequest*));
    if (requestQueue_ == nullptr) {
        return false;
    }

    pendingCount_.store(0);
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
        requestQueue_ = nullptr;
        return false;
    }

    return true;
}

void HttpApiClient::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    accepting_.store(false);

    if (requestQueue_ != nullptr) {
        HttpApiRequest* stopSentinel = nullptr;
        xQueueSend(requestQueue_, &stopSentinel, pdMS_TO_TICKS(100));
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

    pendingCount_.store(0);
    onResponse_ = nullptr;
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

    pendingCount_.fetch_add(1);
    if (xQueueSend(requestQueue_, &job, pdMS_TO_TICKS(QUEUE_SEND_TIMEOUT_MS)) != pdPASS) {
        pendingCount_.fetch_sub(1);
        delete job;
        return false;
    }

    return true;
}

bool HttpApiClient::isRunning() const {
    return running_.load();
}

size_t HttpApiClient::getPendingCount() const {
    return pendingCount_.load();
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
// Wątek workera HTTPS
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
        HttpApiRequest* rawJob = nullptr;
        const BaseType_t gotJob =
            xQueueReceive(requestQueue_, &rawJob, pdMS_TO_TICKS(POLL_TIMEOUT_MS));

        if (gotJob != pdTRUE) {
            continue;
        }

        // Sentinel zakończenia
        if (rawJob == nullptr) {
            break;
        }

        std::unique_ptr<HttpApiRequest> job(rawJob);
        const HttpApiResponse resp = executeRequest(*job);

        if (accepting_.load() && onResponse_) {
            onResponse_(resp);
        }

        pendingCount_.fetch_sub(1);
    }

    // Opróżnienie kolejki na wyjściu
    HttpApiRequest* leftover = nullptr;
    while (requestQueue_ != nullptr && xQueueReceive(requestQueue_, &leftover, 0) == pdTRUE) {
        if (leftover != nullptr) {
            delete leftover;
            pendingCount_.fetch_sub(1);
        }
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

    const std::string url = buildUrl(req);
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

std::string HttpApiClient::buildUrl(const HttpApiRequest& req) const {
    std::string url = config_.baseUrl;

    if (!url.empty() && url.back() == '/' && !req.endpoint.empty() && req.endpoint.front() == '/') {
        url.pop_back();
    } else if (!url.empty() && url.back() != '/' && !req.endpoint.empty() && req.endpoint.front() != '/') {
        url.push_back('/');
    }

    url.append(req.endpoint);

    if (req.method == HttpMethod::Get && !req.payload.empty()) {
        url.push_back(url.find('?') == std::string::npos ? '?' : '&');
        url.append(req.payload);
    }

    return url;
}

uint32_t HttpApiClient::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity