//
// Created by dkulpa on 29.11.2026.
//

#include "BLELNServerTransport.h"

#include <cstdlib>
#include <cstring>
#include <utility>

#include <esp_timer.h>

namespace bleln {

// ============================================================================
// PeerContext & Callback bridges
// ============================================================================

BLELNServerTransport::PeerContext::PeerContext(uint16_t handle,
                                               const BLELNIdentity& identity,
                                               UserMatchPolicy policy,
                                               uint32_t createdAtMs,
                                               uint16_t initialMtu)
    : connHandle(handle),
      attMtu(initialMtu >= defs::MIN_ATT_MTU ? initialMtu : defs::MIN_ATT_MTU),
      session(handle, SessionRole::Server, identity, policy, createdAtMs),
      ctrlFramer(BLELNFramer::DEFAULT_MAX_CONTROL_MSG),
      ctrlDeframer(BLELNFramer::DEFAULT_MAX_CONTROL_MSG, defs::DEFRAME_TIMEOUT_MS),
      dataFramer(BLELNFramer::DEFAULT_MAX_DATA_MSG),
      dataDeframer(BLELNFramer::DEFAULT_MAX_DATA_MSG, defs::DEFRAME_TIMEOUT_MS) {}

void BLELNServerTransport::KeyTxCallbacks::onSubscribe(NimBLECharacteristic* /*ch*/,
                                                       NimBLEConnInfo& connInfo,
                                                       uint16_t subValue) {
    parent_.onKeySubscribe(connInfo.getConnHandle(), subValue);
}

void BLELNServerTransport::KeyRxCallbacks::onWrite(NimBLECharacteristic* ch,
                                                   NimBLEConnInfo& connInfo) {
    const NimBLEAttValue val = ch->getValue();
    if (val.size() > 0) {
        parent_.onKeyWrite(connInfo.getConnHandle(), val.data(), val.size());
    }
}

void BLELNServerTransport::DataRxCallbacks::onWrite(NimBLECharacteristic* ch,
                                                    NimBLEConnInfo& connInfo) {
    const NimBLEAttValue val = ch->getValue();
    if (val.size() > 0) {
        parent_.onDataWrite(connInfo.getConnHandle(), val.data(), val.size());
    }
}

// ============================================================================
// Cykl życia
// ============================================================================

BLELNServerTransport::BLELNServerTransport(BLELNRadio& radio, const BLELNIdentity& identity)
    : radio_(radio),
      identity_(identity),
      keyTxCb_(*this),
      keyRxCb_(*this),
      dataRxCb_(*this) {}

BLELNServerTransport::~BLELNServerTransport() {
    stop();
}

    bool BLELNServerTransport::start(const std::string& serviceUuid,
                                     UserMatchPolicy matchPolicy,
                                     ServerCallbacks callbacks,
                                     const std::string& advName,
                                     bool isForceServer)  {
    if (running_.load()) {
        stop();
    }

    if (!radio_.isInitialized() || !identity_.isInitialized() || serviceUuid.empty()) {
        return false;
    }

    if (!BLELNCrypto::randomBytes(serverSalt_, sizeof(serverSalt_))) {
        return false;
    }
    ++sessionEpoch_;

    matchPolicy_ = matchPolicy;
    callbacks_   = std::move(callbacks);

    eventQueue_ = xQueueCreate(defs::SERVER_QUEUE_LEN, sizeof(WorkerEvent));
    if (eventQueue_ == nullptr) {
        return false;
    }

    srv_ = NimBLEDevice::createServer();
    if (srv_ == nullptr) {
        vQueueDelete(eventQueue_);
        eventQueue_ = nullptr;
        return false;
    }
    srv_->advertiseOnDisconnect(false);

    NimBLEService* svc = srv_->getServiceByUUID(serviceUuid.c_str());
    const bool newlyCreated = (svc == nullptr);
    if (newlyCreated) {
        svc = srv_->createService(serviceUuid);
        if (svc == nullptr) {
            vQueueDelete(eventQueue_);
            eventQueue_ = nullptr;
            srv_ = nullptr;
            return false;
        }

        chKeyToCli_  = svc->createCharacteristic(defs::KEY_TO_CLI_UUID,  NIMBLE_PROPERTY::NOTIFY);
        chKeyToSer_  = svc->createCharacteristic(defs::KEY_TO_SER_UUID,  NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
        chDataToCli_ = svc->createCharacteristic(defs::DATA_TO_CLI_UUID, NIMBLE_PROPERTY::NOTIFY);
        chDataToSer_ = svc->createCharacteristic(defs::DATA_TO_SER_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
    } else {
        chKeyToCli_  = svc->getCharacteristic(defs::KEY_TO_CLI_UUID);
        chKeyToSer_  = svc->getCharacteristic(defs::KEY_TO_SER_UUID);
        chDataToCli_ = svc->getCharacteristic(defs::DATA_TO_CLI_UUID);
        chDataToSer_ = svc->getCharacteristic(defs::DATA_TO_SER_UUID);
    }

    if (chKeyToCli_ == nullptr || chKeyToSer_ == nullptr ||
        chDataToCli_ == nullptr || chDataToSer_ == nullptr) {
        vQueueDelete(eventQueue_);
        eventQueue_ = nullptr;
        srv_ = nullptr;
        return false;
    }

    workerExited_.store(false);
    running_.store(true);
    acceptingEvents_.store(true);

    const BaseType_t taskOk = xTaskCreatePinnedToCore(
        &BLELNServerTransport::workerTaskEntry,
        "BLELN_Srv",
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
        vQueueDelete(eventQueue_);
        eventQueue_ = nullptr;
        srv_ = nullptr;
        return false;
    }

    srv_->setCallbacks(this);
    chKeyToCli_->setCallbacks(&keyTxCb_);
    chKeyToSer_->setCallbacks(&keyRxCb_);
    chDataToSer_->setCallbacks(&dataRxCb_);

    if (newlyCreated) {
        svc->start();
    }

    const AdvMetadata advMeta = AdvMetadata::fromIdentity(identity_, isForceServer);
    if (!radio_.startAdvertising(serviceUuid, advName, &advMeta)) {
        stop();
        return false;
    }

    return true;
}

void BLELNServerTransport::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    acceptingEvents_.store(false);
    radio_.stopAdvertising();

    if (chKeyToCli_ != nullptr)  chKeyToCli_->setCallbacks(nullptr);
    if (chKeyToSer_ != nullptr)  chKeyToSer_->setCallbacks(nullptr);
    if (chDataToSer_ != nullptr) chDataToSer_->setCallbacks(nullptr);
    if (srv_ != nullptr)         srv_->setCallbacks(nullptr);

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

    BLELNCrypto::zeroize(serverSalt_, sizeof(serverSalt_));
    connectedCount_.store(0);
    authorisedCount_.store(0);

    chKeyToCli_  = nullptr;
    chKeyToSer_  = nullptr;
    chDataToCli_ = nullptr;
    chDataToSer_ = nullptr;
    srv_         = nullptr;
    callbacks_   = ServerCallbacks{};
}

// ============================================================================
// Publiczne API wysyłki i diagnostyki
// ============================================================================

bool BLELNServerTransport::sendData(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (!acceptingEvents_.load() || data == nullptr || len == 0 ||
        len > BLELNFramer::DEFAULT_MAX_DATA_MSG) {
        return false;
    }
    return enqueueEvent(EventType::SendData, connHandle, 0, data, len);
}

bool BLELNServerTransport::sendData(uint16_t connHandle, const std::string& msg) {
    return sendData(connHandle, reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
}

bool BLELNServerTransport::sendDataToAll(const uint8_t* data, size_t len) {
    return sendData(defs::BROADCAST_HANDLE, data, len);
}

bool BLELNServerTransport::sendDataToAll(const std::string& msg) {
    return sendData(defs::BROADCAST_HANDLE,
                    reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
}

bool BLELNServerTransport::disconnectPeer(uint16_t connHandle, uint8_t reason) {
    if (!acceptingEvents_.load()) {
        return false;
    }
    return enqueueEvent(EventType::DisconnectPeer, connHandle, static_cast<int32_t>(reason), nullptr, 0);
}

bool BLELNServerTransport::isRunning() const {
    return running_.load();
}

size_t BLELNServerTransport::getConnectedCount() const {
    return connectedCount_.load();
}

size_t BLELNServerTransport::getAuthorisedCount() const {
    return authorisedCount_.load();
}

bool BLELNServerTransport::hasConnectedPeers() const {
    return connectedCount_.load() > 0;
}

// ============================================================================
// Callbacki NimBLE
// ============================================================================

void BLELNServerTransport::onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) {
    if (!acceptingEvents_.load()) {
        return;
    }

    const uint16_t handle = connInfo.getConnHandle();
    const uint16_t mtu    = (pServer != nullptr) ? pServer->getPeerMTU(handle) : defs::MIN_ATT_MTU;

    enqueueEvent(EventType::Connect, handle, static_cast<int32_t>(mtu), nullptr, 0);
    radio_.resumeAdvertising();
}

void BLELNServerTransport::onDisconnect(NimBLEServer* /*pServer*/, NimBLEConnInfo& connInfo, int reason) {
    if (!acceptingEvents_.load()) {
        return;
    }

    enqueueEvent(EventType::Disconnect, connInfo.getConnHandle(), static_cast<int32_t>(reason), nullptr, 0);
    radio_.resumeAdvertising();
}

void BLELNServerTransport::onMTUChange(uint16_t mtu, NimBLEConnInfo& connInfo) {
    if (!acceptingEvents_.load()) {
        return;
    }
    enqueueEvent(EventType::MtuChange, connInfo.getConnHandle(), static_cast<int32_t>(mtu), nullptr, 0);
}

void BLELNServerTransport::onKeySubscribe(uint16_t connHandle, uint16_t subValue) {
    if (!acceptingEvents_.load() || subValue == 0) {
        return;
    }
    enqueueEvent(EventType::KeySubscribed, connHandle, 0, nullptr, 0);
}

void BLELNServerTransport::onKeyWrite(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (!acceptingEvents_.load() || data == nullptr || len == 0) {
        return;
    }
    enqueueEvent(EventType::KeyRx, connHandle, 0, data, len);
}

void BLELNServerTransport::onDataWrite(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (!acceptingEvents_.load() || data == nullptr || len == 0) {
        return;
    }
    enqueueEvent(EventType::DataRx, connHandle, 0, data, len);
}

bool BLELNServerTransport::enqueueEvent(EventType type,
                                        uint16_t connHandle,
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

    WorkerEvent ev{type, connHandle, param, heapBuf, len};
    if (xQueueSend(eventQueue_, &ev, pdMS_TO_TICKS(timeoutMs)) != pdPASS) {
        std::free(heapBuf);
        return false;
    }
    return true;
}

// ============================================================================
// Wątek workera (wyłączny dostęp do peers_)
// ============================================================================

void BLELNServerTransport::workerTaskEntry(void* arg) {
    auto* self = static_cast<BLELNServerTransport*>(arg);
    self->workerLoop();
    self->workerTaskHandle_ = nullptr;
    self->workerExited_.store(true);
    vTaskDelete(nullptr);
}

void BLELNServerTransport::workerLoop() {
    while (running_.load()) {
        WorkerEvent ev{};
        const BaseType_t gotEvent =
            xQueueReceive(eventQueue_, &ev, pdMS_TO_TICKS(defs::WORKER_POLL_TIMEOUT_MS));

        const uint32_t currentMs = nowMs();

        if (gotEvent == pdTRUE) {
            bool shouldBreak = false;

            switch (ev.type) {
                case EventType::Connect:
                    workerHandleConnect(ev.connHandle, static_cast<uint16_t>(ev.param));
                    break;

                case EventType::Disconnect:
                    workerHandleDisconnect(ev.connHandle, static_cast<int>(ev.param));
                    break;

                case EventType::MtuChange:
                    workerHandleMtuChange(ev.connHandle, static_cast<uint16_t>(ev.param));
                    break;

                case EventType::KeySubscribed:
                    workerHandleKeySubscribed(ev.connHandle);
                    break;

                case EventType::KeyRx:
                    workerHandleKeyRx(ev.connHandle, ev.data, ev.len, currentMs);
                    break;

                case EventType::DataRx:
                    workerHandleDataRx(ev.connHandle, ev.data, ev.len, currentMs);
                    break;

                case EventType::SendData:
                    workerHandleSendData(ev.connHandle, ev.data, ev.len);
                    break;

                case EventType::DisconnectPeer:
                    workerHandleDisconnectPeer(ev.connHandle, static_cast<uint8_t>(ev.param));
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

void BLELNServerTransport::workerHandleConnect(uint16_t connHandle, uint16_t mtu) {
    if (findPeer(connHandle) != nullptr) {
        return;
    }

    peers_.push_back(std::unique_ptr<PeerContext>(
        new PeerContext(connHandle, identity_, matchPolicy_, nowMs(), mtu)
    ));
    syncPeerCounters();
}

void BLELNServerTransport::workerHandleDisconnect(uint16_t connHandle, int reason) {
    for (auto it = peers_.begin(); it != peers_.end(); ++it) {
        if ((*it)->connHandle == connHandle) {
            const bool wasAuth = (*it)->wasAuthorised;
            peers_.erase(it);
            syncPeerCounters();

            if (callbacks_.onPeerDisconnected) {
                callbacks_.onPeerDisconnected(connHandle, reason, wasAuth);
            }
            return;
        }
    }
}

void BLELNServerTransport::workerHandleMtuChange(uint16_t connHandle, uint16_t mtu) {
    PeerContext* peer = findPeer(connHandle);
    if (peer != nullptr && mtu >= defs::MIN_ATT_MTU) {
        peer->attMtu = mtu;
    }
}

void BLELNServerTransport::workerHandleKeySubscribed(uint16_t connHandle) {
    PeerContext* peer = findPeer(connHandle);
    if (peer == nullptr) {
        return;
    }

    if (peer->session.getState() != SessionState::Created) {
        return;
    }

    if (srv_ != nullptr) {
        const uint16_t currentMtu = srv_->getPeerMTU(connHandle);
        if (currentMtu >= defs::MIN_ATT_MTU) {
            peer->attMtu = currentMtu;
        }
    }

    std::vector<uint8_t> serverHello;
    const HandshakeStatus status =
        peer->session.startServerHandshake(serverSalt_, sessionEpoch_, serverHello);

    if (status != HandshakeStatus::SendPacket ||
        !sendFramedNotify(*peer, chKeyToCli_, peer->ctrlFramer, serverHello)) {
        failAndDisconnectPeer(*peer, peer->session.getFailReason() != SessionFailReason::None
                                         ? peer->session.getFailReason()
                                         : SessionFailReason::CryptoError);
    }
}

void BLELNServerTransport::workerHandleKeyRx(uint16_t connHandle,
                                             const uint8_t* data,
                                             size_t len,
                                             uint32_t currentMs) {
    PeerContext* peer = findPeer(connHandle);
    if (peer == nullptr || peer->session.getState() == SessionState::Failed) {
        return;
    }

    std::vector<uint8_t> assembled;
    const DeframeStatus dfStatus = peer->ctrlDeframer.pushChunk(data, len, currentMs, assembled);

    if (dfStatus == DeframeStatus::Incomplete) {
        return;
    }
    if (dfStatus != DeframeStatus::Complete) {
        failAndDisconnectPeer(*peer, SessionFailReason::InvalidPacket);
        return;
    }

    std::vector<uint8_t> response;
    const HandshakeStatus hsStatus =
        peer->session.handleControlPacket(assembled.data(), assembled.size(), response);

    switch (hsStatus) {
        case HandshakeStatus::Continue:
            break;

        case HandshakeStatus::SendPacket:
            if (!sendFramedNotify(*peer, chKeyToCli_, peer->ctrlFramer, response)) {
                failAndDisconnectPeer(*peer, SessionFailReason::CryptoError);
            }
            break;

        case HandshakeStatus::SendPacketAndAuthorised:
            if (!sendFramedNotify(*peer, chKeyToCli_, peer->ctrlFramer, response)) {
                failAndDisconnectPeer(*peer, SessionFailReason::CryptoError);
                return;
            }
            peer->wasAuthorised = true;
            syncPeerCounters();
            if (callbacks_.onPeerAuthorised) {
                PeerInfo info{peer->connHandle, peer->session.getSessionId(), peer->session.getPeerCertificate()};
                callbacks_.onPeerAuthorised(info);
            }
            break;

        case HandshakeStatus::Authorised:
            peer->wasAuthorised = true;
            syncPeerCounters();
            if (callbacks_.onPeerAuthorised) {
                PeerInfo info{peer->connHandle, peer->session.getSessionId(), peer->session.getPeerCertificate()};
                callbacks_.onPeerAuthorised(info);
            }
            break;

        case HandshakeStatus::Failed:
            failAndDisconnectPeer(*peer, peer->session.getFailReason());
            break;
    }
}

void BLELNServerTransport::workerHandleDataRx(uint16_t connHandle,
                                              const uint8_t* data,
                                              size_t len,
                                              uint32_t currentMs) {
    PeerContext* peer = findPeer(connHandle);
    if (peer == nullptr) {
        return;
    }

    if (!peer->session.isAuthorised()) {
        workerHandleDisconnectPeer(connHandle, BLE_ERR_CONN_REJ_SECURITY);
        return;
    }

    std::vector<uint8_t> assembled;
    const DeframeStatus dfStatus = peer->dataDeframer.pushChunk(data, len, currentMs, assembled);

    if (dfStatus == DeframeStatus::Incomplete) {
        return;
    }
    if (dfStatus != DeframeStatus::Complete) {
        return;
    }

    std::vector<uint8_t> plain;
    if (!peer->session.decryptData(assembled.data(), assembled.size(), plain)) {
        workerHandleDisconnectPeer(connHandle, BLE_ERR_AUTH_FAIL);
        return;
    }

    if (callbacks_.onMessage && !plain.empty()) {
        callbacks_.onMessage(connHandle, plain.data(), plain.size());
    }
}

void BLELNServerTransport::workerHandleSendData(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
        return;
    }

    if (connHandle == defs::BROADCAST_HANDLE) {
        for (auto& peerPtr : peers_) {
            if (peerPtr->session.isAuthorised()) {
                sendEncryptedToPeer(*peerPtr, data, len);
            }
        }
        return;
    }

    PeerContext* peer = findPeer(connHandle);
    if (peer != nullptr && peer->session.isAuthorised()) {
        sendEncryptedToPeer(*peer, data, len);
    }
}

void BLELNServerTransport::workerHandleDisconnectPeer(uint16_t connHandle, uint8_t reason) {
    if (srv_ != nullptr) {
        srv_->disconnect(connHandle, reason);
    }
}

void BLELNServerTransport::workerTickTimeouts(uint32_t currentMs) {
    for (auto& peerPtr : peers_) {
        PeerContext& peer = *peerPtr;

        if (peer.session.isHandshakeTimedOut(currentMs, defs::HANDSHAKE_TIMEOUT_MS)) {
            peer.session.markTimedOut();
            failAndDisconnectPeer(peer, SessionFailReason::HandshakeTimeout);
            continue;
        }

        peer.ctrlDeframer.expireIfTimedOut(currentMs);
        peer.dataDeframer.expireIfTimedOut(currentMs);
    }
}

void BLELNServerTransport::workerShutdownCleanup() {
    if (srv_ != nullptr) {
        for (auto& peerPtr : peers_) {
            srv_->disconnect(peerPtr->connHandle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    peers_.clear();
    syncPeerCounters();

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

BLELNServerTransport::PeerContext* BLELNServerTransport::findPeer(uint16_t connHandle) {
    for (auto& peerPtr : peers_) {
        if (peerPtr->connHandle == connHandle) {
            return peerPtr.get();
        }
    }
    return nullptr;
}

bool BLELNServerTransport::sendFramedNotify(PeerContext& peer,
                                            NimBLECharacteristic* ch,
                                            BLELNFramer& framer,
                                            const std::vector<uint8_t>& wirePacket) {
    if (ch == nullptr || wirePacket.empty()) {
        return false;
    }

    uint16_t effectiveMtu = peer.attMtu;
    if (srv_ != nullptr) {
        const uint16_t liveMtu = srv_->getPeerMTU(peer.connHandle);
        if (liveMtu >= defs::MIN_ATT_MTU) {
            effectiveMtu = liveMtu;
            peer.attMtu  = liveMtu;
        }
    }

    const size_t maxChunk = BLELNFramer::maxChunkBytesFromMtu(effectiveMtu);
    return framer.encode(wirePacket.data(), wirePacket.size(), maxChunk,
                         [ch, handle = peer.connHandle](const uint8_t* chunk, size_t chunkLen) {
                             for (uint8_t attempt = 0; attempt < defs::NOTIFY_MAX_RETRIES; ++attempt) {
                                 if (ch->notify(chunk, chunkLen, handle)) {
                                     return true;
                                 }
                                 vTaskDelay(pdMS_TO_TICKS(defs::NOTIFY_RETRY_DELAY_MS));
                             }
                             return false;
                         });
}

bool BLELNServerTransport::sendEncryptedToPeer(PeerContext& peer, const uint8_t* data, size_t len) {
    if (!peer.session.isAuthorised()) {
        return false;
    }

    std::vector<uint8_t> wire;
    if (!peer.session.encryptData(data, len, wire)) {
        return false;
    }

    return sendFramedNotify(peer, chDataToCli_, peer.dataFramer, wire);
}

void BLELNServerTransport::failAndDisconnectPeer(PeerContext& peer, SessionFailReason reason) {
    if (callbacks_.onAuthFailed) {
        callbacks_.onAuthFailed(peer.connHandle, reason);
    }
    workerHandleDisconnectPeer(peer.connHandle, mapFailReasonToBleErr(reason));
}

void BLELNServerTransport::syncPeerCounters() {
    size_t authCnt = 0;
    for (const auto& peerPtr : peers_) {
        if (peerPtr->session.isAuthorised()) {
            ++authCnt;
        }
    }
    connectedCount_.store(peers_.size());
    authorisedCount_.store(authCnt);
}

uint32_t BLELNServerTransport::nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
}

uint8_t BLELNServerTransport::mapFailReasonToBleErr(SessionFailReason reason) {
    if (reason == SessionFailReason::UserNotAllowed) {
        return BLE_ERR_CONN_REJ_SECURITY;
    }
    return BLE_ERR_AUTH_FAIL;
}

} // namespace bleln