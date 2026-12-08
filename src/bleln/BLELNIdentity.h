//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNIDENTITY_H
#define MGLIGHTFW_BLELNIDENTITY_H

#include <cstddef>
#include <cstdint>
#include "BLELNCrypto.h"

namespace bleln {

enum class DeviceType : uint8_t {
    Unknown         = 0,
    LightController = 1,
    SoilSensor      = 2,
    AirSensor       = 3,
    MobileApp       = 4
};

enum class UserMatchPolicy : uint8_t {
    SameUserOnly,
    OnboardingServer,
    OnboardingClient
};

struct CertificateData {
    static constexpr size_t MAC_LEN = 6;

    uint8_t    certVersion = 1;
    uint8_t    generation  = 0;
    DeviceType deviceType  = DeviceType::Unknown;
    uint8_t    flags       = 0;
    int32_t    userId      = -1;
    uint8_t    mac[MAC_LEN]{};
    uint8_t    pubKey[BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};
};

struct IdentityConfig {
    CertificateData selfCert{};
    uint8_t certSignature[BLELNCrypto::P256_SIG_LEN]{};
    uint8_t myPrivateKey[BLELNCrypto::P256_PRIV_KEY_LEN]{};
    uint8_t manufacturerPubKey[BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};

    void clear();
};

class BLELNIdentity {
public:
    static constexpr uint8_t CERT_FORMAT_VERSION = 1;
    static constexpr int32_t UNASSIGNED_USER_ID  = -1;
    static constexpr size_t  MAC_LEN             = CertificateData::MAC_LEN;

    // 1(ver) + 1(gen) + 1(type) + 1(flags) + 4(userId) + 6(mac) + 64(pubKey)
    static constexpr size_t  CERT_TBS_LEN        = 78;
    static constexpr size_t  SIGNED_CERT_LEN     = CERT_TBS_LEN + BLELNCrypto::P256_SIG_LEN; // 142 B

    static constexpr char    CERT_SIGN_DOMAIN[]  = "BLELN-CERT-v1";
    static constexpr size_t  CERT_SIGN_DOMAIN_LEN = sizeof(CERT_SIGN_DOMAIN) - 1;

    BLELNIdentity() = default;
    ~BLELNIdentity();

    BLELNIdentity(const BLELNIdentity&) = delete;
    BLELNIdentity& operator=(const BLELNIdentity&) = delete;

    BLELNIdentity(BLELNIdentity&& other) noexcept;
    BLELNIdentity& operator=(BLELNIdentity&& other) noexcept;

    bool init(const IdentityConfig& cfg, bool verifySelfCert = true);
    void clear();

    bool isInitialized() const;
    bool verifySelfCertificate() const;

    bool updateUserAssignment(int32_t newUserId,
                              const uint8_t newCertSignature64[BLELNCrypto::P256_SIG_LEN]);

    // --- Serializacja i weryfikacja certyfikatów ---

    bool exportSignedCertificate(uint8_t outBuf[SIGNED_CERT_LEN]) const;

    bool verifyPeerCertificate(const uint8_t* rawSignedCert, size_t rawLen,
                               CertificateData& outPeerCert) const;

    bool isPeerUserAllowed(const CertificateData& peerCert, UserMatchPolicy policy) const;

    // --- Podpisywanie i weryfikacja transkryptu handshake'u ---

    bool signHash(const uint8_t hash32[BLELNCrypto::SHA256_LEN],
                  uint8_t sigOut64[BLELNCrypto::P256_SIG_LEN]) const;

    static bool verifyPeerHash(const CertificateData& peerCert,
                               const uint8_t hash32[BLELNCrypto::SHA256_LEN],
                               const uint8_t sig64[BLELNCrypto::P256_SIG_LEN]);

    // --- Pomocnicza serializacja części TBS (To-Be-Signed) ---

    static bool serializeTbs(const CertificateData& cert, uint8_t outTbs[CERT_TBS_LEN]);
    static bool deserializeTbs(const uint8_t inTbs[CERT_TBS_LEN], CertificateData& outCert);
    static bool computeCertHash(const uint8_t tbs[CERT_TBS_LEN],
                                uint8_t outHash32[BLELNCrypto::SHA256_LEN]);

    // --- Dostęp do własnych metadanych ---

    const CertificateData& getSelfCertificate() const;
    int32_t getMyUserId() const;

private:
    bool            initialized_ = false;
    CertificateData selfCert_{};
    uint8_t         certSignature_[BLELNCrypto::P256_SIG_LEN]{};
    uint8_t         myPrivateKey_[BLELNCrypto::P256_PRIV_KEY_LEN]{};
    uint8_t         manufacturerPubKey_[BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};
};

} // namespace bleln

#endif //MGLIGHTFW_BLELNIDENTITY_H
