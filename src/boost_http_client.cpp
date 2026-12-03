#include "boost_http_client.h"
#include "stale_retry_policy.h"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef close
#undef close
#endif

namespace beast = boost::beast;
namespace http  = beast::http;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;

namespace hiredist {
namespace beast_http {

namespace {

bool parseUrl(const std::string& url,
              std::string& host,
              std::string& port,
              std::string& target) {
    std::string s = url;
    auto scheme_end = s.find("://");
    if (scheme_end != std::string::npos) {
        s = s.substr(scheme_end + 3);
    }
    auto slash = s.find('/');
    std::string authority;
    if (slash == std::string::npos) { authority = s; target = "/"; }
    else { authority = s.substr(0, slash); target = s.substr(slash); }
    if (target.empty()) target = "/";
    auto colon = authority.rfind(':');
    if (colon == std::string::npos) { host = authority; port = "80"; }
    else { host = authority.substr(0, colon); port = authority.substr(colon + 1); }
    return !host.empty();
}

/// 控制台日志（stderr），由 HttpClient::setLogEnabled 控制
void logLine(bool enabled, const char* tag, const std::string& msg) {
    if (!enabled) return;
    std::fprintf(stderr, "[beast-http][%s] %s\n", tag, msg.c_str());
}

std::string endpointOf(const std::string& host, const std::string& port) {
    return host + ":" + port;
}

} // namespace

// 连接池配置。setPoolConfig 可从任意线程写入，池内读取使用原子变量。
struct PoolSettings {
    std::atomic<bool> enabled{true};
    std::atomic<std::size_t> max_idle_per_host{4};
    std::atomic<int> idle_timeout_ms{30000};
    std::atomic<bool> log_enabled{false};
};

// 空闲长连接池。
// 注意：所有方法都只在 strand（io 线程）上调用，因此内部容器无需加锁。
class ConnectionPool {
public:
    explicit ConnectionPool(PoolSettings& settings) : settings_(settings) {}

    static std::string keyOf(const std::string& host,
                             const std::string& port) {
        return host + ":" + port;
    }

    bool logEnabled() const { return settings_.log_enabled.load(); }

    /// 取出一个可复用连接；没有可用连接时返回 nullptr
    std::unique_ptr<beast::tcp_stream> take(const std::string& key) {
        if (!settings_.enabled.load()) {
            logLine(logEnabled(), "pool", "take " + key + " miss (pool disabled)");
            return nullptr;
        }
        auto it = map_.find(key);
        if (it == map_.end()) {
            logLine(logEnabled(), "pool", "take " + key + " miss (no idle)");
            return nullptr;
        }

        auto& vec = it->second;
        prune(key, vec);
        if (vec.empty()) {
            map_.erase(it);
            logLine(logEnabled(), "pool", "take " + key + " miss (all expired)");
            return nullptr;
        }

        // 取最近放入的连接（LIFO，更容易命中活跃连接）
        auto conn = std::move(vec.back().stream);
        vec.pop_back();
        std::size_t left = vec.size();
        if (vec.empty()) map_.erase(it);
        logLine(logEnabled(), "pool",
                "take " + key + " hit (idle left=" + std::to_string(left) + ")");
        return conn;
    }

    /// 归还连接。超出上限或池关闭时直接丢弃（析构即关闭 socket）
    void put(const std::string& key, beast::tcp_stream&& stream) {
        if (!settings_.enabled.load()) {
            logLine(logEnabled(), "pool", "drop " + key + " (pool disabled)");
            return;
        }
        std::size_t max = settings_.max_idle_per_host.load();
        if (max == 0) {
            logLine(logEnabled(), "pool", "drop " + key + " (max_idle=0)");
            return;
        }

        auto& vec = map_[key];
        prune(key, vec);
        if (vec.size() >= max) {
            logLine(logEnabled(), "pool",
                    "drop " + key + " (idle full: "
                    + std::to_string(vec.size()) + "/" + std::to_string(max) + ")");
            return;
        }
        vec.emplace_back(
            std::make_unique<beast::tcp_stream>(std::move(stream)),
            std::chrono::steady_clock::now());
        logLine(logEnabled(), "pool",
                "put " + key + " (idle=" + std::to_string(vec.size())
                + "/" + std::to_string(max) + ")");
    }

    void clear() {
        std::size_t groups = map_.size();
        std::size_t conns = 0;
        for (auto& kv : map_) conns += kv.second.size();
        map_.clear();
        logLine(logEnabled(), "pool",
                "clear (groups=" + std::to_string(groups)
                + ", idle=" + std::to_string(conns) + ")");
    }

private:
    // 用 unique_ptr 持有 stream：beast::tcp_stream 的移动赋值被删除，
    // 直接放进 vector 会导致 erase 无法编译
    struct IdleConn {
        std::unique_ptr<beast::tcp_stream> stream;
        std::chrono::steady_clock::time_point idle_since;
        IdleConn(std::unique_ptr<beast::tcp_stream> s,
                 std::chrono::steady_clock::time_point t)
            : stream(std::move(s)), idle_since(t) {}
        IdleConn(IdleConn&&) = default;
        IdleConn& operator=(IdleConn&&) = default;
    };

    void prune(const std::string& key, std::vector<IdleConn>& vec) {
        int ttl = settings_.idle_timeout_ms.load();
        if (ttl <= 0) return;   // <=0 表示不过期
        const auto now = std::chrono::steady_clock::now();
        const std::size_t before = vec.size();
        vec.erase(std::remove_if(vec.begin(), vec.end(),
            [&](const IdleConn& c) {
                return now - c.idle_since
                     > std::chrono::milliseconds(ttl);
            }), vec.end());
        if (vec.size() != before) {
            logLine(logEnabled(), "pool",
                    "expire " + std::to_string(before - vec.size())
                    + " idle connection(s) for " + key);
        }
    }

    PoolSettings& settings_;
    std::unordered_map<std::string, std::vector<IdleConn> > map_;
};

// 每个请求一个 RequestSession。所有 handler 都显式捕获 shared_ptr<RequestSession>
// 以保证对象在异步链完成前不被销毁。
class RequestSession
    : public std::enable_shared_from_this<RequestSession> {
public:
    RequestSession(net::io_context& ioc,
                   net::strand<net::io_context::executor_type>& strand,
                   ConnectionPool* pool,
                   const HttpRequest& req,
                   ResponseCallback cb,
                   std::atomic<bool>& shutdown_flag,
                   std::size_t& pending_counter,
                   std::mutex& pending_mtx)
        : resolver_(ioc), stream_(nullptr), deadline_(ioc),
          ioc_(ioc), strand_(strand), pool_(pool), user_req_(req),
          cb_(std::move(cb)), shutdown_flag_(shutdown_flag),
          pending_counter_(pending_counter), pending_mtx_(pending_mtx) {}

    // 由 HttpClient 在 strand 上调用，传入 self 引用避免 enable_shared_from_this
    void start(std::shared_ptr<RequestSession> self) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }

        logMsg("session", "start " + user_req_.method + " "
               + endpointOf(user_req_.host, user_req_.port) + user_req_.target);

        if (user_req_.timeout_ms > 0) {
            deadline_.expires_after(
                std::chrono::milliseconds(user_req_.timeout_ms));
            deadline_.async_wait(
                net::bind_executor(strand_,
                    [self, this](boost::system::error_code ec) {
                        self->onDeadline(ec);
                    }));
        }

        // 计数已在 request() 创建 Session 时累加，保证
        // “start 前被 shutdown 取消”也能成对递减

        // 优先复用连接池中的空闲长连接，跳过 DNS / TCP 握手
        if (pool_ != nullptr) {
            auto pooled = pool_->take(
                ConnectionPool::keyOf(user_req_.host, user_req_.port));
            if (pooled) {
                stream_ = std::move(pooled);
                reused_ = true;
                logMsg("session", "reuse idle connection, skip resolve/connect");
                doWrite(std::move(self));
                return;
            }
        }

        stream_ = std::make_unique<beast::tcp_stream>(ioc_);
        doResolve(std::move(self));
    }

    // 由 shutdown 在 strand 上调用：取消定时器 / DNS / socket，
    // 使在途异步操作以 operation_aborted 收敛到 finishCanceled。
    void requestCancel() {
        logMsg("session", "cancel requested by shutdown");
        deadline_.cancel();
        resolver_.cancel();
        if (!stream_) return;
        boost::system::error_code ignored;
        stream_->socket().close(ignored);
    }

private:
    // 日志开关与连接池共用同一份配置
    void logMsg(const char* tag, const std::string& msg) const {
        logLine(pool_ != nullptr && pool_->logEnabled(), tag, msg);
    }

    // ---- 异步链 ----
    void doResolve(std::shared_ptr<RequestSession> self) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }

        boost::system::error_code ec_addr;
        auto ip = net::ip::make_address(user_req_.host, ec_addr);
        unsigned short port_num =
            static_cast<unsigned short>(std::atoi(user_req_.port.c_str()));

        if (!ec_addr) {
            logMsg("session", "connect " + endpointOf(user_req_.host,
                                                      user_req_.port));
            tcp::endpoint ep(ip, port_num);
            beast::get_lowest_layer(*stream_).async_connect(ep,
                net::bind_executor(strand_,
                    [self, this](boost::system::error_code ec) {
                        self->onConnect(std::move(self), ec);
                    }));
            return;
        }

        logMsg("session", "resolve " + endpointOf(user_req_.host,
                                                  user_req_.port));
        resolver_.async_resolve(
            user_req_.host, user_req_.port,
            net::bind_executor(strand_,
                [self, this](boost::system::error_code ec,
                             tcp::resolver::results_type results) {
                    self->onResolve(std::move(self), ec, results);
                }));
    }

    void onResolve(std::shared_ptr<RequestSession> self,
                   boost::system::error_code ec,
                   tcp::resolver::results_type results) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }
        if (ec) { finishError("resolve failed: " + ec.message()); return; }

        stream_->async_connect(
            results,
            net::bind_executor(strand_,
                [self, this](boost::system::error_code ec, tcp::endpoint) {
                    self->onConnect(std::move(self), ec);
                }));
    }

    void onConnect(std::shared_ptr<RequestSession> self,
                   boost::system::error_code ec) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }
        if (ec) { finishError("connect failed: " + ec.message()); return; }

        stream_->socket().set_option(net::ip::tcp::no_delay(true));
        logMsg("session", "connected, send request");
        doWrite(std::move(self));
    }

    // 构造 Beast 请求并存入成员 —— async_write 内部只保留引用，
    // 请求对象必须活到写操作完成。
    void prepareRequest() {
        beast_req_ = http::request<http::string_body>(
            http::string_to_verb(user_req_.method),
            user_req_.target, 11);
        beast_req_.set(http::field::host,
                       user_req_.host + ":" + user_req_.port);
        beast_req_.set(http::field::user_agent, "hiredist-beast-http/1.0");
        for (auto& kv : user_req_.headers) {
            beast_req_.set(kv.first, kv.second);
        }
        // 启用连接池时显式声明 keep-alive，兼容只认显式头的老服务端
        if (pool_ != nullptr
            && beast_req_.base()[http::field::connection].empty()) {
            beast_req_.set(http::field::connection, "keep-alive");
        }
        if (!user_req_.body.empty()) {
            if (beast_req_.base()[http::field::content_type].empty()) {
                beast_req_.set(http::field::content_type,
                               "application/octet-stream");
            }
            beast_req_.body() = user_req_.body;
            beast_req_.prepare_payload();
        }
    }

    void doWrite(std::shared_ptr<RequestSession> self) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }
        prepareRequest();
        http::async_write(
            *stream_, beast_req_,
            net::bind_executor(strand_,
                [self, this](boost::system::error_code ec, std::size_t) {
                    self->onWrite(std::move(self), ec);
                }));
    }

    // 复用的长连接可能已被对端关闭；只有“尚未收到任何响应字节”时才允许
    // 换新建连接重试一次（此时请求不会被服务端执行，非幂等请求也安全）。
    // operation_aborted 表示超时/shutdown 主动取消，不能当作陈旧连接重试。
    // 判定规则抽到 detail::shouldRetryOnStale，便于单元测试覆盖。
    bool canRetryOnStale(const boost::system::error_code& ec) const {
        detail::StaleRetryContext ctx;
        ctx.reused             = reused_;
        ctx.retried            = retried_;
        ctx.got_response_bytes = parser_ && parser_->got_some();
        return detail::shouldRetryOnStale(ctx, ec);
    }

    void retryOnFreshConnection(std::shared_ptr<RequestSession> self) {
        retried_ = true;
        reused_ = false;
        logMsg("session", "retry on a fresh connection");
        boost::system::error_code ignored;
        if (stream_) stream_->socket().close(ignored);
        stream_ = std::make_unique<beast::tcp_stream>(ioc_);
        response_ = {};
        parser_.reset();
        buffer_.consume(buffer_.size());
        doResolve(std::move(self));
    }

    void onWrite(std::shared_ptr<RequestSession> self,
                 boost::system::error_code ec) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }
        if (ec) {
            if (canRetryOnStale(ec)) {
                logMsg("session", "stale connection (write failed: "
                       + ec.message() + ")");
                retryOnFreshConnection(std::move(self));
                return;
            }
            finishError("write failed: " + ec.message()); return;
        }

        logMsg("session", "request sent, waiting for response");
        // Beast 要求每个消息使用新的 parser 实例；用 pointer 持有便于重置
        parser_.reset(new http::response_parser<http::dynamic_body>());
        http::async_read(
            *stream_, buffer_, *parser_,
            net::bind_executor(strand_,
                [self, this](boost::system::error_code ec, std::size_t) {
                    self->onRead(std::move(self), ec);
                }));
    }

    void onRead(std::shared_ptr<RequestSession> self,
                boost::system::error_code ec) {
        if (shutdown_flag_.load()) { finishCanceled(); return; }
        if (ec) {
            // 复用连接时对端可能已关闭：只要还没解析到任何响应字节
            // （EOF / RST 均可能），换新连接重试就不会造成请求重复执行。
            if (canRetryOnStale(ec)) {
                logMsg("session", "stale connection (closed before any response "
                                  "byte): " + ec.message());
                retryOnFreshConnection(std::move(self)); return;
            }
            if (ec == http::error::end_of_stream)
                finishError("read failed: connection closed");
            else
                finishError("read failed: " + ec.message());
            return;
        }

        response_ = parser_->release();
        parser_.reset();

        logMsg("session", "response " + std::to_string(response_.result_int())
               + " " + std::string(response_.reason()) + ", body="
               + std::to_string(response_.body().size()) + "B, keep_alive="
               + (response_.keep_alive() ? "1" : "0"));
        finishResponse();
    }

    void onDeadline(boost::system::error_code ec) {
        if (ec == net::error::operation_aborted) return;
        logMsg("session", "timeout " + std::to_string(user_req_.timeout_ms)
               + "ms, cancel pending operations");
        // 超时：同时取消 DNS 解析与 socket 上的挂起操作，
        // 否则卡在 resolve 阶段的请求无法被 timeout_ms 终止。
        resolver_.cancel();
        if (stream_) stream_->socket().cancel();
    }

    // ---- 终结处理 ----
    void finishCanceled() {
        logMsg("session", "cancelled by shutdown");
        deadline_.cancel();
        if (stream_) {
            boost::system::error_code ec;
            stream_->socket().close(ec);
        }
        HttpResponse resp;
        resp.error = "cancelled by shutdown";
        deliverResponse(resp);
    }

    void finishError(const std::string& msg) {
        logMsg("session", "error: " + msg);
        deadline_.cancel();
        if (stream_) {
            boost::system::error_code ec;
            stream_->socket().close(ec);
        }
        HttpResponse resp;
        resp.error = msg;
        deliverResponse(resp);
    }

    void finishResponse() {
        deadline_.cancel();

        HttpResponse resp;
        resp.status_code = static_cast<int>(response_.result_int());
        resp.status_reason = response_.reason();
        for (auto& f : response_.base()) {
            resp.headers.emplace_back(
                std::string(f.name_string()), std::string(f.value()));
        }
        auto body_buf = response_.body();
        resp.body = beast::buffers_to_string(body_buf.data());

        // 仅当双方都同意 keep-alive、且缓冲区无残留数据时才复用连接
        const bool reusable = pool_ != nullptr
            && response_.keep_alive()
            && beast_req_.keep_alive()
            && buffer_.size() == 0
            && !shutdown_flag_.load();
        if (reusable && stream_) {
            pool_->put(ConnectionPool::keyOf(user_req_.host,
                                             user_req_.port),
                       std::move(*stream_));
            stream_.reset();
        } else if (stream_) {
            logMsg("session", "connection not reusable, close");
            boost::system::error_code ec;
            stream_->socket().shutdown(
                net::ip::tcp::socket::shutdown_both, ec);
            stream_->socket().close(ec);
        }

        deliverResponse(resp);
    }

    void deliverResponse(const HttpResponse& resp) {
        auto cb = std::move(cb_);
        auto& pc = pending_counter_; auto& pm = pending_mtx_;
        { std::lock_guard<std::mutex> lk(pm); --pc; }
        if (cb) cb(resp);
    }

private:
    tcp::resolver resolver_;
    std::unique_ptr<beast::tcp_stream> stream_;
    net::steady_timer deadline_;
    net::io_context& ioc_;
    net::strand<net::io_context::executor_type>& strand_;
    ConnectionPool* pool_;
    bool reused_ = false;   // 本次是否使用了池中连接
    bool retried_ = false;  // 是否已为 stale 连接重试过

    HttpRequest user_req_;
    http::request<http::string_body> beast_req_;
    // 每个响应都需要独立 parser；由 onRead 判断是否收到过响应字节
    std::unique_ptr<http::response_parser<http::dynamic_body> > parser_;
    http::response<http::dynamic_body> response_;
    beast::flat_buffer buffer_;

    ResponseCallback cb_;
    std::atomic<bool>& shutdown_flag_;

    std::size_t& pending_counter_;
    std::mutex& pending_mtx_;
};

struct HttpClient::Impl {
    std::unique_ptr<net::io_context> ioc_ptr;
    std::unique_ptr<net::strand<net::io_context::executor_type> > strand_ptr;
    std::thread run_thread;
    std::atomic<bool> running{false};
    std::atomic<bool> shutting{false};
    mutable std::mutex pending_mtx;
    std::size_t pending_count = 0;

    // 在途 Session 弱引用表，供 shutdown 主动取消
    std::mutex sessions_mtx;
    std::vector<std::weak_ptr<RequestSession> > sessions;

    // 空闲长连接池（仅在 strand 上访问）
    PoolSettings pool_settings;
    std::unique_ptr<ConnectionPool> pool;

    void cancelAllSessions() {
        std::vector<std::shared_ptr<RequestSession> > live;
        {
            std::lock_guard<std::mutex> lk(sessions_mtx);
            for (auto it = sessions.begin(); it != sessions.end(); ) {
                auto s = it->lock();
                if (s) { live.push_back(std::move(s)); ++it; }
                else   { it = sessions.erase(it); }
            }
        }
        for (auto& s : live) s->requestCancel();
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() { shutdown(); }

void HttpClient::init() {
    if (impl_->running.load()) return;
    impl_->shutting.store(false);
    impl_->ioc_ptr = std::make_unique<net::io_context>(1);
    impl_->strand_ptr = std::make_unique<
        net::strand<net::io_context::executor_type> >(
        impl_->ioc_ptr->get_executor());
    impl_->pending_count = 0;
    impl_->pool = std::make_unique<ConnectionPool>(impl_->pool_settings);
    impl_->run_thread = std::thread([this] {
        impl_->running.store(true);
        net::executor_work_guard<net::io_context::executor_type> guard(
            impl_->ioc_ptr->get_executor());
        boost::system::error_code ec;
        impl_->ioc_ptr->run(ec);
        impl_->running.store(false);
    });
    while (!impl_->running.load()) std::this_thread::yield();

    logLine(impl_->pool_settings.log_enabled.load(), "client",
            "init: io thread started (pool enabled="
            + std::to_string(impl_->pool_settings.enabled.load() ? 1 : 0)
            + ", max_idle=" + std::to_string(
                  impl_->pool_settings.max_idle_per_host.load())
            + ", idle_timeout=" + std::to_string(
                  impl_->pool_settings.idle_timeout_ms.load()) + "ms)");
}

void HttpClient::request(const HttpRequest& req, ResponseCallback cb) {
    if (impl_->shutting.load() || !impl_->running.load()
        || !impl_->ioc_ptr || !impl_->strand_ptr) {
        logLine(impl_->pool_settings.log_enabled.load(), "client",
                "request dropped (client not running): " + req.method + " "
                + endpointOf(req.host, req.port) + req.target);
        return;
    }
    logLine(impl_->pool_settings.log_enabled.load(), "client",
            "submit " + req.method + " "
            + endpointOf(req.host, req.port) + req.target);
    auto sess = std::make_shared<RequestSession>(
        *impl_->ioc_ptr, *impl_->strand_ptr, impl_->pool.get(), req,
        std::move(cb), impl_->shutting, impl_->pending_count,
        impl_->pending_mtx);
    {
        std::lock_guard<std::mutex> lk(impl_->pending_mtx);
        ++impl_->pending_count;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->sessions_mtx);
        // 定期清理已完成的 Session，避免弱引用表无限增长
        if (impl_->sessions.size() > 128) {
            for (auto it = impl_->sessions.begin();
                 it != impl_->sessions.end(); ) {
                if (it->expired()) it = impl_->sessions.erase(it);
                else ++it;
            }
        }
        impl_->sessions.push_back(std::weak_ptr<RequestSession>(sess));
    }
    // shared_ptr 捕获保证 Session 生命周期覆盖整个异步链
    net::post(*impl_->strand_ptr,
        [sess] { sess->start(sess); });
}

void HttpClient::get(const std::string& url, ResponseCallback cb) {
    HttpRequest req; req.method = "GET";
    parseUrl(url, req.host, req.port, req.target);
    request(req, std::move(cb));
}

void HttpClient::post(const std::string& url,
                      const std::string& body, ResponseCallback cb) {
    HttpRequest req; req.method = "POST"; req.body = body;
    parseUrl(url, req.host, req.port, req.target);
    request(req, std::move(cb));
}

void HttpClient::shutdown() {
    bool expected = false;
    if (!impl_->shutting.compare_exchange_strong(expected, true)) return;
    if (!impl_->run_thread.joinable()) {
        impl_->running.store(false); return;
    }

    logLine(impl_->pool_settings.log_enabled.load(), "client",
            "shutdown: begin (pending=" + std::to_string(pendingCount()) + ")");

    // 1. 在 strand 上主动取消所有在途 Session（关闭 socket / 取消 DNS），
    //    它们的 handler 会以 operation_aborted 收敛并触发
    //    error="cancelled by shutdown" 回调。
    if (impl_->ioc_ptr && impl_->strand_ptr) {
        net::post(*impl_->strand_ptr,
            [this] { impl_->cancelAllSessions(); });
    }

    // 2. 等待在途回调收敛（最多 2 秒，避免 DNS 等不可取消场景无限阻塞）
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::seconds(2);
    while (pendingCount() > 0
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // 3. 停止 io_context 并回收线程与资源
    if (impl_->ioc_ptr) impl_->ioc_ptr->stop();
    if (impl_->run_thread.joinable()) impl_->run_thread.join();
    // 先销毁池内连接（socket 依赖 io_context），再销毁 io_context
    if (impl_->pool) impl_->pool->clear();
    impl_->pool.reset();
    impl_->ioc_ptr.reset();
    impl_->strand_ptr.reset();
    {
        std::lock_guard<std::mutex> lk(impl_->sessions_mtx);
        impl_->sessions.clear();
    }
    impl_->running.store(false);

    logLine(impl_->pool_settings.log_enabled.load(), "client",
            "shutdown: done (pending=" + std::to_string(pendingCount()) + ")");
}

bool HttpClient::isRunning() const {
    return impl_->running.load() && !impl_->shutting.load();
}

std::size_t HttpClient::pendingCount() const {
    std::lock_guard<std::mutex> lk(impl_->pending_mtx);
    return impl_->pending_count;
}

void HttpClient::setPoolConfig(const PoolConfig& cfg) {
    impl_->pool_settings.enabled.store(cfg.enabled);
    impl_->pool_settings.max_idle_per_host.store(cfg.max_idle_per_host);
    impl_->pool_settings.idle_timeout_ms.store(cfg.idle_timeout_ms);

    logLine(impl_->pool_settings.log_enabled.load(), "client",
            "pool config updated (enabled="
            + std::to_string(cfg.enabled ? 1 : 0) + ", max_idle="
            + std::to_string(cfg.max_idle_per_host) + ", idle_timeout="
            + std::to_string(cfg.idle_timeout_ms) + "ms)");
}

void HttpClient::setLogEnabled(bool enabled) {
    if (!enabled) {
        // 先输出“关闭”这一条，再真正关掉
        logLine(impl_->pool_settings.log_enabled.load(), "client",
                "log disabled");
        impl_->pool_settings.log_enabled.store(false);
        return;
    }
    impl_->pool_settings.log_enabled.store(true);
    logLine(true, "client", "log enabled");
}

} // namespace beast_http
} // namespace hiredist
