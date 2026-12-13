/* SPDX-License-Identifier: GPL-3.0-or-later */
// RAOP transformations follow shairport-sync common.c / rtsp.c / player.c
// at cf6998daa1876c5a8f97128a960c8afc0e731841 (MIT; vendor/SHAIRPORT-LICENSE).
#include "crypto.hpp"
#include "vendor/shairport_rsa_key.h"
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/version.h>
#include <cerrno>
#include <cstring>
#include <mutex>
#ifdef __SWITCH__
extern "C" {
#include <switch/kernel/random.h>
}
#else
#include <sys/random.h>
#endif

namespace cloudtune::airplay {
namespace {
int randomBytes(void *, unsigned char *bytes, size_t size) {
#ifdef __SWITCH__
    randomGet(bytes, size);
    return 0;
#else
    for (size_t off = 0; off < size;) {
        const auto got = getrandom(bytes + off, size - off, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        off += static_cast<size_t>(got);
    }
    return 0;
#endif
}
struct CachedRsa {
    mbedtls_pk_context pk;
    bool loaded = false;
    std::mutex mutex;
    CachedRsa() {
        mbedtls_pk_init(&pk);
#if MBEDTLS_VERSION_MAJOR >= 3
        loaded = mbedtls_pk_parse_key(&pk,
            reinterpret_cast<const unsigned char *>(airplay_compatibility_rsa_key),
            sizeof(airplay_compatibility_rsa_key), nullptr, 0, randomBytes, nullptr) == 0;
#else
        loaded = mbedtls_pk_parse_key(&pk,
            reinterpret_cast<const unsigned char *>(airplay_compatibility_rsa_key),
            sizeof(airplay_compatibility_rsa_key), nullptr, 0) == 0;
#endif
    }
    ~CachedRsa() { mbedtls_pk_free(&pk); }
};
CachedRsa &rsaKey() {
    static CachedRsa instance;
    return instance;
}
} // namespace

bool decodeBase64(const std::string &text, std::vector<uint8_t> &result) {
    result.clear();
    if (text.empty() || text.size() > 1024) return false;
    for (unsigned char c : text)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '/' || c == '='))
            return false;
    std::string padded = text;
    while (padded.size() % 4) padded += '=';
    result.resize(padded.size() * 3 / 4 + 4);
    size_t length = 0;
    if (mbedtls_base64_decode(result.data(), result.size(), &length,
                              reinterpret_cast<const unsigned char *>(padded.data()),
                              padded.size()) != 0) {
        result.clear();
        return false;
    }
    result.resize(length);
    return true;
}

bool unwrapSessionKey(const std::string &text, std::array<uint8_t, 16> &key) {
    key.fill(0);
    std::vector<uint8_t> encrypted;
    auto &rsa = rsaKey();
    std::lock_guard<std::mutex> lock(rsa.mutex);
    if (!rsa.loaded || !decodeBase64(text, encrypted) ||
        encrypted.size() != mbedtls_pk_get_len(&rsa.pk))
        return false;
    auto *ctx = mbedtls_pk_rsa(rsa.pk);
    mbedtls_rsa_set_padding(ctx, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1);
    size_t length = 0;
#if MBEDTLS_VERSION_MAJOR >= 3
    const int rc = mbedtls_rsa_rsaes_oaep_decrypt(ctx, randomBytes, nullptr, nullptr, 0, &length,
                                                  encrypted.data(), key.data(), key.size());
#else
    const int rc = mbedtls_rsa_rsaes_oaep_decrypt(ctx, randomBytes, nullptr, MBEDTLS_RSA_PRIVATE,
                                                  nullptr, 0, &length, encrypted.data(), key.data(),
                                                  key.size());
#endif
    if (rc != 0 || length != key.size()) {
        key.fill(0);
        return false;
    }
    return true;
}

std::string challengeResponse(const std::string &challenge, uint32_t address,
                              const std::array<uint8_t, 6> &deviceId) {
    std::vector<uint8_t> decoded;
    if (!decodeBase64(challenge, decoded) || decoded.empty() || decoded.size() > 16) return {};
    std::array<uint8_t, 32> payload{};
    std::memcpy(payload.data(), decoded.data(), decoded.size());
    std::memcpy(payload.data() + decoded.size(), &address, sizeof(address));
    std::memcpy(payload.data() + decoded.size() + sizeof(address), deviceId.data(), deviceId.size());
    auto &rsa = rsaKey();
    std::lock_guard<std::mutex> lock(rsa.mutex);
    if (!rsa.loaded) return {};
    auto *ctx = mbedtls_pk_rsa(rsa.pk);
    mbedtls_rsa_set_padding(ctx, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    std::vector<uint8_t> sig(mbedtls_pk_get_len(&rsa.pk));
#if MBEDTLS_VERSION_MAJOR >= 3
    const int rc = mbedtls_rsa_rsassa_pkcs1_v15_sign(ctx, randomBytes, nullptr, MBEDTLS_MD_NONE,
                                                     payload.size(), payload.data(), sig.data());
#else
    const int rc = mbedtls_rsa_rsassa_pkcs1_v15_sign(ctx, randomBytes, nullptr, MBEDTLS_RSA_PRIVATE,
                                                     MBEDTLS_MD_NONE, payload.size(), payload.data(),
                                                     sig.data());
#endif
    if (rc != 0) return {};
    std::string encoded((sig.size() + 2) / 3 * 4 + 1, '\0');
    size_t length = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(encoded.data()), encoded.size(),
                              &length, sig.data(), sig.size()) != 0)
        return {};
    encoded.resize(length);
    while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
    return encoded;
}

bool decryptAudio(const uint8_t *bytes, size_t length, const std::array<uint8_t, 16> &key,
                  const std::array<uint8_t, 16> &originalIv, std::vector<uint8_t> &output) {
    if (!bytes || !length || length > 65536) return false;
    output.resize(length);
    const size_t encryptedLength = length & ~size_t(15);
    if (encryptedLength) {
        struct AesCache {
            std::mutex mutex;
            mbedtls_aes_context ctx;
            std::array<uint8_t, 16> key{};
            bool valid = false;
            AesCache() { mbedtls_aes_init(&ctx); }
            ~AesCache() { mbedtls_aes_free(&ctx); }
        };
        static AesCache cache;
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (!cache.valid || cache.key != key) {
            if (mbedtls_aes_setkey_dec(&cache.ctx, key.data(), 128) != 0) {
                cache.valid = false;
                output.clear();
                return false;
            }
            cache.key = key;
            cache.valid = true;
        }
        std::array<uint8_t, 16> iv = originalIv;
        if (mbedtls_aes_crypt_cbc(&cache.ctx, MBEDTLS_AES_DECRYPT, encryptedLength, iv.data(),
                                  bytes, output.data()) != 0) {
            output.clear();
            return false;
        }
    }
    if (length > encryptedLength)
        std::memcpy(output.data() + encryptedLength, bytes + encryptedLength,
                    length - encryptedLength);
    return true; // The incomplete final block is deliberately cleartext.
}
} // namespace cloudtune::airplay
