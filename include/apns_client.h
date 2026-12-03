// APNs（Apple Push Notification service）HTTP/2 客户端
//
// 架构：
//   - TCP/TLS 连接与底层异步 I/O：Boost.Beast（beast::ssl_stream / tcp_stream）
//   - HTTP/2 协议引擎：nghttp2（帧层、HPACK、多路复用、流控）
//   - JWT（ES256）：OpenSSL，见 apns_jwt.h
//
// 一条 TLS 连接上可复用发送多个推送（同一 ApnsClient 实例内自动多路复用），
// 不必为每个 device token 新建连接。
#ifndef HIREDIST_APNS_CLIENT_H
#define HIREDIST_APNS_CLIENT_H

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace hiredist {
namespace apns {

struct ApnsConfig {
    std::string team_id;          // Apple Team ID（JWT iss）
    std::string key_id;           // .p8 Key ID（JWT kid）
    std::string private_key_pem;  // .p8 文件内容（PKCS#8 EC P-256 私钥）
    std::string topic;            // Bundle ID（apns-topic）

    std::string host = "api.push.apple.com";
    std::string port = "443";

    bool verify_peer = true;          // 生产环境务必保持 true
    int connect_timeout_ms = 5000;    // TCP + TLS 建连超时
    int request_timeout_ms = 10000;   // 单个推送的默认超时
};

struct ApnsNotification {
    std::string device_token;      // 十六进制 device token
    std::string payload;           // JSON 载荷
    std::string push_type = "alert";  // apns-push-type
    std::string priority = "10";      // apns-priority
    std::string apns_id;              // 可选，客户端指定 apns-id
    std::string collapse_id;          // 可选，apns-collapse-id
    long expiration = 0;              // apns-expiration，0 表示不设置
    int timeout_ms = 0;               // 0 表示使用 ApnsConfig::request_timeout_ms
};

struct ApnsResponse {
    int status = 0;         // HTTP/2 :status，0 表示没有拿到响应
    std::string apns_id;    // 响应头 apns-id
    std::string reason;     // 失败时 APNs 返回的 reason，如 BadDeviceToken
    std::string body;       // 响应体（失败时通常是 JSON）
    std::string error;      // 传输层/协议层错误（此时 status 可能为 0）

    // 2xx 且无传输错误即视为成功
    bool ok() const { return error.empty() && status == 200; }

    // 是否值得重试：传输错误、429（限流）、5xx
    bool retryable() const;
};

using ApnsCallback = std::function<void(const ApnsResponse&)>;

class ApnsClient {
public:
    ApnsClient();
    ~ApnsClient();

    ApnsClient(const ApnsClient&) = delete;
    ApnsClient& operator=(const ApnsClient&) = delete;

    // 初始化并启动内部 IO 线程。配置不完整时抛出 std::invalid_argument。
    void init(const ApnsConfig& config);

    // 提交一个推送。线程安全，可从任意线程调用。
    // 返回 false 表示客户端未启动（回调不会被调用）。
    bool send(const ApnsNotification& notification, ApnsCallback callback);

    bool isRunning() const;
    std::size_t pendingCount() const;

    // 优雅关闭：关闭连接、取消在途请求并等待 IO 线程退出。
    void shutdown();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace apns
} // namespace hiredist

#endif // HIREDIST_APNS_CLIENT_H
