//
// Created by dkulpa on 29.11.2026.
//

#include "BLELNIdentity.h"

#include <cstring>

namespace bleln {

#if __cplusplus < 201703L
constexpr char BLELNIdentity::CERT_SIGN_DOMAIN[];
#endif

static_assert(BLELNIdentity::CERT_TBS_LEN == 1 + 1 + 1 + 1 + 4 + BLELNIdentity::MAC_LEN + BLELNCrypto::P256_PUB_KEY_RAW_LEN,
              "BLELNIdentity::CERT_TBS_LEN mismatch");
static_assert(BLELNIdentity::SIGNED_CERT_LEN == BLELNIdentity::CERT_TBS_LEN + BLELNCrypto::P256_SIG_LEN,
              "BLELNIdentity::SIGNED_CERT_LEN mismatch");

namespace {

constexpr size_t OFF_VERSION = 0;
constexpr size_t OFF_GEN     = 1;
constexpr size_t OFF_TYPE    = 2;
constexpr size_t OFF_FLAGS   = 3;
constexpr size_t OFF_USER_ID = 4;
constexpr size_t OFF_MAC     = 8;
constexpr size_t OFF_PUBKEY  = 14;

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

bool isValidUserId(int32_t uid) {
    return uid == BLELNIdentity::UNASSIGNED_USER_ID || uid >= 0;
}

} // namespace

// ============================================================================
// IdentityConfig
// ============================================================================

void IdentityConfig::clear() {
    BLELNCrypto::zeroize(&selfCert, sizeof(selfCert));
    BLELNCrypto::zeroize(certSignature, sizeof(certSignature));
    BLELNCrypto::zeroize(myPrivateKey, sizeof(myPrivateKey));
    BLELNCrypto::zeroize(manufacturerPubKey, sizeof(manufacturerPubKey));
    selfCert.certVersion = BLELNIdentity::CERT_FORMAT_VERSION;
    selfCert.userId = BLELNIdentity::UNASSIGNED_USER_ID;
}

// ============================================================================
// BLELNIdentity
// ============================================================================

BLELNIdentity::~BLELNIdentity() {
    clear();
}

BLELNIdentity::BLELNIdentity(BLELNIdentity&& other) noexcept {
    initialized_ = other.initialized_;
    selfCert_ = other.selfCert_;
    std::memcpy(certSignature_, other.certSignature_, sizeof(certSignature_));
    std::memcpy(myPrivateKey_, other.myPrivateKey_, sizeof(myPrivateKey_));
    std::memcpy(manufacturerPubKey_, other.manufacturerPubKey_, sizeof(manufacturerPubKey_));
    other.clear();
}

BLELNIdentity& BLELNIdentity::operator=(BLELNIdentity&& other) noexcept {
    if (this != &other) {
        clear();
        initialized_ = other.initialized_;
        selfCert_ = other.selfCert_;
        std::memcpy(certSignature_, other.certSignature_, sizeof(certSignature_));
        std::memcpy(myPrivateKey_, other.myPrivateKey_, sizeof(myPrivateKey_));
        std::memcpy(manufacturerPubKey_, other.manufacturerPubKey_, sizeof(manufacturerPubKey_));
        other.clear();
    }
    return *this;
}

bool BLELNIdentity::init(const IdentityConfig& cfg, bool verifySelfCert) {
    clear();

    if (cfg.selfCert.certVersion != CERT_FORMAT_VERSION || !isValidUserId(cfg.selfCert.userId)) {
        return false;
    }

    selfCert_ = cfg.selfCert;
    std::memcpy(certSignature_, cfg.certSignature, sizeof(certSignature_));
    std::memcpy(myPrivateKey_, cfg.myPrivateKey, sizeof(myPrivateKey_));
    std::memcpy(manufacturerPubKey_, cfg.manufacturerPubKey, sizeof(manufacturerPubKey_));
    initialized_ = true;

    if (verifySelfCert && !verifySelfCertificate()) {
        clear();
        return false;
    }

    return true;
}

void BLELNIdentity::clear() {
    initialized_ = false;
    BLELNCrypto::zeroize(&selfCert_, sizeof(selfCert_));
    BLELNCrypto::zeroize(certSignature_, sizeof(certSignature_));
    BLELNCrypto::zeroize(myPrivateKey_, sizeof(myPrivateKey_));
    BLELNCrypto::zeroize(manufacturerPubKey_, sizeof(manufacturerPubKey_));
    selfCert_.certVersion = CERT_FORMAT_VERSION;
    selfCert_.userId = UNASSIGNED_USER_ID;
}

bool BLELNIdentity::isInitialized() const {
    return initialized_;
}

bool BLELNIdentity::verifySelfCertificate() const {
    if (!initialized_) {
        return false;
    }

    uint8_t tbs[CERT_TBS_LEN]{};
    uint8_t hash[BLELNCrypto::SHA256_LEN]{};

    const bool ok = serializeTbs(selfCert_, tbs) &&
                    computeCertHash(tbs, hash) &&
                    BLELNCrypto::ecdsaP256VerifyHash(hash, certSignature_,
                                                    manufacturerPubKey_, sizeof(manufacturerPubKey_));

    BLELNCrypto::zeroize(hash, sizeof(hash));
    return ok;
}

bool BLELNIdentity::updateUserAssignment(int32_t newUserId,
                                         const uint8_t newCertSignature64[BLELNCrypto::P256_SIG_LEN]) {
    if (!initialized_ || newCertSignature64 == nullptr || !isValidUserId(newUserId)) {
        return false;
    }

    CertificateData candidate = selfCert_;
    candidate.userId = newUserId;

    uint8_t tbs[CERT_TBS_LEN]{};
    uint8_t hash[BLELNCrypto::SHA256_LEN]{};

    const bool valid = serializeTbs(candidate, tbs) &&
                       computeCertHash(tbs, hash) &&
                       BLELNCrypto::ecdsaP256VerifyHash(hash, newCertSignature64,
                                                       manufacturerPubKey_, sizeof(manufacturerPubKey_));

    BLELNCrypto::zeroize(hash, sizeof(hash));

    if (!valid) {
        return false;
    }

    selfCert_.userId = newUserId;
    std::memcpy(certSignature_, newCertSignature64, sizeof(certSignature_));
    return true;
}

// ============================================================================
// Serializacja i weryfikacja certyfikatów
// ============================================================================

bool BLELNIdentity::serializeTbs(const CertificateData& cert, uint8_t outTbs[CERT_TBS_LEN]) {
    if (outTbs == nullptr || cert.certVersion != CERT_FORMAT_VERSION || !isValidUserId(cert.userId)) {
        return false;
    }

    outTbs[OFF_VERSION] = cert.certVersion;
    outTbs[OFF_GEN]     = cert.generation;
    outTbs[OFF_TYPE]    = static_cast<uint8_t>(cert.deviceType);
    outTbs[OFF_FLAGS]   = cert.flags;
    writeLe32(outTbs + OFF_USER_ID, static_cast<uint32_t>(cert.userId));
    std::memcpy(outTbs + OFF_MAC, cert.mac, MAC_LEN);
    std::memcpy(outTbs + OFF_PUBKEY, cert.pubKey, BLELNCrypto::P256_PUB_KEY_RAW_LEN);

    return true;
}

bool BLELNIdentity::deserializeTbs(const uint8_t inTbs[CERT_TBS_LEN], CertificateData& outCert) {
    if (inTbs == nullptr || inTbs[OFF_VERSION] != CERT_FORMAT_VERSION) {
        return false;
    }

    const int32_t parsedUid = static_cast<int32_t>(readLe32(inTbs + OFF_USER_ID));
    if (!isValidUserId(parsedUid)) {
        return false;
    }

    outCert.certVersion = inTbs[OFF_VERSION];
    outCert.generation  = inTbs[OFF_GEN];
    outCert.deviceType  = static_cast<DeviceType>(inTbs[OFF_TYPE]);
    outCert.flags       = inTbs[OFF_FLAGS];
    outCert.userId      = parsedUid;
    std::memcpy(outCert.mac, inTbs + OFF_MAC, MAC_LEN);
    std::memcpy(outCert.pubKey, inTbs + OFF_PUBKEY, BLELNCrypto::P256_PUB_KEY_RAW_LEN);

    return true;
}

bool BLELNIdentity::computeCertHash(const uint8_t tbs[CERT_TBS_LEN],
                                    uint8_t outHash32[BLELNCrypto::SHA256_LEN]) {
    if (tbs == nullptr || outHash32 == nullptr) {
        return false;
    }

    const ByteSpan parts[2] = {
        {reinterpret_cast<const uint8_t*>(CERT_SIGN_DOMAIN), CERT_SIGN_DOMAIN_LEN},
        {tbs, CERT_TBS_LEN}
    };
    return BLELNCrypto::sha256Multi(parts, 2, outHash32);
}

bool BLELNIdentity::exportSignedCertificate(uint8_t outBuf[SIGNED_CERT_LEN]) const {
    if (!initialized_ || outBuf == nullptr) {
        return false;
    }

    if (!serializeTbs(selfCert_, outBuf)) {
        return false;
    }
    std::memcpy(outBuf + CERT_TBS_LEN, certSignature_, BLELNCrypto::P256_SIG_LEN);
    return true;
}

bool BLELNIdentity::verifyPeerCertificate(const uint8_t* rawSignedCert, size_t rawLen,
                                          CertificateData& outPeerCert) const {
    if (!initialized_ || rawSignedCert == nullptr || rawLen != SIGNED_CERT_LEN) {
        return false;
    }

    if (rawSignedCert[OFF_VERSION] != CERT_FORMAT_VERSION) {
        return false;
    }

    const uint8_t* tbs = rawSignedCert;
    const uint8_t* sig = rawSignedCert + CERT_TBS_LEN;

    uint8_t hash[BLELNCrypto::SHA256_LEN]{};
    const bool sigOk = computeCertHash(tbs, hash) &&
                       BLELNCrypto::ecdsaP256VerifyHash(hash, sig,
                                                       manufacturerPubKey_, sizeof(manufacturerPubKey_));
    BLELNCrypto::zeroize(hash, sizeof(hash));

    if (!sigOk) {
        return false;
    }

    CertificateData parsed{};
    if (!deserializeTbs(tbs, parsed)) {
        return false;
    }

    outPeerCert = parsed;
    return true;
}

bool BLELNIdentity::isPeerUserAllowed(const CertificateData& peerCert, UserMatchPolicy policy) const {
    if (!initialized_) {
        return false;
    }

    switch (policy) {
        case UserMatchPolicy::SameUserOnly:
            return (selfCert_.userId >= 0) && (peerCert.userId == selfCert_.userId);

        case UserMatchPolicy::OnboardingServer:
            return (selfCert_.userId == UNASSIGNED_USER_ID) && (peerCert.userId >= 0);

        case UserMatchPolicy::OnboardingClient:
            return (selfCert_.userId >= 0) && (peerCert.userId == UNASSIGNED_USER_ID);
    }

    return false;
}

// ============================================================================
// Podpisywanie i weryfikacja transkryptu
// ============================================================================

bool BLELNIdentity::signHash(const uint8_t hash32[BLELNCrypto::SHA256_LEN],
                             uint8_t sigOut64[BLELNCrypto::P256_SIG_LEN]) const {
    if (!initialized_) {
        return false;
    }
    return BLELNCrypto::ecdsaP256SignHash(hash32, myPrivateKey_, sigOut64);
}

bool BLELNIdentity::verifyPeerHash(const CertificateData& peerCert,
                                   const uint8_t hash32[BLELNCrypto::SHA256_LEN],
                                   const uint8_t sig64[BLELNCrypto::P256_SIG_LEN]) {
    return BLELNCrypto::ecdsaP256VerifyHash(hash32, sig64,
                                           peerCert.pubKey, sizeof(peerCert.pubKey));
}

// ============================================================================
// Getters
// ============================================================================

const CertificateData& BLELNIdentity::getSelfCertificate() const {
    return selfCert_;
}

int32_t BLELNIdentity::getMyUserId() const {
    return selfCert_.userId;
}

} // namespace bleln