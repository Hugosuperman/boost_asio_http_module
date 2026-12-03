// APNs Provider Token（ES256 JWT）生成
//
// 说明：
//   - 使用 OpenSSL 完成 ECDSA P-256 + SHA-256 签名；
//   - OpenSSL 的原生 ECDSA 签名输出是 DER 编码（约 70-72 字节），
//     而 APNs 要求固定的 64 字节 r || s 裸签名，内部会自动转换；
//   - 输出为 base64url（无填充）的 JWT，可直接放入 authorization 头。
#ifndef HIREDIST_APNS_JWT_H
#define HIREDIST_APNS_JWT_H

#include <string>

namespace hiredist {
namespace apns {

// 生成 APNs JWT。
//   team_id        : Apple Developer Team ID（JWT 的 iss）
//   key_id         : .p8 密钥的 Key ID（JWT header 的 kid）
//   private_key_pem: .p8 文件内容（PKCS#8 EC 私钥，P-256）
//   iat_seconds    : 签发时间（Unix 秒），一般传 std::time(nullptr)
//   error          : 失败原因（可为 nullptr）
// 返回空字符串表示失败。
std::string createApnsJwt(const std::string& team_id,
                          const std::string& key_id,
                          const std::string& private_key_pem,
                          long long iat_seconds,
                          std::string* error = nullptr);

} // namespace apns
} // namespace hiredist

#endif // HIREDIST_APNS_JWT_H
