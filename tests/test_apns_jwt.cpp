// 单元测试：APNs JWT（ES256 + DER -> 64 字节 r||s 转换）
//
//   cmake --build build_beast --target apns_jwt_tests
//   ctest --test-dir build_beast --output-on-failure -R apns
#include "apns_jwt.h"

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using hiredist::apns::createApnsJwt;

namespace {

int g_total  = 0;
int g_failed = 0;

void expect(bool actual, bool expected, const std::string& name) {
    ++g_total;
    const bool ok = (actual == expected);
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
}

int b64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

// base64url 解码（忽略填充），失败返回 false
bool base64UrlDecode(const std::string& in, std::string* out) {
    std::string s = in;
    while (!s.empty() && s.back() == '=') s.pop_back();

    int acc = 0;
    int bits = 0;
    std::string result;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const int v = b64Value(s[i]);
        if (v < 0) return false;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            result.push_back(static_cast<char>((acc >> bits) & 0xFF));
            acc &= (1 << bits) - 1;
        }
    }
    *out = result;
    return true;
}

EVP_PKEY* generateP256Key() {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (ctx == nullptr) return nullptr;
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen_init(ctx) <= 0 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) <= 0 ||
        EVP_PKEY_keygen(ctx, &key) <= 0) {
        key = nullptr;
    }
    EVP_PKEY_CTX_free(ctx);
    return key;
}

std::string keyToPem(EVP_PKEY* key) {
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) return std::string();
    PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
    char* data = nullptr;
    const long len = BIO_get_mem_data(bio, &data);
    std::string pem(data, static_cast<std::size_t>(len));
    BIO_free(bio);
    return pem;
}

// 用 64 字节裸签名重建 DER，再交给 OpenSSL 验签
bool verifyRawSignature(EVP_PKEY* key, const std::string& input,
                        const std::string& raw64) {
    if (raw64.size() != 64) return false;

    ECDSA_SIG* sig = ECDSA_SIG_new();
    if (sig == nullptr) return false;
    BIGNUM* r = BN_bin2bn(reinterpret_cast<const unsigned char*>(raw64.data()),
                          32, nullptr);
    BIGNUM* s = BN_bin2bn(
        reinterpret_cast<const unsigned char*>(raw64.data()) + 32, 32, nullptr);
    if (r == nullptr || s == nullptr || ECDSA_SIG_set0(sig, r, s) != 1) {
        ECDSA_SIG_free(sig);
        return false;
    }

    unsigned char* der = nullptr;
    const int der_len = i2d_ECDSA_SIG(sig, &der);
    ECDSA_SIG_free(sig);
    if (der_len <= 0) return false;

    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    bool ok = false;
    if (ctx != nullptr &&
        EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1) {
        ok = EVP_DigestVerify(
                 ctx, der, static_cast<std::size_t>(der_len),
                 reinterpret_cast<const unsigned char*>(input.data()),
                 input.size()) == 1;
    }
    EVP_MD_CTX_free(ctx);
    OPENSSL_free(der);
    return ok;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t pos = s.find(sep, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

} // namespace

int main() {
    EVP_PKEY* key = generateP256Key();
    if (key == nullptr) {
        std::printf("FAIL: cannot generate P-256 key\n");
        return 1;
    }
    const std::string pem = keyToPem(key);
    expect(!pem.empty(), true, "generate P-256 private key (PKCS#8 PEM)");

    std::string error;
    const std::string jwt =
        createApnsJwt("TEAM123456", "KEY789", pem, 1700000000, &error);
    expect(!jwt.empty(), true, "createApnsJwt succeeds");
    if (jwt.empty()) {
        std::printf("  error: %s\n", error.c_str());
        EVP_PKEY_free(key);
        return 1;
    }

    const std::vector<std::string> parts = split(jwt, '.');
    expect(parts.size() == 3, true, "JWT has 3 dot-separated parts");

    std::string header;
    std::string payload;
    std::string signature;
    expect(base64UrlDecode(parts[0], &header), true, "header is base64url");
    expect(base64UrlDecode(parts[1], &payload), true, "payload is base64url");
    expect(base64UrlDecode(parts[2], &signature), true, "signature is base64url");

    expect(header.find("\"alg\":\"ES256\"") != std::string::npos, true,
           "header alg=ES256");
    expect(header.find("\"kid\":\"KEY789\"") != std::string::npos, true,
           "header kid=KEY789");
    expect(payload.find("\"iss\":\"TEAM123456\"") != std::string::npos, true,
           "payload iss=TEAM123456");
    expect(payload.find("\"iat\":1700000000") != std::string::npos, true,
           "payload iat=1700000000");

    // 核心：APNs 要求 64 字节裸签名，而不是 DER
    expect(signature.size() == 64, true,
           "signature is raw r||s (64 bytes), not DER");
    expect(signature.size() != 70 && signature.size() != 71 &&
               signature.size() != 72,
           true, "signature is not DER-encoded");

    const std::string signing_input = parts[0] + "." + parts[1];
    expect(verifyRawSignature(key, signing_input, signature), true,
           "raw signature verifies with the signing key");

    // 换一把密钥必须验签失败
    EVP_PKEY* other = generateP256Key();
    expect(other != nullptr &&
               !verifyRawSignature(other, signing_input, signature),
           true, "raw signature rejected by a different key");
    if (other != nullptr) EVP_PKEY_free(other);

    // JWT 的 base64url 不应包含 '+' '/' '='
    expect(jwt.find('+') == std::string::npos &&
               jwt.find('/') == std::string::npos &&
               jwt.find('=') == std::string::npos,
           true, "JWT uses base64url without padding");

    // 非法输入
    std::string err2;
    expect(createApnsJwt("TEAM", "KEY", "not-a-pem", 1700000000, &err2).empty(),
           true, "invalid private key returns empty");
    expect(!err2.empty(), true, "invalid private key reports an error");

    std::string err3;
    expect(createApnsJwt("", "KEY", pem, 1700000000, &err3).empty(), true,
           "missing team_id returns empty");

    EVP_PKEY_free(key);

    std::printf("\n%s (passed=%d, failed=%d)\n",
                g_failed == 0 ? "ALL UNIT TESTS PASSED" : "UNIT TESTS FAILED",
                g_total - g_failed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
