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

#ifndef MGLIGHTFW_WIFIMANAGER_H
#define MGLIGHTFW_WIFIMANAGER_H

#include <atomic>
#include <cstdint>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace connectivity {

enum class WiFiState : uint8_t {
    Idle,
    Connecting,
    NtpSyncing,
    Ready,
    ConnectFailed
};

struct WiFiTimeouts {
    uint32_t connectTimeoutMs = 15000;
    uint32_t ntpTimeoutMs     = 15000;
    uint8_t  maxNtpRetries    = 1;
};

class WiFiManager {
public:
    static constexpr uint32_t   WORKER_STACK_BYTES = 4096;
    static constexpr UBaseType_t WORKER_PRIORITY   = 5;
    static constexpr BaseType_t WORKER_CORE        = (portNUM_PROCESSORS > 1) ? 1 : 0;
    static constexpr uint32_t   POLL_INTERVAL_MS   = 50;
    static constexpr uint32_t   STOP_TIMEOUT_MS    = 3000;
    static constexpr int64_t    MIN_VALID_UNIX_SEC = 1700000000LL; // 2023-11-14

    WiFiManager();
    ~WiFiManager();

    WiFiManager(const WiFiManager&) = delete;
    WiFiManager& operator=(const WiFiManager&) = delete;
    WiFiManager(WiFiManager&&) = delete;
    WiFiManager& operator=(WiFiManager&&) = delete;

    bool startConnect(const std::string& timezone,
                      const std::string& ssid,
                      const std::string& psk,
                      const WiFiTimeouts& timeouts = WiFiTimeouts{});

    void stop();

    WiFiState getState() const;
    bool isConnected() const;
    bool isWifiLinkUp() const;
    bool isRunning() const;
    bool hasFailed() const;
    bool isTimeSynced() const;
    uint32_t getOverallFails() const;

    bool getUnixTime(uint64_t& outUnixSec) const;

private:
    static void workerTaskEntry(void* arg);
    void workerLoop();
    static void shutdownRadio();
    static uint32_t nowMs();

    SemaphoreHandle_t lifecycleMtx_ = nullptr;
    TaskHandle_t      taskHandle_   = nullptr;

    std::atomic<WiFiState> state_{WiFiState::Idle};
    std::atomic<bool>      running_{false};
    std::atomic<bool>      stopRequested_{false};
    std::atomic<bool>      workerExited_{true};
    std::atomic<bool>      timeSynced_{false};
    std::atomic<uint32_t>  overallFails_{0};

    // Konfiguracja zapisywana przed startem taska, potem tylko do odczytu w workerLoop()
    std::string  tz_;
    std::string  ssid_;
    std::string  psk_;
    WiFiTimeouts timeouts_{};
};

} // namespace connectivity

#endif //MGLIGHTFW_WIFIMANAGER_H
