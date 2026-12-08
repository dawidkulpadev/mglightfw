//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNSERVERTRANSPORT_H
#define MGLIGHTFW_BLELNSERVERTRANSPORT_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "BLELNDefs.h"
#include "BLELNFramer.h"
#include "BLELNIdentity.h"
#include "BLELNRadio.h"
#include "BLELNSession.h"

namespace bleln {

class BLELNServerTransport : private NimBLEServerCallbacks {
public:
    BLELNServerTransport(BLELNRadio& radio, const BLELNIdentity& identity);
    ~BLELNServerTransport() override;

    BLELNServerTransport(const BLELNServerTransport&) = delete;
    BLELNServerTransport& operator=(const BLELNServerTransport&) = delete;
    BLELNServerTransport(BLELNServerTransport&&) = delete;
    BLELNServerTransport& operator=(BLELNServerTransport&&) = delete;

    bool start(const std::string& serviceUuid,
           UserMatchPolicy matchPolicy,
           ServerCallbacks callbacks,
           const std::string& advName = "",
           bool isForceServer = false);


    void stop();


    bool sendData(uint16_t connHandle, const uint8_t* data, size_t len);
    bool sendData(uint16_t connHandle, const std::string& msg);

    bool sendDataToAll(const uint8_t* data, size_t len);
    bool sendDataToAll(const std::string& msg);

    bool disconnectPeer(uint16_t connHandle, uint8_t reason = BLE_ERR_REM_USER_CONN_TERM);


    bool isRunning() const;
    size_t getConnectedCount() const;
    size_t getAuthorisedCount() const;
    bool hasConnectedPeers() const;

private:
    enum class EventType : uint8_t {
        Connect,
        Disconnect,
        MtuChange,
        KeySubscribed,
        KeyRx,
        DataRx,
        SendData,
        DisconnectPeer,
        Stop
    };

    struct WorkerEvent {
        EventType type       = EventType::Stop;
        uint16_t  connHandle = 0;
        int32_t   param      = 0; // reason lub MTU
        uint8_t*  data       = nullptr;
        size_t    len        = 0;
    };

    struct PeerContext {
        uint16_t      connHandle = 0;
        uint16_t      attMtu     = defs::MIN_ATT_MTU;
        bool          wasAuthorised = false;
        BLELNSession  session;
        BLELNFramer   ctrlFramer;
        BLELNDeframer ctrlDeframer;
        BLELNFramer   dataFramer;
        BLELNDeframer dataDeframer;

        PeerContext(uint16_t handle,
                    const BLELNIdentity& identity,
                    UserMatchPolicy policy,
                    uint32_t nowMs,
                    uint16_t initialMtu);
    };

    class KeyTxCallbacks : public NimBLECharacteristicCallbacks {
    public:
        explicit KeyTxCallbacks(BLELNServerTransport& parent) : parent_(parent) {}
        void onSubscribe(NimBLECharacteristic* ch, NimBLEConnInfo& connInfo, uint16_t subValue) override;
    private:
        BLELNServerTransport& parent_;
    };

    class KeyRxCallbacks : public NimBLECharacteristicCallbacks {
    public:
        explicit KeyRxCallbacks(BLELNServerTransport& parent) : parent_(parent) {}
        void onWrite(NimBLECharacteristic* ch, NimBLEConnInfo& connInfo) override;
    private:
        BLELNServerTransport& parent_;
    };

    class DataRxCallbacks : public NimBLECharacteristicCallbacks {
    public:
        explicit DataRxCallbacks(BLELNServerTransport& parent) : parent_(parent) {}
        void onWrite(NimBLECharacteristic* ch, NimBLEConnInfo& connInfo) override;
    private:
        BLELNServerTransport& parent_;
    };

    void onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) override;
    void onDisconnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo, int reason) override;
    void onMTUChange(uint16_t mtu, NimBLEConnInfo& connInfo) override;

    void onKeySubscribe(uint16_t connHandle, uint16_t subValue);
    void onKeyWrite(uint16_t connHandle, const uint8_t* data, size_t len);
    void onDataWrite(uint16_t connHandle, const uint8_t* data, size_t len);

    bool enqueueEvent(EventType type,
                      uint16_t connHandle,
                      int32_t param,
                      const uint8_t* data,
                      size_t len,
                      uint32_t timeoutMs = defs::QUEUE_SEND_TIMEOUT_MS);

    static void workerTaskEntry(void* arg);
    void workerLoop();
    void workerHandleConnect(uint16_t connHandle, uint16_t mtu);
    void workerHandleDisconnect(uint16_t connHandle, int reason);
    void workerHandleMtuChange(uint16_t connHandle, uint16_t mtu);
    void workerHandleKeySubscribed(uint16_t connHandle);
    void workerHandleKeyRx(uint16_t connHandle, const uint8_t* data, size_t len, uint32_t nowMs);
    void workerHandleDataRx(uint16_t connHandle, const uint8_t* data, size_t len, uint32_t nowMs);
    void workerHandleSendData(uint16_t connHandle, const uint8_t* data, size_t len);
    void workerHandleDisconnectPeer(uint16_t connHandle, uint8_t reason);
    void workerTickTimeouts(uint32_t nowMs);
    void workerShutdownCleanup();

    PeerContext* findPeer(uint16_t connHandle);
    bool sendFramedNotify(PeerContext& peer,
                          NimBLECharacteristic* ch,
                          BLELNFramer& framer,
                          const std::vector<uint8_t>& wirePacket);
    bool sendEncryptedToPeer(PeerContext& peer, const uint8_t* data, size_t len);
    void failAndDisconnectPeer(PeerContext& peer, SessionFailReason reason);
    void syncPeerCounters();

    static uint32_t nowMs();
    static uint8_t mapFailReasonToBleErr(SessionFailReason reason);

    BLELNRadio&          radio_;
    const BLELNIdentity& identity_;
    UserMatchPolicy      matchPolicy_ = UserMatchPolicy::SameUserOnly;
    ServerCallbacks      callbacks_{};

    NimBLEServer*         srv_        = nullptr;
    NimBLECharacteristic* chKeyToCli_ = nullptr;
    NimBLECharacteristic* chKeyToSer_ = nullptr;
    NimBLECharacteristic* chDataToCli_ = nullptr;
    NimBLECharacteristic* chDataToSer_ = nullptr;

    KeyTxCallbacks  keyTxCb_;
    KeyRxCallbacks  keyRxCb_;
    DataRxCallbacks dataRxCb_;

    uint8_t  serverSalt_[BLELNSession::SALT_LEN]{};
    uint32_t sessionEpoch_ = 0;

    QueueHandle_t       eventQueue_       = nullptr;
    TaskHandle_t        workerTaskHandle_ = nullptr;
    std::atomic<bool>   running_{false};
    std::atomic<bool>   acceptingEvents_{false};
    std::atomic<bool>   workerExited_{true};
    std::atomic<size_t> connectedCount_{0};
    std::atomic<size_t> authorisedCount_{0};

    std::list<std::unique_ptr<PeerContext>> peers_;
};

} // namespace bleln



#endif //MGLIGHTFW_BLELNSERVERTRANSPORT_H
