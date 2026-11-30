//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNCLIENTTRANSPORT_H
#define MGLIGHTFW_BLELNCLIENTTRANSPORT_H

#include <atomic>
#include <cstddef>
#include <cstdint>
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

enum class ClientState : uint8_t {
    Stopped,
    Idle,
    Connecting,
    Handshaking,
    Authorised
};

class BLELNClientTransport : private NimBLEClientCallbacks {
public:
    BLELNClientTransport(BLELNRadio& radio, const BLELNIdentity& identity);
    ~BLELNClientTransport() override;

    BLELNClientTransport(const BLELNClientTransport&) = delete;
    BLELNClientTransport& operator=(const BLELNClientTransport&) = delete;
    BLELNClientTransport(BLELNClientTransport&&) = delete;
    BLELNClientTransport& operator=(BLELNClientTransport&&) = delete;


    bool start(UserMatchPolicy matchPolicy, ClientCallbacks callbacks);
    void stop();

    bool connect(const NimBLEAddress& address,
                 const std::string& serviceUuid = defs::DEFAULT_SERVICE_UUID);

    bool disconnect(uint8_t reason = BLE_ERR_REM_USER_CONN_TERM);

    bool sendData(const uint8_t* data, size_t len);
    bool sendData(const std::string& msg);


    ClientState getState() const;
    bool isRunning() const;
    bool isConnected() const;
    bool isAuthorised() const;

private:
    enum class EventType : uint8_t {
        ConnectRequest,
        DisconnectRequest,
        BleConnected,
        BleConnectFailed,
        BleDisconnected,
        KeyRx,
        DataRx,
        SendData,
        Stop
    };

    struct ConnectRequestPayload {
        NimBLEAddress address{};
        char          serviceUuid[40]{};
    };

    struct WorkerEvent {
        EventType type   = EventType::Stop;
        uint16_t  handle = 0;
        int32_t   param  = 0; // reason
        uint8_t*  data   = nullptr;
        size_t    len    = 0;
    };

    void onConnect(NimBLEClient* pClient) override;
    void onConnectFail(NimBLEClient* pClient, int reason) override;
    void onDisconnect(NimBLEClient* pClient, int reason) override;

    void onKeyNotify(NimBLERemoteCharacteristic* ch, uint8_t* pData, size_t length, bool isNotify);
    void onDataNotify(NimBLERemoteCharacteristic* ch, uint8_t* pData, size_t length, bool isNotify);

    bool enqueueEvent(EventType type,
                      uint16_t handle,
                      int32_t param,
                      const uint8_t* data,
                      size_t len,
                      uint32_t timeoutMs = defs::QUEUE_SEND_TIMEOUT_MS);

    static void workerTaskEntry(void* arg);
    void workerLoop();

    void workerHandleConnectRequest(const ConnectRequestPayload& req);
    void workerHandleDisconnectRequest(uint8_t reason);
    void workerHandleBleConnected(uint16_t connHandle);
    void workerHandleBleConnectFailed(int reason);
    void workerHandleBleDisconnected(int reason);
    void workerHandleKeyRx(const uint8_t* data, size_t len, uint32_t currentMs);
    void workerHandleDataRx(const uint8_t* data, size_t len, uint32_t currentMs);
    void workerHandleSendData(const uint8_t* data, size_t len);
    void workerTickTimeouts(uint32_t currentMs);
    void workerShutdownCleanup();

    bool discoverAndSubscribe(uint16_t connHandle);
    bool sendFramedWrite(NimBLERemoteCharacteristic* ch,
                         BLELNFramer& framer,
                         const std::vector<uint8_t>& wirePacket);
    void failAndDisconnect(SessionFailReason reason);
    void resetActiveSession();

    static uint32_t nowMs();
    static uint8_t mapFailReasonToBleErr(SessionFailReason reason);

    BLELNRadio&          radio_;
    const BLELNIdentity& identity_;
    UserMatchPolicy      matchPolicy_ = UserMatchPolicy::SameUserOnly;
    ClientCallbacks      callbacks_{};

    QueueHandle_t            eventQueue_       = nullptr;
    TaskHandle_t             workerTaskHandle_ = nullptr;
    std::atomic<bool>        running_{false};
    std::atomic<bool>        acceptingEvents_{false};
    std::atomic<bool>        workerExited_{true};
    std::atomic<ClientState> clientState_{ClientState::Stopped};

    NimBLEClient*               client_       = nullptr;
    NimBLERemoteCharacteristic* chKeyToCli_   = nullptr;
    NimBLERemoteCharacteristic* chKeyToSer_   = nullptr;
    NimBLERemoteCharacteristic* chDataToCli_  = nullptr;
    NimBLERemoteCharacteristic* chDataToSer_  = nullptr;

    std::string                   targetServiceUuid_;
    std::unique_ptr<BLELNSession> session_;
    bool                          wasAuthorised_ = false;

    BLELNFramer   ctrlFramer_;
    BLELNDeframer ctrlDeframer_;
    BLELNFramer   dataFramer_;
    BLELNDeframer dataDeframer_;
};

} // namespace bleln



#endif //MGLIGHTFW_BLELNCLIENTTRANSPORT_H
