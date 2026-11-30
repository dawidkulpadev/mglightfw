//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNDEFS_H
#define MGLIGHTFW_BLELNDEFS_H

#ifndef BLELN_DEFS_H
#define BLELN_DEFS_H

#include <cstddef>
#include <cstdint>
#include <functional>

#include "BLELNIdentity.h"
#include "BLELNSession.h"

namespace bleln {

namespace defs {

static constexpr const char* DEFAULT_SERVICE_UUID = "952cb13b-57fa-4885-a445-57d1f17328fd";
static constexpr const char* KEY_TO_CLI_UUID      = "ef7cb0fc-53a4-4062-bb0e-25443e3a1f5d";
static constexpr const char* KEY_TO_SER_UUID      = "345ac506-c96e-45c6-a418-56a2ef2d6072";
static constexpr const char* DATA_TO_CLI_UUID     = "b675ddff-679e-458d-9960-939d8bb03572";
static constexpr const char* DATA_TO_SER_UUID     = "566f9eb0-a95e-4c18-bc45-79bd396389af";

static constexpr uint16_t BROADCAST_HANDLE        = 0xFFFFu;

static constexpr uint32_t WORKER_STACK_BYTES      = 6144;
static constexpr uint32_t WORKER_PRIORITY         = 5;
static constexpr BaseType_t WORKER_CORE           = (portNUM_PROCESSORS > 1) ? 1 : 0;
static constexpr uint32_t WORKER_POLL_TIMEOUT_MS  = 100;
static constexpr uint32_t WORKER_STOP_TIMEOUT_MS  = 5000;

static constexpr size_t   SERVER_QUEUE_LEN        = 64;
static constexpr size_t   CLIENT_QUEUE_LEN        = 32;

static constexpr uint32_t HANDSHAKE_TIMEOUT_MS    = 10000;
static constexpr uint32_t DEFRAME_TIMEOUT_MS      = 3000;
static constexpr uint32_t QUEUE_SEND_TIMEOUT_MS   = 50;
static constexpr uint8_t  NOTIFY_MAX_RETRIES      = 5;
static constexpr uint32_t NOTIFY_RETRY_DELAY_MS   = 5;
static constexpr uint16_t MIN_ATT_MTU             = 23;

} // namespace defs

struct PeerInfo {
    uint16_t        connHandle = 0;
    uint16_t        sessionId  = 0;
    CertificateData cert{};
};

struct ServerCallbacks {
    std::function<void(const PeerInfo& peer)> onPeerAuthorised;
    std::function<void(uint16_t connHandle, const uint8_t* data, size_t len)> onMessage;
    std::function<void(uint16_t connHandle, int reason, bool wasAuthorised)> onPeerDisconnected;
    std::function<void(uint16_t connHandle, SessionFailReason reason)> onAuthFailed;
};

struct ClientCallbacks {
    std::function<void(const PeerInfo& serverPeer)> onAuthorised;
    std::function<void(const uint8_t* data, size_t len)> onMessage;
    std::function<void(int reason, bool wasAuthorised)> onDisconnected;
    std::function<void(SessionFailReason reason)> onAuthFailed;
};

} // namespace bleln

#endif // BLELN_DEFS_H

#endif //MGLIGHTFW_BLELNDEFS_H
