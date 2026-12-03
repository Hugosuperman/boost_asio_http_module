// ===========================================================================
// ApnsClient 使用示例
// ---------------------------------------------------------------------------
// 完整可运行版本：examples/apns_demo.cpp
// 更多场景（同步封装、自定义头、沙箱、JWT 单独使用）：README 第 12.2 节
//
// 1) 最小用法：初始化 + 发送一条推送
//
//    #include "apns_client.h"
//    using namespace hiredist::apns;
//
//    ApnsConfig cfg;
//    cfg.team_id         = "TEAM123456";
//    cfg.key_id          = "ABC123DEFG";
//    cfg.private_key_pem = readFile("AuthKey_ABC123DEFG.p8");
//    cfg.topic           = "com.example.app";
//    // 沙箱：cfg.host = "api.sandbox.push.apple.com";
//
//    ApnsClient client;
//    client.init(cfg);
//
//    ApnsNotification note;
//    note.device_token = "a1b2c3...";
//    note.payload      = R"({"aps":{"alert":"hello"}})";
//
//    client.send(note, [](const ApnsResponse& r) {
//        if (r.ok())            { /* r.apns_id */ }
//        else if (r.retryable()){ /* 退避后重试 */ }
//        else                   { /* r.status / r.reason */ }
//    });
//
//    client.shutdown();
//
// 2) 批量推送：所有请求复用同一条 HTTP/2 连接
//
//    for (const auto& token : tokens) {
//        ApnsNotification n;
//        n.device_token = token;
//        n.payload      = R"({"aps":{"alert":"batch"}})";
//        client.send(n, [token](const ApnsResponse& r) {
//            if (!r.ok()) log(token, r.status, r.reason, r.error);
//        });
//    }
//
// 3) 按响应决定后续行为
//
//    client.send(note, [&client, note](const ApnsResponse& r) {
//        if (r.ok()) return;
//        if (r.reason == "BadDeviceToken" || r.reason == "Unregistered") {
//            removeDeviceToken(note.device_token);   // 清理失效 token
//        } else if (r.retryable()) {
//            // 传输错误 / 429 / 5xx：退避后重新 send（回调在 IO 线程，勿 sleep）
//        }
//    });
//
// 注意：
//   - send() 线程安全，可从任意线程调用；
//   - 回调运行在内部 IO 线程，不要阻塞；回调内可以再次 send()；
//   - 一条连接上的并发流数受 nghttp2 SETTINGS_MAX_CONCURRENT_STREAMS 限制。
// ===========================================================================

#include "apns_client.h"
#include "apns_jwt.h"
#include "http_transport.h"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>

#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace beast = boost::beast;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;

namespace hiredist {
namespace apns {

namespace {

const std::size_t kMaxResponseBody = 64 * 1024;
const int kTokenRefreshSeconds     = 50 * 60;   // APNs 要求 1 小时内有效

std::string extractReason(const std::string& body) {
    const std::string key = "\"reason\"";
    std::size_t pos = body.find(key);
    if (pos == std::string::npos) return std::string();
    pos = body.find(':', pos + key.size());
    if (pos == std::string::npos) return std::string();
    pos = body.find('"', pos);
    if (pos == std::string::npos) return std::string();
    const std::size_t end = body.find('"', pos + 1);
    if (end == std::string::npos) return std::string();
    return body.substr(pos + 1, end - pos - 1);
}

} // namespace

bool ApnsResponse::retryable() const {
    if (!error.empty()) return true;
    return status == 429 || status >= 500;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct ApnsClient::Impl {
    struct Pending {
        ApnsNotification note;
        ApnsCallback cb;
        int32_t stream_id = -1;
        int status = 0;
        bool got_response = false;
        bool delivered = false;
        std::string apns_id;
        std::string body;
        std::string error;
        std::size_t body_off = 0;   // 请求体发送偏移（data provider）
        std::unique_ptr<net::steady_timer> timer;
    };
    using PendingPtr = std::shared_ptr<Pending>;

    ApnsConfig cfg_;
    net::io_context ioc_;
    std::unique_ptr<net::executor_work_guard<net::io_context::executor_type> > work_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::size_t> pending_{0};

    // 底层 TCP/TLS I/O 复用 boost_http_client 模块的共享传输层
    std::shared_ptr<hiredist::beast_http::HttpTransport> transport_;

    nghttp2_session* session_ = nullptr;
    beast::flat_buffer in_buf_;
    std::deque<std::vector<unsigned char> > out_q_;
    bool writing_ = false;
    bool connected_ = false;
    bool connecting_ = false;

    int conn_gen_ = 0;   // 连接代次：忽略旧连接的异步回调

    std::deque<PendingPtr> waiting_;                    // 连接建立前排队
    std::unordered_map<int32_t, PendingPtr> streams_;   // stream_id -> 请求

    std::string token_;
    std::time_t token_iat_ = 0;

    // ---------------- 生命周期 ----------------

    void init(const ApnsConfig& cfg) {
        if (running_.load()) return;
        if (cfg.team_id.empty() || cfg.key_id.empty() ||
            cfg.private_key_pem.empty() || cfg.topic.empty()) {
            throw std::invalid_argument(
                "ApnsConfig requires team_id, key_id, private_key_pem and topic");
        }

        cfg_ = cfg;
        if (cfg_.host.empty()) cfg_.host = "api.push.apple.com";
        if (cfg_.port.empty()) cfg_.port = "443";

        ioc_.restart();
        running_.store(true);
        work_.reset(new net::executor_work_guard<net::io_context::executor_type>(
            ioc_.get_executor()));
        thread_ = std::thread([this] { ioc_.run(); });
    }

    void shutdown() {
        if (!running_.exchange(false)) return;
        net::post(ioc_, [this] {
            closeTransport("client shutdown");
            work_.reset();   // 让 run() 在队列排空后退出
        });
        if (thread_.joinable() &&
            std::this_thread::get_id() != thread_.get_id()) {
            thread_.join();
        }
    }

    // ---------------- 发送入口 ----------------

    bool send(const ApnsNotification& note, ApnsCallback cb) {
        if (!running_.load()) return false;
        PendingPtr p = std::make_shared<Pending>();
        p->note = note;
        p->cb = std::move(cb);
        pending_.fetch_add(1);
        net::post(ioc_, [this, p] { enqueue(p); });
        return true;
    }

    void enqueue(PendingPtr p) {
        if (!running_.load()) {
            ApnsResponse r;
            r.error = "client not running";
            deliver(p, r);
            return;
        }

        const int timeout_ms =
            p->note.timeout_ms > 0 ? p->note.timeout_ms : cfg_.request_timeout_ms;
        if (timeout_ms > 0) {
            p->timer.reset(new net::steady_timer(ioc_));
            p->timer->expires_after(std::chrono::milliseconds(timeout_ms));
            p->timer->async_wait([this, p](const boost::system::error_code& ec) {
                if (!ec) onTimeout(p);
            });
        }

        if (!connected_) {
            waiting_.push_back(p);
            connectIfNeeded();
            return;
        }
        submitNow(p);
    }

    std::string ensureToken() {
        const std::time_t now = std::time(nullptr);
        if (token_.empty() || now - token_iat_ > kTokenRefreshSeconds) {
            std::string err;
            token_ = createApnsJwt(cfg_.team_id, cfg_.key_id,
                                   cfg_.private_key_pem,
                                   static_cast<long long>(now), &err);
            token_iat_ = now;
            if (token_.empty()) token_error_ = err;
        }
        return token_;
    }

    static ssize_t readBody(nghttp2_session*, int32_t, uint8_t* buf,
                            std::size_t length, uint32_t* data_flags,
                            nghttp2_data_source* source, void*) {
        Pending* p = static_cast<Pending*>(source->ptr);
        const std::size_t remain = p->note.payload.size() - p->body_off;
        if (remain == 0) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        const std::size_t n = std::min(length, remain);
        std::memcpy(buf, p->note.payload.data() + p->body_off, n);
        p->body_off += n;
        if (p->body_off == p->note.payload.size()) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<ssize_t>(n);
    }

    // 在已建立的 HTTP/2 连接上提交请求（同一连接可并发多个流）
    void submitNow(PendingPtr p) {
        if (!session_ || !connected_) {
            ApnsResponse r;
            r.error = "connection not ready";
            deliver(p, r);
            return;
        }

        const std::string token = ensureToken();
        if (token.empty()) {
            ApnsResponse r;
            r.error = "jwt generation failed" +
                      (token_error_.empty() ? std::string() : ": " + token_error_);
            deliver(p, r);
            return;
        }

        const std::string path = "/3/device/" + p->note.device_token;
        const std::string auth = "bearer " + token;

        std::vector<nghttp2_nv> nva;
        auto add = [&nva](const char* name, const std::string& value) {
            nghttp2_nv nv;
            nv.name = reinterpret_cast<uint8_t*>(const_cast<char*>(name));
            nv.namelen = std::strlen(name);
            nv.value = reinterpret_cast<uint8_t*>(const_cast<char*>(value.data()));
            nv.valuelen = value.size();
            nv.flags = NGHTTP2_NV_FLAG_NONE;
            nva.push_back(nv);
        };

        // 伪头必须位于最前，且头名全小写
        add(":method", "POST");
        add(":scheme", "https");
        add(":authority", cfg_.host);
        add(":path", path);
        add("authorization", auth);
        add("apns-topic", cfg_.topic);
        add("content-type", "application/json");
        if (!p->note.push_type.empty()) add("apns-push-type", p->note.push_type);
        if (!p->note.priority.empty()) add("apns-priority", p->note.priority);
        if (!p->note.apns_id.empty()) add("apns-id", p->note.apns_id);
        if (!p->note.collapse_id.empty())
            add("apns-collapse-id", p->note.collapse_id);
        if (p->note.expiration > 0)
            add("apns-expiration", std::to_string(p->note.expiration));

        nghttp2_data_provider provider;
        provider.source.ptr = p.get();
        provider.read_callback = &Impl::readBody;

        // nghttp2_submit_request 会复制 nva 中的 name/value
        const int32_t sid = nghttp2_submit_request(
            session_, nullptr, nva.data(), nva.size(), &provider, nullptr);
        if (sid < 0) {
            ApnsResponse r;
            r.error = "nghttp2_submit_request failed: " +
                      std::string(nghttp2_strerror(sid));
            deliver(p, r);
            return;
        }

        p->stream_id = sid;
        streams_[sid] = p;
        flush();
    }

    // ---------------- HTTP/2 回调 ----------------

    static int onHeaderCb(nghttp2_session*, const nghttp2_frame* frame,
                          const uint8_t* name, std::size_t namelen,
                          const uint8_t* value, std::size_t valuelen,
                          uint8_t, void* user_data) {
        return static_cast<Impl*>(user_data)->onHeader(
            frame, name, namelen, value, valuelen);
    }

    int onHeader(const nghttp2_frame* frame, const uint8_t* name,
                 std::size_t namelen, const uint8_t* value,
                 std::size_t valuelen) {
        if (frame->hd.type != NGHTTP2_HEADERS ||
            frame->headers.cat != NGHTTP2_HCAT_RESPONSE) {
            return 0;
        }
        auto it = streams_.find(frame->hd.stream_id);
        if (it == streams_.end()) return 0;
        Pending& p = *it->second;

        if (namelen == 7 && std::memcmp(name, ":status", 7) == 0) {
            p.status = std::atoi(std::string(
                reinterpret_cast<const char*>(value), valuelen).c_str());
            p.got_response = true;
        } else if (namelen == 7 && std::memcmp(name, "apns-id", 7) == 0) {
            p.apns_id.assign(reinterpret_cast<const char*>(value), valuelen);
        }
        return 0;
    }

    static int onDataCb(nghttp2_session*, uint8_t, int32_t stream_id,
                        const uint8_t* data, std::size_t len, void* user_data) {
        return static_cast<Impl*>(user_data)->onData(stream_id, data, len);
    }

    int onData(int32_t stream_id, const uint8_t* data, std::size_t len) {
        auto it = streams_.find(stream_id);
        if (it == streams_.end()) return 0;
        Pending& p = *it->second;
        if (p.body.size() < kMaxResponseBody) {
            const std::size_t n =
                std::min(len, kMaxResponseBody - p.body.size());
            p.body.append(reinterpret_cast<const char*>(data), n);
        }
        return 0;
    }

    static int onCloseCb(nghttp2_session*, int32_t stream_id,
                         uint32_t error_code, void* user_data) {
        return static_cast<Impl*>(user_data)->onStreamClose(stream_id,
                                                            error_code);
    }

    int onStreamClose(int32_t stream_id, uint32_t error_code) {
        auto it = streams_.find(stream_id);
        if (it == streams_.end()) return 0;
        PendingPtr p = it->second;
        streams_.erase(it);

        ApnsResponse r;
        r.status = p->status;
        r.apns_id = p->apns_id;
        r.body = p->body;
        r.reason = extractReason(p->body);

        if (!p->error.empty()) {
            r.error = p->error;
        } else if (!p->got_response) {
            r.status = 0;
            r.error = "stream closed without response (nghttp2 error=" +
                      std::to_string(error_code) + ")";
        }
        deliver(p, r);
        return 0;
    }

    // ---------------- 超时 / 失败 ----------------

    void onTimeout(PendingPtr p) {
        if (!p || p->delivered) return;

        if (p->stream_id >= 0 && session_ != nullptr) {
            if (p->error.empty()) p->error = "request timeout";
            nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE,
                                      p->stream_id, NGHTTP2_CANCEL);
            flush();
            return;
        }

        // 还在等待连接建立
        for (std::size_t i = 0; i < waiting_.size(); ++i) {
            if (waiting_[i] == p) {
                waiting_.erase(waiting_.begin() + static_cast<long>(i));
                break;
            }
        }
        ApnsResponse r;
        r.error = "request timeout";
        deliver(p, r);
    }

    void deliver(PendingPtr p, const ApnsResponse& r) {
        if (!p || p->delivered) return;
        p->delivered = true;
        if (p->timer) p->timer->cancel();

        if (pending_.load() > 0) pending_.fetch_sub(1);

        ApnsCallback cb = p->cb;
        if (cb) {
            // 投递到 IO 线程稍后执行，避免在 nghttp2 回调里重入用户代码
            net::post(ioc_, [cb, r] { cb(r); });
        }
    }

    void failAll(const std::string& reason) {
        std::vector<PendingPtr> all;
        all.reserve(streams_.size() + waiting_.size());
        for (auto& kv : streams_) all.push_back(kv.second);
        streams_.clear();
        for (auto& p : waiting_) all.push_back(p);
        waiting_.clear();

        for (auto& p : all) {
            ApnsResponse r;
            r.error = reason;
            deliver(p, r);
        }
    }

    // ---------------- 连接管理 ----------------

    void connectIfNeeded() {
        if (!running_.load() || connected_ || connecting_) return;
        connecting_ = true;
        const int gen = ++conn_gen_;

        hiredist::beast_http::TransportOptions opts;
        opts.use_tls = true;
        opts.verify_peer = cfg_.verify_peer;
        opts.alpn = "h2";
        opts.connect_timeout_ms = cfg_.connect_timeout_ms;

        transport_ =
            std::make_shared<hiredist::beast_http::HttpTransport>(ioc_);
        transport_->asyncConnect(
            cfg_.host, cfg_.port, opts,
            [this, gen](const boost::system::error_code& ec) {
                if (gen != conn_gen_) return;
                if (ec) {
                    closeTransport("connect failed: " + ec.message());
                    return;
                }
                if (transport_->negotiatedProtocol() != "h2") {
                    closeTransport("ALPN did not negotiate h2");
                    return;
                }
                connected_ = true;
                connecting_ = false;
                setupSession(gen);
            });
    }

    void setupSession(int gen) {
        nghttp2_session_callbacks* cbs = nullptr;
        nghttp2_session_callbacks_new(&cbs);
        nghttp2_session_callbacks_set_on_header_callback(cbs, &Impl::onHeaderCb);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
            cbs, &Impl::onDataCb);
        nghttp2_session_callbacks_set_on_stream_close_callback(cbs,
                                                               &Impl::onCloseCb);
        const int rv = nghttp2_session_client_new(&session_, cbs, this);
        nghttp2_session_callbacks_del(cbs);
        if (rv != 0) {
            session_ = nullptr;
            closeTransport("nghttp2 session init failed");
            return;
        }

        const nghttp2_settings_entry iv[] = {
            {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
            {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100},
            {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 1u << 20},
        };
        nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, iv,
                                sizeof(iv) / sizeof(iv[0]));

        flush();
        doRead(gen);

        // 连接建立前排队的请求，现在统一提交（复用同一连接）
        std::deque<PendingPtr> queued;
        queued.swap(waiting_);
        for (auto& p : queued) submitNow(p);
    }

    void doRead(int gen) {
        if (!transport_) return;
        transport_->asyncReadSome(
            in_buf_.prepare(16 * 1024),
            [this, gen](const boost::system::error_code& ec, std::size_t n) {
                if (gen != conn_gen_) return;
                if (ec) {
                    closeTransport(ec == net::error::eof
                                       ? "server closed connection"
                                       : "read failed: " + ec.message());
                    return;
                }
                in_buf_.commit(n);

                while (in_buf_.size() > 0) {
                    const ssize_t rv = nghttp2_session_mem_recv(
                        session_,
                        static_cast<const uint8_t*>(in_buf_.data().data()),
                        in_buf_.size());
                    if (rv < 0) {
                        closeTransport("http2 parse error: " +
                                       std::string(nghttp2_strerror(
                                           static_cast<int>(rv))));
                        return;
                    }
                    if (rv == 0) break;
                    in_buf_.consume(static_cast<std::size_t>(rv));
                }

                flush();
                if (session_ == nullptr) return;

                if (!nghttp2_session_want_read(session_) &&
                    !nghttp2_session_want_write(session_)) {
                    closeTransport("http2 connection closed");
                    return;
                }
                doRead(gen);
            });
    }

    void flush() {
        if (session_ == nullptr) return;
        for (;;) {
            const uint8_t* data = nullptr;
            const ssize_t len = nghttp2_session_mem_send(session_, &data);
            if (len < 0) {
                closeTransport("http2 send error: " +
                               std::string(nghttp2_strerror(
                                   static_cast<int>(len))));
                return;
            }
            if (len == 0) break;
            out_q_.push_back(std::vector<unsigned char>(data, data + len));
        }
        if (!writing_ && !out_q_.empty()) doWrite();
    }

    void doWrite() {
        if (!transport_ || out_q_.empty()) {
            writing_ = false;
            return;
        }
        writing_ = true;
        const int gen = conn_gen_;
        std::shared_ptr<std::vector<unsigned char> > chunk =
            std::make_shared<std::vector<unsigned char> >(std::move(out_q_.front()));
        out_q_.pop_front();

        transport_->asyncWrite(
            net::buffer(*chunk),
            [this, gen, chunk](const boost::system::error_code& ec, std::size_t) {
                if (gen != conn_gen_) return;
                if (ec) {
                    closeTransport("write failed: " + ec.message());
                    return;
                }
                if (!out_q_.empty()) doWrite();
                else writing_ = false;
            });
    }

    void closeTransport(const std::string& reason) {
        ++conn_gen_;
        const bool had_pending =
            session_ != nullptr || transport_ != nullptr || !waiting_.empty() ||
            !streams_.empty();

        if (session_ != nullptr) {
            nghttp2_session_del(session_);
            session_ = nullptr;
        }
        if (transport_) {
            transport_->close();
            transport_.reset();
        }

        connected_ = false;
        connecting_ = false;
        writing_ = false;
        out_q_.clear();
        in_buf_.consume(in_buf_.size());

        if (had_pending) failAll(reason);
    }

    std::string token_error_;
};

// ---------------------------------------------------------------------------
// ApnsClient
// ---------------------------------------------------------------------------

ApnsClient::ApnsClient() : impl_(std::make_shared<Impl>()) {}

ApnsClient::~ApnsClient() {
    if (impl_) impl_->shutdown();
}

void ApnsClient::init(const ApnsConfig& config) {
    impl_->init(config);
}

bool ApnsClient::send(const ApnsNotification& notification,
                      ApnsCallback callback) {
    return impl_->send(notification, std::move(callback));
}

bool ApnsClient::isRunning() const {
    return impl_->running_.load();
}

std::size_t ApnsClient::pendingCount() const {
    return impl_->pending_.load();
}

void ApnsClient::shutdown() {
    impl_->shutdown();
}

} // namespace apns
} // namespace hiredist
