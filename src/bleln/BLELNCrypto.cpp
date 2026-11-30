//
// Created by dkulpa on 29.11.2026.
//

#include "BLELNCrypto.h"

#include <cstring>

#include <mbedtls/version.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#if defined(ESP_PLATFORM) || defined(ARDUINO_ARCH_ESP32)
    #if __has_include(<esp_random.h>)
        #include <esp_random.h>
    #else
        #include <esp_system.h>
    #endif
#else
    #include <mbedtls/ctr_drbg.h>
    #include <mbedtls/entropy.h>
#endif

namespace bleln {

namespace {

int mbedtlsRngCallback(void* /*ctx*/, unsigned char* out, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (out == nullptr) {
        return -1;
    }

#if defined(ESP_PLATFORM) || defined(ARDUINO_ARCH_ESP32)
    esp_fill_random(out, len);
    return 0;
#else
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctrDrbg);

    const char* pers = "bleln-host-rng";
    int ret = mbedtls_ctr_drbg_seed(&ctrDrbg, mbedtls_entropy_func, &entropy,
                                    reinterpret_cast<const unsigned char*>(pers),
                                    std::strlen(pers));
    if (ret == 0) {
        ret = mbedtls_ctr_drbg_random(&ctrDrbg, out, len);
    }

    mbedtls_ctr_drbg_free(&ctrDrbg);
    mbedtls_entropy_free(&entropy);
    return ret;
#endif
}

int sha256StartsCompat(mbedtls_sha256_context* ctx) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_starts(ctx, 0);
#else
    return mbedtls_sha256_starts_ret(ctx, 0);
#endif
}

int sha256UpdateCompat(mbedtls_sha256_context* ctx, const unsigned char* input, size_t ilen) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_update(ctx, input, ilen);
#else
    return mbedtls_sha256_update_ret(ctx, input, ilen);
#endif
}

int sha256FinishCompat(mbedtls_sha256_context* ctx, unsigned char output[32]) {
#if MBEDTLS_VERSION_MAJOR >= 3
    return mbedtls_sha256_finish(ctx, output);
#else
    return mbedtls_sha256_finish_ret(ctx, output);
#endif
}

} // namespace

// ============================================================================
// EcdhKeyPair
// ============================================================================

BLELNCrypto::EcdhKeyPair::~EcdhKeyPair() {
    clear();
}

BLELNCrypto::EcdhKeyPair::EcdhKeyPair(EcdhKeyPair&& other) noexcept {
    std::memcpy(priv, other.priv, sizeof(priv));
    std::memcpy(pub, other.pub, sizeof(pub));
    valid = other.valid;
    other.clear();
}

BLELNCrypto::EcdhKeyPair& BLELNCrypto::EcdhKeyPair::operator=(EcdhKeyPair&& other) noexcept {
    if (this != &other) {
        clear();
        std::memcpy(priv, other.priv, sizeof(priv));
        std::memcpy(pub, other.pub, sizeof(pub));
        valid = other.valid;
        other.clear();
    }
    return *this;
}

void BLELNCrypto::EcdhKeyPair::clear() {
    BLELNCrypto::zeroize(priv, sizeof(priv));
    BLELNCrypto::zeroize(pub, sizeof(pub));
    valid = false;
}

bool BLELNCrypto::randomBytes(uint8_t* out, size_t len) {
    if (len == 0) {
        return true;
    }
    if (out == nullptr) {
        return false;
    }
    return mbedtlsRngCallback(nullptr, out, len) == 0;
}

void BLELNCrypto::zeroize(void* buf, size_t len) {
    if (buf != nullptr && len > 0) {
        mbedtls_platform_zeroize(buf, len);
    }
}

bool BLELNCrypto::constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) {
    if (len == 0) {
        return true;
    }
    if (a == nullptr || b == nullptr) {
        return false;
    }

    volatile uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff = static_cast<uint8_t>(diff | static_cast<uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0;
}

// ============================================================================
// SHA-256 i HKDF-SHA256
// ============================================================================

bool BLELNCrypto::sha256(const uint8_t* data, size_t dataLen, uint8_t out32[SHA256_LEN]) {
    if (out32 == nullptr || (data == nullptr && dataLen > 0)) {
        return false;
    }
    const ByteSpan span{data, dataLen};
    return sha256Multi(&span, 1, out32);
}

bool BLELNCrypto::sha256Multi(const ByteSpan* parts, size_t partCount, uint8_t out32[SHA256_LEN]) {
    if (out32 == nullptr || (parts == nullptr && partCount > 0)) {
        return false;
    }

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);

    int ret = sha256StartsCompat(&ctx);
    if (ret != 0) {
        goto cleanup;
    }

    for (size_t i = 0; i < partCount; ++i) {
        if (parts[i].len > 0) {
            if (parts[i].data == nullptr) {
                ret = -1;
                goto cleanup;
            }
            ret = sha256UpdateCompat(&ctx, parts[i].data, parts[i].len);
            if (ret != 0) {
                goto cleanup;
            }
        }
    }

    ret = sha256FinishCompat(&ctx, out32);

cleanup:
    mbedtls_sha256_free(&ctx);
    if (ret != 0) {
        zeroize(out32, SHA256_LEN);
    }
    return ret == 0;
}

bool BLELNCrypto::hkdfSha256(const uint8_t* salt, size_t saltLen,
                            const uint8_t* ikm, size_t ikmLen,
                            const uint8_t* info, size_t infoLen,
                            uint8_t* okm, size_t okmLen) {
    constexpr size_t MAX_OKM_LEN = 255 * SHA256_LEN;

    if (okm == nullptr || okmLen == 0 || okmLen > MAX_OKM_LEN) {
        return false;
    }
    if ((salt == nullptr && saltLen > 0) ||
        (ikm == nullptr && ikmLen > 0) ||
        (info == nullptr && infoLen > 0)) {
        return false;
    }

    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == nullptr) {
        return false;
    }

    uint8_t zeroSalt[SHA256_LEN]{};
    const uint8_t* actualSalt = (salt != nullptr && saltLen > 0) ? salt : zeroSalt;
    const size_t actualSaltLen = (salt != nullptr && saltLen > 0) ? saltLen : sizeof(zeroSalt);

    uint8_t prk[SHA256_LEN]{};
    uint8_t T[SHA256_LEN]{};
    size_t tLen = 0;
    size_t offset = 0;
    uint8_t counter = 1;
    int ret = 0;

    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);

    ret = mbedtls_md_setup(&ctx, md, 1);
    if (ret != 0) {
        goto cleanup;
    }

    // HKDF-Extract: PRK = HMAC-SHA256(salt, IKM)
    ret = mbedtls_md_hmac_starts(&ctx, actualSalt, actualSaltLen);
    if (ret != 0) {
        goto cleanup;
    }
    if (ikmLen > 0) {
        ret = mbedtls_md_hmac_update(&ctx, ikm, ikmLen);
        if (ret != 0) {
            goto cleanup;
        }
    }
    ret = mbedtls_md_hmac_finish(&ctx, prk);
    if (ret != 0) {
        goto cleanup;
    }

    // HKDF-Expand: T(i) = HMAC-SHA256(PRK, T(i-1) | info | counter)
    while (offset < okmLen) {
        ret = mbedtls_md_hmac_starts(&ctx, prk, sizeof(prk));
        if (ret != 0) {
            goto cleanup;
        }
        if (tLen > 0) {
            ret = mbedtls_md_hmac_update(&ctx, T, tLen);
            if (ret != 0) {
                goto cleanup;
            }
        }
        if (infoLen > 0) {
            ret = mbedtls_md_hmac_update(&ctx, info, infoLen);
            if (ret != 0) {
                goto cleanup;
            }
        }
        ret = mbedtls_md_hmac_update(&ctx, &counter, 1);
        if (ret != 0) {
            goto cleanup;
        }
        ret = mbedtls_md_hmac_finish(&ctx, T);
        if (ret != 0) {
            goto cleanup;
        }

        const size_t remaining = okmLen - offset;
        const size_t toCopy = (remaining < SHA256_LEN) ? remaining : SHA256_LEN;
        std::memcpy(okm + offset, T, toCopy);

        offset += toCopy;
        tLen = SHA256_LEN;
        ++counter;
    }

cleanup:
    zeroize(prk, sizeof(prk));
    zeroize(T, sizeof(T));
    mbedtls_md_free(&ctx);

    if (ret != 0) {
        zeroize(okm, okmLen);
    }
    return ret == 0;
}

// ============================================================================
// ECDH (secp256r1 / P-256)
// ============================================================================

bool BLELNCrypto::ecdhGenerateKeyPair(EcdhKeyPair& outKeyPair) {
    outKeyPair.clear();
    if (ecdhGenerateKeyPair(outKeyPair.priv, outKeyPair.pub)) {
        outKeyPair.valid = true;
        return true;
    }
    return false;
}

bool BLELNCrypto::ecdhGenerateKeyPair(uint8_t outPriv32[P256_PRIV_KEY_LEN],
                                     uint8_t outPub65[P256_PUB_KEY_UNCOMP_LEN]) {
    if (outPriv32 == nullptr || outPub65 == nullptr) {
        return false;
    }

    mbedtls_ecp_group group;
    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    size_t olen = 0;
    int ret = 0;

    mbedtls_ecp_group_init(&group);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);

    ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_gen_keypair(&group, &d, &Q, mbedtlsRngCallback, nullptr);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_write_binary(&d, outPriv32, P256_PRIV_KEY_LEN);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_point_write_binary(&group, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                         &olen, outPub65, P256_PUB_KEY_UNCOMP_LEN);
    if (ret != 0 || olen != P256_PUB_KEY_UNCOMP_LEN || outPub65[0] != 0x04) {
        ret = (ret != 0) ? ret : MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
        goto cleanup;
    }

cleanup:
    mbedtls_ecp_point_free(&Q);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&group);

    if (ret != 0) {
        zeroize(outPriv32, P256_PRIV_KEY_LEN);
        zeroize(outPub65, P256_PUB_KEY_UNCOMP_LEN);
    }
    return ret == 0;
}

bool BLELNCrypto::ecdhComputeShared(const EcdhKeyPair& myKeyPair,
                                   const uint8_t peerPub65[P256_PUB_KEY_UNCOMP_LEN],
                                   uint8_t outShared32[P256_SHARED_SECRET_LEN]) {
    if (!myKeyPair.valid) {
        return false;
    }
    return ecdhComputeShared(myKeyPair.priv, peerPub65, outShared32);
}

bool BLELNCrypto::ecdhComputeShared(const uint8_t myPriv32[P256_PRIV_KEY_LEN],
                                   const uint8_t peerPub65[P256_PUB_KEY_UNCOMP_LEN],
                                   uint8_t outShared32[P256_SHARED_SECRET_LEN]) {
    if (myPriv32 == nullptr || peerPub65 == nullptr || outShared32 == nullptr) {
        return false;
    }
    if (peerPub65[0] != 0x04) {
        return false;
    }

    mbedtls_ecp_group group;
    mbedtls_mpi d;
    mbedtls_ecp_point peerQ;
    mbedtls_mpi shared;
    int ret = 0;

    mbedtls_ecp_group_init(&group);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&peerQ);
    mbedtls_mpi_init(&shared);

    ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_read_binary(&d, myPriv32, P256_PRIV_KEY_LEN);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_check_privkey(&group, &d);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_point_read_binary(&group, &peerQ, peerPub65, P256_PUB_KEY_UNCOMP_LEN);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_check_pubkey(&group, &peerQ);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecdh_compute_shared(&group, &shared, &peerQ, &d, mbedtlsRngCallback, nullptr);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_write_binary(&shared, outShared32, P256_SHARED_SECRET_LEN);

cleanup:
    mbedtls_mpi_free(&shared);
    mbedtls_ecp_point_free(&peerQ);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&group);

    if (ret != 0) {
        zeroize(outShared32, P256_SHARED_SECRET_LEN);
    }
    return ret == 0;
}

// ============================================================================
// AES-256-GCM
// ============================================================================

bool BLELNCrypto::aes256GcmEncrypt(const uint8_t key32[AES256_KEY_LEN],
                                  const uint8_t iv12[AES_GCM_IV_LEN],
                                  const uint8_t* aad, size_t aadLen,
                                  const uint8_t* plaintext, size_t len,
                                  uint8_t* ciphertextOut,
                                  uint8_t tag16Out[AES_GCM_TAG_LEN]) {
    if (key32 == nullptr || iv12 == nullptr || tag16Out == nullptr) {
        return false;
    }
    if (aadLen > 0 && aad == nullptr) {
        return false;
    }
    if (len > 0 && (plaintext == nullptr || ciphertextOut == nullptr)) {
        return false;
    }

    uint8_t dummy = 0;
    const uint8_t* aadPtr = (aadLen > 0) ? aad : &dummy;
    const uint8_t* inPtr  = (len > 0) ? plaintext : &dummy;
    uint8_t* outPtr       = (len > 0) ? ciphertextOut : &dummy;

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);

    int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key32, 256);
    if (ret == 0) {
        ret = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT,
                                        len,
                                        iv12, AES_GCM_IV_LEN,
                                        aadPtr, aadLen,
                                        inPtr, outPtr,
                                        AES_GCM_TAG_LEN, tag16Out);
    }

    mbedtls_gcm_free(&gcm);

    if (ret != 0) {
        if (len > 0) {
            zeroize(ciphertextOut, len);
        }
        zeroize(tag16Out, AES_GCM_TAG_LEN);
    }
    return ret == 0;
}

bool BLELNCrypto::aes256GcmDecrypt(const uint8_t key32[AES256_KEY_LEN],
                                  const uint8_t iv12[AES_GCM_IV_LEN],
                                  const uint8_t* aad, size_t aadLen,
                                  const uint8_t* ciphertext, size_t len,
                                  const uint8_t tag16[AES_GCM_TAG_LEN],
                                  uint8_t* plaintextOut) {
    if (key32 == nullptr || iv12 == nullptr || tag16 == nullptr) {
        return false;
    }
    if (aadLen > 0 && aad == nullptr) {
        return false;
    }
    if (len > 0 && (ciphertext == nullptr || plaintextOut == nullptr)) {
        return false;
    }

    uint8_t dummy = 0;
    const uint8_t* aadPtr = (aadLen > 0) ? aad : &dummy;
    const uint8_t* inPtr  = (len > 0) ? ciphertext : &dummy;
    uint8_t* outPtr       = (len > 0) ? plaintextOut : &dummy;

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);

    int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key32, 256);
    if (ret == 0) {
        ret = mbedtls_gcm_auth_decrypt(&gcm,
                                       len,
                                       iv12, AES_GCM_IV_LEN,
                                       aadPtr, aadLen,
                                       tag16, AES_GCM_TAG_LEN,
                                       inPtr, outPtr);
    }

    mbedtls_gcm_free(&gcm);

    if (ret != 0 && len > 0) {
        zeroize(plaintextOut, len);
    }
    return ret == 0;
}

// ============================================================================
// ECDSA P-256
// ============================================================================

bool BLELNCrypto::ecdsaP256SignHash(const uint8_t hash32[SHA256_LEN],
                                   const uint8_t privKey32[P256_PRIV_KEY_LEN],
                                   uint8_t sigOut64[P256_SIG_LEN]) {
    if (hash32 == nullptr || privKey32 == nullptr || sigOut64 == nullptr) {
        return false;
    }

    mbedtls_ecp_group group;
    mbedtls_mpi d;
    mbedtls_mpi r;
    mbedtls_mpi s;
    int ret = 0;

    mbedtls_ecp_group_init(&group);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);

    ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_read_binary(&d, privKey32, P256_PRIV_KEY_LEN);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_check_privkey(&group, &d);
    if (ret != 0) {
        goto cleanup;
    }

#if MBEDTLS_VERSION_MAJOR >= 3
    ret = mbedtls_ecdsa_sign_det_ext(&group, &r, &s, &d,
                                     hash32, SHA256_LEN,
                                     MBEDTLS_MD_SHA256,
                                     mbedtlsRngCallback, nullptr);
#else
    ret = mbedtls_ecdsa_sign_det(&group, &r, &s, &d,
                                 hash32, SHA256_LEN,
                                 MBEDTLS_MD_SHA256);
#endif
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_write_binary(&r, sigOut64, 32);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_write_binary(&s, sigOut64 + 32, 32);

cleanup:
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&group);

    if (ret != 0) {
        zeroize(sigOut64, P256_SIG_LEN);
    }
    return ret == 0;
}

bool BLELNCrypto::ecdsaP256VerifyHash(const uint8_t hash32[SHA256_LEN],
                                     const uint8_t sig64[P256_SIG_LEN],
                                     const uint8_t* pubKey, size_t pubKeyLen) {
    if (hash32 == nullptr || sig64 == nullptr || pubKey == nullptr) {
        return false;
    }
    if (pubKeyLen != P256_PUB_KEY_UNCOMP_LEN && pubKeyLen != P256_PUB_KEY_RAW_LEN) {
        return false;
    }

    uint8_t pubKeyBuf[P256_PUB_KEY_UNCOMP_LEN]{};
    if (pubKeyLen == P256_PUB_KEY_UNCOMP_LEN) {
        if (pubKey[0] != 0x04) {
            return false;
        }
        std::memcpy(pubKeyBuf, pubKey, P256_PUB_KEY_UNCOMP_LEN);
    } else {
        pubKeyBuf[0] = 0x04;
        std::memcpy(pubKeyBuf + 1, pubKey, P256_PUB_KEY_RAW_LEN);
    }

    mbedtls_ecp_group group;
    mbedtls_ecp_point Q;
    mbedtls_mpi r;
    mbedtls_mpi s;
    int ret = 0;

    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&Q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);

    ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_point_read_binary(&group, &Q, pubKeyBuf, sizeof(pubKeyBuf));
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecp_check_pubkey(&group, &Q);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_read_binary(&r, sig64, 32);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_mpi_read_binary(&s, sig64 + 32, 32);
    if (ret != 0) {
        goto cleanup;
    }

    ret = mbedtls_ecdsa_verify(&group, hash32, SHA256_LEN, &Q, &r, &s);

cleanup:
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&group);

    return ret == 0;
}

bool BLELNCrypto::ecdsaP256Sign(const uint8_t* data, size_t dataLen,
                               const uint8_t privKey32[P256_PRIV_KEY_LEN],
                               uint8_t sigOut64[P256_SIG_LEN]) {
    if (data == nullptr || dataLen == 0) {
        return false;
    }

    uint8_t hash[SHA256_LEN]{};
    const bool ok = sha256(data, dataLen, hash) &&
                    ecdsaP256SignHash(hash, privKey32, sigOut64);
    zeroize(hash, sizeof(hash));
    return ok;
}

bool BLELNCrypto::ecdsaP256Verify(const uint8_t* data, size_t dataLen,
                                 const uint8_t sig64[P256_SIG_LEN],
                                 const uint8_t* pubKey, size_t pubKeyLen) {
    if (data == nullptr || dataLen == 0) {
        return false;
    }

    uint8_t hash[SHA256_LEN]{};
    const bool ok = sha256(data, dataLen, hash) &&
                    ecdsaP256VerifyHash(hash, sig64, pubKey, pubKeyLen);
    zeroize(hash, sizeof(hash));
    return ok;
}

} // namespace bleln