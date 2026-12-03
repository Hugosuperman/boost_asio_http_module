// 单元测试：陈旧连接重试判定 detail::shouldRetryOnStale
//
// 只依赖纯函数，不启动网络 / 线程，可直接执行：
//   cmake --build build_beast --target beast_http_unit_tests
//   ./build_beast/beast_http_unit_tests
// 或通过 ctest 运行。
#include "stale_retry_policy.h"

#include <boost/asio/error.hpp>
#include <boost/beast/http/error.hpp>
#include <cstdio>
#include <string>

using hiredist::beast_http::detail::StaleRetryContext;
using hiredist::beast_http::detail::shouldRetryOnStale;

namespace net  = boost::asio;
namespace http = boost::beast::http;

namespace {

int g_total  = 0;
int g_failed = 0;

void expect(bool actual, bool expected, const std::string& name) {
    ++g_total;
    const bool ok = (actual == expected);
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
}

StaleRetryContext ctx(bool reused, bool retried, bool got_bytes) {
    StaleRetryContext c;
    c.reused             = reused;
    c.retried            = retried;
    c.got_response_bytes = got_bytes;
    return c;
}

} // namespace

int main() {
    using boost::system::error_code;

    // 1) 正常陈旧连接：复用 + 未重试 + 未收到任何响应字节
    //    服务端 keep-alive 后关闭，客户端读到 EOF
    expect(shouldRetryOnStale(ctx(true, false, false),
                              http::error::end_of_stream),
           true, "EOF before any response byte -> retry");

    // 2) 服务端已关闭导致写入触发 RST（connection_reset），同样重试
    expect(shouldRetryOnStale(ctx(true, false, false),
                              net::error::connection_reset),
           true, "connection reset before any response byte -> retry");

    // 3) 新建连接失败不属于“陈旧”，不重试
    expect(shouldRetryOnStale(ctx(false, false, false),
                              net::error::connection_reset),
           false, "fresh connection failure -> no retry");

    // 4) 最多重试一次
    expect(shouldRetryOnStale(ctx(true, true, false),
                              http::error::end_of_stream),
           false, "already retried -> no retry");

    // 5) 已收到响应字节（含 partial_message），重试可能重复执行非幂等请求
    expect(shouldRetryOnStale(ctx(true, false, true),
                              http::error::partial_message),
           false, "partial response received -> no retry");

    // 6) 超时 / shutdown 主动取消：错误码为 operation_aborted，不能重试
    //    （否则会绕过 timeout_ms，且可能重复执行 POST 等请求）
    expect(shouldRetryOnStale(ctx(true, false, false),
                              net::error::operation_aborted),
           false, "operation_aborted (timeout/shutdown) -> no retry");

    // 7) operation_aborted 与“已收到响应字节”叠加，仍不重试
    expect(shouldRetryOnStale(ctx(true, false, true),
                              net::error::operation_aborted),
           false, "operation_aborted with response bytes -> no retry");

    // 8) 无错误不应进入重试分支
    expect(shouldRetryOnStale(ctx(true, false, false), error_code()),
           false, "no error -> no retry");

    // 9) 其他未收到任何响应字节的错误（如 timed_out）仍可安全重试
    expect(shouldRetryOnStale(ctx(true, false, false),
                              net::error::timed_out),
           true, "other error before any response byte -> retry");

    // 10) 所有否决条件同时成立时保持不重试
    expect(shouldRetryOnStale(ctx(false, true, true),
                              net::error::operation_aborted),
           false, "all veto conditions -> no retry");

    std::printf("\n%s (passed=%d, failed=%d)\n",
                g_failed == 0 ? "ALL UNIT TESTS PASSED" : "UNIT TESTS FAILED",
                g_total - g_failed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
