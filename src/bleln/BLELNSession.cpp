//
// Created by dkulpa on 29.11.2026.
//
#include "BLELNSession.h"

#include <cstring>
#include <limits>

namespace bleln {

namespace {

constexpr char   DOMAIN_TRANSCRIPT[] = "BLELNv1|transcript";
constexpr char   DOMAIN_KEYS[]       = "BLELNv1|keys";
constexpr char   DOMAIN_AUTH_SRV[]   = "BLELNv1|auth|S";
constexpr char   DOMAIN_AUTH_CLI[]   = "BLELNv1|auth|C";
constexpr char   AAD_PREFIX[]        = "BLELN1";

constexpr size_t DOMAIN_TRANSCRIPT_LEN = sizeof(DOMAIN_TRANSCRIPT) - 1;
constexpr size_t DOMAIN_KEYS_LEN       = sizeof(DOMAIN_KEYS) - 1;
constexpr size_t DOMAIN_AUTH_SRV_LEN   = sizeof(DOMAIN_AUTH_SRV) - 1;
constexpr size_t DOMAIN_AUTH_CLI_LEN   = sizeof(DOMAIN_AUTH_CLI) - 1;
constexpr size_t AAD_PREFIX_LEN        = sizeof(AAD_PREFIX) - 1;

constexpr uint8_t AUTH_STATUS_OK = 0x00;

void writeLe32(uint8_t* dst, uint32_t val) {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

uint32_t readLe32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0])) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

void writeBe32(uint8_t* dst, uint32_t val) {
    dst[0] = static_cast<uint8_t>((val >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(val & 0xFFu);
}

uint32_t readBe32(const uint8_t* src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           (static_cast<uint32_t>(src[3]));
}

void writeBe16(uint8_t* dst, uint16_t val) {
    dst[0] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(val & 0xFFu);
}

uint16_t readBe16(const uint8_t* src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

} // namespace

// ============================================================================
// Cykl życia
// ============================================================================

BLELNSession::BLELNSession(uint16_t connHandle,
                           SessionRole role,
                           const BLELNIdentity& identity,
                           UserMatchPolicy matchPolicy,
                           uint32_t createdAtMs)
    : connHandle_(connHandle),
      role_(role),
      identity_(&identity),
      matchPolicy_(matchPolicy),
      createdAtMs_(createdAtMs) {}

BLELNSession::~BLELNSession() {
    clearAllSecrets();
}

// ============================================================================
// Start handshake'u
// ============================================================================

HandshakeStatus BLELNSession::startServerHandshake(const uint8_t serverSalt32[SALT_LEN],
                                                   uint32_t sessionEpoch,
                                                   std::vector<uint8_t>& outControlPacket) {
    outControlPacket.clear();

    if (role_ != SessionRole::Server || state_ != SessionState::Created) {
        return fail(SessionFailReason::InvalidState);
    }
    if (identity_ == nullptr || !identity_->isInitialized()) {
        return fail(SessionFailReason::InvalidIdentity);
    }
    if (serverSalt32 == nullptr) {
        return fail(SessionFailReason::InvalidPacket);
    }

    if (!BLELNCrypto::ecdhGenerateKeyPair(myEcdh_) ||
        !BLELNCrypto::randomBytes(srvNonce_, NONCE_LEN)) {
        return fail(SessionFailReason::CryptoError);
    }

    std::memcpy(srvSalt_, serverSalt32, SALT_LEN);
    epoch_ = sessionEpoch;

    // Flight 1: [type=0x01][ver=1][epochLE:4][salt:32][srvPub:65][srvNonce:16]
    outControlPacket.resize(SERVER_HELLO_LEN);
    uint8_t* p = outControlPacket.data();
    *p++ = static_cast<uint8_t>(CtrlMsgType::ServerHello);
    *p++ = PROTO_VERSION;
    writeLe32(p, epoch_);                                                  p += 4;
    std::memcpy(p, srvSalt_, SALT_LEN);                                    p += SALT_LEN;
    std::memcpy(p, myEcdh_.pub, BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN);      p += BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN;
    std::memcpy(p, srvNonce_, NONCE_LEN);

    state_ = SessionState::WaitingClientHello;
    return HandshakeStatus::SendPacket;
}

HandshakeStatus BLELNSession::startClientHandshake() {
    if (role_ != SessionRole::Client || state_ != SessionState::Created) {
        return fail(SessionFailReason::InvalidState);
    }
    if (identity_ == nullptr || !identity_->isInitialized()) {
        return fail(SessionFailReason::InvalidIdentity);
    }

    state_ = SessionState::WaitingServerHello;
    return HandshakeStatus::Continue;
}

// ============================================================================
// Dyspozytor pakietów sterujących (kanał KEY)
// ============================================================================

HandshakeStatus BLELNSession::handleControlPacket(const uint8_t* inData,
                                                  size_t inLen,
                                                  std::vector<uint8_t>& outControlPacket) {
    outControlPacket.clear();

    if (identity_ == nullptr || !identity_->isInitialized()) {
        return fail(SessionFailReason::InvalidIdentity);
    }
    if (inData == nullptr || inLen == 0) {
        return fail(SessionFailReason::InvalidPacket);
    }

    switch (state_) {
        case SessionState::WaitingClientHello:
            return handleClientHello(inData, inLen, outControlPacket);

        case SessionState::WaitingServerHello:
            return handleServerHello(inData, inLen, outControlPacket);

        case SessionState::WaitingServerAuth:
            return handleServerAuth(inData, inLen, outControlPacket);

        case SessionState::WaitingClientAuth:
            return handleClientAuth(inData, inLen, outControlPacket);

        case SessionState::WaitingAuthFinish:
            return handleAuthFinish(inData, inLen);

        default:
            return fail(SessionFailReason::InvalidState);
    }
}

// ============================================================================
// Poszczególne kroki handshake'u
// ============================================================================

HandshakeStatus BLELNSession::handleClientHello(const uint8_t* data,
                                                size_t len,
                                                std::vector<uint8_t>& outPacket) {
    if (len != CLIENT_HELLO_LEN || data[0] != static_cast<uint8_t>(CtrlMsgType::ClientHello)) {
        return fail(SessionFailReason::InvalidPacket);
    }
    if (data[1] != PROTO_VERSION) {
        return fail(SessionFailReason::UnsupportedVersion);
    }

    const uint8_t* cliPub   = data + 2;
    const uint8_t* cliNonce = cliPub + BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN;

    if (!deriveKeysAndTranscript(myEcdh_.pub, cliPub, srvNonce_, cliNonce)) {
        return fail(SessionFailReason::CryptoError);
    }

    if (!identity_->exportSignedCertificate(srvCertRaw_)) {
        return fail(SessionFailReason::InvalidIdentity);
    }

    uint8_t authHash[BLELNCrypto::SHA256_LEN]{};
    uint8_t srvSig[BLELNCrypto::P256_SIG_LEN]{};

    const bool signedOk = computeServerAuthHash(srvCertRaw_, authHash) &&
                          identity_->signHash(authHash, srvSig);
    BLELNCrypto::zeroize(authHash, sizeof(authHash));

    if (!signedOk) {
        BLELNCrypto::zeroize(srvSig, sizeof(srvSig));
        return fail(SessionFailReason::CryptoError);
    }

    // Flight 3: [type=0x03][srvCert:142][srvSig:64] (szyfrowane)
    uint8_t plain[AUTH_PLAIN_LEN]{};
    plain[0] = static_cast<uint8_t>(CtrlMsgType::ServerAuth);
    std::memcpy(plain + 1, srvCertRaw_, BLELNIdentity::SIGNED_CERT_LEN);
    std::memcpy(plain + 1 + BLELNIdentity::SIGNED_CERT_LEN, srvSig, BLELNCrypto::P256_SIG_LEN);
    BLELNCrypto::zeroize(srvSig, sizeof(srvSig));

    const bool encOk = encryptRecord(Channel::Control, plain, sizeof(plain), outPacket);
    BLELNCrypto::zeroize(plain, sizeof(plain));

    if (!encOk) {
        return fail(SessionFailReason::CryptoError);
    }

    state_ = SessionState::WaitingClientAuth;
    return HandshakeStatus::SendPacket;
}

HandshakeStatus BLELNSession::handleServerHello(const uint8_t* data,
                                                size_t len,
                                                std::vector<uint8_t>& outPacket) {
    if (len != SERVER_HELLO_LEN || data[0] != static_cast<uint8_t>(CtrlMsgType::ServerHello)) {
        return fail(SessionFailReason::InvalidPacket);
    }
    if (data[1] != PROTO_VERSION) {
        return fail(SessionFailReason::UnsupportedVersion);
    }

    const uint8_t* p = data + 2;
    epoch_ = readLe32(p);                                                  p += 4;
    std::memcpy(srvSalt_, p, SALT_LEN);                                    p += SALT_LEN;
    const uint8_t* srvPub = p;                                             p += BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN;
    std::memcpy(srvNonce_, p, NONCE_LEN);

    uint8_t cliNonce[NONCE_LEN]{};
    if (!BLELNCrypto::ecdhGenerateKeyPair(myEcdh_) ||
        !BLELNCrypto::randomBytes(cliNonce, NONCE_LEN)) {
        return fail(SessionFailReason::CryptoError);
    }

    // Flight 2: [type=0x02][ver=1][cliPub:65][cliNonce:16]
    outPacket.resize(CLIENT_HELLO_LEN);
    uint8_t* out = outPacket.data();
    *out++ = static_cast<uint8_t>(CtrlMsgType::ClientHello);
    *out++ = PROTO_VERSION;
    std::memcpy(out, myEcdh_.pub, BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN);    out += BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN;
    std::memcpy(out, cliNonce, NONCE_LEN);

    const bool derived = deriveKeysAndTranscript(srvPub, myEcdh_.pub, srvNonce_, cliNonce);
    BLELNCrypto::zeroize(cliNonce, sizeof(cliNonce));

    if (!derived) {
        outPacket.clear();
        return fail(SessionFailReason::CryptoError);
    }

    state_ = SessionState::WaitingServerAuth;
    return HandshakeStatus::SendPacket;
}

HandshakeStatus BLELNSession::handleServerAuth(const uint8_t* data,
                                               size_t len,
                                               std::vector<uint8_t>& outPacket) {
    std::vector<uint8_t> plain;
    if (!decryptRecord(Channel::Control, data, len, plain)) {
        return fail(SessionFailReason::DecryptOrReplayError);
    }

    if (plain.size() != AUTH_PLAIN_LEN || plain[0] != static_cast<uint8_t>(CtrlMsgType::ServerAuth)) {
        return fail(SessionFailReason::InvalidPacket);
    }

    const uint8_t* srvCertPtr = plain.data() + 1;
    const uint8_t* srvSigPtr  = srvCertPtr + BLELNIdentity::SIGNED_CERT_LEN;

    CertificateData parsedSrvCert{};
    if (!identity_->verifyPeerCertificate(srvCertPtr, BLELNIdentity::SIGNED_CERT_LEN, parsedSrvCert)) {
        return fail(SessionFailReason::CertificateInvalid);
    }

    if (!identity_->isPeerUserAllowed(parsedSrvCert, matchPolicy_)) {
        return fail(SessionFailReason::UserNotAllowed);
    }

    uint8_t srvAuthHash[BLELNCrypto::SHA256_LEN]{};
    const bool srvSigOk = computeServerAuthHash(srvCertPtr, srvAuthHash) &&
                          BLELNIdentity::verifyPeerHash(parsedSrvCert, srvAuthHash, srvSigPtr);
    BLELNCrypto::zeroize(srvAuthHash, sizeof(srvAuthHash));

    if (!srvSigOk) {
        return fail(SessionFailReason::SignatureInvalid);
    }

    peerCert_ = parsedSrvCert;
    std::memcpy(srvCertRaw_, srvCertPtr, BLELNIdentity::SIGNED_CERT_LEN);

    // Przygotowanie Flight 4 (ClientAuth)
    uint8_t cliCertRaw[BLELNIdentity::SIGNED_CERT_LEN]{};
    if (!identity_->exportSignedCertificate(cliCertRaw)) {
        return fail(SessionFailReason::InvalidIdentity);
    }

    uint8_t cliAuthHash[BLELNCrypto::SHA256_LEN]{};
    uint8_t cliSig[BLELNCrypto::P256_SIG_LEN]{};
    const bool cliSignedOk = computeClientAuthHash(cliCertRaw, srvCertRaw_, cliAuthHash) &&
                             identity_->signHash(cliAuthHash, cliSig);
    BLELNCrypto::zeroize(cliAuthHash, sizeof(cliAuthHash));

    if (!cliSignedOk) {
        BLELNCrypto::zeroize(cliCertRaw, sizeof(cliCertRaw));
        BLELNCrypto::zeroize(cliSig, sizeof(cliSig));
        return fail(SessionFailReason::CryptoError);
    }

    uint8_t outPlain[AUTH_PLAIN_LEN]{};
    outPlain[0] = static_cast<uint8_t>(CtrlMsgType::ClientAuth);
    std::memcpy(outPlain + 1, cliCertRaw, BLELNIdentity::SIGNED_CERT_LEN);
    std::memcpy(outPlain + 1 + BLELNIdentity::SIGNED_CERT_LEN, cliSig, BLELNCrypto::P256_SIG_LEN);

    BLELNCrypto::zeroize(cliCertRaw, sizeof(cliCertRaw));
    BLELNCrypto::zeroize(cliSig, sizeof(cliSig));

    const bool encOk = encryptRecord(Channel::Control, outPlain, sizeof(outPlain), outPacket);
    BLELNCrypto::zeroize(outPlain, sizeof(outPlain));

    if (!encOk) {
        return fail(SessionFailReason::CryptoError);
    }

    clearHandshakeTemp();
    state_ = SessionState::WaitingAuthFinish;
    return HandshakeStatus::SendPacket;
}

HandshakeStatus BLELNSession::handleClientAuth(const uint8_t* data,
                                               size_t len,
                                               std::vector<uint8_t>& outPacket) {
    std::vector<uint8_t> plain;
    if (!decryptRecord(Channel::Control, data, len, plain)) {
        return fail(SessionFailReason::DecryptOrReplayError);
    }

    if (plain.size() != AUTH_PLAIN_LEN || plain[0] != static_cast<uint8_t>(CtrlMsgType::ClientAuth)) {
        return fail(SessionFailReason::InvalidPacket);
    }

    const uint8_t* cliCertPtr = plain.data() + 1;
    const uint8_t* cliSigPtr  = cliCertPtr + BLELNIdentity::SIGNED_CERT_LEN;

    CertificateData parsedCliCert{};
    if (!identity_->verifyPeerCertificate(cliCertPtr, BLELNIdentity::SIGNED_CERT_LEN, parsedCliCert)) {
        return fail(SessionFailReason::CertificateInvalid);
    }

    if (!identity_->isPeerUserAllowed(parsedCliCert, matchPolicy_)) {
        return fail(SessionFailReason::UserNotAllowed);
    }

    uint8_t cliAuthHash[BLELNCrypto::SHA256_LEN]{};
    const bool cliSigOk = computeClientAuthHash(cliCertPtr, srvCertRaw_, cliAuthHash) &&
                          BLELNIdentity::verifyPeerHash(parsedCliCert, cliAuthHash, cliSigPtr);
    BLELNCrypto::zeroize(cliAuthHash, sizeof(cliAuthHash));

    if (!cliSigOk) {
        return fail(SessionFailReason::SignatureInvalid);
    }

    peerCert_ = parsedCliCert;

    // Flight 5: [type=0x05][status=0x00] (szyfrowane)
    const uint8_t finishPlain[AUTH_FINISH_PLAIN_LEN] = {
        static_cast<uint8_t>(CtrlMsgType::AuthFinish),
        AUTH_STATUS_OK
    };

    if (!encryptRecord(Channel::Control, finishPlain, sizeof(finishPlain), outPacket)) {
        return fail(SessionFailReason::CryptoError);
    }

    clearHandshakeTemp();
    state_ = SessionState::Authorised;
    return HandshakeStatus::SendPacketAndAuthorised;
}

HandshakeStatus BLELNSession::handleAuthFinish(const uint8_t* data, size_t len) {
    std::vector<uint8_t> plain;
    if (!decryptRecord(Channel::Control, data, len, plain)) {
        return fail(SessionFailReason::DecryptOrReplayError);
    }

    if (plain.size() != AUTH_FINISH_PLAIN_LEN ||
        plain[0] != static_cast<uint8_t>(CtrlMsgType::AuthFinish)) {
        return fail(SessionFailReason::InvalidPacket);
    }

    if (plain[1] != AUTH_STATUS_OK) {
        return fail(SessionFailReason::AuthRejected);
    }

    state_ = SessionState::Authorised;
    return HandshakeStatus::Authorised;
}

// ============================================================================
// Szyfrowanie danych aplikacyjnych (kanał DATA)
// ============================================================================

bool BLELNSession::encryptData(const uint8_t* plaintext,
                               size_t plaintextLen,
                               std::vector<uint8_t>& outWirePacket) {
    outWirePacket.clear();
    if (state_ != SessionState::Authorised || plaintext == nullptr || plaintextLen == 0) {
        return false;
    }
    return encryptRecord(Channel::Data, plaintext, plaintextLen, outWirePacket);
}

bool BLELNSession::decryptData(const uint8_t* wirePacket,
                               size_t wireLen,
                               std::vector<uint8_t>& outPlaintext) {
    outPlaintext.clear();
    if (state_ != SessionState::Authorised || wirePacket == nullptr || wireLen <= RECORD_OVERHEAD_LEN) {
        return false;
    }
    return decryptRecord(Channel::Data, wirePacket, wireLen, outPlaintext);
}

// ============================================================================
// Wyprowadzanie kluczy, transkrypt i rekordy AES-256-GCM
// ============================================================================

bool BLELNSession::deriveKeysAndTranscript(const uint8_t srvPub65[BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN],
                                           const uint8_t cliPub65[BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN],
                                           const uint8_t srvNonce16[NONCE_LEN],
                                           const uint8_t cliNonce16[NONCE_LEN]) {
    const uint8_t* peerPub = (role_ == SessionRole::Server) ? cliPub65 : srvPub65;

    uint8_t sharedSecret[BLELNCrypto::P256_SHARED_SECRET_LEN]{};
    const bool ecdhOk = BLELNCrypto::ecdhComputeShared(myEcdh_, peerPub, sharedSecret);

    myEcdh_.clear();

    if (!ecdhOk) {
        BLELNCrypto::zeroize(sharedSecret, sizeof(sharedSecret));
        return false;
    }

    uint8_t epochLe[4]{};
    writeLe32(epochLe, epoch_);

    // transcriptHash = SHA256("BLELNv1|transcript" || epochLE || srvSalt || srvPub || cliPub || srvNonce || cliNonce)
    const ByteSpan transcriptParts[7] = {
        {reinterpret_cast<const uint8_t*>(DOMAIN_TRANSCRIPT), DOMAIN_TRANSCRIPT_LEN},
        {epochLe, sizeof(epochLe)},
        {srvSalt_, SALT_LEN},
        {srvPub65, BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN},
        {cliPub65, BLELNCrypto::P256_PUB_KEY_UNCOMP_LEN},
        {srvNonce16, NONCE_LEN},
        {cliNonce16, NONCE_LEN}
    };

    if (!BLELNCrypto::sha256Multi(transcriptParts, 7, transcriptHash_)) {
        BLELNCrypto::zeroize(sharedSecret, sizeof(sharedSecret));
        return false;
    }

    // HKDF salt = srvSalt(32) || epochLE(4)
    uint8_t hkdfSalt[SALT_LEN + 4]{};
    std::memcpy(hkdfSalt, srvSalt_, SALT_LEN);
    std::memcpy(hkdfSalt + SALT_LEN, epochLe, sizeof(epochLe));

    // HKDF info = "BLELNv1|keys" || transcriptHash(32)
    uint8_t hkdfInfo[DOMAIN_KEYS_LEN + BLELNCrypto::SHA256_LEN]{};
    std::memcpy(hkdfInfo, DOMAIN_KEYS, DOMAIN_KEYS_LEN);
    std::memcpy(hkdfInfo + DOMAIN_KEYS_LEN, transcriptHash_, BLELNCrypto::SHA256_LEN);

    // Blok kluczy (82 B): key_s2c(32) | key_c2s(32) | ivPrefix_s2c(8) | ivPrefix_c2s(8) | sid(2)
    constexpr size_t KEY_BLOCK_LEN = (2 * BLELNCrypto::AES256_KEY_LEN) + (2 * IV_PREFIX_LEN) + 2;
    uint8_t keyBlock[KEY_BLOCK_LEN]{};

    const bool hkdfOk = BLELNCrypto::hkdfSha256(hkdfSalt, sizeof(hkdfSalt),
                                               sharedSecret, sizeof(sharedSecret),
                                               hkdfInfo, sizeof(hkdfInfo),
                                               keyBlock, sizeof(keyBlock));

    BLELNCrypto::zeroize(sharedSecret, sizeof(sharedSecret));
    BLELNCrypto::zeroize(hkdfSalt, sizeof(hkdfSalt));
    BLELNCrypto::zeroize(hkdfInfo, sizeof(hkdfInfo));

    if (!hkdfOk) {
        BLELNCrypto::zeroize(keyBlock, sizeof(keyBlock));
        return false;
    }

    const uint8_t* keyS2c = keyBlock;
    const uint8_t* keyC2s = keyS2c + BLELNCrypto::AES256_KEY_LEN;
    const uint8_t* ivS2c  = keyC2s + BLELNCrypto::AES256_KEY_LEN;
    const uint8_t* ivC2s  = ivS2c + IV_PREFIX_LEN;
    const uint8_t* sidPtr = ivC2s + IV_PREFIX_LEN;

    if (role_ == SessionRole::Server) {
        std::memcpy(txKey_, keyS2c, BLELNCrypto::AES256_KEY_LEN);
        std::memcpy(rxKey_, keyC2s, BLELNCrypto::AES256_KEY_LEN);
        std::memcpy(txIvPrefix_, ivS2c, IV_PREFIX_LEN);
        std::memcpy(rxIvPrefix_, ivC2s, IV_PREFIX_LEN);
    } else {
        std::memcpy(txKey_, keyC2s, BLELNCrypto::AES256_KEY_LEN);
        std::memcpy(rxKey_, keyS2c, BLELNCrypto::AES256_KEY_LEN);
        std::memcpy(txIvPrefix_, ivC2s, IV_PREFIX_LEN);
        std::memcpy(rxIvPrefix_, ivS2c, IV_PREFIX_LEN);
    }

    sid_ = readBe16(sidPtr);
    txCtr_ = 0;
    rxLastCtr_ = 0;
    keysDerived_ = true;

    BLELNCrypto::zeroize(keyBlock, sizeof(keyBlock));
    return true;
}

bool BLELNSession::computeServerAuthHash(const uint8_t srvCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                                         uint8_t outHash32[BLELNCrypto::SHA256_LEN]) const {
    const ByteSpan parts[3] = {
        {reinterpret_cast<const uint8_t*>(DOMAIN_AUTH_SRV), DOMAIN_AUTH_SRV_LEN},
        {transcriptHash_, BLELNCrypto::SHA256_LEN},
        {srvCertRaw, BLELNIdentity::SIGNED_CERT_LEN}
    };
    return BLELNCrypto::sha256Multi(parts, 3, outHash32);
}

bool BLELNSession::computeClientAuthHash(const uint8_t cliCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                                         const uint8_t srvCertRaw[BLELNIdentity::SIGNED_CERT_LEN],
                                         uint8_t outHash32[BLELNCrypto::SHA256_LEN]) const {
    const ByteSpan parts[4] = {
        {reinterpret_cast<const uint8_t*>(DOMAIN_AUTH_CLI), DOMAIN_AUTH_CLI_LEN},
        {transcriptHash_, BLELNCrypto::SHA256_LEN},
        {cliCertRaw, BLELNIdentity::SIGNED_CERT_LEN},
        {srvCertRaw, BLELNIdentity::SIGNED_CERT_LEN}
    };
    return BLELNCrypto::sha256Multi(parts, 4, outHash32);
}

void BLELNSession::buildAad(Channel channel, Direction dir, uint32_t ctr, uint8_t outAad[18]) const {
    // AAD(18 B) = "BLELN1"(6) || channel(1) || dir(1) || sidBE(2) || epochLE(4) || ctrBE(4)
    uint8_t* p = outAad;
    std::memcpy(p, AAD_PREFIX, AAD_PREFIX_LEN); p += AAD_PREFIX_LEN;
    *p++ = static_cast<uint8_t>(channel);
    *p++ = static_cast<uint8_t>(dir);
    writeBe16(p, sid_);                         p += 2;
    writeLe32(p, epoch_);                       p += 4;
    writeBe32(p, ctr);
}

bool BLELNSession::encryptRecord(Channel channel,
                                 const uint8_t* plaintext,
                                 size_t plaintextLen,
                                 std::vector<uint8_t>& outWirePacket) {
    outWirePacket.clear();

    if (!keysDerived_) {
        return false;
    }
    if (txCtr_ == std::numeric_limits<uint32_t>::max()) {
        fail(SessionFailReason::CounterExhausted);
        return false;
    }

    const uint32_t nextCtr = txCtr_ + 1;

    uint8_t iv[BLELNCrypto::AES_GCM_IV_LEN]{};
    std::memcpy(iv, txIvPrefix_, IV_PREFIX_LEN);
    writeBe32(iv + IV_PREFIX_LEN, nextCtr);

    const Direction dir = (role_ == SessionRole::Server)
                              ? Direction::ServerToClient
                              : Direction::ClientToServer;
    uint8_t aad[18]{};
    buildAad(channel, dir, nextCtr, aad);

    // Pakiet: [ctrBE:4][ciphertext:N][tag:16]
    outWirePacket.resize(RECORD_OVERHEAD_LEN + plaintextLen);
    writeBe32(outWirePacket.data(), nextCtr);

    uint8_t* cipherOut = outWirePacket.data() + CTR_LEN;
    uint8_t* tagOut    = cipherOut + plaintextLen;

    const bool ok = BLELNCrypto::aes256GcmEncrypt(txKey_, iv,
                                                 aad, sizeof(aad),
                                                 plaintext, plaintextLen,
                                                 cipherOut, tagOut);
    BLELNCrypto::zeroize(iv, sizeof(iv));

    if (!ok) {
        outWirePacket.clear();
        return false;
    }

    txCtr_ = nextCtr;
    return true;
}

bool BLELNSession::decryptRecord(Channel channel,
                                 const uint8_t* wirePacket,
                                 size_t wireLen,
                                 std::vector<uint8_t>& outPlaintext) {
    outPlaintext.clear();

    if (!keysDerived_ || wirePacket == nullptr || wireLen < RECORD_OVERHEAD_LEN) {
        return false;
    }

    const uint32_t ctr = readBe32(wirePacket);
    if (ctr <= rxLastCtr_) {
        return false;
    }

    const size_t cipherLen = wireLen - RECORD_OVERHEAD_LEN;
    const uint8_t* cipher  = wirePacket + CTR_LEN;
    const uint8_t* tag     = cipher + cipherLen;

    uint8_t iv[BLELNCrypto::AES_GCM_IV_LEN]{};
    std::memcpy(iv, rxIvPrefix_, IV_PREFIX_LEN);
    writeBe32(iv + IV_PREFIX_LEN, ctr);

    const Direction dir = (role_ == SessionRole::Server)
                              ? Direction::ClientToServer
                              : Direction::ServerToClient;
    uint8_t aad[18]{};
    buildAad(channel, dir, ctr, aad);

    outPlaintext.resize(cipherLen);
    const bool ok = BLELNCrypto::aes256GcmDecrypt(rxKey_, iv,
                                                 aad, sizeof(aad),
                                                 cipher, cipherLen,
                                                 tag, outPlaintext.data());
    BLELNCrypto::zeroize(iv, sizeof(iv));

    if (!ok) {
        outPlaintext.clear();
        return false;
    }

    rxLastCtr_ = ctr;
    return true;
}

// ============================================================================
// Timeout, obsługa błędów i czyszczenie pamięci
// ============================================================================

bool BLELNSession::isHandshakeTimedOut(uint32_t nowMs, uint32_t timeoutMs) const {
    if (state_ == SessionState::Authorised || state_ == SessionState::Failed) {
        return false;
    }
    return static_cast<uint32_t>(nowMs - createdAtMs_) >= timeoutMs;
}

void BLELNSession::markTimedOut() {
    if (state_ != SessionState::Authorised && state_ != SessionState::Failed) {
        fail(SessionFailReason::HandshakeTimeout);
    }
}

uint32_t BLELNSession::getAgeMs(uint32_t nowMs) const {
    return static_cast<uint32_t>(nowMs - createdAtMs_);
}

HandshakeStatus BLELNSession::fail(SessionFailReason reason) {
    state_ = SessionState::Failed;
    failReason_ = reason;
    clearAllSecrets();
    return HandshakeStatus::Failed;
}

void BLELNSession::clearHandshakeTemp() {
    myEcdh_.clear();
    BLELNCrypto::zeroize(srvSalt_, sizeof(srvSalt_));
    BLELNCrypto::zeroize(srvNonce_, sizeof(srvNonce_));
    BLELNCrypto::zeroize(transcriptHash_, sizeof(transcriptHash_));
    BLELNCrypto::zeroize(srvCertRaw_, sizeof(srvCertRaw_));
}

void BLELNSession::clearAllSecrets() {
    clearHandshakeTemp();
    BLELNCrypto::zeroize(txKey_, sizeof(txKey_));
    BLELNCrypto::zeroize(rxKey_, sizeof(rxKey_));
    BLELNCrypto::zeroize(txIvPrefix_, sizeof(txIvPrefix_));
    BLELNCrypto::zeroize(rxIvPrefix_, sizeof(rxIvPrefix_));
    keysDerived_ = false;
    txCtr_ = 0;
    rxLastCtr_ = 0;
}

// ============================================================================
// Gettery
// ============================================================================

uint16_t BLELNSession::getConnHandle() const {
    return connHandle_;
}

SessionRole BLELNSession::getRole() const {
    return role_;
}

SessionState BLELNSession::getState() const {
    return state_;
}

SessionFailReason BLELNSession::getFailReason() const {
    return failReason_;
}

bool BLELNSession::isAuthorised() const {
    return state_ == SessionState::Authorised;
}

uint16_t BLELNSession::getSessionId() const {
    return sid_;
}

const CertificateData& BLELNSession::getPeerCertificate() const {
    return peerCert_;
}

} // namespace bleln