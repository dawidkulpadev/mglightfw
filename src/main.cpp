/**
    MioGiapicco Light Firmware - Firmware for Light Device of MioGiapicco system
    Copyright (C) 2023  Dawid Kulpa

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

  FEATURES:
    - Cert store HTTPS connections
    - Creats PWM output 12V power rail for LED power and controll
    - Turns output on and off as specified in MioGiapicco Database for sepcific device
    - Makes fade slope as specified in MioGiapicco Database for specific device (sunrise and sunset simulation)
    - Connects to MioGiapicco Database with MioGiapicco Light API
    - Connects to WiFi specified in non volatile memory
    - Config mode for WiFi and MG Light API configuration
    - Configurable with MioGiapicco Home App (BLE connection)
    - Enter config mode if button is pressed on startup
    - Factory reset on veeeeery long button press (>15s)

  TODO:
    * Configure real time with BLE                          []
    * Implement OTA                                         []
    * Make auto timezone read                               []

  BUGS:
    *

*/
#include <Arduino.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <Ticker.h>

#include "DeviceConfig.h"
#include "InternalTempSensor.h"
#include "PWMLed.h"
#include "caCertsBundle.h"
#include "config.h"
#include "connectivity/Connectivity.h"

namespace {

constexpr uint8_t  PRODUCT_GENERATION        = 2;
constexpr uint32_t API_TALK_INTERVAL_MS      = 60UL * 1000UL;
constexpr uint32_t API_RETRY_NOT_READY_MS    = 5UL * 1000UL;
constexpr uint32_t CONFIG_LED_BLINK_MS       = 250UL;
constexpr uint32_t STACK_LOG_INTERVAL_MS     = 10000UL;

constexpr int      FACTORY_RESET_HOLD_SEC        = 6; // Przycisk trzymany > 5 s
constexpr int      FACTORY_RESET_BLINKS_CNT      = 6;
constexpr uint32_t FACTORY_RESET_BLINKS_INTERVAL = 200;

constexpr BaseType_t CON_LOOP_CORE = (portNUM_PROCESSORS > 1) ? 1 : 0;

/**
 * Adapter łączący istniejącą klasę DeviceConfig z interfejsem connectivity::IConfigStorage.
 */
class DeviceConfigStorageAdapter : public connectivity::IConfigStorage {
public:
    explicit DeviceConfigStorageAdapter(DeviceConfig& cfg) : cfg_(cfg) {}

    std::string getWifiSsid() const override { return cfg_.getSsid(); }
    bool setWifiSsid(const std::string& ssid) override { cfg_.setSsid(ssid); return true; }
    bool setWifiPsk(const std::string& psk) override { cfg_.setPsk(psk); return true; }

    std::string getPicklock() const override { return cfg_.getPicklock(); }
    bool setPicklock(const std::string& picklock) override { cfg_.setPicklock(picklock); return true; }

    std::string getTimezone() const override { return cfg_.getTimezone(); }
    bool setTimezone(const std::string& tz) override { cfg_.setTimezone(tz); return true; }

    char getRole() const override { return cfg_.getRole(); }
    bool setRole(char role) override { cfg_.setRole(role); return true; }

    bool setUserIdAndCertSign(int32_t userId,
                              const uint8_t certSign[bleln::BLELNCrypto::P256_SIG_LEN]) override {
        cfg_.setUid(std::to_string(userId));
        cfg_.setCertSign(certSign); // Wymaga metody setCertSign(const uint8_t*) w DeviceConfig
        return true;
    }

    bool commit() override {
        cfg_.writeBaseConfig();
        cfg_.writeIdConfig();
        return true;
    }

private:
    DeviceConfig& cfg_;
};

int32_t parseUserId(const std::string& uidStr) {
    try {
        const long val = std::stol(uidStr, nullptr, 10);
        if (val == bleln::BLELNIdentity::UNASSIGNED_USER_ID || val >= 0) {
            return static_cast<int32_t>(val);
        }
    } catch (...) {
    }
    return bleln::BLELNIdentity::UNASSIGNED_USER_ID;
}

int getUIntValue(const std::string& text, const std::string& key) {
    const size_t kpos = text.find(key);
    if (kpos == std::string::npos) {
        return -1;
    }

    try {
        return std::stoi(text.substr(kpos + key.length()));
    } catch (const std::invalid_argument&) {
        return -2;
    } catch (const std::out_of_range&) {
        return -3;
    }
}

const char* operatingModeName(connectivity::OperatingMode mode) {
    switch (mode) {
        case connectivity::OperatingMode::Stopped:            return "Stopped";
        case connectivity::OperatingMode::Config:             return "Config";
        case connectivity::OperatingMode::Client:             return "Client";
        case connectivity::OperatingMode::PromotingWaitWifi:  return "PromotingWaitWifi";
        case connectivity::OperatingMode::PromotingFinalScan: return "PromotingFinalScan";
        case connectivity::OperatingMode::ServerWaitWifi:     return "ServerWaitWifi";
        case connectivity::OperatingMode::Server:             return "Server";
    }
    return "Unknown";
}

} // namespace

// ============================================================================
// Obiekty globalne
// ============================================================================

int deviceMode = DEVICE_MODE_NORMAL;

DeviceConfig configs;
DeviceConfigStorageAdapter configStorage(configs);
connectivity::Connectivity connectivityMgr;
PWMLed light(0, pinout_intensity, 200);

Ticker configButtonTicker;

std::atomic<bool> runConnectivity{false};
std::atomic<bool> factoryResetRequested{false};

int      btnPressCnt       = 0;
uint32_t lastLedChangeMs   = 0;
uint8_t  ledState          = LOW;
uint32_t nextApiTalkMs     = 0;

// ============================================================================
// Funkcje pomocnicze
// ============================================================================

int nowDayTime() {
    struct tm timeinfo{};
    if (!getLocalTime(&timeinfo, 10)) {
        return 0;
    }
    return timeinfo.tm_hour * 3600 + timeinfo.tm_min * 60 + timeinfo.tm_sec;
}

void printHello() {
    const uint64_t fmac = ESP.getEfuseMac();
    const auto* mac = reinterpret_cast<const uint8_t*>(&fmac);

    Serial.println("MioGiapicco Light Firmware  Copyright (C) 2023  Dawid Kulpa");
    Serial.println("This program comes with ABSOLUTELY NO WARRANTY;");
    Serial.println("This is free software, and you are welcome to redistribute it under certain conditions;");
    Serial.println("You should have received a copy of the GNU General Public License along with this program. If not, see <http://www.gnu.org/licenses/>.");
    Serial.printf("Hardware code: %d, Firmware code: %d, MAC: %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                  hw_id, fw_version, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void performFactoryReset() {
    runConnectivity.store(false);
    connectivityMgr.stop(true);
    light.setIntensity(0);

    for (int i = 0; i < FACTORY_RESET_BLINKS_CNT; ++i) {
        digitalWrite(pinout_sys_led, LOW);
        delay(FACTORY_RESET_BLINKS_INTERVAL);
        digitalWrite(pinout_sys_led, HIGH);
        delay(FACTORY_RESET_BLINKS_INTERVAL);
    }

    configs.factoryReset();
    esp_restart();
}

void countButtonPressPeriod() {
    if (digitalRead(pinout_switch) == LOW) {
        ++btnPressCnt;
        if (btnPressCnt >= FACTORY_RESET_HOLD_SEC) {
            factoryResetRequested.store(true);
        }
    } else {
        btnPressCnt = 0;
    }
}

void connectivityLoopTask(void* /*arg*/) {
    uint32_t lastWaterMarkPrintMs = millis();

    while (runConnectivity.load()) {
        connectivityMgr.loop();

        const uint32_t now = millis();
        if ((now - lastWaterMarkPrintMs) >= STACK_LOG_INTERVAL_MS) {
            const UBaseType_t freeWords = uxTaskGetStackHighWaterMark(nullptr);
            Serial.printf("Connectivity loop stack free: %u | Free heap: %u\r\n",
                          freeWords, ESP.getFreeHeap());
            lastWaterMarkPrintMs = now;
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    vTaskDelete(nullptr);
}

void handleDayConfigApiResponse(uint16_t /*requestId*/,
                                connectivity::ApiError err,
                                uint16_t httpCode,
                                const std::string& body) {
    if (err != connectivity::ApiError::Ok || httpCode != 200) {
        Serial.printf("main - API Talk failed (err=%u, http=%u): %s\r\n",
                      static_cast<unsigned>(err), httpCode, body.c_str());
        return;
    }

    bool changed = false;
    int val = 0;

    val = getUIntValue(body, "\"DLI\":");
    if (val >= 0 && val != configs.getDli()) { configs.setDli(val); changed = true; }

    val = getUIntValue(body, "\"DS\":");
    if (val >= 0 && val != configs.getDs())  { configs.setDs(val);  changed = true; }

    val = getUIntValue(body, "\"DE\":");
    if (val >= 0 && val != configs.getDe())  { configs.setDe(val);  changed = true; }

    val = getUIntValue(body, "\"SSD\":");
    if (val >= 0 && val != configs.getSsd()) { configs.setSsd(val); changed = true; }

    val = getUIntValue(body, "\"SRD\":");
    if (val >= 0 && val != configs.getSrd()) { configs.setSrd(val); changed = true; }

    Serial.printf("main - Day config received | DS:%d DE:%d SSD:%d SRD:%d DLI:%d (changed=%d)\r\n",
                  configs.getDs(), configs.getDe(), configs.getSsd(), configs.getSrd(),
                  configs.getDli(), changed ? 1 : 0);

    if (changed) {
        configs.writeDayConfig();
    }
}

connectivity::ConnectivityOptions buildConnectivityOptions() {
    connectivity::ConnectivityOptions opts{};

    opts.configMode        = (deviceMode == DEVICE_MODE_CONFIG);
    opts.role              = connectivity::Connectivity::roleFromChar(configs.getRole());
    opts.bleDeviceName     = BLE_NAME;
    opts.httpServiceUuid   = BLELN_HTTP_REQUESTER_UUID;
    opts.configServiceUuid = BLELN_CONFIG_UUID;

    // Tożsamość BLELN (142 B certyfikat binarny)
    const uint64_t fmac = ESP.getEfuseMac();
    opts.identity.selfCert.certVersion = bleln::BLELNIdentity::CERT_FORMAT_VERSION;
    opts.identity.selfCert.generation  = PRODUCT_GENERATION;
    opts.identity.selfCert.deviceType  = bleln::DeviceType::LightController;
    opts.identity.selfCert.flags       = 0;
    opts.identity.selfCert.userId      = parseUserId(configs.getUid());
    std::memcpy(opts.identity.selfCert.mac, reinterpret_cast<const uint8_t*>(&fmac), bleln::BLELNIdentity::MAC_LEN);
    std::memcpy(opts.identity.selfCert.pubKey, configs.getMyPublicKey(), bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN);
    std::memcpy(opts.identity.myPrivateKey, configs.getMyPrivateKey(), bleln::BLELNCrypto::P256_PRIV_KEY_LEN);
    std::memcpy(opts.identity.certSignature, configs.getCertSign(), bleln::BLELNCrypto::P256_SIG_LEN);
    std::memcpy(opts.identity.manufacturerPubKey, configs.getManuPubKey(), bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN);

    // UWAGA: Jeśli w DeviceConfig masz jeszcze stary podpis nad formatem CSV zamiast nowego
    // binarnego TBS (78 B), ustaw tymczasowo verifySelfCert = false do czasu wygenerowania nowego podpisu.
    opts.verifySelfCert = true;

    // Sieć Wi-Fi i backend HTTPS
    opts.wifiSsid                = configs.getSsid();
    opts.wifiPsk                 = configs.getPsk();
    opts.timezone                = configs.getTimezone();
    opts.httpConfig.baseUrl      = api_url;
    opts.httpConfig.caCertBundle     = rootca_crt_bundle_start;
    opts.httpConfig.caCertBundleSize = rootca_crt_bundle_size;

    // Tryb konfiguracji (onboarding)
    opts.configStorage  = &configStorage;
    opts.configWifiScan = true;

    return opts;
}

// ============================================================================
// setup() / loop()
// ============================================================================

void setup() {
    deviceMode = DEVICE_MODE_NORMAL;

    pinMode(pinout_switch, INPUT_PULLUP);
    pinMode(pinout_sys_led, OUTPUT);
    pinMode(pinout_fan, OUTPUT);
    digitalWrite(pinout_fan, LOW);
    digitalWrite(pinout_sys_led, LOW);

    Serial.begin(115200);
    Serial.println("");
    delay(1000);
    printHello();
    delay(5000);

    bool buttonPressed = false;
    if (digitalRead(pinout_switch) == LOW) {
        delay(25);
        if (digitalRead(pinout_switch) == LOW) {
            buttonPressed = true;
        }
    }

    configs.loadConfig();
    if (buttonPressed || parseUserId(configs.getUid()) == bleln::BLELNIdentity::UNASSIGNED_USER_ID) {
        Serial.println("Device: Config mode");
        deviceMode = DEVICE_MODE_CONFIG;
    } else {
        Serial.println("Device: Normal mode");
    }

    const connectivity::ConnectivityOptions connOpts = buildConnectivityOptions();

    connectivity::ConnectivityEvents connEvents{};
    connEvents.onApiResponse = handleDayConfigApiResponse;
    connEvents.onModeChanged = [](connectivity::OperatingMode newMode) {
        Serial.printf("main - Connectivity mode changed -> %s\r\n", operatingModeName(newMode));
    };
    connEvents.onTimeSynced = [](uint64_t unixSec) {
        Serial.printf("main - Time synced: %llu\r\n", static_cast<unsigned long long>(unixSec));
    };

    if (!connectivityMgr.start(connOpts, std::move(connEvents))) {
        Serial.println("[E] main - Failed to start Connectivity (check certSignature / options)!");
    }

    light.start();
    if (deviceMode == DEVICE_MODE_NORMAL) {
        Serial.println("Reading Day config file...");
        Serial.printf("Day config:\r\n\tDLI: %d\r\n\tDS: %d\r\n\tDE: %d\r\n\tSSD: %d\r\n\tSRD: %d\r\n",
                      configs.getDli(), configs.getDs(), configs.getDe(), configs.getSsd(), configs.getSrd());
    } else {
        light.setIntensity(0);
    }

    configButtonTicker.attach(1, countButtonPressPeriod);
    digitalWrite(pinout_sys_led, HIGH);

    nextApiTalkMs = millis() + 10000UL; // Pierwsze zapytanie po ustabilizowaniu roli

    runConnectivity.store(true);
    xTaskCreatePinnedToCore(
        connectivityLoopTask,
        "conlp",
        8192,
        nullptr,
        5,
        nullptr,
        CON_LOOP_CORE
    );
}

void loop() {
    if (factoryResetRequested.load()) {
        performFactoryReset();
    }

    const uint32_t now = millis();

    if (deviceMode == DEVICE_MODE_CONFIG) {
        if ((now - lastLedChangeMs) >= CONFIG_LED_BLINK_MS) {
            ledState = (ledState == LOW) ? HIGH : LOW;
            digitalWrite(pinout_sys_led, ledState);
            lastLedChangeMs = now;
        }
        delay(10);
        return;
    }

    // Tryb normalny: sterowanie światłem i chłodzeniem
    const float intensity = configs.getSunIntensity(nowDayTime(), light.getIntensity());
    light.setIntensity(intensity);
    digitalWrite(pinout_fan, (intensity > 30.0f) ? HIGH : LOW);

    // Okresowe odpytanie backendu o konfigurację dnia
    if (static_cast<int32_t>(now - nextApiTalkMs) >= 0) {
        if (connectivityMgr.isReadyForApi()) {
            const float temp = InternalTempSensor_read();
            char payload[64]{};
            std::snprintf(payload, sizeof(payload), R"({"fv":%d,"t":%d})",
                          fw_version, static_cast<int>(temp));

            const uint16_t reqId = connectivityMgr.requestApiTalk(
                connectivity::HttpMethod::Post,
                "device/light/request-config",
                configs.getPicklock(),
                payload
            );

            if (reqId != 0) {
                Serial.printf("main - Requested API Talk (reqId=%u)\r\n", reqId);
                nextApiTalkMs = now + API_TALK_INTERVAL_MS;
            } else {
                nextApiTalkMs = now + API_RETRY_NOT_READY_MS;
            }
        } else {
            nextApiTalkMs = now + API_RETRY_NOT_READY_MS;
        }
    }

    delay(10);
}