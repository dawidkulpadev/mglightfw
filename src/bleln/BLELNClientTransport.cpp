//
// Created by dkulpa on 29.11.2026.
//

#include "BLELNClientTransport.h"

#include <cstdlib>
#include <cstring>
#include <utility>

#include <esp_timer.h>

namespace bleln {

// ============================================================================
// Cykl życia
// ============================================================================

BLELNClientTransport::BLELNClientTransport(BLELNRadio& radio, const BLELNIdentity& identity)
    : radio_(radio),
      identity_(identity),
      ctrlFramer_(BLELNFramer::DEFAULT_MAX_CONTROL_MSG),
      ctrlDeframer_(BLELNFramer::DEFAULT_MAX_CONTROL_MSG, defs::DEFRAME_TIMEOUT_MS),
      dataFramer_(BLELNFramer::DEFAULT_MAX_DATA_MSG),
      dataDeframer_(BLELNFramer::DEFAULT_MAX_DATA_MSG, defs::DEFRAME_TIMEOUT_MS) {}

BLELNClientTransport::~BLELNClientTransport() {
    stop();
}

bool BLELNClientTransport::start(UserMatchPolicy matchPolicy, ClientCallbacks callbacks) {
    if (running_.load()) {
        stop();
    }

    if (!radio_.isInitialized() || !identity_.isInitialized()) {
        return false;
    }

    matchPolicy_ = matchPolicy;
    callbacks_   = std::move(callbacks);

    eventQueue_ = xQueueCreate(defs::CLIENT_QUEUE_LEN, sizeof(WorkerEvent));
    if (eventQueue_ == nullptr) {
        return false;
    }

    workerExited_.store(false);
    running_.store(true);
    acceptingEvents_.store(true);
    clientState_.store(ClientState::Idle);

    const BaseType_t taskOk = xTaskCreatePinnedToCore(
        &BLELNClientTransport::workerTaskEntry,
        "BLELN_Cli",
        defs::WORKER_STACK_BYTES,
        this,
        defs::WORKER_PRIORITY,
        &workerTaskHandle_,
        defs::WORKER_CORE
    );

    if (taskOk != pdPASS) {
        acceptingEvents_.store(false);
        running_.store(false);
        workerExited_.store(true);
        clientState_.store(ClientState::Stopped);
        vQueueDelete(eventQueue_);
        eventQueue_ = nullptr;
        return false;
    }

    return true;
}

void BLELNClientTransport::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    acceptingEvents_.store(false);

    if (eventQueue_ != nullptr) {
        WorkerEvent stopEv{};
        stopEv.type = EventType::Stop;
        xQueueSend(eventQueue_, &stopEv, pdMS_TO_TICKS(100));
    }

    const uint32_t startWait = nowMs();
    while (!workerExited_.load() && (nowMs() - startWait) < defs::WORKER_STOP_TIMEOUT_MS) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (!workerExited_.load() && workerTaskHandle_ != nullptr) {
        vTaskDelete(workerTaskHandle_);
        workerTaskHandle_ = nullptr;
        workerExited_.store(true);
    }

    if (eventQueue_ != nullptr) {
        WorkerEvent leftover{};
        while (xQueueReceive(eventQueue_, &leftover, 0) == pdTRUE) {
            std::free(leftover.data);
        }
        vQueueDelete(eventQueue_);
        eventQueue_ = nullptr;
    }

    clientState_.store(ClientState::Stopped);
    callbacks_ = ClientCallbacks{};
}

// ============================================================================
// Publiczne API połączenia i wysyłki
// ============================================================================

bool BLELNClientTransport::connect(const NimBLEAddress& address, const std::string& serviceUuid) {
    if (!acceptingEvents_.load() || serviceUuid.empty() ||
        serviceUuid.size() >= sizeof(ConnectRequestPayload::serviceUuid)) {
        return false;
    }

    if (clientState_.load() != ClientState::Idle) {
        return false;
    }

    ConnectRequestPayload payload{};
    payload.address = address;
    std::strncpy(payload.serviceUuid, serviceUuid.c_str(), sizeof(payload.serviceUuid) - 1);

    return enqueueEvent(EventType::ConnectRequest, 0, 0,
                        reinterpret_cast<const uint8_t*>(&payload), sizeof(payload));
}

bool BLELNClientTransport::disconnect(uint8_t reason) {
    if (!acceptingEvents_.load()) {
        return false;
    }
    return enqueueEvent(EventType::DisconnectRequest, 0, static_cast<int32_t>(reason), nullptr, 0);
}

bool BLELNClientTransport::sendData(const uint8_t* data, size_t len) {
    if (!acceptingEvents_.load() || clientState_.load() != ClientState::Authorised ||
        data == nullptr || len == 0 || len > BLELNFramer::DEFAULT_MAX_DATA_MSG) {
        return false;
    }
    return enqueueEvent(EventType::SendData, 0, 0, data, len);
}

bool BLELNClientTransport::sendData(const std::string& msg) {
    return sendData(reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
}

ClientState BLELNClientTransport::getState() const {
    return clientState_.load();
}

bool BLELNClientTransport::isRunning() const {
    return running_.load();
}

bool BLELNClientTransport::isConnected() const {
    const ClientState st = clientState_.load();
    return st == ClientState::Handshaking || st == ClientState::Authorised;
}

bool BLELNClientTransport::isAuthorised() const {
    return clientState_.load() == ClientState::Authorised;
}

// ============================================================================
// Callbacki NimBLE (wyłącznie przekazanie do kolejki)
// ============================================================================

void BLELNClientTransport::onConnect(NimBLEClient* pClient) {
    if (!acceptingEvents_.load() || pClient == nullptr) {
        return;
    }
    enqueueEvent(EventType::BleConnected, pClient->getConnHandle(), 0, nullptr, 0);
}

void BLELNClientTransport::onConnectFail(NimBLEClient* pClient, int reason) {
    if (!acceptingEvents_.load()) {
        return;
    }
    const uint16_t handle = (pClient != nullptr) ? pClient->getConnHandle() : 0;
    enqueueEvent(EventType::BleConnectFailed, handle, static_cast<int32_t>(reason), nullptr, 0);
}

void BLELNClientTransport::onDisconnect(NimBLEClient* pClient, int reason) {
    if (!acceptingEvents_.load()) {
        return;
    }
    const uint16_t handle = (pClient != nullptr) ? pClient->getConnHandle() : 0;
    enqueueEvent(EventType::BleDisconnected, handle, static_cast<int32_t>(reason), nullptr, 0);
}

void BLELNClientTransport::onKeyNotify(NimBLERemoteCharacteristic* /*ch*/,
                                       uint8_t* pData,
                                       size_t length,
                                       bool /*isNotify*/) {
    if (!acceptingEvents_.load() || pData == nullptr || length == 0) {
        return;
    }
    enqueueEvent(EventType::KeyRx, 0, 0, pData, length);
}

void BLELNClientTransport::onDataNotify(NimBLERemoteCharacteristic* /*ch*/,
                                        uint8_t* pData,
                                        size_t length,
                                        bool /*isNotify*/) {
    if (!acceptingEvents_.load() || pData == nullptr || length == 0) {
        return;
    }
    enqueueEvent(EventType::DataRx, 0, 0, pData, length);
}

bool BLELNClientTransport::enqueueEvent(EventType type,
                                        uint16_t handle,
                                        int32_t param,
                                        const uint8_t* data,
                                        size_t len,
                                        uint32_t timeoutMs) {
    if (!acceptingEvents_.load() || eventQueue_ == nullptr) {
        return false;
    }

    uint8_t* heapBuf = nullptr;
    if (data != nullptr && len > 0) {
        heapBuf = static_cast<uint8_t*>(std::malloc(len));
        if (heapBuf == nullptr) {
            return false;
        }
        std::memcpy(heapBuf, data, len);
    } else {
        len = 0;
    }

    WorkerEvent ev{type, handle, param, heapBuf, len};
    if (xQueueSend(eventQueue_, &ev, pdMS_TO_TICKS(timeoutMs)) != pdPASS) {
        std::free(heapBuf);
        return false;
    }
    return true;
}

// ============================================================================
// Wątek workera
// ============================================================================

void BLELNClientTransport::workerTaskEntry(void* arg) {
    auto* self = static_cast<BLELNClientTransport*>(arg);
    self->workerLoop();
    self->workerTaskHandle_ = nullptr;
    self->workerExited_.store(true);
    vTaskDelete(nullptr);
}

void BLELNClientTransport::workerLoop() {
    while (running_.load()) {
        WorkerEvent ev{};
        const BaseType_t gotEvent =
            xQueueReceive(eventQueue_, &ev, pdMS_TO_TICKS(defs::WORKER_POLL_TIMEOUT_MS));

        const uint32_t currentMs = nowMs();

        if (gotEvent == pdTRUE) {
            bool shouldBreak = false;

            switch (ev.type) {
                case EventType::ConnectRequest:
                    if (ev.data != nullptr && ev.len == sizeof(ConnectRequestPayload)) {
                        ConnectRequestPayload req{};
                        std::memcpy(&req, ev.data, sizeof(req));
                        workerHandleConnectRequest(req);
                    }
                    break;

                case EventType::DisconnectRequest:
                    workerHandleDisconnectRequest(static_cast<uint8_t>(ev.param));
                    break;

                case EventType::BleConnected:
                    workerHandleBleConnected(ev.handle);
                    break;

                case EventType::BleConnectFailed:
                    workerHandleBleConnectFailed(static_cast<int>(ev.param));
                    break;

                case EventType::BleDisconnected:
                    workerHandleBleDisconnected(static_cast<int>(ev.param));
                    break;

                case EventType::KeyRx:
                    workerHandleKeyRx(ev.data, ev.len, currentMs);
                    break;

                case EventType::DataRx:
                    workerHandleDataRx(ev.data, ev.len, currentMs);
                    break;

                case EventType::SendData:
                    workerHandleSendData(ev.data, ev.len);
                    break;

                case EventType::Stop:
                    shouldBreak = true;
                    break;
            }

            std::free(ev.data);
            if (shouldBreak) {
                break;
            }
        }

        workerTickTimeouts(currentMs);
    }

    workerShutdownCleanup();
}

void BLELNClientTransport::workerHandleConnectRequest(const ConnectRequestPayload& req) {
    if (clientState_.load() != ClientState::Idle) {
        return;
    }

    radio_.stopScan();

    if (client_ == nullptr) {
        client_ = NimBLEDevice::createClient();
        if (client_ == nullptr) {
            if (callbacks_.onDisconnected) {
                callbacks_.onDisconnected(BLE_HS_ENOMEM, false);
            }
            return;
        }
        client_->setClientCallbacks(this, false);
    }

    if (client_->isConnected()) {
        client_->disconnect();
    }

    targetServiceUuid_ = req.serviceUuid;
    resetActiveSession();
    clientState_.store(ClientState::Connecting);

    const bool initiated = client_->connect(req.address, true, true, true);
    if (!initiated) {
        clientState_.store(ClientState::Idle);
        if (callbacks_.onDisconnected) {
            callbacks_.onDisconnected(BLE_HS_EUNKNOWN, false);
        }
    }
}

void BLELNClientTransport::workerHandleDisconnectRequest(uint8_t reason) {
    if (client_ != nullptr && client_->isConnected()) {
        client_->disconnect(reason);
    } else if (clientState_.load() != ClientState::Idle) {
        workerHandleBleDisconnected(static_cast<int>(reason));
    }
}

void BLELNClientTransport::workerHandleBleConnected(uint16_t connHandle) {
    if (client_ == nullptr || !client_->isConnected()) {
        workerHandleBleDisconnected(BLE_ERR_CONN_TERM_LOCAL);
        return;
    }

    resetActiveSession();
    session_.reset(new BLELNSession(connHandle, SessionRole::Client, identity_, matchPolicy_, nowMs()));

    if (session_->startClientHandshake() != HandshakeStatus::Continue) {
        failAndDisconnect(session_->getFailReason());
        return;
    }

    clientState_.store(ClientState::Handshaking);

    if (!discoverAndSubscribe(connHandle)) {
        failAndDisconnect(SessionFailReason::InvalidState);
    }
}

void BLELNClientTransport::workerHandleBleConnectFailed(int reason) {
    resetActiveSession();
    clientState_.store(ClientState::Idle);

    if (callbacks_.onDisconnected) {
        callbacks_.onDisconnected(reason, false);
    }
}

void BLELNClientTransport::workerHandleBleDisconnected(int reason) {
    const ClientState prevState = clientState_.load();
    const bool wasAuth          = wasAuthorised_;

    resetActiveSession();
    clientState_.store(ClientState::Idle);

    if (prevState != ClientState::Idle && prevState != ClientState::Stopped &&
        callbacks_.onDisconnected) {
        callbacks_.onDisconnected(reason, wasAuth);
    }
}

void BLELNClientTransport::workerHandleKeyRx(const uint8_t* data, size_t len, uint32_t currentMs) {
    if (session_ == nullptr || clientState_.load() != ClientState::Handshaking) {
        return;
    }

    std::vector<uint8_t> assembled;
    const DeframeStatus dfStatus = ctrlDeframer_.pushChunk(data, len, currentMs, assembled);

    if (dfStatus == DeframeStatus::Incomplete) {
        return;
    }
    if (dfStatus != DeframeStatus::Complete) {
        failAndDisconnect(SessionFailReason::InvalidPacket);
        return;
    }

    std::vector<uint8_t> response;
    const HandshakeStatus hsStatus =
        session_->handleControlPacket(assembled.data(), assembled.size(), response);

    switch (hsStatus) {
        case HandshakeStatus::Continue:
            break;

        case HandshakeStatus::SendPacket:
            if (!sendFramedWrite(chKeyToSer_, ctrlFramer_, response)) {
                failAndDisconnect(SessionFailReason::CryptoError);
            }
            break;

        case HandshakeStatus::SendPacketAndAuthorised:
            if (!sendFramedWrite(chKeyToSer_, ctrlFramer_, response)) {
                failAndDisconnect(SessionFailReason::CryptoError);
                return;
            }
            wasAuthorised_ = true;
            clientState_.store(ClientState::Authorised);
            if (callbacks_.onAuthorised) {
                PeerInfo info{session_->getConnHandle(), session_->getSessionId(), session_->getPeerCertificate()};
                callbacks_.onAuthorised(info);
            }
            break;

        case HandshakeStatus::Authorised:
            wasAuthorised_ = true;
            clientState_.store(ClientState::Authorised);
            if (callbacks_.onAuthorised) {
                PeerInfo info{session_->getConnHandle(), session_->getSessionId(), session_->getPeerCertificate()};
                callbacks_.onAuthorised(info);
            }
            break;

        case HandshakeStatus::Failed:
            failAndDisconnect(session_->getFailReason());
            break;
    }
}

void BLELNClientTransport::workerHandleDataRx(const uint8_t* data, size_t len, uint32_t currentMs) {
    if (session_ == nullptr || !session_->isAuthorised()) {
        workerHandleDisconnectRequest(BLE_ERR_CONN_REJ_SECURITY);
        return;
    }

    std::vector<uint8_t> assembled;
    const DeframeStatus dfStatus = dataDeframer_.pushChunk(data, len, currentMs, assembled);

    if (dfStatus == DeframeStatus::Incomplete) {
        return;
    }
    if (dfStatus != DeframeStatus::Complete) {
        return;
    }

    std::vector<uint8_t> plain;
    if (!session_->decryptData(assembled.data(), assembled.size(), plain)) {
        workerHandleDisconnectRequest(BLE_ERR_AUTH_FAIL);
        return;
    }

    if (callbacks_.onMessage && !plain.empty()) {
        callbacks_.onMessage(plain.data(), plain.size());
    }
}

void BLELNClientTransport::workerHandleSendData(const uint8_t* data, size_t len) {
    if (session_ == nullptr || !session_->isAuthorised() ||
        chDataToSer_ == nullptr || data == nullptr || len == 0) {
        return;
    }

    std::vector<uint8_t> wire;
    if (!session_->encryptData(data, len, wire)) {
        return;
    }

    sendFramedWrite(chDataToSer_, dataFramer_, wire);
}

void BLELNClientTransport::workerTickTimeouts(uint32_t currentMs) {
    if (session_ != nullptr && session_->isHandshakeTimedOut(currentMs, defs::HANDSHAKE_TIMEOUT_MS)) {
        session_->markTimedOut();
        failAndDisconnect(SessionFailReason::HandshakeTimeout);
        return;
    }

    ctrlDeframer_.expireIfTimedOut(currentMs);
    dataDeframer_.expireIfTimedOut(currentMs);
}

void BLELNClientTransport::workerShutdownCleanup() {
    resetActiveSession();

    if (client_ != nullptr) {
        client_->setClientCallbacks(nullptr);
        if (client_->isConnected()) {
            client_->disconnect(BLE_ERR_REM_USER_CONN_TERM);
        }
        NimBLEDevice::deleteClient(client_);
        client_ = nullptr;
    }

    if (eventQueue_ != nullptr) {
        WorkerEvent leftover{};
        while (xQueueReceive(eventQueue_, &leftover, 0) == pdTRUE) {
            std::free(leftover.data);
        }
    }
}

// ============================================================================
// Metody pomocnicze workera
// ============================================================================

bool BLELNClientTransport::discoverAndSubscribe(uint16_t /*connHandle*/) {
    if (client_ == nullptr || !client_->isConnected()) {
        return false;
    }

    NimBLERemoteService* svc = client_->getService(targetServiceUuid_);
    if (svc == nullptr) {
        return false;
    }

    chKeyToCli_  = svc->getCharacteristic(defs::KEY_TO_CLI_UUID);
    chKeyToSer_  = svc->getCharacteristic(defs::KEY_TO_SER_UUID);
    chDataToCli_ = svc->getCharacteristic(defs::DATA_TO_CLI_UUID);
    chDataToSer_ = svc->getCharacteristic(defs::DATA_TO_SER_UUID);

    if (chKeyToCli_ == nullptr || chKeyToSer_ == nullptr ||
        chDataToCli_ == nullptr || chDataToSer_ == nullptr) {
        return false;
    }

    const bool dataSubOk = chDataToCli_->subscribe(
        true,
        [this](NimBLERemoteCharacteristic* ch, uint8_t* pData, size_t length, bool isNotify) {
            this->onDataNotify(ch, pData, length, isNotify);
        }
    );
    if (!dataSubOk) {
        return false;
    }

    const bool keySubOk = chKeyToCli_->subscribe(
        true,
        [this](NimBLERemoteCharacteristic* ch, uint8_t* pData, size_t length, bool isNotify) {
            this->onKeyNotify(ch, pData, length, isNotify);
        }
    );
    return keySubOk;
}

bool BLELNClientTransport::sendFramedWrite(NimBLERemoteCharacteristic* ch,
                                           BLELNFramer& framer,
                                           const std::vector<uint8_t>& wirePacket) {
    if (client_ == nullptr || !client_->isConnected() || ch == nullptr || wirePacket.empty()) {
        return false;
    }

    const uint16_t liveMtu  = client_->getMTU();
    const uint16_t effMtu   = (liveMtu >= defs::MIN_ATT_MTU) ? liveMtu : defs::MIN_ATT_MTU;
    const size_t   maxChunk = BLELNFramer::maxChunkBytesFromMtu(effMtu);

    return framer.encode(wirePacket.data(), wirePacket.size(), maxChunk,
                         [ch](const uint8_t* chunk, size_t chunkLen) {
                             // Write-with-response zapewnia kolejność i kontrolę przepływu dla wieloczęściowych ramek
                             return ch->writeValue(chunk, chunkLen, true);
                         });
}

void BLELNClientTransport::failAndDisconnect(SessionFailReason reason) {
    if (callbacks_.onAuthFailed) {
        callbacks_.onAuthFailed(reason);
    }
    workerHandleDisconnectRequest(mapFailReasonToBleErr(reason));
}

void BLELNClientTransport::resetActiveSession() {
    chKeyToCli_   = nullptr;
    chKeyToSer_   = nullptr;
    chDataToCli_  = nullptr;
    chDataToSer_  = nullptr;
    wasAuthorised_ = false;
    session_.reset();
    ctrlFramer_.reset();
    ctrlDeframer_.reset();
    dataFramer_.reset();
    dataDeframer_.reset();
}

uint32_t BLELNClientTransport::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

uint8_t BLELNClientTransport::mapFailReasonToBleErr(SessionFailReason reason) {
    if (reason == SessionFailReason::UserNotAllowed) {
        return BLE_ERR_CONN_REJ_SECURITY;
    }
    return BLE_ERR_AUTH_FAIL;
}

} // namespace bleln