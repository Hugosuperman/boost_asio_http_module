#include "http_transport.h"

#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>

#include <openssl/ssl.h>

#include <chrono>
#include <utility>

namespace beast = boost::beast;
namespace net   = boost::asio;
namespace ssl   = net::ssl;
using tcp       = net::ip::tcp;

namespace hiredist {
namespace beast_http {

struct HttpTransport::Impl {
    explicit Impl(net::io_context& ioc_) : ioc(ioc_) {}

    bool hasTransport() const { return tls != nullptr || plain != nullptr; }

    beast::tcp_stream& lowestLayer() {
        return tls != nullptr ? beast::get_lowest_layer(*tls) : *plain;
    }

    void start(const tcp::resolver::results_type& results,
               ConnectHandler handler) {
        if (options.use_tls) {
            ssl_ctx.set_options(ssl::context::default_workarounds |
                                ssl::context::no_sslv2 |
                                ssl::context::no_sslv3 |
                                ssl::context::no_tlsv1 |
                                ssl::context::no_tlsv1_1);
            if (options.verify_peer) {
                ssl_ctx.set_default_verify_paths();
                ssl_ctx.set_verify_mode(ssl::verify_peer);
            } else {
                ssl_ctx.set_verify_mode(ssl::verify_none);
            }
            SSL_CTX_set_min_proto_version(ssl_ctx.native_handle(),
                                          TLS1_2_VERSION);

            tls.reset(new beast::ssl_stream<beast::tcp_stream>(ioc, ssl_ctx));
            SSL* ssl = tls->native_handle();
            SSL_set_tlsext_host_name(ssl, host.c_str());

            if (!options.alpn.empty()) {
                // ALPN 协议列表：1 字节长度 + 协议名
                std::string protos;
                protos.push_back(static_cast<char>(options.alpn.size()));
                protos += options.alpn;
                SSL_set_alpn_protos(
                    ssl, reinterpret_cast<const unsigned char*>(protos.data()),
                    static_cast<unsigned int>(protos.size()));
            }

            if (options.verify_peer) {
                tls->set_verify_callback(
                    net::ssl::host_name_verification(host));
            }
        } else {
            plain.reset(new beast::tcp_stream(ioc));
        }

        lowestLayer().expires_after(
            std::chrono::milliseconds(options.connect_timeout_ms));

        lowestLayer().async_connect(
            results,
            [this, handler](const boost::system::error_code& ec,
                            const tcp::resolver::results_type::endpoint_type&) {
                if (ec) {
                    handler(ec);
                    return;
                }
                if (tls == nullptr) {
                    lowestLayer().expires_never();
                    handler(ec);
                    return;
                }
                tls->async_handshake(
                    ssl::stream_base::client,
                    [this, handler](const boost::system::error_code& hec) {
                        lowestLayer().expires_never();
                        handler(hec);
                    });
            });
    }

    net::io_context& ioc;
    TransportOptions options;
    std::string host;

    ssl::context ssl_ctx{ssl::context::tls_client};
    std::unique_ptr<beast::ssl_stream<beast::tcp_stream> > tls;
    std::unique_ptr<beast::tcp_stream> plain;
};

HttpTransport::HttpTransport(net::io_context& ioc)
    : impl_(new Impl(ioc)) {}

HttpTransport::~HttpTransport() {
    close();
}

void HttpTransport::asyncConnect(const std::string& host,
                                 const std::string& port,
                                 const TransportOptions& options,
                                 ConnectHandler handler) {
    impl_->host = host;
    impl_->options = options;

    auto resolver = std::make_shared<tcp::resolver>(impl_->ioc);
    resolver->async_resolve(
        host, port,
        [this, resolver, handler](const boost::system::error_code& ec,
                                  tcp::resolver::results_type results) {
            if (ec) {
                handler(ec);
                return;
            }
            impl_->start(results, handler);
        });
}

void HttpTransport::asyncReadSome(net::mutable_buffer buffer,
                                  IoHandler handler) {
    if (impl_->tls != nullptr) {
        impl_->tls->async_read_some(buffer, std::move(handler));
        return;
    }
    if (impl_->plain != nullptr) {
        impl_->plain->async_read_some(buffer, std::move(handler));
        return;
    }
    net::post(impl_->ioc, [handler] {
        handler(net::error::make_error_code(net::error::not_connected), 0);
    });
}

void HttpTransport::asyncWrite(net::const_buffer buffer, IoHandler handler) {
    if (impl_->tls != nullptr) {
        net::async_write(*impl_->tls, buffer, std::move(handler));
        return;
    }
    if (impl_->plain != nullptr) {
        net::async_write(*impl_->plain, buffer, std::move(handler));
        return;
    }
    net::post(impl_->ioc, [handler] {
        handler(net::error::make_error_code(net::error::not_connected), 0);
    });
}

std::string HttpTransport::negotiatedProtocol() const {
    if (impl_->tls == nullptr) return std::string();
    const unsigned char* proto = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(impl_->tls->native_handle(), &proto, &len);
    if (proto == nullptr || len == 0) return std::string();
    return std::string(reinterpret_cast<const char*>(proto), len);
}

void HttpTransport::close() {
    boost::system::error_code ignored;
    if (impl_->tls != nullptr) {
        beast::get_lowest_layer(*impl_->tls).socket().shutdown(
            tcp::socket::shutdown_both, ignored);
        beast::get_lowest_layer(*impl_->tls).socket().close(ignored);
        impl_->tls.reset();
    }
    if (impl_->plain != nullptr) {
        impl_->plain->socket().shutdown(tcp::socket::shutdown_both, ignored);
        impl_->plain->socket().close(ignored);
        impl_->plain.reset();
    }
}

} // namespace beast_http
} // namespace hiredist
