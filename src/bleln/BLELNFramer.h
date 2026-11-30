//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNFRAMER_H
#define MGLIGHTFW_BLELNFRAMER_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace bleln {

enum class DeframeStatus : uint8_t {
    Incomplete, // Poprawny fragment przyjęty, oczekiwanie na kolejne
    Complete,   // Złożono pełną wiadomość (wynik w outMessage)
    TimedOut,   // Przekroczono czas składania wiadomości (bufor wyczyszczony)
    Error       // Błędny nagłówek, kolejność, msgId lub przekroczony limit rozmiaru (bufor wyczyszczony)
};

class BLELNFramer {
public:
    static constexpr uint8_t  FLAG_FIRST               = 0x80u;
    static constexpr uint8_t  FLAG_LAST                = 0x40u;
    static constexpr uint8_t  MSG_ID_MASK              = 0x3Fu;

    static constexpr size_t   HEADER_LEN               = 2; // [ctrl:1][seq:1]
    static constexpr size_t   MULTI_FIRST_HEADER_LEN   = 4; // [ctrl:1][seq:1][totalLenLE:2]
    static constexpr size_t   ATT_OVERHEAD_LEN         = 3; // ATT opcode(1) + handle(2)
    static constexpr size_t   MIN_CHUNK_BYTES          = 8;
    static constexpr size_t   MAX_CHUNKS               = 256;

    static constexpr size_t   DEFAULT_MAX_CONTROL_MSG  = 512;
    static constexpr size_t   DEFAULT_MAX_DATA_MSG     = 4096;
    static constexpr uint32_t DEFAULT_TIMEOUT_MS       = 3000;

    using ChunkCallback = std::function<bool(const uint8_t* chunkData, size_t chunkLen)>;

    explicit BLELNFramer(size_t maxMessageSize = DEFAULT_MAX_DATA_MSG);

    static size_t maxChunkBytesFromMtu(uint16_t attMtu);

    static size_t calculateChunkCount(size_t payloadLen, size_t maxChunkBytes);

    bool encode(const uint8_t* payload,
                size_t payloadLen,
                size_t maxChunkBytes,
                const ChunkCallback& emitChunk);

    bool encodeToList(const uint8_t* payload,
                      size_t payloadLen,
                      size_t maxChunkBytes,
                      std::vector<std::vector<uint8_t>>& outChunks);

    size_t getMaxMessageSize() const;
    void setMaxMessageSize(size_t maxMessageSize);
    void reset();

private:
    size_t  maxMessageSize_;
    uint8_t nextMsgId_ = 0;
};

class BLELNDeframer {
public:
    explicit BLELNDeframer(size_t maxMessageSize = BLELNFramer::DEFAULT_MAX_DATA_MSG,
                           uint32_t reassemblyTimeoutMs = BLELNFramer::DEFAULT_TIMEOUT_MS);

    DeframeStatus pushChunk(const uint8_t* chunkData,
                            size_t chunkLen,
                            uint32_t nowMs,
                            std::vector<uint8_t>& outMessage);

    bool expireIfTimedOut(uint32_t nowMs);

    void reset();

    bool isInProgress() const;
    size_t getMaxMessageSize() const;
    void setMaxMessageSize(size_t maxMessageSize);

private:
    size_t               maxMessageSize_;
    uint32_t             reassemblyTimeoutMs_;

    bool                 inProgress_       = false;
    uint8_t              activeMsgId_      = 0;
    uint8_t              expectedSeq_      = 0;
    uint16_t             expectedTotalLen_ = 0;
    uint32_t             lastChunkMs_      = 0;
    std::vector<uint8_t> buffer_;
};

} // namespace bleln


#endif //MGLIGHTFW_BLELNFRAMER_H
