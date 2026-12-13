// SPDX-License-Identifier: GPL-3.0-or-later
// Protocol compatibility based on gmg137/netease-cloud-music-api 2.2.0,
// Copyright (C) 2019-2026 gmg137. See THIRD_PARTY_NOTICES.md.
#include "netease/crypto.hpp"
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/md5.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <mutex>
#ifdef __SWITCH__
#include <switch.h>
#else
#include <sys/random.h>
#endif

namespace netease::crypto {
namespace {
template <typename T, void (*Init)(T *), void (*Free)(T *)> struct Context {
    T value;
    Context() { Init(&value); }
    ~Context() { Free(&value); }
    T *get() { return &value; }
    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;
};
constexpr char kEkey[] = "e82ckenh8dichen8";
constexpr char kWeapiKey[] = "0CoJUm6Qyw8W8jud";
constexpr char kWeapiIv[] = "0102030405060708";
const std::string &xkey() {
    static const std::string key =
        unhex("ab1d5a430f6bb04a3f01e81ddd72bd916d5ce591248ac128714806d7f8fb1b84");
    return key;
}
void check(bool ok, const char *reason) {
    if (!ok) throw ApiError(std::string("Crypto: ") + reason);
}
const unsigned char *u(const std::string &s) { return reinterpret_cast<const unsigned char *>(s.data()); }
unsigned char *u(std::string &s) { return reinterpret_cast<unsigned char *>(s.data()); }

int rng(void *, unsigned char *bytes, std::size_t size) {
#ifdef __SWITCH__
    randomGet(bytes, size);
    return 0;
#else
    for (std::size_t off = 0; off < size;) {
        const auto got = getrandom(bytes + off, size - off, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        off += static_cast<std::size_t>(got);
    }
    return 0;
#endif
}

struct AesKeyCache {
    mbedtls_aes_context enc{}, dec{};
    AesKeyCache(const unsigned char *key, unsigned bits) {
        mbedtls_aes_init(&enc);
        mbedtls_aes_init(&dec);
        check(mbedtls_aes_setkey_enc(&enc, key, bits) == 0 &&
                  mbedtls_aes_setkey_dec(&dec, key, bits) == 0,
              "AES init failed");
    }
    ~AesKeyCache() {
        mbedtls_aes_free(&enc);
        mbedtls_aes_free(&dec);
    }
};
const AesKeyCache &weapi_aes() {
    static const AesKeyCache c(reinterpret_cast<const unsigned char *>(kWeapiKey), 128);
    return c;
}
const AesKeyCache &eapi_aes() {
    static const AesKeyCache c(reinterpret_cast<const unsigned char *>(kEkey), 128);
    return c;
}
const AesKeyCache &xkey_aes() {
    static const AesKeyCache c(u(xkey()), 256);
    return c;
}

std::string aes_run(const mbedtls_aes_context &ctx, const std::string &data,
                    const unsigned char *iv, bool decrypt) {
    check(data.size() <= INT_MAX, "AES input too large");
    auto *c = const_cast<mbedtls_aes_context *>(&ctx);
    const int mode = decrypt ? MBEDTLS_AES_DECRYPT : MBEDTLS_AES_ENCRYPT;
    if (!decrypt) {
        const std::size_t full = data.size() & ~std::size_t(15);
        const std::size_t rem = data.size() - full;
        const unsigned char pad = static_cast<unsigned char>(16 - rem);
        unsigned char last[16];
        if (rem) std::memcpy(last, data.data() + full, rem);
        std::memset(last + rem, pad, pad);
        std::string out(full + 16, '\0');
        if (!iv) {
            for (std::size_t off = 0; off < full; off += 16)
                check(mbedtls_aes_crypt_ecb(c, mode, u(data) + off, u(out) + off) == 0, "AES-ECB failed");
            check(mbedtls_aes_crypt_ecb(c, mode, last, u(out) + full) == 0, "AES-ECB failed");
        } else {
            unsigned char miv[16];
            std::memcpy(miv, iv, 16);
            if (full)
                check(mbedtls_aes_crypt_cbc(c, mode, full, miv, u(data), u(out)) == 0, "AES-CBC failed");
            check(mbedtls_aes_crypt_cbc(c, mode, 16, miv, last, u(out) + full) == 0, "AES-CBC failed");
        }
        return out;
    }
    check(!data.empty() && (data.size() & 15) == 0, "Invalid AES ciphertext length");
    std::string out(data.size(), '\0');
    if (!iv) {
        for (std::size_t off = 0; off < data.size(); off += 16)
            check(mbedtls_aes_crypt_ecb(c, mode, u(data) + off, u(out) + off) == 0, "AES-ECB failed");
    } else {
        unsigned char miv[16];
        std::memcpy(miv, iv, 16);
        check(mbedtls_aes_crypt_cbc(c, mode, data.size(), miv, u(data), u(out)) == 0, "AES-CBC failed");
    }
    const auto pad = static_cast<unsigned char>(out.back());
    check(pad > 0 && pad <= 16 && pad <= out.size(), "Invalid AES padding");
    check(std::all_of(out.end() - pad, out.end(), [pad](unsigned char b) { return b == pad; }),
          "Invalid AES padding");
    out.resize(out.size() - pad);
    return out;
}

std::string hmac(const std::string &key, const std::string &data) {
    static const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    std::string out(32, '\0');
    check(mbedtls_md_hmac(info, u(key), key.size(), u(data), data.size(), u(out)) == 0,
          "HMAC-SHA256 failed");
    return out;
}

void append_percent(std::string &out, const std::string &s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.reserve(out.size() + s.size() + s.size() / 4);
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
}

// Constant-time RFC 7748 X25519 (5x51-bit limbs) using native 64x64->128 multiply.
namespace x25519 {
using Fe = uint64_t[5];
using u128 = unsigned __int128;
constexpr uint64_t M51 = (1ULL << 51) - 1;
void carry(Fe h) {
    uint64_t c = h[0] >> 51; h[0] &= M51; h[1] += c;
    c = h[1] >> 51; h[1] &= M51; h[2] += c;
    c = h[2] >> 51; h[2] &= M51; h[3] += c;
    c = h[3] >> 51; h[3] &= M51; h[4] += c;
    c = h[4] >> 51; h[4] &= M51; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
}
void add(Fe h, const Fe a, const Fe b) {
    for (int i = 0; i < 5; ++i) h[i] = a[i] + b[i];
}
void sub(Fe h, const Fe a, const Fe b) {
    h[0] = (a[0] + 0xFFFFFFFFFFFDAULL) - b[0];
    for (int i = 1; i < 5; ++i) h[i] = (a[i] + 0xFFFFFFFFFFFFEULL) - b[i];
    carry(h);
}
void mul(Fe h, const Fe f, const Fe g) {
    const uint64_t g1 = g[1] * 19, g2 = g[2] * 19, g3 = g[3] * 19, g4 = g[4] * 19;
    u128 t0 = u128(f[0]) * g[0] + u128(f[1]) * g4 + u128(f[2]) * g3 + u128(f[3]) * g2 + u128(f[4]) * g1;
    u128 t1 = u128(f[0]) * g[1] + u128(f[1]) * g[0] + u128(f[2]) * g4 + u128(f[3]) * g3 + u128(f[4]) * g2;
    u128 t2 = u128(f[0]) * g[2] + u128(f[1]) * g[1] + u128(f[2]) * g[0] + u128(f[3]) * g4 + u128(f[4]) * g3;
    u128 t3 = u128(f[0]) * g[3] + u128(f[1]) * g[2] + u128(f[2]) * g[1] + u128(f[3]) * g[0] + u128(f[4]) * g4;
    u128 t4 = u128(f[0]) * g[4] + u128(f[1]) * g[3] + u128(f[2]) * g[2] + u128(f[3]) * g[1] + u128(f[4]) * g[0];
    uint64_t c = uint64_t(t0 >> 51); h[0] = uint64_t(t0) & M51; t1 += c;
    c = uint64_t(t1 >> 51); h[1] = uint64_t(t1) & M51; t2 += c;
    c = uint64_t(t2 >> 51); h[2] = uint64_t(t2) & M51; t3 += c;
    c = uint64_t(t3 >> 51); h[3] = uint64_t(t3) & M51; t4 += c;
    c = uint64_t(t4 >> 51); h[4] = uint64_t(t4) & M51; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
}
void sq(Fe h, const Fe f) { mul(h, f, f); }
void sqn(Fe h, const Fe f, int n) {
    sq(h, f);
    for (int i = 1; i < n; ++i) sq(h, h);
}
void inv(Fe out, const Fe z) {
    Fe t0, t1, t2, t3;
    sq(t0, z); sqn(t1, t0, 2); mul(t1, z, t1); mul(t0, t0, t1);
    sq(t2, t0); mul(t1, t1, t2); sqn(t2, t1, 5); mul(t1, t2, t1);
    sqn(t2, t1, 10); mul(t2, t2, t1); sqn(t3, t2, 20); mul(t2, t3, t2);
    sqn(t2, t2, 10); mul(t1, t2, t1); sqn(t2, t1, 50); mul(t2, t2, t1);
    sqn(t3, t2, 100); mul(t2, t3, t2); sqn(t2, t2, 50); mul(t1, t2, t1);
    sqn(t1, t1, 5); mul(out, t1, t0);
}
void cswap(Fe a, Fe b, uint64_t bit) {
    const uint64_t mask = 0ULL - bit;
    for (int i = 0; i < 5; ++i) {
        const uint64_t t = mask & (a[i] ^ b[i]);
        a[i] ^= t; b[i] ^= t;
    }
}
void from_bytes(Fe h, const unsigned char s[32]) {
    auto load = [&](int off) {
        uint64_t v = 0;
        std::memcpy(&v, s + off, 8);
        return v;
    };
    h[0] = load(0) & M51;
    h[1] = (load(6) >> 3) & M51;
    h[2] = (load(12) >> 6) & M51;
    h[3] = (load(19) >> 1) & M51;
    h[4] = (load(24) >> 12) & M51;
}
void to_bytes(unsigned char out[32], const Fe f) {
    Fe h;
    std::memcpy(h, f, sizeof(Fe));
    carry(h); carry(h);
    uint64_t q = (h[0] + 19) >> 51;
    for (int i = 1; i < 5; ++i) q = (h[i] + q) >> 51;
    h[0] += 19 * q;
    carry(h);
    auto store = [&](int off, uint64_t v) { std::memcpy(out + off, &v, 8); };
    store(0, h[0] | (h[1] << 51));
    store(8, (h[1] >> 13) | (h[2] << 38));
    store(16, (h[2] >> 26) | (h[3] << 25));
    store(24, (h[3] >> 39) | (h[4] << 12));
}
void scalarmult(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32]) {
    unsigned char k[32];
    std::memcpy(k, scalar, 32);
    k[0] &= 248; k[31] = (k[31] & 127) | 64;
    Fe x1, x2 = {1}, z2 = {0}, x3, z3 = {1}, a, aa, b, bb, e, c, d, da, cb, tmp;
    from_bytes(x1, point);
    std::memcpy(x3, x1, sizeof(Fe));
    uint64_t swap = 0;
    constexpr Fe kA24 = {121665, 0, 0, 0, 0};
    for (int t = 254; t >= 0; --t) {
        const uint64_t kt = (k[t >> 3] >> (t & 7)) & 1ULL;
        swap ^= kt;
        cswap(x2, x3, swap); cswap(z2, z3, swap);
        swap = kt;
        add(a, x2, z2); sq(aa, a);
        sub(b, x2, z2); sq(bb, b);
        sub(e, aa, bb);
        add(c, x3, z3); sub(d, x3, z3);
        mul(da, d, a); mul(cb, c, b);
        add(tmp, da, cb); sq(x3, tmp);
        sub(tmp, da, cb); sq(tmp, tmp); mul(z3, x1, tmp);
        mul(x2, aa, bb);
        mul(tmp, kA24, e); add(tmp, aa, tmp); mul(z2, e, tmp);
    }
    cswap(x2, x3, swap); cswap(z2, z3, swap);
    inv(z2, z2); mul(x2, x2, z2);
    to_bytes(out, x2);
}
} // namespace x25519

std::string encrypt_s(const std::string &dynamic_key, const Json &state) {
    auto peer_bytes = unbase64(state.at("publicKey").get<std::string>());
    check(peer_bytes.size() == 32, "X25519 public key must be 32 bytes");
    unsigned char priv[32];
    check(rng(nullptr, priv, sizeof(priv)) == 0, "X25519 keygen failed");
    static constexpr unsigned char kBase[32] = {9};
    std::string pub(32, '\0'), shared(32, '\0');
    x25519::scalarmult(u(pub), priv, kBase);
    x25519::scalarmult(u(shared), priv, u(peer_bytes));
    unsigned char acc = 0;
    for (char ch : shared) acc |= static_cast<unsigned char>(ch);
    check(acc != 0, "X25519 derive failed");
    auto key = hmac(hmac(std::string(32, '\0'), shared), pub + '\1').substr(0, 16);
    auto iv = random_bytes(12);
    auto text = base64(dynamic_key) + "|android|" + state.at("sk").get<std::string>();
    Context<mbedtls_gcm_context, mbedtls_gcm_init, mbedtls_gcm_free> ctx;
    check(mbedtls_gcm_setkey(ctx.get(), MBEDTLS_CIPHER_ID_AES, u(key), 128) == 0, "AES-GCM init failed");
    std::string encrypted(text.size(), '\0'), tag(16, '\0');
    check(mbedtls_gcm_crypt_and_tag(ctx.get(), MBEDTLS_GCM_ENCRYPT, text.size(), u(iv), iv.size(),
                                    nullptr, 0, u(text), u(encrypted), tag.size(), u(tag)) == 0,
          "AES-GCM encrypt failed");
    std::string out;
    out.reserve(pub.size() + iv.size() + encrypted.size() + tag.size());
    out.append(pub).append(iv).append(encrypted).append(tag);
    return out;
}
} // namespace

std::string random_bytes(std::size_t count) {
    check(count <= INT_MAX, "random request too large");
    std::string result(count, '\0');
    check(rng(nullptr, u(result), count) == 0, "secure random generator unavailable");
    return result;
}
std::string hex(const std::string &input, bool upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    std::string result(input.size() * 2, '\0');
    char *dst = result.data();
    for (unsigned char c : input) {
        *dst++ = digits[c >> 4];
        *dst++ = digits[c & 15];
    }
    return result;
}
std::string unhex(const std::string &input) {
    check((input.size() & 1) == 0, "invalid hex length");
    static constexpr auto kTable = [] {
        std::array<int8_t, 256> t{};
        for (int i = 0; i < 256; ++i) t[i] = -1;
        for (int i = 0; i <= 9; ++i) t['0' + i] = static_cast<int8_t>(i);
        for (int i = 0; i < 6; ++i) t['a' + i] = t['A' + i] = static_cast<int8_t>(10 + i);
        return t;
    }();
    std::string result(input.size() / 2, '\0');
    for (std::size_t i = 0; i < input.size(); i += 2) {
        const int8_t hi = kTable[static_cast<unsigned char>(input[i])];
        const int8_t lo = kTable[static_cast<unsigned char>(input[i + 1])];
        check((hi | lo) >= 0, "invalid hex digit");
        result[i / 2] = static_cast<char>((hi << 4) | lo);
    }
    return result;
}
std::string md5(const std::string &input) {
    std::string digest(16, '\0');
    check(mbedtls_md5_ret(u(input), input.size(), u(digest)) == 0, "MD5 failed");
    return hex(digest);
}
std::string base64(const std::string &input) {
    check(input.size() <= INT_MAX, "base64 input too large");
    std::string out(4 * ((input.size() + 2) / 3) + 1, '\0');
    std::size_t len = 0;
    check(mbedtls_base64_encode(u(out), out.size(), &len, u(input), input.size()) == 0,
          "base64 encode failed");
    out.resize(len);
    return out;
}
std::string unbase64(const std::string &input) {
    if (input.empty()) return {};
    check(input.size() % 4 == 0 && input.size() <= INT_MAX, "invalid base64 length");
    std::string out(input.size() / 4 * 3 + 1, '\0');
    std::size_t len = 0;
    check(mbedtls_base64_decode(u(out), out.size(), &len, u(input), input.size()) == 0,
          "invalid base64 input");
    out.resize(len);
    return out;
}
std::string form_encode(const Json &params) {
    std::string result;
    for (auto it = params.begin(); it != params.end(); ++it) {
        if (!result.empty()) result += '&';
        append_percent(result, it.key());
        result += '=';
        append_percent(result, it.value().is_string() ? it.value().get_ref<const std::string &>()
                                                      : it.value().dump());
    }
    return result;
}
std::string aes(const std::string &data, const std::string &key, const std::string &iv, bool decrypt) {
    check(key.size() == 16 || key.size() == 32, "AES key must be 16 or 32 bytes");
    check(iv.empty() || iv.size() == 16, "AES IV must be 16 bytes");
    Context<mbedtls_aes_context, mbedtls_aes_init, mbedtls_aes_free> ctx;
    check((decrypt ? mbedtls_aes_setkey_dec(ctx.get(), u(key), static_cast<unsigned>(key.size() * 8))
                   : mbedtls_aes_setkey_enc(ctx.get(), u(key), static_cast<unsigned>(key.size() * 8))) == 0,
          "AES init failed");
    return aes_run(*ctx.get(), data, iv.empty() ? nullptr : u(iv), decrypt);
}
std::string weapi(const std::string &json, const std::string &test_secret) {
    std::string secret = test_secret;
    if (secret.empty()) {
        constexpr char base62[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        secret.reserve(16);
        for (unsigned char c : random_bytes(16)) secret += base62[c % 62];
    }
    check(secret.size() == 16, "WEAPI key must be 16 bytes");
    const auto *iv = reinterpret_cast<const unsigned char *>(kWeapiIv);
    const auto first = base64(aes_run(weapi_aes().enc, json, iv, false));
    Context<mbedtls_aes_context, mbedtls_aes_init, mbedtls_aes_free> sec_ctx;
    check(mbedtls_aes_setkey_enc(sec_ctx.get(), u(secret), 128) == 0, "AES init failed");
    const auto params = base64(aes_run(*sec_ctx.get(), first, iv, false));
    static const struct WeapiRsa {
        mbedtls_pk_context pk;
        mutable std::mutex mutex;
        WeapiRsa() {
            mbedtls_pk_init(&pk);
            constexpr char pem[] =
                "-----BEGIN PUBLIC KEY-----\n"
                "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDgtQn2JZ34ZC28NWYpAUd98iZ37BUr"
                "X/aKzmFbt7clFSs6sXqHauqKWqdtLkF2KexO40H1YTX8z2lSgBBOAxLsvaklV8k4cBFK"
                "9snQXE9/DDaFt6Rr7iVZMldczhC0JNgTz+SHXT6CBHuX3e9SdB1Ua44oncaTWz7OBGLbCiK45wIDAQAB\n"
                "-----END PUBLIC KEY-----";
            check(mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const unsigned char *>(pem),
                                              sizeof(pem)) == 0,
                  "RSA public key import failed");
        }
        ~WeapiRsa() { mbedtls_pk_free(&pk); }
    } rsa;
    unsigned char input[128]{};
    for (std::size_t i = 0; i < 16; ++i) input[112 + i] = static_cast<unsigned char>(secret[15 - i]);
    std::string output(128, '\0');
    {
        std::lock_guard<std::mutex> lock(rsa.mutex);
        check(mbedtls_rsa_public(mbedtls_pk_rsa(rsa.pk), input, u(output)) == 0, "RSA encrypt failed");
    }
    std::string form;
    form.reserve(params.size() + 300);
    form = "encSecKey=";
    form += hex(output);
    form += "&params=";
    append_percent(form, params);
    return form;
}
std::string eapi(const std::string &path, const std::string &json) {
    std::string md5_in;
    md5_in.reserve(path.size() + json.size() + 24);
    md5_in.append("nobody").append(path).append("use").append(json).append("md5forencrypt");
    const auto digest = md5(md5_in);
    std::string payload;
    payload.reserve(path.size() + json.size() + digest.size() + 28);
    payload.append(path).append("-36cd479b6b5-").append(json).append("-36cd479b6b5-").append(digest);
    return "params=" + hex(aes_run(eapi_aes().enc, payload, nullptr, false), true);
}
std::string xeapi_signature(const std::string &timestamp, const std::string &nonce) {
    return base64(hmac(
        "mUHCwVNWJbunMqAHf5MImuirT6plvs6VSFW62MGHstFQxhBGdEoIhLItH3djc4+FB/OKty3+lL2rGeoFBpVe5g==",
        timestamp + nonce));
}
Json xeapi_public_key(const std::string &encrypted) {
    return Json::parse(aes_run(xkey_aes().dec, unbase64(encrypted), nullptr, true));
}
std::string xeapi(const Json &params, const Json &state) {
    auto fields = params;
    fields.erase("e_r");
    auto plain = Json({{"body", base64(form_encode(fields))}, {"queryString", "e_r=true"}}).dump();
    auto encrypted = aes_run(xkey_aes().enc, plain, nullptr, false);
    auto random = random_bytes(16);
    for (std::size_t i = 0; i < encrypted.size(); ++i) encrypted[i] ^= random[i & 15];
    auto b64 = base64(encrypted);
    const auto rot = (static_cast<unsigned char>(random[0]) & 15) % b64.size();
    std::string mid;
    mid.reserve(16 + b64.size());
    mid.append(random).append(b64, rot, std::string::npos).append(b64, 0, rot);
    auto key = random_bytes(16);
    auto version = state.at("version").is_string() ? state.at("version").get<std::string>()
                                                   : state.at("version").dump();
    std::string out;
    out.reserve(mid.size() * 2 + 256);
    out = "B=";
    append_percent(out, base64(aes(mid, key)));
    out += "&R=";
    append_percent(out, base64(aes_run(xkey_aes().enc, version + "|", nullptr, false)));
    out += "&S=";
    append_percent(out, base64(encrypt_s(key, state)));
    return out;
}
std::string xeapi_response(const std::string &bytes) {
    auto decoded = aes_run(eapi_aes().dec, bytes, nullptr, true);
    if (decoded.size() < 2 || static_cast<unsigned char>(decoded[0]) != 0x1f ||
        static_cast<unsigned char>(decoded[1]) != 0x8b)
        return decoded;
    z_stream stream{};
    check(inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK, "gzip init failed");
    stream.next_in = reinterpret_cast<Bytef *>(decoded.data());
    stream.avail_in = static_cast<uInt>(decoded.size());
    std::array<char, 16384> block{};
    std::string output;
    int status = Z_OK;
    do {
        stream.next_out = reinterpret_cast<Bytef *>(block.data());
        stream.avail_out = static_cast<uInt>(block.size());
        status = inflate(&stream, Z_NO_FLUSH);
        output.append(block.data(), block.size() - stream.avail_out);
        if (output.size() > 32 * 1024 * 1024) {
            inflateEnd(&stream);
            throw ApiError("Response exceeds limit");
        }
    } while (status == Z_OK);
    inflateEnd(&stream);
    check(status == Z_STREAM_END, "gzip response corrupt");
    return output;
}
} // namespace netease::crypto
