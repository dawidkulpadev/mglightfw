//
// Created by dkulpa on 29.11.2026.
//

#include "BLELNFramer.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace bleln {

namespace {

void writeLe16(uint8_t* dst, uint16_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

uint16_t readLe16(const uint8_t* src) {
    return static_cast<uint16_t>(static_cast<uint16_t>(src[0]) |
                                 (static_cast<uint16_t>(src[1]) << 8));
}

} // namespace

// ============================================================================
// BLELNFramer (TX)
// ============================================================================

BLELNFramer::BLELNFramer(size_t maxMessageSize)
    : maxMessageSize_(maxMessageSize) {}

size_t BLELNFramer::maxChunkBytesFromMtu(uint16_t attMtu) {
    if (attMtu <= ATT_OVERHEAD_LEN) {
        return 0;
    }
    return static_cast<size_t>(attMtu - ATT_OVERHEAD_LEN);
}

size_t BLELNFramer::calculateChunkCount(size_t payloadLen, size_t maxChunkBytes) {
    if (payloadLen == 0 ||
        payloadLen > std::numeric_limits<uint16_t>::max() ||
        maxChunkBytes < MIN_CHUNK_BYTES) {
        return 0;
    }

    const size_t singleCap = maxChunkBytes - HEADER_LEN;
    if (payloadLen <= singleCap) {
        return 1;
    }

    const size_t firstCap = maxChunkBytes - MULTI_FIRST_HEADER_LEN;
    const size_t contCap  = maxChunkBytes - HEADER_LEN;
    const size_t remaining = payloadLen - firstCap;
    const size_t extraChunks = (remaining + contCap - 1) / contCap;
    const size_t totalChunks = 1 + extraChunks;

    if (totalChunks > MAX_CHUNKS) {
        return 0;
    }
    return totalChunks;
}

bool BLELNFramer::encode(const uint8_t* payload,
                         size_t payloadLen,
                         size_t maxChunkBytes,
                         const ChunkCallback& emitChunk) {
    if (payload == nullptr || !emitChunk || payloadLen == 0) {
        return false;
    }
    if (payloadLen > maxMessageSize_ || payloadLen > std::numeric_limits<uint16_t>::max()) {
        return false;
    }

    const size_t totalChunks = calculateChunkCount(payloadLen, maxChunkBytes);
    if (totalChunks == 0) {
        return false;
    }

    const uint8_t msgId = nextMsgId_;
    nextMsgId_ = static_cast<uint8_t>((nextMsgId_ + 1u) & MSG_ID_MASK);

    std::vector<uint8_t> chunkBuf;
    chunkBuf.reserve(std::min(maxChunkBytes, payloadLen + MULTI_FIRST_HEADER_LEN));

    if (totalChunks == 1) {
        chunkBuf.resize(HEADER_LEN + payloadLen);
        chunkBuf[0] = static_cast<uint8_t>(FLAG_FIRST | FLAG_LAST | msgId);
        chunkBuf[1] = 0;
        std::memcpy(chunkBuf.data() + HEADER_LEN, payload, payloadLen);
        return emitChunk(chunkBuf.data(), chunkBuf.size());
    }

    const size_t firstCap = maxChunkBytes - MULTI_FIRST_HEADER_LEN;
    const size_t contCap  = maxChunkBytes - HEADER_LEN;

    chunkBuf.resize(MULTI_FIRST_HEADER_LEN + firstCap);
    chunkBuf[0] = static_cast<uint8_t>(FLAG_FIRST | msgId);
    chunkBuf[1] = 0;
    writeLe16(chunkBuf.data() + 2, static_cast<uint16_t>(payloadLen));
    std::memcpy(chunkBuf.data() + MULTI_FIRST_HEADER_LEN, payload, firstCap);

    if (!emitChunk(chunkBuf.data(), chunkBuf.size())) {
        return false;
    }

    size_t offset = firstCap;
    uint8_t seq = 1;

    while (offset < payloadLen) {
        const size_t remaining = payloadLen - offset;
        const size_t partLen = std::min(remaining, contCap);
        const bool isLast = (offset + partLen == payloadLen);

        chunkBuf.resize(HEADER_LEN + partLen);
        chunkBuf[0] = static_cast<uint8_t>((isLast ? FLAG_LAST : 0u) | msgId);
        chunkBuf[1] = seq;
        std::memcpy(chunkBuf.data() + HEADER_LEN, payload + offset, partLen);

        if (!emitChunk(chunkBuf.data(), chunkBuf.size())) {
            return false;
        }

        offset += partLen;
        ++seq;
    }

    return true;
}

bool BLELNFramer::encodeToList(const uint8_t* payload,
                               size_t payloadLen,
                               size_t maxChunkBytes,
                               std::vector<std::vector<uint8_t>>& outChunks) {
    outChunks.clear();

    const size_t count = calculateChunkCount(payloadLen, maxChunkBytes);
    if (count == 0) {
        return false;
    }
    outChunks.reserve(count);

    const bool ok = encode(payload, payloadLen, maxChunkBytes,
                           [&outChunks](const uint8_t* data, size_t len) {
                               outChunks.emplace_back(data, data + len);
                               return true;
                           });

    if (!ok) {
        outChunks.clear();
    }
    return ok;
}

size_t BLELNFramer::getMaxMessageSize() const {
    return maxMessageSize_;
}

void BLELNFramer::setMaxMessageSize(size_t maxMessageSize) {
    maxMessageSize_ = maxMessageSize;
}

void BLELNFramer::reset() {
    nextMsgId_ = 0;
}

// ============================================================================
// BLELNDeframer (RX)
// ============================================================================

BLELNDeframer::BLELNDeframer(size_t maxMessageSize, uint32_t reassemblyTimeoutMs)
    : maxMessageSize_(maxMessageSize),
      reassemblyTimeoutMs_(reassemblyTimeoutMs) {}

DeframeStatus BLELNDeframer::pushChunk(const uint8_t* chunkData,
                                       size_t chunkLen,
                                       uint32_t nowMs,
                                       std::vector<uint8_t>& outMessage) {
    outMessage.clear();

    if (chunkData == nullptr || chunkLen <= BLELNFramer::HEADER_LEN) {
        reset();
        return DeframeStatus::Error;
    }

    const uint8_t ctrl   = chunkData[0];
    const uint8_t seq    = chunkData[1];
    const bool isFirst   = (ctrl & BLELNFramer::FLAG_FIRST) != 0;
    const bool isLast    = (ctrl & BLELNFramer::FLAG_LAST) != 0;
    const uint8_t msgId  = static_cast<uint8_t>(ctrl & BLELNFramer::MSG_ID_MASK);

    if (isFirst && isLast) {
        reset();

        if (seq != 0) {
            return DeframeStatus::Error;
        }

        const size_t payloadLen = chunkLen - BLELNFramer::HEADER_LEN;
        if (payloadLen == 0 || payloadLen > maxMessageSize_) {
            return DeframeStatus::Error;
        }

        outMessage.assign(chunkData + BLELNFramer::HEADER_LEN, chunkData + chunkLen);
        return DeframeStatus::Complete;
    }

    if (isFirst) {
        reset();

        if (seq != 0 || chunkLen <= BLELNFramer::MULTI_FIRST_HEADER_LEN) {
            return DeframeStatus::Error;
        }

        const uint16_t totalLen = readLe16(chunkData + 2);
        const size_t firstPayloadLen = chunkLen - BLELNFramer::MULTI_FIRST_HEADER_LEN;

        if (totalLen <= firstPayloadLen || totalLen > maxMessageSize_) {
            return DeframeStatus::Error;
        }

        buffer_.reserve(totalLen);
        buffer_.assign(chunkData + BLELNFramer::MULTI_FIRST_HEADER_LEN, chunkData + chunkLen);

        inProgress_       = true;
        activeMsgId_      = msgId;
        expectedSeq_      = 1;
        expectedTotalLen_ = totalLen;
        lastChunkMs_      = nowMs;
        return DeframeStatus::Incomplete;
    }

    if (!inProgress_) {
        return DeframeStatus::Error;
    }

    if (reassemblyTimeoutMs_ > 0 &&
        static_cast<uint32_t>(nowMs - lastChunkMs_) >= reassemblyTimeoutMs_) {
        reset();
        return DeframeStatus::TimedOut;
    }

    if (msgId != activeMsgId_ || seq != expectedSeq_) {
        reset();
        return DeframeStatus::Error;
    }

    const size_t payloadLen = chunkLen - BLELNFramer::HEADER_LEN;
    if (payloadLen == 0 || (buffer_.size() + payloadLen) > expectedTotalLen_) {
        reset();
        return DeframeStatus::Error;
    }

    buffer_.insert(buffer_.end(), chunkData + BLELNFramer::HEADER_LEN, chunkData + chunkLen);
    lastChunkMs_ = nowMs;

    if (isLast) {
        if (buffer_.size() != expectedTotalLen_) {
            reset();
            return DeframeStatus::Error;
        }

        outMessage = std::move(buffer_);
        reset();
        return DeframeStatus::Complete;
    }

    if (buffer_.size() >= expectedTotalLen_ || expectedSeq_ == 255) {
        reset();
        return DeframeStatus::Error;
    }

    ++expectedSeq_;
    return DeframeStatus::Incomplete;
}

bool BLELNDeframer::expireIfTimedOut(uint32_t nowMs) {
    if (!inProgress_ || reassemblyTimeoutMs_ == 0) {
        return false;
    }

    if (static_cast<uint32_t>(nowMs - lastChunkMs_) >= reassemblyTimeoutMs_) {
        reset();
        return true;
    }
    return false;
}

void BLELNDeframer::reset() {
    inProgress_       = false;
    activeMsgId_      = 0;
    expectedSeq_      = 0;
    expectedTotalLen_ = 0;
    lastChunkMs_      = 0;
    std::vector<uint8_t>().swap(buffer_);
}

bool BLELNDeframer::isInProgress() const {
    return inProgress_;
}

size_t BLELNDeframer::getMaxMessageSize() const {
    return maxMessageSize_;
}

void BLELNDeframer::setMaxMessageSize(size_t maxMessageSize) {
    maxMessageSize_ = maxMessageSize;
}

} // namespace bleln