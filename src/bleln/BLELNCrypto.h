//
// Created by dkulpa on 29.11.2026.
//

#ifndef MGLIGHTFW_BLELNCRYPTO_H
#define MGLIGHTFW_BLELNCRYPTO_H

#include <cstddef>
#include <cstdint>

namespace bleln {

struct ByteSpan {
    const uint8_t* data = nullptr;
    size_t len = 0;
};

class BLELNCrypto {
public:
    static constexpr size_t P256_PRIV_KEY_LEN       = 32;
    static constexpr size_t P256_PUB_KEY_RAW_LEN    = 64; // X(32) || Y(32)
    static constexpr size_t P256_PUB_KEY_UNCOMP_LEN = 65; // 0x04 || X(32) || Y(32)
    static constexpr size_t P256_SHARED_SECRET_LEN  = 32;
    static constexpr size_t P256_SIG_LEN            = 64; // R(32) || S(32)

    static constexpr size_t SHA256_LEN              = 32;
    static constexpr size_t AES256_KEY_LEN          = 32;
    static constexpr size_t AES_GCM_IV_LEN          = 12;
    static constexpr size_t AES_GCM_TAG_LEN         = 16;

    /**
     * RAII wrapper na efemeryczną parę kluczy ECDH (P-256).
     * Nie pozwala na kopiowanie, czyści klucz prywatny przy zniszczeniu lub wywołaniu clear().
     */
    struct EcdhKeyPair {
        uint8_t priv[P256_PRIV_KEY_LEN]{};
        uint8_t pub[P256_PUB_KEY_UNCOMP_LEN]{};
        bool valid = false;

        EcdhKeyPair() = default;
        ~EcdhKeyPair();

        EcdhKeyPair(const EcdhKeyPair&) = delete;
        EcdhKeyPair& operator=(const EcdhKeyPair&) = delete;

        EcdhKeyPair(EcdhKeyPair&& other) noexcept;
        EcdhKeyPair& operator=(EcdhKeyPair&& other) noexcept;

        void clear();
    };

    // --- Losowość i higiena pamięci ---

    static bool randomBytes(uint8_t* out, size_t len);
    static void zeroize(void* buf, size_t len);
    static bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len);

    // --- SHA-256 i HKDF-SHA256 (RFC 5869) ---

    static bool sha256(const uint8_t* data, size_t dataLen, uint8_t out32[SHA256_LEN]);
    static bool sha256Multi(const ByteSpan* parts, size_t partCount, uint8_t out32[SHA256_LEN]);

    static bool hkdfSha256(const uint8_t* salt, size_t saltLen,
                           const uint8_t* ikm, size_t ikmLen,
                           const uint8_t* info, size_t infoLen,
                           uint8_t* okm, size_t okmLen);

    // --- ECDH (secp256r1 / P-256) ---

    static bool ecdhGenerateKeyPair(EcdhKeyPair& outKeyPair);
    static bool ecdhGenerateKeyPair(uint8_t outPriv32[P256_PRIV_KEY_LEN],
                                    uint8_t outPub65[P256_PUB_KEY_UNCOMP_LEN]);

    static bool ecdhComputeShared(const EcdhKeyPair& myKeyPair,
                                  const uint8_t peerPub65[P256_PUB_KEY_UNCOMP_LEN],
                                  uint8_t outShared32[P256_SHARED_SECRET_LEN]);
    static bool ecdhComputeShared(const uint8_t myPriv32[P256_PRIV_KEY_LEN],
                                  const uint8_t peerPub65[P256_PUB_KEY_UNCOMP_LEN],
                                  uint8_t outShared32[P256_SHARED_SECRET_LEN]);

    // --- AES-256-GCM (bufor wejściowy i wyjściowy mogą się pokrywać / in-place) ---

    static bool aes256GcmEncrypt(const uint8_t key32[AES256_KEY_LEN],
                                 const uint8_t iv12[AES_GCM_IV_LEN],
                                 const uint8_t* aad, size_t aadLen,
                                 const uint8_t* plaintext, size_t len,
                                 uint8_t* ciphertextOut,
                                 uint8_t tag16Out[AES_GCM_TAG_LEN]);

    static bool aes256GcmDecrypt(const uint8_t key32[AES256_KEY_LEN],
                                 const uint8_t iv12[AES_GCM_IV_LEN],
                                 const uint8_t* aad, size_t aadLen,
                                 const uint8_t* ciphertext, size_t len,
                                 const uint8_t tag16[AES_GCM_TAG_LEN],
                                 uint8_t* plaintextOut);

    // --- ECDSA P-256 (surowy podpis R||S = 64 B, klucz prywatny d = 32 B, publiczny 64 B lub 65 B) ---

    static bool ecdsaP256SignHash(const uint8_t hash32[SHA256_LEN],
                                  const uint8_t privKey32[P256_PRIV_KEY_LEN],
                                  uint8_t sigOut64[P256_SIG_LEN]);

    static bool ecdsaP256VerifyHash(const uint8_t hash32[SHA256_LEN],
                                    const uint8_t sig64[P256_SIG_LEN],
                                    const uint8_t* pubKey, size_t pubKeyLen);

    static bool ecdsaP256Sign(const uint8_t* data, size_t dataLen,
                              const uint8_t privKey32[P256_PRIV_KEY_LEN],
                              uint8_t sigOut64[P256_SIG_LEN]);

    static bool ecdsaP256Verify(const uint8_t* data, size_t dataLen,
                                const uint8_t sig64[P256_SIG_LEN],
                                const uint8_t* pubKey, size_t pubKeyLen);
};

} // namespace bleln

#endif //MGLIGHTFW_BLELNCRYPTO_H
