//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNSESSION_H
#define MGLIGHTFW_BLELNSESSION_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "BLELNCrypto.h"
#include "BLELNIdentity.h"

namespace bleln {

enum class SessionRole : uint8_t {
    Server,
    Client
};

enum class SessionState : uint8_t {
    Created,
    WaitingClientHello, // Server wysłał ServerHello, czeka na ClientHello
    WaitingServerHello, // Client czeka na ServerHello
    WaitingServerAuth,  // Client wysłał ClientHello, czeka na ServerAuth
    WaitingClientAuth,  // Server wysłał ServerAuth, czeka na ClientAuth
    WaitingAuthFinish,  // Client wysłał ClientAuth, czeka na AuthFinish
    Authorised,
    Failed
};

enum class HandshakeStatus : uint8_t {
    Continue,                // Brak pakietu do wysłania, handshake trwa
    SendPacket,              // Wyślij outControlPacket po kanale KEY
    Authorised,              // Handshake zakończony sukcesem (brak pakietu do wysłania)
    SendPacketAndAuthorised, // Wyślij outControlPacket po kanale KEY, po czym sesja jest Authorised
    Failed                   // Błąd protokołu/krypto — rozłącz połączenie
};

enum class SessionFailReason : uint8_t {
    None,
    InvalidState,
    InvalidIdentity,
    InvalidPacket,
    UnsupportedVersion,
    CryptoError,
    CertificateInvalid,
    UserNotAllowed,
    SignatureInvalid,
    AuthRejected,
    DecryptOrReplayError,
    CounterExhausted,
    HandshakeTimeout
};

class BLELNSession {
public:
    static constexpr uint8_t PROTO_VERSION        = 1;
    static constexpr size_t  SALT_LEN             = 32;
    static constexpr size_t  NONCE_LEN            = 16;
    static constexpr size_t  IV_PREFIX_LEN        = 8;
    static constexpr size_t  CTR_LEN              = 4;
    static constexpr size_t  RECORD_OVERHEAD_LEN  = CTR_LEN + BLELNCrypto::AES_GCM_TAG_LEN; // 20 B

    static constexpr size_t  SERVER_HELLO_LEN     = 1 + 1 + 4 + SALT_LEN + BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN + NONCE_LEN; // 119 B
    static constexpr size_t  CLIENT_HELLO_LEN     = 1 + 1 + BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN + NONCE_LEN;                 // 83 B
    static constexpr size_t  AUTH_PLAIN_LEN       = 1 + BLELNIdentity::SIGNED_CERT_LEN + BLELNCrypto::P256_SIG_LEN;           // 207 B
    static constexpr size_t  AUTH_FINISH_PLAIN_LEN = 2;                                                                      // 2 B

    BLELNSession(uint16_t connHandle,
                 SessionRole role,
                 const BLELNIdentity& identity,
                 UserMatchPolicy matchPolicy,
                 uint32_t createdAtMs);
    ~BLELNSession();

    BLELNSession(const BLELNSession&) = delete;
    BLELNSession& operator=(const BLELNSession&) = delete;
    BLELNSession(BLELNSession&&) = delete;
    BLELNSession& operator=(BLELNSession&&) = delete;

    // --- Rozpoczęcie handshake'u ---

    HandshakeStatus startServerHandshake(const uint8_t serverSalt32[SALT_LEN],
                                         uint32_t sessionEpoch,
                                         std::vector<uint8_t>& outControlPacket);

    HandshakeStatus startClientHandshake();

    // --- Obsługa pakietów sterujących (kanał KEY) ---

    HandshakeStatus handleControlPacket(const uint8_t* inData,
                                        size_t inLen,
                                        std::vector<uint8_t>& outControlPacket);

    // --- Szyfrowanie i deszyfrowanie danych aplikacji (kanał DATA tylko w stanie Authorised) ---

    bool encryptData(const uint8_t* plaintext,
                     size_t plaintextLen,
                     std::vector<uint8_t>& outWirePacket);

    bool decryptData(const uint8_t* wirePacket,
                     size_t wireLen,
                     std::vector<uint8_t>& outPlaintext);

    // --- Timeout i diagnostyka ---

    bool isHandshakeTimedOut(uint32_t nowMs, uint32_t timeoutMs) const;
    void markTimedOut();
    uint32_t getAgeMs(uint32_t nowMs) const;

    uint16_t getConnHandle() const;
    SessionRole getRole() const;
    SessionState getState() const;
    SessionFailReason getFailReason() const;
    bool isAuthorised() const;
    uint16_t getSessionId() const;
    const CertificateData& getPeerCertificate() const;

private:
    enum class Channel : uint8_t {
        Control = 0x01,
        Data    = 0x02
    };

    enum class Direction : uint8_t {
        ServerToClient = 0x01,
        ClientToServer = 0x02
    };

    enum class CtrlMsgType : uint8_t {
        ServerHello = 0x01,
        ClientHello = 0x02,
        ServerAuth  = 0x03,
        ClientAuth  = 0x04,
        AuthFinish  = 0x05
    };

    HandshakeStatus handleClientHello(const uint8_t* data, size_t len, std::vector<uint8_t>& outPacket);
    HandshakeStatus handleServerHello(const uint8_t* data, size_t len, std::vector<uint8_t>& outPacket);
    HandshakeStatus handleServerAuth(const uint8_t* data, size_t len, std::vector<uint8_t>& outPacket);
    HandshakeStatus handleClientAuth(const uint8_t* data, size_t len, std::vector<uint8_t>& outPacket);
    HandshakeStatus handleAuthFinish(const uint8_t* data, size_t len);

    bool deriveKeysAndTranscript(const uint8_t srvPub65[BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN],
                                 const uint8_t cliPub65[BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN],
                                 const uint8_t srvNonce16[NONCE_LEN],
                                 const uint8_t cliNonce16[NONCE_LEN]);

    bool computeServerAuthHash(const uint8_t srvCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                               uint8_t outHash32[BLELNCrypto::SHA256_LEN]) const;

    bool computeClientAuthHash(const uint8_t cliCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                               const uint8_t srvCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                               uint8_t outHash32[BLELNCrypto::SHA256_LEN]) const;

    bool encryptRecord(Channel channel,
                       const uint8_t* plaintext,
                       size_t plaintextLen,
                       std::vector<uint8_t>& outWirePacket);

    bool decryptRecord(Channel channel,
                       const uint8_t* wirePacket,
                       size_t wireLen,
                       std::vector<uint8_t>& outPlaintext);

    void buildAad(Channel channel, Direction dir, uint32_t ctr, uint8_t outAad[18]) const;

    HandshakeStatus fail(SessionFailReason reason);
    void clearHandshakeTemp();
    void clearAllSecrets();

    // Identyfikacja połączenia i polityka
    uint16_t             connHandle_   = 0;
    SessionRole          role_         = SessionRole::Client;
    const BLELNIdentity* identity_     = nullptr;
    UserMatchPolicy      matchPolicy_  = UserMatchPolicy::SameUserOnly;
    uint32_t             createdAtMs_  = 0;

    SessionState         state_        = SessionState::Created;
    SessionFailReason    failReason_   = SessionFailReason::None;

    // Parametry i klucze aktywnej sesji
    bool                 keysDerived_  = false;
    uint32_t             epoch_        = 0;
    uint16_t             sid_          = 0;

    uint8_t              txKey_[BLELNCrypto::AES256_KEY_LEN]{};
    uint8_t              rxKey_[BLELNCrypto::AES256_KEY_LEN]{};
    uint8_t              txIvPrefix_[IV_PREFIX_LEN]{};
    uint8_t              rxIvPrefix_[IV_PREFIX_LEN]{};
    uint32_t             txCtr_        = 0;
    uint32_t             rxLastCtr_    = 0;

    CertificateData      peerCert_{};

    BLELNCrypto::EcdhKeyPair myEcdh_{};
    uint8_t              srvSalt_[SALT_LEN]{};
    uint8_t              srvNonce_[NONCE_LEN]{};
    uint8_t              transcriptHash_[BLELNCrypto::SHA256_LEN]{};
    uint8_t              srvCertRaw_[BLELNIdentity::SIGNED_CERT_LEN]{};
};

} // namespace bleln



#endif //MGLIGHTFW_BLELNSESSION_H
