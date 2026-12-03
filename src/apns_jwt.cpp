#include "apns_jwt.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <vector>

namespace hiredist {
namespace apns {
namespace {

std::string lastError() {
    unsigned long code = ERR_get_error();
    if (code == 0) return "unknown OpenSSL error";
    char buf[256];
    ERR_error_string_n(code, buf, sizeof(buf));
    return std::string(buf);
}

void setError(std::string* error, const std::string& msg) {
    if (error != nullptr) *error = msg;
}

// base64url（RFC 7515）：标准 base64 后把 '+'->'-'、'/'->'_'，去掉 '=' 填充
std::string base64UrlEncode(const unsigned char* data, std::size_t len) {
    if (len == 0) return std::string();
    std::string out;
    out.resize(4 * ((len + 2) / 3) + 1);
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]),
                                  data, static_cast<int>(len));
    if (n <= 0) return std::string();
    out.resize(static_cast<std::size_t>(n));
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (out[i] == '+') out[i] = '-';
        else if (out[i] == '/') out[i] = '_';
    }
    while (!out.empty() && out.back() == '=') out.pop_back();
    return out;
}

std::string base64UrlEncode(const std::string& s) {
    return base64UrlEncode(reinterpret_cast<const unsigned char*>(s.data()),
                           s.size());
}

// DER 编码的 ECDSA 签名 -> 固定 64 字节 r(32) || s(32)
// APNs 要求裸签名；DER 长度不固定（约 70-72 字节），必须转换。
bool derToRawEs256(const unsigned char* der, std::size_t der_len,
                   std::string* raw) {
    const unsigned char* p = der;
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_len));
    if (sig == nullptr) return false;

    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);

    unsigned char buf[64];
    // P-256 的 r/s 各 32 字节；BN_bn2binpad 会在左侧补零并校验长度
    const bool ok = (BN_bn2binpad(r, buf, 32) == 32) &&
                    (BN_bn2binpad(s, buf + 32, 32) == 32);
    ECDSA_SIG_free(sig);
    if (!ok) return false;

    raw->assign(reinterpret_cast<char*>(buf), sizeof(buf));
    return true;
}

EVP_PKEY* loadPrivateKey(const std::string& pem, std::string* error) {
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (bio == nullptr) {
        setError(error, "BIO_new_mem_buf failed: " + lastError());
        return nullptr;
    }
    EVP_PKEY* pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (pkey == nullptr) {
        setError(error, "load .p8 private key failed: " + lastError());
        return nullptr;
    }
    return pkey;
}

bool signEs256(EVP_PKEY* pkey, const std::string& data,
               std::vector<unsigned char>* der, std::string* error) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) {
        setError(error, "EVP_MD_CTX_new failed");
        return false;
    }

    bool ok = EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, pkey) == 1;

    std::size_t sig_len = 0;
    if (ok) {
        ok = EVP_DigestSign(ctx, nullptr, &sig_len,
                            reinterpret_cast<const unsigned char*>(data.data()),
                            data.size()) == 1;
    }
    if (ok) {
        der->resize(sig_len);
        ok = EVP_DigestSign(ctx, der->data(), &sig_len,
                            reinterpret_cast<const unsigned char*>(data.data()),
                            data.size()) == 1;
        if (ok) der->resize(sig_len);
    }

    EVP_MD_CTX_free(ctx);
    if (!ok) setError(error, "ES256 sign failed: " + lastError());
    return ok;
}

} // namespace

std::string createApnsJwt(const std::string& team_id,
                          const std::string& key_id,
                          const std::string& private_key_pem,
                          long long iat_seconds,
                          std::string* error) {
    if (team_id.empty() || key_id.empty() || private_key_pem.empty()) {
        setError(error, "team_id / key_id / private_key_pem must not be empty");
        return std::string();
    }

    EVP_PKEY* pkey = loadPrivateKey(private_key_pem, error);
    if (pkey == nullptr) return std::string();

    const std::string header =
        "{\"alg\":\"ES256\",\"kid\":\"" + key_id + "\"}";
    const std::string payload =
        "{\"iss\":\"" + team_id + "\",\"iat\":" + std::to_string(iat_seconds) + "}";

    const std::string signing_input =
        base64UrlEncode(header) + "." + base64UrlEncode(payload);

    std::vector<unsigned char> der;
    const bool signed_ok = signEs256(pkey, signing_input, &der, error);
    EVP_PKEY_free(pkey);
    if (!signed_ok) return std::string();

    std::string raw;
    if (!derToRawEs256(der.data(), der.size(), &raw)) {
        setError(error, "convert ECDSA DER signature to r||s failed "
                        "(key is not a P-256 EC key?)");
        return std::string();
    }

    return signing_input + "." +
           base64UrlEncode(reinterpret_cast<const unsigned char*>(raw.data()),
                           raw.size());
}

} // namespace apns
} // namespace hiredist
