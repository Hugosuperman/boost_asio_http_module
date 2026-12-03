#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hiredist {
namespace beast_http {

/**
 * @brief HTTP 请求选项
 *
 * host / port / target 分开指定，避免 URL 解析歧义。
 * 示例：host="example.com" port="80" target="/api/v1/data?x=1"
 */
struct HttpRequest {
    std::string host;   ///< 主机名或 IP，不含协议
    std::string port;   ///< "80"、"443" 等，HTTP 默认 80
    std::string method; ///< "GET" / "POST" / "PUT" / "DELETE" ...
    std::string target; ///< 请求目标，含 query，如 "/path?q=1"；默认 "/"
    std::vector<std::pair<std::string, std::string> > headers;
    std::string body;
    int timeout_ms = 10000; ///< 单请求总超时，<=0 表示不设
};

/**
 * @brief HTTP 响应结果
 *
 * error 非空表示请求失败（DNS/连接/超时/协议错误），
 * 此时 status_code 为 0、headers/body 为空。
 */
struct HttpResponse {
    int status_code = 0;
    std::string status_reason;
    std::vector<std::pair<std::string, std::string> > headers;
    std::string body;
    std::string error;
};

/// 响应回调，在 io_context 线程触发
using ResponseCallback = std::function<void(const HttpResponse&)>;

/**
 * @brief 连接池配置
 *
 * 同一 host:port 的空闲长连接会被缓存复用；仅在请求/响应双方都允许
 * keep-alive、且响应体已完整读取时归还连接。
 */
struct PoolConfig {
    bool enabled = true;                ///< 是否启用连接池
    std::size_t max_idle_per_host = 4;  ///< 每个 host:port 最多缓存的空闲连接数
    int idle_timeout_ms = 30000;        ///< 空闲超时（毫秒），<=0 表示不过期
};

/**
 * @brief 基于 Boost.Asio + Boost.Beast 的异步 HTTP 客户端
 *
 * 设计要点：
 *   - 独立 io_context + 独立运行线程，与调用线程解耦
 *   - 所有 I/O 在 strand 上串行执行，无需额外锁
 *   - 每个请求一个 RequestSession（enable_shared_from_this 管理生命周期）
 *   - 支持按 host:port 复用空闲长连接（连接池，默认开启）
 *   - shutdown() 先 post cancel 到 strand，再 stop io_context，最后 join 线程
 *     保证退出时无悬垂回调
 *   - 仅依赖 Boost.Asio + Boost.Beast（header-only），不需要编译 Boost 库
 *
 * 线程安全：request / get / post / shutdown 可从任意线程调用；
 * 回调在 io_context 线程触发，不要在回调里做阻塞操作或自调用 shutdown。
 *
 * 当前支持 plain HTTP，未内置 TLS（避免依赖 OpenSSL）。
 * 若需 HTTPS，可后续引入 boost::asio::ssl + OpenSSL。
 */
class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    /// 启动 io_context 运行线程。幂等，已启动时忽略。
    void init();

    /**
     * @brief 提交异步 HTTP 请求（线程安全）
     *
     * url 格式：http://host[:port]/path[?query]
     * 不含 http:// 时按 host[:port]/path 解析。
     * 默认 port 80、target "/"。
     */
    void request(const HttpRequest& req, ResponseCallback cb);

    /// 简化 GET
    void get(const std::string& url, ResponseCallback cb);

    /// 简化 POST（application/x-www-form-urlencoded 需自行设置 headers）
    void post(const std::string& url,
              const std::string& body,
              ResponseCallback cb);

    /**
     * @brief 优雅关闭
     *
     * 1. 向 strand 投递 cancel：取消所有 in-flight 请求的定时器 / DNS /
     *    socket，回调以 HttpResponse.error="cancelled by shutdown" 触发
     * 2. 等待在途回调收敛（最多 2 秒）
     * 3. stop io_context
     * 4. join 运行线程
     * 幂等。关闭后再调 request 会静默丢弃（回调不触发）。
     */
    void shutdown();

    bool isRunning() const;

    /// 当前 in-flight 请求数（调试用）
    std::size_t pendingCount() const;

    /**
     * @brief 设置连接池参数（线程安全，可随时调用）
     *
     * 默认：enabled=true、每 host:port 4 条、空闲 30s 过期。
     * 建议在 init() 前设置；运行期修改在下一次取/还连接时生效。
     */
    void setPoolConfig(const PoolConfig& cfg);

    /**
     * @brief 开关关键流程的控制台日志（默认关闭，输出到 stderr）
     *
     * 覆盖：生命周期（init/shutdown）、请求提交/完成、DNS/connect、
     * 连接池取用/归还/丢弃/过期、陈旧连接重试、超时取消。
     * 线程安全，可随时调用，建议在 init() 前开启。
     */
    void setLogEnabled(bool enabled);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace beast_http
} // namespace hiredist
