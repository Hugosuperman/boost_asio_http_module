// 陈旧连接重试判定（内部头文件，不属于公开 API）
//
// 抽成纯函数便于单元测试：不依赖 socket / io_context / 线程。
#ifndef HIREDIST_BEAST_HTTP_STALE_RETRY_POLICY_H
#define HIREDIST_BEAST_HTTP_STALE_RETRY_POLICY_H

#include <boost/asio/error.hpp>
#include <boost/system/error_code.hpp>

namespace hiredist {
namespace beast_http {
namespace detail {

struct StaleRetryContext {
    bool reused;             // 连接来自连接池（复用连接）
    bool retried;            // 本次请求已经重试过
    bool got_response_bytes; // 已经解析到过任何响应字节
};

// 只有同时满足以下条件才允许换新建连接重试一次：
//   1. 是复用连接（新建连接失败不属于“陈旧”）
//   2. 尚未重试过（最多重试一次）
//   3. 还没有收到任何响应字节（收到部分响应时重试可能重复执行非幂等请求）
//   4. 错误不是 operation_aborted（超时 / shutdown 主动取消）
//   5. 确实发生了错误
inline bool shouldRetryOnStale(const StaleRetryContext& ctx,
                               const boost::system::error_code& ec) {
    if (!ec) return false;
    if (!ctx.reused || ctx.retried) return false;
    if (ctx.got_response_bytes) return false;
    if (ec == boost::asio::error::operation_aborted) return false;
    return true;
}

} // namespace detail
} // namespace beast_http
} // namespace hiredist

#endif // HIREDIST_BEAST_HTTP_STALE_RETRY_POLICY_H
