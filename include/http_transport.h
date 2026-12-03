// 可复用的底层传输层（TCP / TLS）
//
// 从 boost_http_client 模块中抽出，供需要自建协议栈的场景（如 HTTP/2、APNs）
// 复用同一套 Beast + Asio 的异步 I/O 能力：
//   - TCP 连接、TLS 握手、SNI、证书校验、ALPN
//   - 连接超时（覆盖 DNS 之外的全过程）
//   - 原始字节流读写（asyncReadSome / asyncWrite）
//
// 注意：本类只负责传输，不解析任何 HTTP 语义。
#ifndef HIREDIST_HTTP_TRANSPORT_H
#define HIREDIST_HTTP_TRANSPORT_H

#include <boost/asio.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace hiredist {
namespace beast_http {

struct TransportOptions {
    bool use_tls = true;
    bool verify_peer = true;
    std::string alpn;               // 如 "h2"；为空表示不协商 ALPN
    int connect_timeout_ms = 5000;  // TCP + TLS 全过程超时
};

class HttpTransport {
public:
    using ConnectHandler =
        std::function<void(const boost::system::error_code&)>;
    using IoHandler =
        std::function<void(const boost::system::error_code&, std::size_t)>;

    explicit HttpTransport(boost::asio::io_context& ioc);
    ~HttpTransport();

    HttpTransport(const HttpTransport&) = delete;
    HttpTransport& operator=(const HttpTransport&) = delete;

    // 异步建立 TCP（可选 TLS）连接。
    void asyncConnect(const std::string& host, const std::string& port,
                      const TransportOptions& options,
                      ConnectHandler handler);

    // 原始字节流读写，不涉及 HTTP 解析。
    void asyncReadSome(boost::asio::mutable_buffer buffer, IoHandler handler);
    void asyncWrite(boost::asio::const_buffer buffer, IoHandler handler);

    // TLS 下返回 ALPN 协商结果，如 "h2"；明文或未协商返回空串。
    std::string negotiatedProtocol() const;

    // 关闭底层 socket（可在未连接时调用）。
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace beast_http
} // namespace hiredist

#endif // HIREDIST_HTTP_TRANSPORT_H
