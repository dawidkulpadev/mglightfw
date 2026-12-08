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

#include "WiFiManager.h"

#include <ctime>

#include <WiFi.h>
#include <esp_timer.h>

namespace connectivity {

namespace {

constexpr const char* NTP_SERVER_PRIMARY   = "pool.ntp.org";
constexpr const char* NTP_SERVER_SECONDARY = "time.nist.gov";

} // namespace

// ============================================================================
// Cykl życia
// ============================================================================

WiFiManager::WiFiManager() {
    lifecycleMtx_ = xSemaphoreCreateMutex();
}

WiFiManager::~WiFiManager() {
    stop();
    if (lifecycleMtx_ != nullptr) {
        vSemaphoreDelete(lifecycleMtx_);
        lifecycleMtx_ = nullptr;
    }
}

bool WiFiManager::startConnect(const std::string& timezone,
                               const std::string& ssid,
                               const std::string& psk,
                               const WiFiTimeouts& timeouts) {
    if (lifecycleMtx_ == nullptr || ssid.empty()) {
        return false;
    }

    if (xSemaphoreTake(lifecycleMtx_, pdMS_TO_TICKS(500)) != pdTRUE) {
        return false;
    }

    if (running_.load() || !workerExited_.load()) {
        xSemaphoreGive(lifecycleMtx_);
        return false;
    }

    tz_       = timezone.empty() ? "UTC0" : timezone;
    ssid_     = ssid;
    psk_      = psk;
    timeouts_ = timeouts;

    stopRequested_.store(false);
    workerExited_.store(false);
    running_.store(true);
    state_.store(WiFiState::Connecting);

    const BaseType_t taskOk = xTaskCreatePinnedToCore(
        &WiFiManager::workerTaskEntry,
        "WiFiMgr",
        WORKER_STACK_BYTES,
        this,
        WORKER_PRIORITY,
        &taskHandle_,
        WORKER_CORE
    );

    if (taskOk != pdPASS) {
        taskHandle_ = nullptr;
        running_.store(false);
        workerExited_.store(true);
        state_.store(WiFiState::ConnectFailed);
        xSemaphoreGive(lifecycleMtx_);
        return false;
    }

    xSemaphoreGive(lifecycleMtx_);
    return true;
}

void WiFiManager::stop() {
    if (lifecycleMtx_ == nullptr) {
        return;
    }

    if (xSemaphoreTake(lifecycleMtx_, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }

    stopRequested_.store(true);

    const uint32_t waitStart = nowMs();
    while (!workerExited_.load() && (nowMs() - waitStart) < STOP_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (!workerExited_.load() && taskHandle_ != nullptr) {
        vTaskDelete(taskHandle_);
        taskHandle_ = nullptr;
        workerExited_.store(true);
        shutdownRadio();
    }

    running_.store(false);
    state_.store(WiFiState::Idle);
    xSemaphoreGive(lifecycleMtx_);
}

// ============================================================================
// Stan (lock-free)
// ============================================================================

WiFiState WiFiManager::getState() const {
    return state_.load();
}

bool WiFiManager::isConnected() const {
    return state_.load() == WiFiState::Ready;
}

bool WiFiManager::isWifiLinkUp() const {
    const WiFiState st = state_.load();
    return st == WiFiState::Ready || st == WiFiState::NtpSyncing;
}

bool WiFiManager::isRunning() const {
    return running_.load();
}

bool WiFiManager::hasFailed() const {
    return state_.load() == WiFiState::ConnectFailed;
}

bool WiFiManager::isTimeSynced() const {
    return timeSynced_.load();
}

uint32_t WiFiManager::getOverallFails() const {
    return overallFails_.load();
}

bool WiFiManager::getUnixTime(uint64_t& outUnixSec) const {
    outUnixSec = 0;
    if (!timeSynced_.load()) {
        return false;
    }
    const time_t nowSec = time(nullptr);
    if (static_cast<int64_t>(nowSec) < MIN_VALID_UNIX_SEC) {
        return false;
    }
    outUnixSec = static_cast<uint64_t>(nowSec);
    return true;
}

// ============================================================================
// Wątek workera
// ============================================================================

void WiFiManager::workerTaskEntry(void* arg) {
    auto* self = static_cast<WiFiManager*>(arg);
    self->workerLoop();
    self->taskHandle_ = nullptr;
    self->running_.store(false);
    self->workerExited_.store(true);
    vTaskDelete(nullptr);
}

void WiFiManager::workerLoop() {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid_.c_str(), psk_.c_str());

    uint32_t connectStartMs = nowMs();
    uint32_t ntpStartMs     = 0;
    uint8_t  ntpRetries     = 0;

    state_.store(WiFiState::Connecting);

    while (!stopRequested_.load()) {
        const WiFiState curState = state_.load();
        const uint32_t  currentMs = nowMs();

        if (curState == WiFiState::Connecting) {
            const wl_status_t st = WiFi.status();

            if (st == WL_CONNECTED) {
                const time_t nowSec = time(nullptr);
                if (timeSynced_.load() && static_cast<int64_t>(nowSec) >= MIN_VALID_UNIX_SEC) {
                    state_.store(WiFiState::Ready);
                } else {
                    configTzTime(tz_.c_str(), NTP_SERVER_PRIMARY, NTP_SERVER_SECONDARY);
                    ntpStartMs = currentMs;
                    ntpRetries = 0;
                    state_.store(WiFiState::NtpSyncing);
                }
            } else if (st == WL_NO_SSID_AVAIL || st == WL_CONNECT_FAILED ||
                       (currentMs - connectStartMs) >= timeouts_.connectTimeoutMs) {
                overallFails_.fetch_add(1);
                state_.store(WiFiState::ConnectFailed);
                break;
            }
        } else if (curState == WiFiState::NtpSyncing) {
            if (WiFi.status() != WL_CONNECTED) {
                connectStartMs = currentMs;
                WiFi.reconnect();
                state_.store(WiFiState::Connecting);
            } else {
                const time_t nowSec = time(nullptr);
                if (static_cast<int64_t>(nowSec) >= MIN_VALID_UNIX_SEC) {
                    timeSynced_.store(true);
                    state_.store(WiFiState::Ready);
                } else if ((currentMs - ntpStartMs) >= timeouts_.ntpTimeoutMs) {
                    if (ntpRetries < timeouts_.maxNtpRetries) {
                        ++ntpRetries;
                        configTzTime(tz_.c_str(), NTP_SERVER_PRIMARY, NTP_SERVER_SECONDARY);
                        ntpStartMs = currentMs;
                    } else {
                        overallFails_.fetch_add(1);
                        state_.store(WiFiState::ConnectFailed);
                        break;
                    }
                }
            }
        } else if (curState == WiFiState::Ready) {
            if (WiFi.status() != WL_CONNECTED) {
                connectStartMs = currentMs;
                WiFi.reconnect();
                state_.store(WiFiState::Connecting);
            }
        } else {
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }

    shutdownRadio();

    if (stopRequested_.load()) {
        state_.store(WiFiState::Idle);
    }
}

void WiFiManager::shutdownRadio() {
    WiFi.scanDelete();
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
}

uint32_t WiFiManager::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

} // namespace connectivity