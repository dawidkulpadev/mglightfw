//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_CONNECTIVITYPROTOCOL_H
#define MGLIGHTFW_CONNECTIVITYPROTOCOL_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace connectivity {

enum class MsgType : uint8_t {
    Unknown          = 0x00,

    // API proxy (Client <-> Server)
    ApiRequest       = 0x01,
    ApiResponse      = 0x02,

    // Synchronizacja czasu (Client <-> Server)
    NtpRequest       = 0x10,
    NtpResponse      = 0x11,

    // Konfiguracja / Onboarding (MobileApp <-> Device)
    ConfigGetRequest = 0x20,
    ConfigSetRequest = 0x21,
    ConfigResponse   = 0x22,
    WifiListNotify   = 0x23,
    RebootRequest    = 0x24,
    RebootAck        = 0x25,

    // Rezerwacja pod aktualizacje OTA (Client <-> Server)
    OtaChunkRequest  = 0x30,
    OtaChunkResponse = 0x31
};

enum class HttpMethod : uint8_t {
    Get    = 1,
    Post   = 2,
    Put    = 3,
    Delete = 4
};

enum class ApiError : uint8_t {
    Ok                = 0,
    NoWifi            = 1,
    HttpConnectFailed = 2,
    HttpRequestFailed = 3,
    ServerUnavailable = 4,
    Timeout           = 5,
    InvalidRequest    = 6,
    QueueFull         = 7,
    ResponseTooLarge  = 8
};

enum class ConfigKey : uint8_t {
    WifiSsid   = 0x01, // UTF-8 string
    WifiPsk    = 0x02, // UTF-8 string (write-only)
    Picklock   = 0x03, // UTF-8 string
    Timezone   = 0x04, // POSIX TZ string
    UserId     = 0x05, // int32_t LE (4 B)
    Role       = 0x06, // uint8_t ('A' = Auto, 'S' = Server, 'C' = Client)
    CertSign   = 0x07, // raw 64 B ECDSA P-256 signature (write-only)
    MacAddress = 0x08  // raw 6 B (read-only)
};

enum class ConfigStatus : uint8_t {
    Ok           = 0,
    UnknownKey   = 1,
    ReadOnly     = 2,
    WriteOnly    = 3,
    InvalidValue = 4,
    ApplyFailed  = 5
};

enum class OtaStatus : uint8_t {
    Ok           = 0,
    NotFound     = 1,
    Busy         = 2,
    Error        = 3,
    Unauthorized = 4
};

// ============================================================================
// Struktury wiadomości aplikacyjnych
// ============================================================================

struct ApiRequestMsg {
    uint16_t    requestId = 0; // Niezerowe ID zdefiniowane przez klienta
    HttpMethod  method    = HttpMethod::Get;
    std::string endpoint;      // np. "light/get.php"
    std::string picklock;
    std::string payload;       // query string dla GET lub JSON body dla POST/PUT
};

struct ApiResponseMsg {
    uint16_t    requestId  = 0;
    ApiError    error      = ApiError::Ok;
    uint16_t    httpStatus = 0; // 0 przy błędzie warstwy transportowej
    std::string body;
};

struct NtpResponseMsg {
    bool     synced      = false;
    uint64_t unixTimeSec = 0;
};

struct ConfigGetMsg {
    ConfigKey key = ConfigKey::WifiSsid;
};

struct ConfigSetMsg {
    ConfigKey            key = ConfigKey::WifiSsid;
    std::vector<uint8_t> value;
};

struct ConfigResponseMsg {
    ConfigKey            key    = ConfigKey::WifiSsid;
    ConfigStatus         status = ConfigStatus::Ok;
    std::vector<uint8_t> value; // Puste przy odpowiedzi na SET lub przy błędzie
};

struct WifiApEntry {
    std::string ssid;
    int8_t      rssi    = -127;
    bool        secured = true;
};

struct WifiListMsg {
    std::vector<WifiApEntry> networks;
};

struct RebootRequestMsg {
    uint16_t delayMs = 2000;
};

struct RebootAckMsg {
    uint8_t status = 0; // 0 = zaplanowano restart
};

struct OtaChunkRequestMsg {
    uint32_t fwId   = 0;
    uint32_t offset = 0;
    uint16_t reqLen = 0;
};

struct OtaChunkResponseMsg {
    uint32_t             fwId      = 0;
    uint32_t             offset    = 0;
    OtaStatus            status    = OtaStatus::Ok;
    uint16_t             backoffMs = 0;
    std::vector<uint8_t> data;
};

// ============================================================================
// Koder / dekoder protokołu
// ============================================================================

class ConnectivityProtocol {
public:
    static constexpr uint8_t PROTO_VERSION         = 1;
    static constexpr size_t  HEADER_LEN            = 2;    // [ver:1][type:1]
    static constexpr size_t  MAX_PACKET_SIZE       = 4000; // Zapas poniżej 4096 B (Framer) - 20 B (AES-GCM)
    static constexpr size_t  MAX_API_BODY_LEN      = 3900;
    static constexpr size_t  MAX_SHORT_STR_LEN     = 255;
    static constexpr size_t  MAX_WIFI_LIST_ENTRIES = 32;
    static constexpr uint16_t MAX_OTA_CHUNK_DATA_LEN = 2048;

    static bool peekType(const uint8_t* data, size_t len, MsgType& outType);

    static bool encodeApiRequest(const ApiRequestMsg& msg, std::vector<uint8_t>& out);
    static bool decodeApiRequest(const uint8_t* data, size_t len, ApiRequestMsg& out);

    static bool encodeApiResponse(const ApiResponseMsg& msg, std::vector<uint8_t>& out);
    static bool decodeApiResponse(const uint8_t* data, size_t len, ApiResponseMsg& out);

    static bool encodeNtpRequest(std::vector<uint8_t>& out);
    static bool decodeNtpRequest(const uint8_t* data, size_t len);

    static bool encodeNtpResponse(const NtpResponseMsg& msg, std::vector<uint8_t>& out);
    static bool decodeNtpResponse(const uint8_t* data, size_t len, NtpResponseMsg& out);

    static bool encodeConfigGet(const ConfigGetMsg& msg, std::vector<uint8_t>& out);
    static bool decodeConfigGet(const uint8_t* data, size_t len, ConfigGetMsg& out);

    static bool encodeConfigSet(const ConfigSetMsg& msg, std::vector<uint8_t>& out);
    static bool decodeConfigSet(const uint8_t* data, size_t len, ConfigSetMsg& out);

    static bool encodeConfigResponse(const ConfigResponseMsg& msg, std::vector<uint8_t>& out);
    static bool decodeConfigResponse(const uint8_t* data, size_t len, ConfigResponseMsg& out);

    static bool encodeWifiList(const WifiListMsg& msg, std::vector<uint8_t>& out);
    static bool decodeWifiList(const uint8_t* data, size_t len, WifiListMsg& out);

    static bool encodeRebootRequest(const RebootRequestMsg& msg, std::vector<uint8_t>& out);
    static bool decodeRebootRequest(const uint8_t* data, size_t len, RebootRequestMsg& out);

    static bool encodeRebootAck(const RebootAckMsg& msg, std::vector<uint8_t>& out);
    static bool decodeRebootAck(const uint8_t* data, size_t len, RebootAckMsg& out);

    static bool encodeOtaChunkRequest(const OtaChunkRequestMsg& msg, std::vector<uint8_t>& out);
    static bool decodeOtaChunkRequest(const uint8_t* data, size_t len, OtaChunkRequestMsg& out);

    static bool encodeOtaChunkResponse(const OtaChunkResponseMsg& msg, std::vector<uint8_t>& out);
    static bool decodeOtaChunkResponse(const uint8_t* data, size_t len, OtaChunkResponseMsg& out);

    static std::vector<uint8_t> stringToBytes(const std::string& str);
    static std::string bytesToString(const std::vector<uint8_t>& bytes);
    static std::vector<uint8_t> int32ToBytes(int32_t val);
    static bool bytesToInt32(const std::vector<uint8_t>& bytes, int32_t& outVal);

    static bool charToHttpMethod(char c, HttpMethod& outMethod);
    static char httpMethodToChar(HttpMethod method);
};

} // namespace connectivity

#endif //MGLIGHTFW_CONNECTIVITYPROTOCOL_H
