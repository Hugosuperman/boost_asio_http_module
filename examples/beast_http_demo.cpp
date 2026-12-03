// hiredist_beast_http 示例 + 自测：覆盖全部对外接口与关键流程日志
//
// 构建：
//   cmake --build build_beast --target beast_http_demo
//
// 运行（需要本地测试服务端）：
//   python3 examples/http_test_server.py 8080 &
//   ./build_beast/beast_http_demo 127.0.0.1 8080
//
// 输出：
//   stdout —— 接口测试结果（[PASS]/[FAIL]）与服务端 /stats 统计
//   stderr —— [beast-http] 客户端关键流程日志：
//             生命周期、请求提交、DNS/connect、连接池取用/归还/丢弃、
//             陈旧连接重试、超时取消、关闭清理
//
// 覆盖的对外接口：
//   HttpClient 构造/析构、init、request、get、post、
//   setPoolConfig、setLogEnabled、isRunning、pendingCount、shutdown

#include "boost_http_client.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

using hiredist::beast_http::HttpClient;
using hiredist::beast_http::HttpRequest;
using hiredist::beast_http::HttpResponse;
using hiredist::beast_http::PoolConfig;

namespace {

int g_fail = 0;

void check(bool ok, const std::string& name,
           const std::string& detail = std::string()) {
    std::printf("%s %s%s%s\n", ok ? "[PASS]" : "[FAIL]", name.c_str(),
                detail.empty() ? "" : " | ", detail.c_str());
    if (!ok) ++g_fail;
}

void section(const char* title) {
    std::printf("\n===== %s =====\n", title);
}

struct Pending {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    HttpResponse resp;
};

// 同步等待一次 request() 完成（仅示例/测试用）
HttpResponse runSync(HttpClient& c, const HttpRequest& req,
                     int wait_ms = 5000) {
    Pending p;
    c.request(req, [&p](const HttpResponse& r) {
        {
            std::lock_guard<std::mutex> lk(p.m);
            p.resp = r;
            p.done = true;
        }
        p.cv.notify_one();
    });
    std::unique_lock<std::mutex> lk(p.m);
    p.cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                  [&p] { return p.done; });
    return p.resp;
}

HttpResponse runGet(HttpClient& c, const std::string& url, int wait_ms = 5000) {
    Pending p;
    c.get(url, [&p](const HttpResponse& r) {
        {
            std::lock_guard<std::mutex> lk(p.m);
            p.resp = r;
            p.done = true;
        }
        p.cv.notify_one();
    });
    std::unique_lock<std::mutex> lk(p.m);
    p.cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                  [&p] { return p.done; });
    return p.resp;
}

HttpResponse runPost(HttpClient& c, const std::string& url,
                     const std::string& body, int wait_ms = 5000) {
    Pending p;
    c.post(url, body, [&p](const HttpResponse& r) {
        {
            std::lock_guard<std::mutex> lk(p.m);
            p.resp = r;
            p.done = true;
        }
        p.cv.notify_one();
    });
    std::unique_lock<std::mutex> lk(p.m);
    p.cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                  [&p] { return p.done; });
    return p.resp;
}

HttpRequest getReq(const std::string& host, const std::string& port,
                   const std::string& target, int timeout_ms = 3000) {
    HttpRequest r;
    r.method     = "GET";
    r.host       = host;
    r.port       = port;
    r.target     = target;
    r.timeout_ms = timeout_ms;
    return r;
}

// 从 /stats 的 "accepted=N requests=M" 中解析 accepted
int parseAccepted(const std::string& body) {
    const std::string key = "accepted=";
    auto pos = body.find(key);
    if (pos == std::string::npos) return -1;
    return std::atoi(body.c_str() + pos + key.size());
}

} // namespace

int main(int argc, char* argv[]) {
    const std::string host = argc > 1 ? argv[1] : "127.0.0.1";
    const std::string port = argc > 2 ? argv[2] : "8080";
    const std::string base = "http://" + host + ":" + port;

    std::printf("target: %s\n", base.c_str());
    std::printf("请先启动测试服务端: python3 examples/http_test_server.py %s\n",
                port.c_str());

    HttpClient client;

    // ---------------------------------------------------------------
    section("1. 生命周期与日志开关");
    check(!client.isRunning(), "isRunning()==false before init()");
    client.setLogEnabled(true);   // 开启关键流程日志（输出到 stderr）
    check(client.pendingCount() == 0, "pendingCount()==0 before init()");
    client.init();
    check(client.isRunning(), "isRunning()==true after init()");

    // ---------------------------------------------------------------
    section("2. setPoolConfig");
    PoolConfig cfg;
    cfg.enabled = true;
    cfg.max_idle_per_host = 2;
    cfg.idle_timeout_ms = 30000;
    client.setPoolConfig(cfg);
    check(true, "setPoolConfig(enabled=true, max_idle=2, idle_timeout=30s)");

    // ---------------------------------------------------------------
    section("3. request（GET /）");
    HttpResponse r1 = runSync(client, getReq(host, port, "/"));
    check(r1.error.empty() && r1.status_code == 200 && r1.body == "ok",
          "GET / -> 200 ok",
          "status=" + std::to_string(r1.status_code)
          + " body=" + r1.body + " error=" + r1.error);

    // ---------------------------------------------------------------
    section("4. request（POST /echo，自定义头 + body）");
    HttpRequest post;
    post.method     = "POST";
    post.host       = host;
    post.port       = port;
    post.target     = "/echo";
    post.body       = R"({"name":"hiredist","async":true})";
    post.timeout_ms = 3000;
    post.headers.emplace_back("Content-Type", "application/json");
    post.headers.emplace_back("X-Demo", "beast-async");
    HttpResponse r2 = runSync(client, post);
    check(r2.error.empty() && r2.status_code == 200 && r2.body == post.body,
          "POST /echo 回显一致",
          "status=" + std::to_string(r2.status_code)
          + " body=" + r2.body);

    // ---------------------------------------------------------------
    section("5. get() / post() 便捷接口（URL 形式）");
    HttpResponse r3 = runGet(client, base + "/");
    check(r3.error.empty() && r3.status_code == 200 && r3.body == "ok",
          "get(url) -> 200 ok", "body=" + r3.body);
    HttpResponse r4 = runPost(client, base + "/echo", "form-body");
    check(r4.error.empty() && r4.status_code == 200 && r4.body == "form-body",
          "post(url, body) 回显一致", "body=" + r4.body);

    // ---------------------------------------------------------------
    section("6. 连接池复用（顺序请求）");
    HttpResponse s1 = runSync(client, getReq(host, port, "/stats"));
    const int a1 = parseAccepted(s1.body);
    for (int i = 0; i < 3; ++i) {
        HttpResponse r = runSync(client, getReq(host, port, "/"));
        check(r.error.empty() && r.status_code == 200,
              "复用连接顺序请求 #" + std::to_string(i + 1));
    }
    HttpResponse s2 = runSync(client, getReq(host, port, "/stats"));
    const int a2 = parseAccepted(s2.body);
    check(a1 > 0 && a2 == a1,
          "3 次顺序请求未新建 TCP 连接",
          "accepted: " + std::to_string(a1) + " -> " + std::to_string(a2));

    // ---------------------------------------------------------------
    section("7. 关闭连接池（enabled=false）");
    PoolConfig no_pool;
    no_pool.enabled = false;
    client.setPoolConfig(no_pool);
    const int b1 = parseAccepted(runSync(client, getReq(host, port, "/stats")).body);
    runSync(client, getReq(host, port, "/"));
    runSync(client, getReq(host, port, "/"));
    const int b2 = parseAccepted(runSync(client, getReq(host, port, "/stats")).body);
    check(b1 > 0 && b2 == b1 + 3,
          "关闭池后每个请求新建连接",
          "accepted: " + std::to_string(b1) + " -> " + std::to_string(b2));

    // 恢复连接池
    client.setPoolConfig(cfg);

    // ---------------------------------------------------------------
    section("8. Connection: close（不复用）");
    HttpResponse rc = runSync(client, getReq(host, port, "/close"));
    check(rc.error.empty() && rc.status_code == 200 && rc.body == "bye",
          "GET /close -> 200 bye", "body=" + rc.body);
    HttpResponse rc2 = runSync(client, getReq(host, port, "/"));
    check(rc2.error.empty() && rc2.status_code == 200,
          "Connection: close 之后的下一个请求正常");

    // ---------------------------------------------------------------
    section("9. 陈旧长连接重试（/stale）");
    runSync(client, getReq(host, port, "/"));   // 先制造一条空闲连接
    const int d1 = parseAccepted(runSync(client, getReq(host, port, "/stats")).body);
    HttpResponse rs = runSync(client, getReq(host, port, "/stale"));
    HttpResponse rn = runSync(client, getReq(host, port, "/"));
    const int d2 = parseAccepted(runSync(client, getReq(host, port, "/stats")).body);
    check(rs.error.empty() && rs.status_code == 200 && rs.body == "stale-body",
          "GET /stale -> 200（服务端随后断开）", "body=" + rs.body);
    check(rn.error.empty() && rn.status_code == 200 && d2 == d1 + 1,
          "陈旧连接自动换新连接重试成功",
          "accepted: " + std::to_string(d1) + " -> " + std::to_string(d2));

    // ---------------------------------------------------------------
    section("10. 超时（timeout_ms=200，服务端 /slow 延迟 500ms）");
    const auto t0 = std::chrono::steady_clock::now();
    HttpResponse rt = runSync(client, getReq(host, port, "/slow", 200));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    check(!rt.error.empty() && rt.status_code == 0
          && rt.error.find("read failed") != std::string::npos
          && elapsed < 2000,
          "超时取消在途请求",
          "elapsed=" + std::to_string(elapsed) + "ms error=" + rt.error);

    // ---------------------------------------------------------------
    section("11. 非 2xx 状态码（/status/404）");
    HttpResponse r404 = runSync(client, getReq(host, port, "/status/404"));
    check(r404.error.empty() && r404.status_code == 404
          && r404.body == "not-found",
          "404 作为正常响应返回（error 为空）",
          "status=" + std::to_string(r404.status_code)
          + " body=" + r404.body);

    // ---------------------------------------------------------------
    section("12. pendingCount（在途请求计数）");
    {
        Pending p;
        client.request(getReq(host, port, "/slow", 2000),
            [&p](const HttpResponse& r) {
                {
                    std::lock_guard<std::mutex> lk(p.m);
                    p.resp = r;
                    p.done = true;
                }
                p.cv.notify_one();
            });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::size_t during = client.pendingCount();
        check(during == 1, "在途请求 pendingCount()==1",
              "pending=" + std::to_string(during));
        std::unique_lock<std::mutex> lk(p.m);
        p.cv.wait_for(lk, std::chrono::seconds(3), [&p] { return p.done; });
    }
    check(client.pendingCount() == 0, "完成后 pendingCount()==0",
          "pending=" + std::to_string(client.pendingCount()));

    // ---------------------------------------------------------------
    section("13. 连接失败（127.0.0.1:1）");
    HttpResponse rf = runSync(client, getReq(host, "1", "/", 1000));
    check(!rf.error.empty() && rf.status_code == 0
          && rf.error.find("connect failed") != std::string::npos,
          "连接拒绝上报为 error", "error=" + rf.error);

    // ---------------------------------------------------------------
    section("14. shutdown（优雅关闭 + 幂等）");
    client.shutdown();
    check(!client.isRunning(), "shutdown() 后 isRunning()==false");
    check(client.pendingCount() == 0, "shutdown() 后 pendingCount()==0");
    client.shutdown();   // 幂等
    check(!client.isRunning(), "shutdown() 幂等");

    // 已关闭：request 被静默丢弃，回调不触发（同时输出 dropped 日志）
    std::atomic<bool> dropped_cb(false);
    client.request(getReq(host, port, "/"), [&](const HttpResponse&) {
        dropped_cb.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(!dropped_cb.load(), "shutdown() 后 request 被丢弃（回调不触发）");

    // ---------------------------------------------------------------
    section("15. 重新 init() 并再次请求");
    client.init();
    check(client.isRunning(), "重新 init() 后 isRunning()==true");
    HttpResponse rr = runSync(client, getReq(host, port, "/"));
    check(rr.error.empty() && rr.status_code == 200,
          "重新 init() 后请求正常", "status=" + std::to_string(rr.status_code));
    client.setLogEnabled(false);   // 关闭日志（输出最后一条 "log disabled"）
    client.shutdown();
    check(!client.isRunning(), "最终 shutdown() 完成");

    // 析构：~HttpClient() 会再次调用 shutdown()（幂等）

    std::printf("\n%s (fails=%d)\n",
                g_fail == 0 ? "ALL DEMO CHECKS PASSED"
                            : "SOME DEMO CHECKS FAILED",
                g_fail);
    return g_fail == 0 ? 0 : 1;
}
