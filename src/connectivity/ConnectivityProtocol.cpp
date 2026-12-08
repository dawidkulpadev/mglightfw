//
// Created by dkulpa on 29.11.2026.
//

#include "ConnectivityProtocol.h"

#include <cstring>

namespace connectivity {

namespace {

class ByteWriter {
public:
    explicit ByteWriter(std::vector<uint8_t>& buf, size_t maxSize)
        : buf_(buf), maxSize_(maxSize) {
        buf_.clear();
    }

    bool writeU8(uint8_t v) {
        if (!canAppend(1)) {
            return false;
        }
        buf_.push_back(v);
        return true;
    }

    bool writeI8(int8_t v) {
        return writeU8(static_cast<uint8_t>(v));
    }

    bool writeLe16(uint16_t v) {
        if (!canAppend(2)) {
            return false;
        }
        buf_.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        return true;
    }

    bool writeLe32(uint32_t v) {
        if (!canAppend(4)) {
            return false;
        }
        buf_.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        return true;
    }

    bool writeLe64(uint64_t v) {
        if (!canAppend(8)) {
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
        return true;
    }

    bool writeRaw(const uint8_t* data, size_t len) {
        if (len == 0) {
            return true;
        }
        if (data == nullptr || !canAppend(len)) {
            return false;
        }
        buf_.insert(buf_.end(), data, data + len);
        return true;
    }

    bool writeStr8(const std::string& s) {
        if (s.size() > ConnectivityProtocol::MAX_SHORT_STR_LEN) {
            return false;
        }
        return writeU8(static_cast<uint8_t>(s.size())) &&
               writeRaw(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }

    bool writeStr16(const std::string& s) {
        if (s.size() > 0xFFFFu) {
            return false;
        }
        return writeLe16(static_cast<uint16_t>(s.size())) &&
               writeRaw(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }

    bool writeBytes16(const std::vector<uint8_t>& data) {
        if (data.size() > 0xFFFFu) {
            return false;
        }
        return writeLe16(static_cast<uint16_t>(data.size())) &&
               writeRaw(data.data(), data.size());
    }

    bool writeHeader(MsgType type) {
        return writeU8(ConnectivityProtocol::PROTO_VERSION) &&
               writeU8(static_cast<uint8_t>(type));
    }

private:
    bool canAppend(size_t n) const {
        return n <= (maxSize_ - buf_.size());
    }

    std::vector<uint8_t>& buf_;
    size_t                maxSize_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t len)
        : data_(data), len_(len), pos_(0) {}

    size_t remaining() const {
        return len_ - pos_;
    }

    bool eof() const {
        return pos_ == len_;
    }

    bool readU8(uint8_t& out) {
        if (remaining() < 1) {
            return false;
        }
        out = data_[pos_++];
        return true;
    }

    bool readI8(int8_t& out) {
        uint8_t raw = 0;
        if (!readU8(raw)) {
            return false;
        }
        out = static_cast<int8_t>(raw);
        return true;
    }

    bool readLe16(uint16_t& out) {
        if (remaining() < 2) {
            return false;
        }
        out = static_cast<uint16_t>(static_cast<uint16_t>(data_[pos_]) |
                                    (static_cast<uint16_t>(data_[pos_ + 1]) << 8));
        pos_ += 2;
        return true;
    }

    bool readLe32(uint32_t& out) {
        if (remaining() < 4) {
            return false;
        }
        out = static_cast<uint32_t>(data_[pos_]) |
              (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
              (static_cast<uint32_t>(data_[pos_ + 2]) << 16) |
              (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
        pos_ += 4;
        return true;
    }

    bool readLe64(uint64_t& out) {
        if (remaining() < 8) {
            return false;
        }
        uint64_t val = 0;
        for (int i = 0; i < 8; ++i) {
            val |= (static_cast<uint64_t>(data_[pos_ + i]) << (i * 8));
        }
        pos_ += 8;
        out = val;
        return true;
    }

    bool readStr8(std::string& out) {
        uint8_t len = 0;
        if (!readU8(len) || remaining() < len) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    bool readStr16(std::string& out) {
        uint16_t len = 0;
        if (!readLe16(len) || remaining() < len) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    bool readBytes16(std::vector<uint8_t>& out) {
        uint16_t len = 0;
        if (!readLe16(len) || remaining() < len) {
            return false;
        }
        out.assign(data_ + pos_, data_ + pos_ + len);
        pos_ += len;
        return true;
    }

    bool expectHeader(MsgType expectedType) {
        uint8_t ver = 0;
        uint8_t rawType = 0;
        if (!readU8(ver) || !readU8(rawType)) {
            return false;
        }
        return ver == ConnectivityProtocol::PROTO_VERSION &&
               rawType == static_cast<uint8_t>(expectedType);
    }

private:
    const uint8_t* data_;
    size_t         len_;
    size_t         pos_;
};

bool isValidMsgType(uint8_t raw) {
    switch (static_cast<MsgType>(raw)) {
        case MsgType::ApiRequest:
        case MsgType::ApiResponse:
        case MsgType::NtpRequest:
        case MsgType::NtpResponse:
        case MsgType::ConfigGetRequest:
        case MsgType::ConfigSetRequest:
        case MsgType::ConfigResponse:
        case MsgType::WifiListNotify:
        case MsgType::RebootRequest:
        case MsgType::RebootAck:
        case MsgType::OtaChunkRequest:
        case MsgType::OtaChunkResponse:
            return true;
        default:
            return false;
    }
}

bool isValidHttpMethod(uint8_t raw) {
    return raw >= static_cast<uint8_t>(HttpMethod::Get) &&
           raw <= static_cast<uint8_t>(HttpMethod::Delete);
}

bool isValidApiError(uint8_t raw) {
    return raw <= static_cast<uint8_t>(ApiError::ResponseTooLarge);
}

bool isValidConfigKey(uint8_t raw) {
    return raw >= static_cast<uint8_t>(ConfigKey::WifiSsid) &&
           raw <= static_cast<uint8_t>(ConfigKey::MacAddress);
}

bool isValidConfigStatus(uint8_t raw) {
    return raw <= static_cast<uint8_t>(ConfigStatus::ApplyFailed);
}

bool isValidOtaStatus(uint8_t raw) {
    return raw <= static_cast<uint8_t>(OtaStatus::Unauthorized);
}

} // namespace

// ============================================================================
// Nagłówek
// ============================================================================

bool ConnectivityProtocol::peekType(const uint8_t* data, size_t len, MsgType& outType) {
    outType = MsgType::Unknown;
    if (data == nullptr || len < HEADER_LEN || len > MAX_PACKET_SIZE) {
        return false;
    }
    if (data[0] != PROTO_VERSION || !isValidMsgType(data[1])) {
        return false;
    }
    outType = static_cast<MsgType>(data[1]);
    return true;
}

// ============================================================================
// API Request / Response
// ============================================================================

bool ConnectivityProtocol::encodeApiRequest(const ApiRequestMsg& msg, std::vector<uint8_t>& out) {
    if (msg.requestId == 0 || msg.endpoint.empty() ||
        !isValidHttpMethod(static_cast<uint8_t>(msg.method))) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::ApiRequest) &&
                    w.writeLe16(msg.requestId) &&
                    w.writeU8(static_cast<uint8_t>(msg.method)) &&
                    w.writeStr8(msg.endpoint) &&
                    w.writeStr8(msg.picklock) &&
                    w.writeStr16(msg.payload);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeApiRequest(const uint8_t* data, size_t len, ApiRequestMsg& out) {
    out = ApiRequestMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawMethod = 0;

    const bool ok = r.expectHeader(MsgType::ApiRequest) &&
                    r.readLe16(out.requestId) &&
                    r.readU8(rawMethod) &&
                    isValidHttpMethod(rawMethod) &&
                    r.readStr8(out.endpoint) &&
                    r.readStr8(out.picklock) &&
                    r.readStr16(out.payload) &&
                    r.eof() &&
                    out.requestId != 0 &&
                    !out.endpoint.empty();

    if (!ok) {
        out = ApiRequestMsg{};
        return false;
    }

    out.method = static_cast<HttpMethod>(rawMethod);
    return true;
}

bool ConnectivityProtocol::encodeApiResponse(const ApiResponseMsg& msg, std::vector<uint8_t>& out) {
    if (!isValidApiError(static_cast<uint8_t>(msg.error)) || msg.body.size() > MAX_API_BODY_LEN) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::ApiResponse) &&
                    w.writeLe16(msg.requestId) &&
                    w.writeU8(static_cast<uint8_t>(msg.error)) &&
                    w.writeLe16(msg.httpStatus) &&
                    w.writeStr16(msg.body);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeApiResponse(const uint8_t* data, size_t len, ApiResponseMsg& out) {
    out = ApiResponseMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawErr = 0;

    const bool ok = r.expectHeader(MsgType::ApiResponse) &&
                    r.readLe16(out.requestId) &&
                    r.readU8(rawErr) &&
                    isValidApiError(rawErr) &&
                    r.readLe16(out.httpStatus) &&
                    r.readStr16(out.body) &&
                    r.eof();

    if (!ok) {
        out = ApiResponseMsg{};
        return false;
    }

    out.error = static_cast<ApiError>(rawErr);
    return true;
}

// ============================================================================
// NTP
// ============================================================================

bool ConnectivityProtocol::encodeNtpRequest(std::vector<uint8_t>& out) {
    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::NtpRequest);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeNtpRequest(const uint8_t* data, size_t len) {
    if (data == nullptr || len != HEADER_LEN) {
        return false;
    }
    ByteReader r(data, len);
    return r.expectHeader(MsgType::NtpRequest) && r.eof();
}

bool ConnectivityProtocol::encodeNtpResponse(const NtpResponseMsg& msg, std::vector<uint8_t>& out) {
    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::NtpResponse) &&
                    w.writeU8(msg.synced ? 1u : 0u) &&
                    w.writeLe64(msg.unixTimeSec);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeNtpResponse(const uint8_t* data, size_t len, NtpResponseMsg& out) {
    out = NtpResponseMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t syncedByte = 0;

    const bool ok = r.expectHeader(MsgType::NtpResponse) &&
                    r.readU8(syncedByte) &&
                    (syncedByte == 0u || syncedByte == 1u) &&
                    r.readLe64(out.unixTimeSec) &&
                    r.eof();

    if (!ok) {
        out = NtpResponseMsg{};
        return false;
    }

    out.synced = (syncedByte == 1u);
    return true;
}

// ============================================================================
// Config / Onboarding
// ============================================================================

bool ConnectivityProtocol::encodeConfigGet(const ConfigGetMsg& msg, std::vector<uint8_t>& out) {
    if (!isValidConfigKey(static_cast<uint8_t>(msg.key))) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::ConfigGetRequest) &&
                    w.writeU8(static_cast<uint8_t>(msg.key));
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeConfigGet(const uint8_t* data, size_t len, ConfigGetMsg& out) {
    out = ConfigGetMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawKey = 0;

    const bool ok = r.expectHeader(MsgType::ConfigGetRequest) &&
                    r.readU8(rawKey) &&
                    isValidConfigKey(rawKey) &&
                    r.eof();

    if (!ok) {
        return false;
    }

    out.key = static_cast<ConfigKey>(rawKey);
    return true;
}

bool ConnectivityProtocol::encodeConfigSet(const ConfigSetMsg& msg, std::vector<uint8_t>& out) {
    if (!isValidConfigKey(static_cast<uint8_t>(msg.key))) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::ConfigSetRequest) &&
                    w.writeU8(static_cast<uint8_t>(msg.key)) &&
                    w.writeBytes16(msg.value);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeConfigSet(const uint8_t* data, size_t len, ConfigSetMsg& out) {
    out = ConfigSetMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawKey = 0;

    const bool ok = r.expectHeader(MsgType::ConfigSetRequest) &&
                    r.readU8(rawKey) &&
                    isValidConfigKey(rawKey) &&
                    r.readBytes16(out.value) &&
                    r.eof();

    if (!ok) {
        out = ConfigSetMsg{};
        return false;
    }

    out.key = static_cast<ConfigKey>(rawKey);
    return true;
}

bool ConnectivityProtocol::encodeConfigResponse(const ConfigResponseMsg& msg, std::vector<uint8_t>& out) {
    if (!isValidConfigKey(static_cast<uint8_t>(msg.key)) ||
        !isValidConfigStatus(static_cast<uint8_t>(msg.status))) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::ConfigResponse) &&
                    w.writeU8(static_cast<uint8_t>(msg.key)) &&
                    w.writeU8(static_cast<uint8_t>(msg.status)) &&
                    w.writeBytes16(msg.value);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeConfigResponse(const uint8_t* data, size_t len, ConfigResponseMsg& out) {
    out = ConfigResponseMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawKey = 0;
    uint8_t rawStatus = 0;

    const bool ok = r.expectHeader(MsgType::ConfigResponse) &&
                    r.readU8(rawKey) &&
                    isValidConfigKey(rawKey) &&
                    r.readU8(rawStatus) &&
                    isValidConfigStatus(rawStatus) &&
                    r.readBytes16(out.value) &&
                    r.eof();

    if (!ok) {
        out = ConfigResponseMsg{};
        return false;
    }

    out.key = static_cast<ConfigKey>(rawKey);
    out.status = static_cast<ConfigStatus>(rawStatus);
    return true;
}

bool ConnectivityProtocol::encodeWifiList(const WifiListMsg& msg, std::vector<uint8_t>& out) {
    if (msg.networks.size() > MAX_WIFI_LIST_ENTRIES) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    if (!w.writeHeader(MsgType::WifiListNotify) ||
        !w.writeU8(static_cast<uint8_t>(msg.networks.size()))) {
        out.clear();
        return false;
    }

    for (const auto& ap : msg.networks) {
        if (!w.writeI8(ap.rssi) ||
            !w.writeU8(ap.secured ? 1u : 0u) ||
            !w.writeStr8(ap.ssid)) {
            out.clear();
            return false;
        }
    }

    return true;
}

bool ConnectivityProtocol::decodeWifiList(const uint8_t* data, size_t len, WifiListMsg& out) {
    out = WifiListMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t count = 0;

    if (!r.expectHeader(MsgType::WifiListNotify) ||
        !r.readU8(count) ||
        count > MAX_WIFI_LIST_ENTRIES) {
        return false;
    }

    out.networks.reserve(count);
    for (uint8_t i = 0; i < count; ++i) {
        WifiApEntry ap{};
        uint8_t secByte = 0;
        if (!r.readI8(ap.rssi) ||
            !r.readU8(secByte) ||
            (secByte != 0u && secByte != 1u) ||
            !r.readStr8(ap.ssid)) {
            out = WifiListMsg{};
            return false;
        }
        ap.secured = (secByte == 1u);
        out.networks.push_back(std::move(ap));
    }

    if (!r.eof()) {
        out = WifiListMsg{};
        return false;
    }

    return true;
}

bool ConnectivityProtocol::encodeRebootRequest(const RebootRequestMsg& msg, std::vector<uint8_t>& out) {
    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::RebootRequest) &&
                    w.writeLe16(msg.delayMs);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeRebootRequest(const uint8_t* data, size_t len, RebootRequestMsg& out) {
    out = RebootRequestMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    const bool ok = r.expectHeader(MsgType::RebootRequest) &&
                    r.readLe16(out.delayMs) &&
                    r.eof();
    if (!ok) {
        out = RebootRequestMsg{};
    }
    return ok;
}

bool ConnectivityProtocol::encodeRebootAck(const RebootAckMsg& msg, std::vector<uint8_t>& out) {
    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::RebootAck) &&
                    w.writeU8(msg.status);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeRebootAck(const uint8_t* data, size_t len, RebootAckMsg& out) {
    out = RebootAckMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    const bool ok = r.expectHeader(MsgType::RebootAck) &&
                    r.readU8(out.status) &&
                    r.eof();
    if (!ok) {
        out = RebootAckMsg{};
    }
    return ok;
}

// ============================================================================
// OTA
// ============================================================================

bool ConnectivityProtocol::encodeOtaChunkRequest(const OtaChunkRequestMsg& msg, std::vector<uint8_t>& out) {
    if (msg.fwId == 0 || msg.reqLen == 0 || msg.reqLen > MAX_OTA_CHUNK_DATA_LEN) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::OtaChunkRequest) &&
                    w.writeLe32(msg.fwId) &&
                    w.writeLe32(msg.offset) &&
                    w.writeLe16(msg.reqLen);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeOtaChunkRequest(const uint8_t* data, size_t len, OtaChunkRequestMsg& out) {
    out = OtaChunkRequestMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    const bool ok = r.expectHeader(MsgType::OtaChunkRequest) &&
                    r.readLe32(out.fwId) &&
                    r.readLe32(out.offset) &&
                    r.readLe16(out.reqLen) &&
                    r.eof() &&
                    out.fwId != 0 &&
                    out.reqLen > 0 &&
                    out.reqLen <= MAX_OTA_CHUNK_DATA_LEN;
    if (!ok) {
        out = OtaChunkRequestMsg{};
    }
    return ok;
}

bool ConnectivityProtocol::encodeOtaChunkResponse(const OtaChunkResponseMsg& msg, std::vector<uint8_t>& out) {
    if (!isValidOtaStatus(static_cast<uint8_t>(msg.status)) ||
        msg.data.size() > MAX_OTA_CHUNK_DATA_LEN) {
        out.clear();
        return false;
    }

    ByteWriter w(out, MAX_PACKET_SIZE);
    const bool ok = w.writeHeader(MsgType::OtaChunkResponse) &&
                    w.writeLe32(msg.fwId) &&
                    w.writeLe32(msg.offset) &&
                    w.writeU8(static_cast<uint8_t>(msg.status)) &&
                    w.writeLe16(msg.backoffMs) &&
                    w.writeBytes16(msg.data);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool ConnectivityProtocol::decodeOtaChunkResponse(const uint8_t* data, size_t len, OtaChunkResponseMsg& out) {
    out = OtaChunkResponseMsg{};
    if (data == nullptr || len > MAX_PACKET_SIZE) {
        return false;
    }

    ByteReader r(data, len);
    uint8_t rawStatus = 0;

    const bool ok = r.expectHeader(MsgType::OtaChunkResponse) &&
                    r.readLe32(out.fwId) &&
                    r.readLe32(out.offset) &&
                    r.readU8(rawStatus) &&
                    isValidOtaStatus(rawStatus) &&
                    r.readLe16(out.backoffMs) &&
                    r.readBytes16(out.data) &&
                    r.eof() &&
                    out.data.size() <= MAX_OTA_CHUNK_DATA_LEN;

    if (!ok) {
        out = OtaChunkResponseMsg{};
        return false;
    }

    out.status = static_cast<OtaStatus>(rawStatus);
    return true;
}

// ============================================================================
// Pomocnicze konwersje
// ============================================================================

std::vector<uint8_t> ConnectivityProtocol::stringToBytes(const std::string& str) {
    return std::vector<uint8_t>(
        reinterpret_cast<const uint8_t*>(str.data()),
        reinterpret_cast<const uint8_t*>(str.data()) + str.size()
    );
}

std::string ConnectivityProtocol::bytesToString(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::vector<uint8_t> ConnectivityProtocol::int32ToBytes(int32_t val) {
    const uint32_t u = static_cast<uint32_t>(val);
    return {
        static_cast<uint8_t>(u & 0xFFu),
        static_cast<uint8_t>((u >> 8) & 0xFFu),
        static_cast<uint8_t>((u >> 16) & 0xFFu),
        static_cast<uint8_t>((u >> 24) & 0xFFu)
    };
}

bool ConnectivityProtocol::bytesToInt32(const std::vector<uint8_t>& bytes, int32_t& outVal) {
    if (bytes.size() != 4) {
        return false;
    }
    const uint32_t u = static_cast<uint32_t>(bytes[0]) |
                       (static_cast<uint32_t>(bytes[1]) << 8) |
                       (static_cast<uint32_t>(bytes[2]) << 16) |
                       (static_cast<uint32_t>(bytes[3]) << 24);
    outVal = static_cast<int32_t>(u);
    return true;
}

bool ConnectivityProtocol::charToHttpMethod(char c, HttpMethod& outMethod) {
    switch (c) {
        case 'G': outMethod = HttpMethod::Get;    return true;
        case 'P': outMethod = HttpMethod::Post;   return true;
        case 'U': outMethod = HttpMethod::Put;    return true;
        case 'D': outMethod = HttpMethod::Delete; return true;
        default:  return false;
    }
}

char ConnectivityProtocol::httpMethodToChar(HttpMethod method) {
    switch (method) {
        case HttpMethod::Get:    return 'G';
        case HttpMethod::Post:   return 'P';
        case HttpMethod::Put:    return 'U';
        case HttpMethod::Delete: return 'D';
    }
    return '?';
}

} // namespace connectivity