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

    SCENARIUSZ:
    Użytkownik ma 5 urządzeń do sterowania światłem i 2 sensory parametrów powietrza. Kupił je jednocześnie i teraz
    chce wszystko połączyć. Podłącza do zasilania pierwsze urządzenie sterowania światłem. Urządzenie jest uruchamiane
    po raz pierwszy więc wchodzi w tryb konfiguracji. W tym trybie staje się serwerem BLELN i
    oczekuje na połączenie z aplikacją na telefonie. Użytkownik otwiera aplikacje, klika "szukaj urządzeń" i aplikacja
    rozpoczyna automatyczne wyszukiwanie urządzeń MG i po znalezieniu oczekującego serwera BLELN urządzenia sterowania
    światłem łączy się z nim i pobiera aktualne parametry zapisane w urządzeniu (na razie puste - parametry: WiFi SSID,
    WiFi PSK, Picklock, Timezone, UserId, Rola, MacAddress). W tym momencie użytkownik wprowadza informacje o swojej sieci
    domowej WIFI (hasło i ssid) (to jest ułatwione poprzez zgłaszanie przez urządzenie sterowania światłem sieci wifi które widzi),
    nadaje nazwę urządzenia (tylko zapisana w bazie backend), gdzie urządzenie będzie pracować (to również tylko na potrzeby bazy
    danych backend), sterfę czasową w której będzie urządzenie pracować oraz może zdefiniować czy urządzenie będzie zawsze
    pracować jako serwer BLELN czy będzie działać w trybie automatycznym (czyli jest serwerem jeżeli nie widzi innego
    serwera w zasięgu, a w przeciwnym przypadku będzie pracować w roli klienta BLELN). Po wpisaniu tych parametrów przez
    użytkownika klika on "Zarejestruj", a wtedy telefon łączy się z backendem gdzie generowany jest certSign (???),
    urządzenie jest wtedy też przypisywane do użytkownika w bazie danych i telefon odsyła wygenerowany certSign do
    urządzenia sterowania światłem i pozostałe dane (WiFi SSID, WiFi psk, picklock, timezone, role, userId). Na tym
    rejestracja urządzenia się kończy i jest ono teraz przypisane do konta użytkownika i urządzenie rozpoczyna normalną
    pracę nie w trybie konfiguracji. Teraz nasz użytkownik rejestruje pozostałe urządzenia sterowania światłem w ten samo sposób.
    Urządzenia parametrów powietrza rejestruje się w ten sposób z tą różnicą że nie przyjmują informacji o sieci WiFi (bo nie łączą
    się z nią) oraz o roli.

    Teraz użytkownik ma zarejestrowane wszystkie urządzenia które włączaja już teraz w jednym momencie.
    Lampy rozpoczynają szukanie serwerów BLELN. Ponieważ wszystkie uruchomiły się jednocześnie to nie znajdują żadnego serwera
    i tu istnieje jakiś mechanizm zabezpieczający przed przejściem wszystkich na raz w stan serwera. Tylko jeden przechodzi w stan serwera,
    a reszta w stan klienta. Od tego momentu sterowniki lamp które są w trybie klienta co jakieś 10min szukają serwera BLELN i łączą się
    z nim żeby pobrać za jego pośrednictwem dane konfiguracyjne świecenia lampą. Podobnie
    sensory parametrów powietrza raz na jakiś czas szukają serwera BLELN żeby wysłać na serwer parametry powietrza. Każde połączenie
    z serwerem zapisuje też w bazie danych że dane urządzenie się łączyło i nadal działa (taka detekcja ewentualnego zawieszenia/uszkodzenia
    urządzenia). Jeżeli z jakiegoś powodu urządzenie sterowania lampą w trybie serwera się wyłączy i inne lampy klienckie nie znajdą serwera
    to jedna z lamp klienckich staje się automatycznie serwerem. Ponieważ urządzenia klienckie nie mają dostępu do internetu to synchronizują
    swój czas przez odpowiedni mechanizm protokołu komunikacji BLELN.

    Pewnego dnia na serwerze pojawia się nowa wersja oprogramowania dla urządzeń lamp. Urządzenia użytkownika są w starszej
    wersji więc użytkownik widzi w aplikacji informację o możliwości aktualizacji. Użytkownik może zdecydować w którym momencie zezwolić na aktualizację.
    W nocy nasz użytkownik decyduje że to ten moment. W aplikacji przy każdej z lamp klika "Aktualizuj". Powoduje to zapisanie na serwerze flagi zezwalającej na aktualizację.
    Przy następnej komunikacji urządzenia sterowania lampą z serwerem, urządzenie sterowania otrzymuje w odpowiedzi flagę pozwalającą na aktualizacje.
    W odpowiedzi na to urządzenie przeprowadza aktualizację swojego softu. Taka procedura ma też zastosowanie do innych urządzeń systemu które będą otrzymywały
    nowe wersje oprogramowania.
*/
#include <Arduino.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <Ticker.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "DeviceConfig.h"
#include "InternalTempSensor.h"
#include "PWMLed.h"
#include "caCertsBundle.h"
#include "config.h"
#include "connectivity/Connectivity.h"

#include "ota/OtaManager.h"

namespace {

constexpr uint8_t  PRODUCT_GENERATION            = 2;
constexpr uint32_t API_TALK_INTERVAL_MS          = 10UL * 60UL * 1000UL; // 10 min (zgodnie ze scenariuszem)
constexpr uint32_t API_RETRY_NOT_READY_MS        = 5UL * 1000UL;
constexpr uint32_t API_RETRY_ON_ERROR_MS         = 20UL * 1000UL;        // Szybkie ponowienie po błędzie / zmianie serwera
constexpr uint32_t CONFIG_LED_BLINK_MS           = 250UL;
constexpr uint32_t STACK_LOG_INTERVAL_MS         = 10000UL;

constexpr int      FACTORY_RESET_HOLD_SEC        = 6; // Przycisk trzymany > 5 s
constexpr int      FACTORY_RESET_BLINKS_CNT      = 6;
constexpr uint32_t FACTORY_RESET_BLINKS_INTERVAL = 200;

constexpr BaseType_t CON_LOOP_CORE = (portNUM_PROCESSORS > 1) ? 1 : 0;

class ScopedMutex {
public:
    ScopedMutex(SemaphoreHandle_t mtx, TickType_t timeout = pdMS_TO_TICKS(100))
        : mtx_(mtx) {
        if (mtx_ != nullptr) {
            locked_ = (xSemaphoreTake(mtx_, timeout) == pdTRUE);
        }
    }

    ~ScopedMutex() {
        if (locked_ && mtx_ != nullptr) {
            xSemaphoreGive(mtx_);
        }
    }

    bool locked() const { return locked_; }

    ScopedMutex(const ScopedMutex&) = delete;
    ScopedMutex& operator=(const ScopedMutex&) = delete;

private:
    SemaphoreHandle_t mtx_;
    bool              locked_ = false;
};

/**
 * Adapter łączący DeviceConfig z connectivity::IConfigStorage
 */
class DeviceConfigStorageAdapter : public connectivity::IConfigStorage {
public:
    DeviceConfigStorageAdapter(DeviceConfig& cfg, SemaphoreHandle_t& mtx)
        : cfg_(cfg), mtx_(mtx) {}

    std::string getWifiSsid() const override {
        ScopedMutex lock(mtx_);
        return lock.locked() ? cfg_.getSsid() : std::string{};
    }

    bool setWifiSsid(const std::string& ssid) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setSsid(ssid);
        return true;
    }

    bool setWifiPsk(const std::string& psk) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setPsk(psk);
        return true;
    }

    std::string getPicklock() const override {
        ScopedMutex lock(mtx_);
        return lock.locked() ? cfg_.getPicklock() : std::string{};
    }

    bool setPicklock(const std::string& picklock) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setPicklock(picklock);
        return true;
    }

    std::string getTimezone() const override {
        ScopedMutex lock(mtx_);
        return lock.locked() ? cfg_.getTimezone() : std::string{};
    }

    bool setTimezone(const std::string& tz) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setTimezone(tz);
        return true;
    }

    char getRole() const override {
        ScopedMutex lock(mtx_);
        return lock.locked() ? cfg_.getRole() : DEVICE_CONFIG_ROLE_AUTO;
    }

    bool setRole(char role) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setRole(role);
        return true;
    }

    bool setUserIdAndCertSign(int32_t userId,
                              const uint8_t certSign[bleln::BLELNCrypto::P256_SIG_LEN]) override {
        ScopedMutex lock(mtx_);
        if (!lock.locked()) return false;
        cfg_.setUid(std::to_string(userId));
        cfg_.setCertSign(certSign);
        return true;
    }

    bool commit() override {
        ScopedMutex lock(mtx_, pdMS_TO_TICKS(500));
        if (!lock.locked()) return false;
        cfg_.writeBaseConfig();
        cfg_.writeIdConfig();
        return true;
    }

private:
    DeviceConfig&      cfg_;
    SemaphoreHandle_t& mtx_;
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
        case connectivity::OperatingMode::SelfOta:      return "SelfOta";
    }
    return "Unknown";
}

} // namespace

// ============================================================================
// Obiekty globalne
// ============================================================================

int deviceMode = DEVICE_MODE_NORMAL;

SemaphoreHandle_t configsMtx = nullptr;
DeviceConfig configs;
DeviceConfigStorageAdapter configStorage(configs, configsMtx);
connectivity::Connectivity connectivityMgr;
PWMLed light(0, pinout_intensity, 200);

Ticker configButtonTicker;

std::atomic<bool> runConnectivity{false};
std::atomic<bool> connectivityTaskExited{true};
std::atomic<bool> factoryResetRequested{false};
std::atomic<bool> apiRetrySoon{false};

bool     waitButtonRelease = false;
int      btnPressCnt       = 0;
uint32_t lastLedChangeMs   = 0;
uint8_t  ledState          = LOW;
uint32_t nextApiTalkMs     = 0;

bool     appBootConfirmed = false;
uint32_t bootStartedMs    = 0;

// ============================================================================
// Funkcje pomocnicze
// ============================================================================

int nowDayTime() {
    struct tm timeinfo{};
    if (!getLocalTime(&timeinfo, 0)) {
        return -1;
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
    configButtonTicker.detach();
    runConnectivity.store(false);

    const uint32_t waitStart = millis();
    while (!connectivityTaskExited.load() && (millis() - waitStart) < 2000UL) {
        delay(10);
    }

    connectivityMgr.stop(true);
    light.setIntensity(0.0f);
    digitalWrite(pinout_fan, LOW);

    for (int i = 0; i < FACTORY_RESET_BLINKS_CNT; ++i) {
        digitalWrite(pinout_sys_led, LOW);
        delay(FACTORY_RESET_BLINKS_INTERVAL);
        digitalWrite(pinout_sys_led, HIGH);
        delay(FACTORY_RESET_BLINKS_INTERVAL);
    }

    {
        ScopedMutex lock(configsMtx, pdMS_TO_TICKS(500));
        configs.factoryReset();
    }
    esp_restart();
}

void countButtonPressPeriod() {
    const bool pressed = (digitalRead(pinout_switch) == LOW);

    if (waitButtonRelease) {
        if (!pressed) {
            waitButtonRelease = false;
        }
        btnPressCnt = 0;
        return;
    }

    if (pressed) {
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

    connectivityTaskExited.store(true);
    vTaskDelete(nullptr);
}

void handleDayConfigApiResponse(uint16_t /*requestId*/,
                                connectivity::ApiError err,
                                uint16_t httpCode,
                                const std::string& body) {
    if (err != connectivity::ApiError::Ok || httpCode != 200) {
        Serial.printf("main - API Talk failed (err=%u, http=%u): %s\r\n",
                      static_cast<unsigned>(err), httpCode, body.c_str());
        apiRetrySoon.store(true);
        return;
    }

    bool changed = false;
    int ds = 0, de = 0, ssd = 0, srd = 0, dli = 0;

    {
        ScopedMutex lock(configsMtx, pdMS_TO_TICKS(200));
        if (!lock.locked()) {
            Serial.println("[W] main - Could not lock configsMtx to apply day config");
            return;
        }

        int val = getUIntValue(body, "\"DLI\":");
        if (val >= 0 && val != configs.getDli()) { configs.setDli(val); changed = true; }

        val = getUIntValue(body, "\"DS\":");
        if (val >= 0 && val != configs.getDs())  { configs.setDs(val);  changed = true; }

        val = getUIntValue(body, "\"DE\":");
        if (val >= 0 && val != configs.getDe())  { configs.setDe(val);  changed = true; }

        val = getUIntValue(body, "\"SSD\":");
        if (val >= 0 && val != configs.getSsd()) { configs.setSsd(val); changed = true; }

        val = getUIntValue(body, "\"SRD\":");
        if (val >= 0 && val != configs.getSrd()) { configs.setSrd(val); changed = true; }

        const int ua = getUIntValue(body, "\"UA\":");
        if (ua == 1) {
            Serial.println("main - Update allowed (UA=1), notifying Connectivity");
            connectivityMgr.notifyUpdateAvailable();
        }

        ds  = configs.getDs();
        de  = configs.getDe();
        ssd = configs.getSsd();
        srd = configs.getSrd();
        dli = configs.getDli();

        if (changed) {
            configs.writeDayConfig();
        }
    }

    Serial.printf("main - Day config received | DS:%d DE:%d SSD:%d SRD:%d DLI:%d (changed=%d)\r\n",
                  ds, de, ssd, srd, dli, changed ? 1 : 0);
}

connectivity::ConnectivityOptions buildConnectivityOptions() {
    connectivity::ConnectivityOptions opts{};

    opts.configMode        = (deviceMode == DEVICE_MODE_CONFIG);
    opts.role              = connectivity::Connectivity::roleFromChar(configs.getRole());
    opts.bleDeviceName     = BLE_NAME;
    opts.httpServiceUuid   = BLELN_HTTP_REQUESTER_UUID;
    opts.configServiceUuid = BLELN_CONFIG_UUID;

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

    opts.verifySelfCert = true;

    opts.wifiSsid                    = configs.getSsid();
    opts.wifiPsk                     = configs.getPsk();
    opts.timezone                    = configs.getTimezone();
    opts.httpConfig.baseUrl          = api_url;
    opts.httpConfig.caCertBundle     = rootca_crt_bundle_start;
    opts.httpConfig.caCertBundleSize = rootca_crt_bundle_size;

    opts.configStorage  = &configStorage;
    opts.configWifiScan = true;

    opts.hwId        = static_cast<uint16_t>(hw_id);
    opts.fwVersion   = static_cast<uint32_t>(fw_version);
    opts.ownPicklock = configs.getPicklock();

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

    bool buttonPressedAtBoot = false;
    if (digitalRead(pinout_switch) == LOW) {
        delay(30);
        if (digitalRead(pinout_switch) == LOW) {
            buttonPressedAtBoot = true;
        }
    }

    Serial.begin(115200);
    Serial.println("");
    delay(1000);
    printHello();
    delay(2000);

    configsMtx = xSemaphoreCreateMutex();
    configs.loadConfig();

    if (buttonPressedAtBoot || parseUserId(configs.getUid()) == bleln::BLELNIdentity::UNASSIGNED_USER_ID) {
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

    connEvents.onOtaProgress = [](uint8_t percent) {
        Serial.printf("main - OTA progress: %u%%\r\n", static_cast<unsigned>(percent));
    };
    connEvents.onOtaCompleted = [](bool success, ota::OtaError err) {
        Serial.printf("main - OTA finished: success=%d, err=%u\r\n",
                      success ? 1 : 0, static_cast<unsigned>(err));
    };
    connEvents.onBeforeOtaReboot = []() {
        Serial.println("main - OTA ready, shutting down light & fan before reboot");
        light.setIntensity(0.0f);
        digitalWrite(pinout_fan, LOW);
    };

    bootStartedMs = millis();

    if (!connectivityMgr.start(connOpts, std::move(connEvents))) {
        Serial.println("[E] main - Failed to start Connectivity (check certSignature / options)!");
    }

    light.start();
    if (deviceMode == DEVICE_MODE_NORMAL) {
        Serial.println("Reading Day config file...");
        Serial.printf("Day config:\r\n\tDLI: %d\r\n\tDS: %d\r\n\tDE: %d\r\n\tSSD: %d\r\n\tSRD: %d\r\n",
                      configs.getDli(), configs.getDs(), configs.getDe(), configs.getSsd(), configs.getSrd());
    } else {
        light.setIntensity(0.0f);
    }

    waitButtonRelease = (digitalRead(pinout_switch) == LOW);
    configButtonTicker.attach(1, countButtonPressPeriod);
    digitalWrite(pinout_sys_led, HIGH);

    nextApiTalkMs = millis() + 10000UL;

    runConnectivity.store(true);
    connectivityTaskExited.store(false);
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

    if (!appBootConfirmed && (millis() - bootStartedMs) >= 15000UL) {
        appBootConfirmed = true;
        if (ota::OtaManager::confirmRunningAppIfPending()) {
            Serial.println("main - Running firmware confirmed (rollback cancelled)");
        }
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

    if (connectivityMgr.isTimeSynced()) {
        const int dayTime = nowDayTime();
        if (dayTime >= 0) {
            float intensity = 0.0f;
            {
                ScopedMutex lock(configsMtx, pdMS_TO_TICKS(20));
                if (lock.locked()) {
                    intensity = configs.getSunIntensity(static_cast<uint32_t>(dayTime), light.getIntensity());
                }
            }
            light.setIntensity(intensity);
            digitalWrite(pinout_fan, (intensity > 30.0f) ? HIGH : LOW);
        }
    } else {
        light.setIntensity(0.0f);
        digitalWrite(pinout_fan, LOW);
    }

    if (apiRetrySoon.exchange(false)) {
        nextApiTalkMs = now + API_RETRY_ON_ERROR_MS;
    }

    if (static_cast<int32_t>(now - nextApiTalkMs) >= 0) {
        if (connectivityMgr.isReadyForApi()) {
            const float temp = InternalTempSensor_read();
            char payload[64]{};
            std::snprintf(payload, sizeof(payload), R"({"fv":%d,"t":%d})",
                          fw_version, static_cast<int>(temp));

            std::string picklock;
            {
                ScopedMutex lock(configsMtx, pdMS_TO_TICKS(50));
                if (lock.locked()) {
                    picklock = configs.getPicklock();
                }
            }

            const uint16_t reqId = connectivityMgr.requestApiTalk(
                connectivity::HttpMethod::Post,
                "device/light/request-config",
                picklock,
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