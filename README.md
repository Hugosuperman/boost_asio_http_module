# boost_asio_http_module 使用文档

> 基于 **Boost.Asio + Boost.Beast** 的异步 HTTP 客户端模块。

- **版本**: 1.0.0
- **C++ 标准**: C++14
- **依赖**: Boost ≥ 1.70（仅头文件 Asio/Beast）、Threads、（Linux）rt
- **平台**: Linux / macOS

---

## 目录

1. [模块概述](#1-模块概述)
2. [目录结构](#2-目录结构)
3. [构建方式](#3-构建方式)
4. [快速开始](#4-快速开始)
5. [API 参考](#5-api-参考)
6. [配置与选项](#6-配置与选项)
7. [线程模型与并发安全](#7-线程模型与并发安全)
8. [生命周期与优雅关闭](#8-生命周期与优雅关闭)
9. [错误处理](#9-错误处理)
10. [依赖范围（最小化）](#10-依赖范围最小化)
11. [示例：完整 POST 请求](#11-示例完整-post-请求)
12. [APNs 推送（HTTP/2 over TLS）](#12-apns-推送http2-over-tls)
13. [限制与扩展](#13-限制与扩展)

---

## 1. 模块概述

`boost_asio_http_module` 提供了一个独立的异步 HTTP 客户端，适合在需要异步网络 IO 而不希望阻塞调用线程的场景中使用。核心特性：

| 特性 | 说明 |
|---|---|
| 异步 IO | 基于 Boost.Asio，请求在独立的 `io_context` 线程上执行 |
| 并发安全 | 所有 API（`init` / `request` / `get` / `post` / `shutdown`）可从任意线程调用 |
| 连接池 | 按 `host:port` 复用空闲长连接（Keep-Alive），默认开启，可配置上限与空闲过期 |
| 可观测性 | `setLogEnabled(true)` 后输出生命周期、请求、连接池取用/归还/过期、陈旧重试等日志（stderr，默认关闭） |
| 超时控制 | 每个请求可独立设置 `timeout_ms`，超时后自动取消 |
| 优雅关闭 | `shutdown()` 先取消所有在途请求（定时器/DNS/socket），等待回调收敛（≤2 秒），再停止 io_context 并 join 线程；在途请求以 `"cancelled by shutdown"` 回调收敛 |
| 最小依赖 | 仅依赖 Boost.Asio / Beast / System（均为 header-only），无需编译 Boost 库 |

### 适用场景

- 服务内部调用下游 HTTP 接口（健康检查、回调推送）
- 异步爬虫 / 数据采集
- 任何不希望被网络阻塞的场景

### 不适用场景

- 不支持 HTTPS（未集成 OpenSSL）
- 不支持 HTTP/2 / WebSocket
- 连接池仅做空闲复用，不含定时健康探测（失效连接在下次请求时自动重试）

---

## 2. 目录结构

```
boost_asio_http_module/
├── CMakeLists.txt                # 独立构建入口，最小 Boost 依赖
├── include/
│   ├── boost_http_client.h       # 公开 API：HttpClient / HttpRequest / HttpResponse
│   ├── shared_mutex.h            # 零依赖读写锁（pthread_rwlock / SRWLOCK）
│   ├── http_transport.h          # 共享底层传输层（TCP/TLS + ALPN）
│   ├── apns_client.h             # APNs HTTP/2 客户端
│   └── apns_jwt.h                # APNs JWT（ES256）生成
├── src/
│   ├── boost_http_client.cpp     # HTTP/1.1 实现（RequestSession 异步链）
│   ├── stale_retry_policy.h      # 内部：陈旧连接重试判定（纯函数，可单测）
│   ├── http_transport.cpp        # 传输层实现（Beast + OpenSSL）
│   ├── apns_client.cpp           # APNs：基于 HttpTransport + nghttp2 多流复用
│   └── apns_jwt.cpp              # APNs：OpenSSL ES256 签名 + DER->raw
├── tests/
│   ├── test_stale_retry_policy.cpp  # 重试判定单元测试（无网络依赖）
│   ├── test_shared_mutex.cpp        # 读写锁单元测试（多线程）
│   └── test_apns_jwt.cpp            # JWT 签名格式与验签测试
├── examples/
│   ├── beast_http_demo.cpp       # 全接口自测 demo（15 组用例 + 控制台日志）
│   ├── apns_demo.cpp             # APNs 推送示例（多 token 复用连接）
│   └── http_test_server.py       # 本地测试服务端（keep-alive/close/stale/slow/404/stats）
└── third_party/
    ├── boost/                    # 精简 Boost 头文件子集（~14MB，见第 10 节）
    └── nghttp2/                  # 内置 nghttp2（头文件 + macOS dylib/静态库 + Linux .so + COPYING）
        ├── LICENSE_1_0.txt       # Boost Software License 1.0
        └── boost/                # asio / beast / system / config + 传递依赖
```

---

## 3. 构建方式

### 3.1 单独构建

```bash
cd <项目根>/boost_asio_http_module

cmake -S . -B build_beast -DCMAKE_BUILD_TYPE=Release
cmake --build build_beast -j
```

产物：

- 静态库：`build_beast/libhiredist_beast_http.a`
- 示例程序：`build_beast/beast_http_demo`
- 单元测试：`build_beast/beast_http_unit_tests`、`build_beast/beast_http_shared_mutex_tests`、
  `build_beast/apns_jwt_tests`

APNs 目标需要 OpenSSL 与 nghttp2；nghttp2 已内置到 `third_party/nghttp2`，
OpenSSL 缺失时自动跳过 APNs 目标，不影响 HTTP/1.1 客户端。

运行单元测试（陈旧连接重试判定 + 读写锁，第二个需要多线程）：

```bash
ctest --test-dir build_beast --output-on-failure
# 或直接执行
./build_beast/beast_http_unit_tests
./build_beast/beast_http_shared_mutex_tests
./build_beast/apns_jwt_tests
```

如需关闭测试构建：`cmake -S . -B build_beast -DHIREDIST_BEAST_HTTP_BUILD_TESTS=OFF`

### 3.2 随根工程构建

根工程 `CMakeLists.txt` 已集成条件检测逻辑：优先使用本模块自带的 Boost 头文件子集，
不存在时才回退到系统 Boost ≥ 1.70：

```cmake
if(EXISTS boost_asio_http_module/third_party/boost/boost/asio.hpp)
    add_subdirectory(boost_asio_http_module)      # 自带子集，无需系统 Boost
else()
    find_package(Boost 1.70 QUIET)
    if(Boost_FOUND)
        add_subdirectory(boost_asio_http_module)
    else()
        message(STATUS "Boost >= 1.70 not found; skipping boost_asio_http_module")
    endif()
endif()
```

### 3.3 链接到你的 CMake target

```cmake
target_link_libraries(your_target PRIVATE hiredist_beast_http)
target_include_directories(your_target PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/boost_asio_http_module/include)
```

### 3.4 C++14 标准支持

本模块以 **C++14** 为最低标准构建（CMake 中 `CMAKE_CXX_STANDARD=14`），**不要求 C++17**。

| 项目 | 说明 |
|---|---|
| 最低标准 | C++14（GCC/Clang：`-std=c++14`；MSVC：`/std:c++14`） |
| 编译器 | GCC ≥ 5、Clang ≥ 3.4、Apple Clang ≥ 9、MSVC ≥ 2015 |
| Boost 要求 | Boost ≥ 1.70（Asio / Beast 本身最低 C++11，与 C++14 完全兼容） |
| 根工程 | 根 `CMakeLists.txt` 同步为 C++14；`thread_pool_module` 仍单独使用 C++11，互不影响 |

为兼容 C++14，实现中做了以下调整：

1. **移除 `std::optional`（C++17）**：Beast 请求对象改为 `RequestSession` 的普通成员
   `http::request<http::string_body> beast_req_`。它的生命周期与 Session 一致，
   仍满足 `http::async_write` 只持有引用、要求请求对象存活到写完成的要求。
2. 其余代码仅使用 C++11/14 特性（`std::make_unique`、lambda、`shared_ptr`、
   `enable_shared_from_this`、`std::atomic`），不依赖任何 C++17 语法。

独立编译验证：

```bash
cmake -S boost_asio_http_module -B build_beast -DCMAKE_BUILD_TYPE=Release
cmake --build build_beast -j
# 构建参数中应包含 -std=c++14（可用 flags.make 或编译日志确认）
```

根工程整体也已在 C++14 下编译通过（`libhiredist-cluster.a`、`libhiredist_threadpool.a`、
`libhiredist_beast_http.a`）。`http_module` 依赖 `sys/epoll.h`，属于 Linux 专属模块，
在 macOS 上无法编译，与本模块无关。

---

## 4. 快速开始

```cpp
#include "boost_http_client.h"

using hiredist::beast_http::HttpClient;
using hiredist::beast_http::HttpResponse;

int main() {
    HttpClient client;
    client.init();                      // 启动 IO 线程

    client.get("http://example.com/api",
        [](const HttpResponse& r) {
            if (!r.error.empty())
                std::printf("error: %s\n", r.error.c_str());
            else
                std::printf("status=%d\n  body=%s\n",
                            r.status_code, r.body.c_str());
        });

    // ... 做其他事情 ...

    client.shutdown();                  // 等待所有 in-flight 回调收敛后返回
    return 0;
}
```

编译链接：

```bash
clang++ -std=c++14 quick.cpp \
    -Iboost_asio_http_module/include \
    -Lbuild_beast -lhiredist_beast_http \
    -lpthread -o quick
```

---

## 5. API 参考

### 5.1 `HttpRequest`

请求选项结构体。`host` / `port` / `target` 分开指定，避免 URL 解析歧义。

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `host` | `std::string` | 空 | 主机名或 IP，不含协议前缀。例：`"example.com"`、`"127.0.0.1"` |
| `port` | `std::string` | 空 | 端口字符串。例：`"80"`、`"8080"` |
| `method` | `std::string` | 空 | HTTP 方法，大小写不敏感。例：`"GET"`、`"POST"`、`"DELETE"` |
| `target` | `std::string` | 空 | 请求目标，含 query。例：`"/api/v1/data?x=1"` |
| `headers` | `vector<pair<string,string>>` | 空 | 自定义请求头 |
| `body` | `std::string` | 空 | 请求体，通常用于 POST/PUT |
| `timeout_ms` | `int` | `10000` | 单请求总超时（毫秒）。`<= 0` 表示不设超时 |

> 示例：`host="127.0.0.1" port="8766" target="/hello"`

### 5.2 `HttpResponse`

响应结果结构体。

| 字段 | 类型 | 说明 |
|---|---|---|
| `status_code` | `int` | HTTP 状态码。失败时为 `0` |
| `status_reason` | `std::string` | 状态码描述文本 |
| `headers` | `vector<pair<string,string>>` | 响应头列表 |
| `body` | `std::string` | 响应体 |
| `error` | `std::string` | 错误描述。**非空表示请求失败**，此时 `status_code=0` |

判断成功/失败的标准方式：

```cpp
if (!resp.error.empty()) {
    // 失败：resp.error 为 "connect failed: ..."、"resolve failed: ..."、
    //       "read failed: ..."、"cancelled by shutdown" 等
} else {
    // 成功：resp.status_code 为 200/404/...，resp.body 为响应体
}
```

### 5.3 `ResponseCallback`

```cpp
using ResponseCallback = std::function<void(const HttpResponse&)>;
```

回调在 **io_context 线程** 上触发。不要在回调中执行阻塞操作，也不要在回调中调用 `shutdown()`。

### 5.4 `HttpClient`

| 方法 | 说明 |
|---|---|
| `HttpClient()` | 构造，不启动线程 |
| `~HttpClient()` | 析构，自动调用 `shutdown()` |
| `void init()` | 启动 IO 线程。**幂等**，已运行时忽略 |
| `void request(const HttpRequest&, ResponseCallback)` | 提交异步请求（线程安全） |
| `void get(const std::string& url, ResponseCallback)` | 便捷 GET，自动解析 URL |
| `void post(const std::string& url, const std::string& body, ResponseCallback)` | 便捷 POST |
| `void shutdown()` | 优雅关闭（幂等） |
| `bool isRunning() const` | 是否处于运行状态（running && !shutting） |
| `std::size_t pendingCount() const` | 当前 in-flight 请求数（调试用） |
| `void setPoolConfig(const PoolConfig&)` | 设置连接池参数（线程安全，可随时调用） |
| `void setLogEnabled(bool)` | 开关关键流程控制台日志（stderr，默认关闭） |

> 禁止拷贝：`HttpClient` 的拷贝构造和赋值运算符被 `= delete`。

日志默认关闭，调用 `setLogEnabled(true)` 后关键流程会输出到 stderr，
覆盖生命周期、请求提交、DNS/connect、连接池取用/归还/丢弃/过期、陈旧连接重试与超时取消。
详见 [第 6 节日志小节](#日志)。

### 5.5 `PoolConfig`

连接池参数结构体。

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `enabled` | `bool` | `true` | 是否启用连接池；关闭后每个请求新建连接并在响应后关闭 |
| `max_idle_per_host` | `std::size_t` | `4` | 每个 `host:port` 最多缓存的空闲连接数；`0` 表示不缓存 |
| `idle_timeout_ms` | `int` | `30000` | 空闲连接存活时间（毫秒）；超过后被丢弃；`<= 0` 表示不过期 |

```cpp
hiredist::beast_http::PoolConfig cfg;
cfg.enabled = true;
cfg.max_idle_per_host = 8;
cfg.idle_timeout_ms = 60000;   // 1 分钟
client.setPoolConfig(cfg);
```

`setPoolConfig()` 可从任意线程调用，内部使用原子变量，建议在 `init()` 前设置；
运行期修改在下一次取用/归还连接时生效，已缓存的连接不会立即清理。

### 5.6 `SharedMutex`（读写锁）

`boost::shared_mutex` 在 POSIX 平台依赖 Boost.Thread 编译库（`libboost_thread`），
与本模块“只内嵌 Asio/Beast 头文件、不引入额外编译库”的约束冲突。
因此模块自带一个零依赖的等价实现 `<shared_mutex.h>`：

- POSIX：`pthread_rwlock_t`
- Windows：`SRWLOCK`
- 接口与 `std::shared_mutex` 一致：`lock/unlock/try_lock` + `lock_shared/unlock_shared/try_lock_shared`
- 提供 `WriteLockGuard` / `ReadLockGuard`，也兼容 `std::lock_guard` / `std::unique_lock`

```cpp
#include "shared_mutex.h"

using hiredist::beast_http::SharedMutex;
using hiredist::beast_http::ReadLockGuard;
using hiredist::beast_http::WriteLockGuard;

SharedMutex mtx;
{
    ReadLockGuard lock(mtx);    // 多个读者可并发
    // 读共享数据
}
{
    WriteLockGuard lock(mtx);   // 写者独占
    // 修改共享数据
}
```

> 与标准语义一致：读写锁**不可重入**，同一线程持锁期间不要再次加锁；
> 读者升级为写者请先释放读锁再申请写锁。

#### 示例 1：保护配置对象（读多写少）

多个工作线程高频读取配置，只有控制线程偶尔更新：

```cpp
#include "shared_mutex.h"
#include <string>

using hiredist::beast_http::SharedMutex;
using hiredist::beast_http::ReadLockGuard;
using hiredist::beast_http::WriteLockGuard;

class RuntimeConfig {
public:
    std::string endpoint() const {
        ReadLockGuard lock(mtx_);   // 读者之间不互斥
        return endpoint_;
    }

    int timeoutMs() const {
        ReadLockGuard lock(mtx_);
        return timeout_ms_;
    }

    // 控制线程热更新：写者独占，读者会被短暂阻塞
    void update(const std::string& endpoint, int timeout_ms) {
        WriteLockGuard lock(mtx_);
        endpoint_   = endpoint;
        timeout_ms_ = timeout_ms;
    }

private:
    mutable SharedMutex mtx_;   // const 读接口需要 mutable
    std::string endpoint_ = "127.0.0.1:8080";
    int timeout_ms_ = 3000;
};
```

#### 示例 2：集群槽位路由表读写

读者查槽位，拓扑刷新线程整体替换映射表：

```cpp
#include <map>
#include <string>
#include <vector>

class RouteTable {
public:
    // 读：按槽位查节点
    std::string nodeFor(int slot) const {
        ReadLockGuard lock(mtx_);
        auto it = slot_to_node_.find(slot);
        return it == slot_to_node_.end() ? std::string() : it->second;
    }

    // 写：拓扑刷新后整体替换
    void replace(std::map<int, std::string> table) {
        WriteLockGuard lock(mtx_);
        slot_to_node_.swap(table);   // 持锁时间尽量短
    }

private:
    mutable SharedMutex mtx_;
    std::map<int, std::string> slot_to_node_;
};
```

#### 示例 3：与标准 RAII 模板配合

`SharedMutex` 满足 `Lockable`，写侧可直接用标准模板：

```cpp
#include <mutex>

SharedMutex mtx;

{
    std::lock_guard<SharedMutex> lock(mtx);
    // 独占写
}

{
    std::unique_lock<SharedMutex> lock(mtx);
    // 可提前 unlock / 转移所有权
    lock.unlock();
}
```

#### 示例 4：非阻塞尝试读（降级处理）

读锁 `try_lock_shared()` 失败时走降级路径，避免工作线程排队：

```cpp
struct Cache {
    SharedMutex mtx;
    std::string value;
};

bool tryReadCached(Cache& cache, std::string& out) {
    if (!cache.mtx.try_lock_shared()) {
        return false;   // 正有写者在更新，本次走降级逻辑
    }
    out = cache.value;
    cache.mtx.unlock_shared();
    return true;
}
```

> 手动 `try_lock_shared()` 后务必配对 `unlock_shared()`，
> 异常路径建议用 `ReadLockGuard` 避免泄漏。

#### 示例 5：读者升级为写者

读写锁不支持锁升级，必须在写锁前完全释放读锁：

```cpp
bool updateIfExpired(Cache& cache) {
    {
        ReadLockGuard lock(cache.mtx);
        if (!cache.expired()) return false;   // 仍在有效期，直接返回
    }   // 先释放读锁

    WriteLockGuard lock(cache.mtx);           // 再申请写锁
    if (!cache.expired()) return false;       // 双重检查：可能已被其他线程更新
    cache.reload();
    return true;
}
```

#### 示例 6：C++17 下无缝切换 `std::shared_mutex`

如果后续把标准升到 C++17，可只改别名，业务代码不变：

```cpp
#include <mutex>
#include <shared_mutex>
#include "shared_mutex.h"   // SharedMutex / ReadLockGuard / WriteLockGuard

#if __cplusplus >= 201703L
using Mutex      = std::shared_mutex;
using ReadGuard  = std::shared_lock<Mutex>;
using WriteGuard = std::lock_guard<Mutex>;
#else
using Mutex      = hiredist::beast_http::SharedMutex;
using ReadGuard  = hiredist::beast_http::ReadLockGuard;
using WriteGuard = hiredist::beast_http::WriteLockGuard;
#endif
```

> C++14 下没有 `std::shared_lock`，因此读锁统一用 `ReadLockGuard`。

---

## 6. 配置与选项

### 超时设置

每个请求独立控制超时，通过 `HttpRequest::timeout_ms` 指定：

```cpp
req.timeout_ms = 5000;   // 5 秒
req.timeout_ms = 0;      // 不设超时（无限等待）
req.timeout_ms = -1;     // 不设超时
```

超时覆盖 **DNS 解析 / connect / write / read** 全部阶段：到点后会同时
`resolver_.cancel()` 与 `socket().cancel()`，因此卡在域名解析阶段的请求也能被
`timeout_ms` 终止。回调收到：

```
resp.error = "resolve failed: Operation canceled"
// 或 "connect failed: Operation canceled"
// 或 "read failed: Operation canceled" 等
```

### 自定义请求头

```cpp
req.headers.emplace_back("Authorization", "Bearer xxx");
req.headers.emplace_back("Content-Type", "application/json");
```

### 超时自动设置的头

模块会自动添加以下头（无需手动设置）：

- `Host: <host>:<port>`
- `User-Agent: hiredist-beast-http/1.0`
- `Connection: keep-alive`（连接池启用且用户未自行设置 `Connection` 时）
- `Content-Type: application/octet-stream`（当 `body` 非空且未手动设置 Content-Type 时）
- `Content-Length`（`prepare_payload()` 自动计算）

### 日志

日志默认**关闭**，避免生产环境无谓开销。开启后输出到 **stderr**（不影响业务 stdout），
每条日志带 `[beast-http][tag]` 前缀，`tag` 取值 `client` / `session` / `pool`：

```cpp
HttpClient client;
client.setLogEnabled(true);   // 建议在 init() 前开启
client.init();                // init 之后即可看到启动日志
```

覆盖范围：

| tag | 关键日志 |
|---|---|
| `client` | `init: io thread started (...)`、`submit METHOD host:port/target`、`shutdown: begin/done (pending=N)`、`pool config updated (...)`、被丢弃的请求 |
| `session` | `connect/resolve`、`reuse idle connection, skip resolve/connect`、`response 200 OK, body=NB, keep_alive=1`、`connection not reusable, close`、`stale connection (...)`、`retry on a fresh connection`、`timeout Nms, cancel pending operations`、`error: ...` |
| `pool` | `take <host:port> hit (idle left=N)` / `miss (no idle\|pool disabled\|all expired)`、`put <host:port> (idle=N/max)`、`drop <host:port> (pool disabled\|max_idle=0\|idle full: N/max)`、`expire N idle connection(s) for <key>`、`clear (groups=N, idle=M)` |

典型输出（顺序 2 次请求 + 关闭连接池）：

```
[beast-http][client] init: io thread started (pool enabled=1, max_idle=4, idle_timeout=30000ms)
[beast-http][client] submit GET 127.0.0.1:8080/
[beast-http][session] start GET 127.0.0.1:8080/
[beast-http][pool] take 127.0.0.1:8080 miss (no idle)
[beast-http][session] connect 127.0.0.1:8080
[beast-http][session] connected, send request
[beast-http][session] response 200 OK, body=2B, keep_alive=1
[beast-http][pool] put 127.0.0.1:8080 (idle=1/4)
[beast-http][client] submit GET 127.0.0.1:8080/
[beast-http][pool] take 127.0.0.1:8080 hit (idle left=0)
[beast-http][session] reuse idle connection, skip resolve/connect
[beast-http][session] response 200 OK, body=2B, keep_alive=1
[beast-http][pool] put 127.0.0.1:8080 (idle=1/4)
```

> 日志开关存储为原子变量，可在运行期随时调用；`setLogEnabled(false)` 之后
> 新产生的日志立即停止输出（已进入 `fprintf` 的那一条除外）。

### 连接池配置

连接池默认开启，无需额外配置。如需调整：

```cpp
#include "boost_http_client.h"

hiredist::beast_http::PoolConfig cfg;
cfg.enabled = true;             // false: 每次请求新建连接（等价旧行为）
cfg.max_idle_per_host = 4;      // 每个 host:port 缓存的空闲连接上限
cfg.idle_timeout_ms = 30000;    // 空闲 30s 后丢弃

client.setPoolConfig(cfg);
```

- 池内按 `host:port` 分组，取用为 **LIFO**（最近归还的连接更可能是活跃的）
- 单 host 空闲数超过 `max_idle_per_host` 时直接丢弃（析构即关闭 socket）
- 过期判断为**惰性**：在取用/归还连接时清理，不依赖后台定时器
- 关闭连接池（`enabled=false`）只影响后续请求的取用与归还，已缓存的空闲连接保留到客户端 `shutdown()` 时统一析构关闭

#### 示例 1：连续请求复用连接（完整可运行）

顺序发起 5 个请求：第 1 个建立 TCP 连接，第 2~5 个直接复用，
服务端只看到 **1 次 accept**。

```cpp
#include "boost_http_client.h"

#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>

using namespace hiredist::beast_http;

// 同步等待单个请求完成（仅示例用；生产环境建议直接用异步回调）
static HttpResponse getSync(HttpClient& client, const std::string& port) {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    HttpResponse result;

    HttpRequest req;
    req.method     = "GET";
    req.host       = "127.0.0.1";
    req.port       = port;
    req.target     = "/";
    req.timeout_ms = 5000;      // 建议始终设置，避免异常时长期占用连接

    client.request(req, [&](const HttpResponse& r) {
        {
            std::lock_guard<std::mutex> lk(m);
            result = r;
            done = true;
        }
        cv.notify_one();
    });

    std::unique_lock<std::mutex> lk(m);
    cv.wait(lk, [&] { return done; });
    return result;
}

int main() {
    HttpClient client;

    // 连接池默认开启；如需调整参数，请在 init() 前设置
    PoolConfig cfg;
    cfg.enabled = true;
    cfg.max_idle_per_host = 4;     // 每个 host:port 最多缓存 4 条空闲连接
    cfg.idle_timeout_ms = 30000;   // 空闲 30s 后丢弃
    client.setPoolConfig(cfg);

    client.init();                 // 启动 IO 线程

    // 顺序发起 5 个请求：第 1 个建连，后 4 个复用同一条连接
    for (int i = 0; i < 5; ++i) {
        HttpResponse r = getSync(client, "8080");
        if (!r.error.empty())
            std::printf("req error: %s\n", r.error.c_str());
        else
            std::printf("req ok: status=%d body=%s\n",
                        r.status_code, r.body.c_str());
    }

    // 空闲连接随池销毁自动关闭，无需手动处理
    client.shutdown();
    return 0;
}
```

验证复用效果（服务端统计接受的 TCP 连接数）：

```bash
# 启动 keep-alive 服务端后运行上面的示例
# 预期：5 次 HTTP 请求，服务端只 accept 1 次
```

> **并发提交的建连数**：空闲连接只在响应完整读完后才归还池中。若同时提交 N 个请求，
> 在第一条连接归还前其余请求找不到可复用连接，会各自新建连接（最多 N 条）。
> 之后的请求按 `max_idle_per_host` 上限复用这些空闲连接。

#### 示例 2：关闭连接复用

```cpp
PoolConfig cfg;
cfg.enabled = false;        // 每个请求新建连接，响应后关闭（旧行为）
client.setPoolConfig(cfg);
```

关闭后行为与未引入连接池时完全一致，可与示例 1 对比服务端 accept 次数（预期 5 次）。

#### 示例 3：多下游按 host:port 独立复用

池按 `host:port` 分组，不同下游互不影响，每组各自维护空闲连接与上限：

```cpp
// 两个下游各自复用，互不占用对方配额
sendTo("127.0.0.1", "8080", "/api/a");   // 组 "127.0.0.1:8080"
sendTo("127.0.0.1", "9090", "/api/b");   // 组 "127.0.0.1:9090"
```

#### 示例 4：单个请求不复用连接

不想让某个请求进入连接池时，显式设置 `Connection: close` 即可；
该请求响应后连接立即关闭，不影响其它请求的复用：

```cpp
HttpRequest req;
req.method = "POST";
req.host   = "127.0.0.1";
req.port   = "8080";
req.target = "/one-shot";
req.body   = "payload";
req.headers.emplace_back("Connection", "close");
client.request(req, callback);
```

#### 示例 5：调整池参数（运行期）

```cpp
PoolConfig cfg;
cfg.enabled = true;
cfg.max_idle_per_host = 16;    // 高并发下游，放宽单 host 缓存
cfg.idle_timeout_ms = 120000;  // 对端 keep-alive 较长时同步调大
client.setPoolConfig(cfg);     // 线程安全，下一次取用/归还连接时生效
```

---

## 7. 线程模型与并发安全

### 线程模型

```
调用线程 ──request()──▶ strand ──▶ io_context 线程 ──▶ 网络
         (post 提交)    (串行)      (run)              (TCP)
```

- **一个 `HttpClient` 实例对应一个 IO 线程**（`io_context(1)`，并发度 1）
- 所有异步操作通过 `strand` 串行执行，**Session 内部状态无需加锁**
- 回调在 io_context 线程触发

### 线程安全保证

| 操作 | 线程安全 |
|---|---|
| `init()` | ✅ 可从任意线程调用 |
| `request()` / `get()` / `post()` | ✅ 可从任意线程调用 |
| `shutdown()` | ✅ 可从任意线程调用，内部 CAS 保证幂等 |
| `pendingCount()` / `isRunning()` | ✅ 可从任意线程调用 |
| `setPoolConfig()` | ✅ 可从任意线程调用（原子变量热更新） |
| `setLogEnabled()` | ✅ 可从任意线程调用（原子变量，建议在 `init()` 前开启） |

### 注意事项

- 回调中**不要调用 `shutdown()`**（可能造成死锁）
- 回调中**不要做阻塞操作**（会阻塞 IO 线程，影响后续请求）
- 如需在回调中处理耗时任务，建议将结果投递到业务线程池

---

## 8. 生命周期与优雅关闭

### RequestSession 生命周期

每个请求创建一个 `RequestSession`，通过 `shared_ptr` 在整条异步链中传递：

```
request() 创建 Session ──▶ start() ──▶ resolve/connect ──▶ write ──▶ read ──▶ 回调
     shared_ptr 持有        shared_ptr 传递    ...         shared_ptr 传递
```

最后一个 handler 执行完毕后，`shared_ptr` 计数归零，Session 自动析构。

### shutdown() 流程

```
shutdown()
  │
  ├─ CAS: shutting = true
  │
  ├─ post(strand, cancelAllSessions())
  │     └─ 逐个 cancel 定时器 / DNS / socket
  │
  ├─ 轮询等待 pendingCount() 归零（最多 2 秒）
  │     └─ 在途 handler 以 operation_aborted 收敛，
  │        回调 error="cancelled by shutdown"
  │
  ├─ io_context.stop()
  │
  ├─ run_thread.join()
  │
  ├─ ioc_ptr.reset() / strand_ptr.reset()
  │
  └─ running = false
```

- **在途请求的回调一定会被触发**（除非请求已完成），`resp.error = "cancelled by shutdown"`
- 等待收敛有 **2 秒上限**：极小概率下（如 DNS 解析无法被取消且系统调用长时间阻塞），`shutdown()` 到点后会强制停止并返回
- `shutdown()` 是**同步阻塞**调用，返回时所有回调已执行完毕
- `shutdown()` **幂等**，多次调用安全

### 重新初始化

`shutdown()` 之后可以再次调用 `init()` 重新启动：

```cpp
client.shutdown();
client.init();   // 重新创建 io_context + 线程
```

### 8.4 优雅退出修复细节

**问题现象**：早期版本 `shutdown()` 只做「标记 shutting → `io_context.stop()` → join」。
对于仍阻塞在 connect / read 阶段的请求，`stop()` 会直接丢弃尚未执行的 handler，导致：

- 该请求的回调**永远不触发**；
- `pendingCount()` 停留在 1，无法归零；
- 业务侧等待回调的线程可能永久阻塞。

**根因**：

1. `stop()` 只是让 `run()` 尽快返回，并不会触发挂起操作的完成回调；
2. 之前没有任何机制主动取消在途的 `tcp_stream` / `resolver`；
3. 计数在 `start()` 内累加，若请求在 `start()` 执行前就被 shutdown 取消，
   会「只减不增」造成 `size_t` 下溢。

**修复方案**：

| 修改点 | 说明 |
|---|---|
| 在途会话登记 | `HttpClient::Impl` 新增 `std::vector<std::weak_ptr<RequestSession>> sessions`；`request()` 创建 Session 时登记（超过 128 条顺带清理过期项，避免无限增长） |
| 主动取消 | 新增 `RequestSession::requestCancel()`，在 strand 上依次 `deadline_.cancel()` / `resolver_.cancel()` / `socket().close()`，使挂起操作以 `operation_aborted` 收敛 |
| 关闭顺序 | `shutdown()` 先 `post(strand, cancelAllSessions())`，再轮询等待 `pendingCount()` 归零（上限 2 秒），最后 `io_context.stop()` + join |
| 错误归类 | 各 handler 将 `shutdown_flag` 判断前置，保证 shutdown 场景统一回调 `"cancelled by shutdown"`，而非 `operation_aborted` 派生文案 |
| 计数修正 | `pending_count` 改为在 `request()` 中累加、`deliverResponse()` 中递减，消除下溢 |

**验证**（服务器接受连接但永不响应，模拟真实在途请求）：

```
# 修复后
pending=1 running=1
after shutdown pending=0 done=1 err=cancelled by shutdown

# 修复前（同一场景）
pending=1 running=1
after shutdown pending=1 done=0 err=
```

即：修复后回调必定触发、计数归零；修复前回调丢失、计数残留。

> 注意：等待上限为 2 秒。若 DNS 解析处于不可取消的系统调用中，最坏情况下
> `shutdown()` 会在 2 秒后强制停止并返回，此时极少数请求的回调可能被丢弃。

### 8.5 连接池与长连接复用

**取用**：`RequestSession::start()` 先按 `host:port` 从池中取空闲连接。命中时跳过
DNS 解析与 TCP 握手，直接写请求；未命中才走 `resolve → connect → write`。
池的所有读写都发生在 strand 上，因此内部容器无需加锁。

**归还**：`finishResponse()` 中同时满足以下条件才把连接放回池：

| 条件 | 说明 |
|---|---|
| 池已启用 | `PoolConfig::enabled == true` |
| 响应允许复用 | `response_.keep_alive()`（HTTP/1.1 默认 keep-alive，`Connection: close` 时为 false） |
| 请求允许复用 | `beast_req_.keep_alive()` |
| 无残留数据 | `buffer_.size() == 0`（否则可能是流水线数据或解析错位） |
| 非关闭中 | `shutdown_flag == false` |

不满足时对 socket 执行 `shutdown_both + close`，连接随即释放。

**失效连接重试**：服务端可能在响应后单方面关闭长连接，池中连接因此变“陈旧”。
客户端在**尚未收到任何响应字节**时自动换新连接重试一次：

| 触发点 | 判定 |
|---|---|
| 公共条件 | `reused_ && !retried_`，且 `ec != net::error::operation_aborted` |
| 写请求失败 | 满足公共条件即可重试 |
| 读响应失败 | 额外要求 `parser_ && !parser_->got_some()` |

- 每个响应使用**独立的 `http::response_parser`**（Beast 要求每个消息新实例），
  `got_some()` 表示是否已经解析到过任何响应字节，比错误码更可靠：
  服务端 `close`（EOF）与客户端写入触发 `RST` 两种陈旧场景都能覆盖。
- 超时与 `shutdown()` 主动取消会产生 `operation_aborted`，同样满足
  “未收到响应字节”，但**必须排除**，否则超时请求会被当成陈旧连接重试，
  既绕过 `timeout_ms` 又可能重复执行非幂等请求。

> 已收到部分响应（如 `http::error::partial_message`）时**不会重试**，
> 避免 POST 等非幂等请求被服务端重复执行。

**关闭清理**：`shutdown()` 在 join 线程池后销毁 `ConnectionPool`，池内所有
`beast::tcp_stream` 随之析构并关闭 socket，不会遗留连接。

> 实现注意：Beast 的 `http::response` 默认构造后 `result_int()` 即为 `200`，
> 因此不能用“响应对象复位后 `result_int() == 0`”判断是否收到响应，
> 这也是改用 `parser_->got_some()` 的原因。

重试判定已抽为 `src/stale_retry_policy.h` 中的纯函数 `detail::shouldRetryOnStale()`，
由 `tests/test_stale_retry_policy.cpp` 覆盖全部组合（EOF / RST / 新建连接 / 已重试 /
部分响应 / operation_aborted / 无错误等），可离线运行。

**验证**（`examples/beast_http_demo.cpp` + `examples/http_test_server.py` 实测结果）：

```
[PASS] 3 次顺序请求未新建 TCP 连接 | accepted: 1 -> 1
[PASS] 关闭池后每个请求新建连接     | accepted: 2 -> 5
[PASS] Connection: close 之后的下一个请求正常
[PASS] 陈旧连接自动换新连接重试成功 | accepted: 6 -> 7
[PASS] 超时取消在途请求             | elapsed=201ms error=read failed: Operation canceled
[PASS] shutdown() 后池内连接随关闭释放
```

---

## 9. 错误处理

`HttpResponse::error` 可能的取值：

| 场景 | error 值 |
|---|---|
| DNS 解析失败 | `"resolve failed: <系统消息>"` |
| TCP 连接失败 | `"connect failed: Connection refused"` |
| 连接超时 | `"connect failed: Operation canceled"` |
| 发送失败 | `"write failed: ..."` |
| 接收失败 | `"read failed: ..."` |
| 对端关闭连接（未响应） | `"read failed: connection closed"` |
| 主动 shutdown | `"cancelled by shutdown"` |

> `HttpResponse::error` **非空即视为失败**，此时 `status_code = 0`。

---

## 10. 依赖范围（最小化）

### 10.1 自带 Boost 头文件子集

完整 Boost 头文件约 **174MB**，本模块实际只需要其中 **14MB**（1586 个文件），
已裁剪并放在 `third_party/boost/`，构建时**无需安装系统 Boost**。

| 项目 | 说明 |
|---|---|
| 版本 | Boost 1.85.0 |
| 路径 | `boost_asio_http_module/third_party/boost/` |
| 大小 | ~14MB（完整 Boost 头文件约 174MB） |
| 许可证 | Boost Software License 1.0（见 `LICENSE_1_0.txt`） |

组成方式：

| 内容 | 拷贝方式 | 原因 |
|---|---|---|
| `boost/asio` | 整目录 | 保留各平台实现（epoll / kqueue / IOCP）与配置分支，保证 Linux 可编译 |
| `boost/beast` | 整目录 | 同上，避免遗漏平台相关头 |
| `boost/system` | 整目录 | error_code 类型定义 |
| `boost/config` | 整目录 | 平台/编译器探测头（`platform/linux.hpp`、`compiler/gcc.hpp` 等） |
| 其余（type_traits / mpl / preprocessor / intrusive / date_time / smart_ptr / mp11 / core / numeric / move / container_hash / optional / describe / utility / io / align / static_string / logic 等） | 按实际 include 闭包精确拷贝 | 仅保留真正被引用的头文件 |

其余依赖：

| 依赖 | 类型 | 是否需要编译 |
|---|---|---|
| Boost.Asio / Beast / System | header-only | 否 |
| Threads (pthread) | 系统库 | 链接 |
| librt | Linux 系统库 | 链接 |

**不需要**：`boost_thread` / `boost_context` / `boost_fiber` / `boost_regex` 等。

> APNs 客户端（第 12 节）是可选模块，额外需要 OpenSSL；
> nghttp2 已随模块内置（`third_party/nghttp2`）。
> HTTP/1.1 客户端本身不依赖它们，构建时找不到会自动跳过 APNs 目标。

### 10.2 CMake 查找顺序

```cmake
# 1. 优先：模块自带子集
if(EXISTS third_party/boost/boost/asio.hpp)
    use third_party/boost
# 2. 回退：系统 Boost（>= 1.70）
else()
    find_package(Boost 1.70 QUIET CONFIG)
    find_package(Boost 1.70 QUIET)   # CONFIG 失败时回退 MODULE
endif()
```

自带子集存在时不会调用 `find_package(Boost)`，也不链接任何 Boost 编译库；
根工程 `CMakeLists.txt` 同样据此决定是否 `add_subdirectory(boost_asio_http_module)`。

### 10.3 更新自带子集

升级 Boost 或修改代码后，用编译器依赖扫描重新生成闭包：

```bash
BOOST_SRC=/path/to/boost/include
clang++ -std=c++14 \
    -Iboost_asio_http_module/include -I$BOOST_SRC \
    -M -c boost_asio_http_module/src/boost_http_client.cpp \
  | tr ' ' '\n' | grep "^$BOOST_SRC/boost/" | sort -u > boost_deps.txt

# 整目录拷贝 asio / beast / system / config，其余按清单精确拷贝
sed "s|^$BOOST_SRC/||" boost_deps.txt > boost_rel.txt
rsync -a --files-from=boost_rel.txt $BOOST_SRC/ \
    boost_asio_http_module/third_party/boost/
```

---

## 11. 示例：完整 POST 请求

完整示例见 [`examples/beast_http_demo.cpp`](file:///Users/kl-im/Documents/hugo/code/hiredist-cluster/boost_asio_http_module/examples/beast_http_demo.cpp)。

```cpp
#include "boost_http_client.h"
#include <condition_variable>
#include <mutex>

using hiredist::beast_http::HttpClient;
using hiredist::beast_http::HttpRequest;
using hiredist::beast_http::HttpResponse;

int main() {
    HttpClient client;
    client.init();

    std::mutex m;
    std::condition_variable cv;
    bool done = false;

    HttpRequest req;
    req.method  = "POST";
    req.host    = "httpbin.org";
    req.port    = "80";
    req.target  = "/post";
    req.body    = R"({"name":"hiredist","async":true})";
    req.timeout_ms = 10000;
    req.headers.emplace_back("Content-Type", "application/json");

    client.request(req, [&](const HttpResponse& r) {
        {
            std::lock_guard<std::mutex> lk(m);
            done = true;
        }
        cv.notify_one();

        if (!r.error.empty())
            std::printf("[ERROR] %s\n", r.error.c_str());
        else
            std::printf("[OK] status=%d\n  body=%s\n",
                        r.status_code, r.body.c_str());
    });

    // 等待回调
    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&done] { return done; });
    }

    client.shutdown();
    return 0;
}
```

### 使用便捷接口

```cpp
// GET
client.get("http://example.com/api", callback);

// POST
client.post("http://example.com/api",
            R"({"key":"value"})",
            callback);
```

### 本地自测：demo + 测试服务端

`examples/beast_http_demo.cpp` 覆盖全部对外接口（15 组用例，输出 `[PASS]/[FAIL]` 到
stdout，客户端日志输出到 stderr）。配套的 `examples/http_test_server.py` 提供
keep-alive / close / stale / slow / 404 / stats 等行为：

```bash
# 1. 启动测试服务端（默认 8080，可指定端口）
python3 examples/http_test_server.py 8080

# 2. 另开终端运行 demo（默认 127.0.0.1:8080）
./build_beast/beast_http_demo 127.0.0.1 8080

# 只看客户端日志
./build_beast/beast_http_demo 127.0.0.1 8080 2> client.log
```

服务端端点：

| 端点 | 行为 |
|---|---|
| `GET /` | 返回 `ok` |
| `POST /echo` | 回显请求体 |
| `GET /close` | 响应带 `Connection: close`，随后断开 |
| `GET /stale` | 声称 keep-alive 但响应后断开，用于触发陈旧连接重试 |
| `GET /slow` | 延迟 500ms，用于验证 `timeout_ms` |
| `GET /status/404` | 返回 404 |
| `GET /stats` | 返回 `accepted=N requests=M`，用于断言连接是否复用 |

demo 的 15 组用例依次为：生命周期与日志开关、`setPoolConfig`、`request`(GET)、
`request`(POST+自定义头)、`get()/post()`、连接池复用、关闭池、`Connection: close`、
陈旧重试、超时、404、`pendingCount`、连接失败、`shutdown` 幂等、重新 `init()`。

---

## 12. APNs 推送（HTTP/2 over TLS）

APNs 强制 HTTP/2 + TLS，Beast 不支持 HTTP/2，因此单独提供 `ApnsClient`：

- 底层 TCP/TLS I/O：模块内共享传输层 `HttpTransport`（从 `boost_http_client`
  模块抽出，负责连接、TLS、SNI、证书校验、ALPN、超时与原始字节流）
- HTTP/2 协议引擎：`nghttp2`（内置动态库，帧层、HPACK、多路复用、流控）
- JWT（ES256）：OpenSSL，签名格式自动从 DER 转为 APNs 要求的 64 字节 `r || s`
- 同一 `ApnsClient` 的一条 TLS 连接可并发发送多个推送，无需按 token 建连
- HTTP/2 的请求/响应模型由 `ApnsClient` 自己维护；`boost_http_client` 的
  HTTP/1.1 消息模型不参与 APNs（仅复用 I/O 能力）

### 12.1 依赖与构建

| 依赖 | 用途 | 获取方式 |
|---|---|---|
| OpenSSL | TLS、ES256 签名 | 系统包管理器 / Homebrew |
| nghttp2 | HTTP/2 协议引擎 | **已内置** `third_party/nghttp2`（macOS + Linux 动态库） |

内置库布局：

```
third_party/nghttp2/
├── include/nghttp2/                 # 1.65.0 头文件
├── lib/
│   ├── libnghttp2.14.dylib          # macOS arm64（install_name = @rpath）
│   ├── libnghttp2.a                 # macOS 静态回退
│   └── linux/
│       ├── x86_64/libnghttp2.so.14  # Linux x86_64（1.52.0，GLIBC ≥ 2.17）
│       └── aarch64/libnghttp2.so.14 # Linux aarch64（1.52.0，GLIBC ≥ 2.17）
└── COPYING
```

CMake 的自动选择顺序：

1. **macOS arm64**：`libnghttp2.14.dylib`（不存在时用 `libnghttp2.a`）；
2. **Linux x86_64 / aarch64**：按 `CMAKE_SYSTEM_PROCESSOR` 选择
   `lib/linux/<arch>/libnghttp2.so.14`，构建时加入 `$ORIGIN` 相对 rpath；
3. **其他情况**（Intel Mac、其他架构、musl）：回退系统 nghttp2
   （`apt install libnghttp2-dev` / `brew install libnghttp2`）。

Linux 使用内置 `.so` 时要求目标系统为 **glibc ≥ 2.17**（Debian 8+/CentOS 7+
及以上）。Alpine 等 musl 发行版不兼容，请关闭内置库使用系统版本：

```bash
cmake -S . -B build -DHIREDIST_USE_BUNDLED_NGHTTP2=OFF
```

系统路径非标准时可用环境变量指定（仅回退分支生效）：

```bash
export HIREDIST_NGHTTP2_ROOT=/path/to/nghttp2
cmake -S . -B build
```

#### 动态库分发

CMake 已内置安装规则，`cmake --install` 会生成可直接整体搬移的目录：

```bash
cmake -S . -B build
cmake --build build -j
cmake --install build --prefix dist
```

```
dist/
├── bin/apns_demo
├── lib/
│   ├── libnghttp2.14.dylib      # macOS；Linux 下为 libnghttp2.so.14
│   ├── libhiredist_beast_http.a
│   ├── libhiredist_http_transport.a
│   ├── libhiredist_apns.a
│   └── libhiredist_apns_jwt.a
├── include/hiredist/beast_http/ # 公开头文件
└── licenses/COPYING             # nghttp2 许可证
```

- macOS 安装后 `INSTALL_RPATH = @executable_path/../lib`，
  Linux 为 `$ORIGIN/../lib`，`dist/` 可整体复制到任意路径运行；
- 构建目录中的 `bin/apns_demo` 同时带有绝对 rpath 和相对 rpath，
  移动 `bin/` 时只要保持 `third_party/nghttp2` 的相对位置即可；
- 若使用静态回退或系统 nghttp2，安装产物不包含内置动态库；
- **OpenSSL 仍是外部运行时依赖**（`libssl.3.dylib` / `libcrypto.3.dylib`），
  目标机器需安装 OpenSSL 3；如需完全自包含，可在安装后把 OpenSSL 动态库
  一并拷入 `lib/` 并用 `install_name_tool -change` 修正引用。

产物：`libhiredist_http_transport.a`、`libhiredist_apns.a`、
`libhiredist_apns_jwt.a`、`apns_demo`、`apns_jwt_tests`。

`HttpTransport` 可独立复用（不绑定 APNs）：

```cpp
#include "http_transport.h"

hiredist::beast_http::TransportOptions opts;
opts.alpn = "h2";               // 需要 ALPN 时填写
opts.connect_timeout_ms = 3000;

hiredist::beast_http::HttpTransport transport(ioc);
transport.asyncConnect(host, port, opts,
    [&](const boost::system::error_code& ec) {
        if (ec) return;
        if (transport.negotiatedProtocol() != "h2") return;
        // transport.asyncReadSome(buffer, handler);
        // transport.asyncWrite(buffer, handler);
    });
```

### 12.2 使用示例

```cpp
#include "apns_client.h"

using namespace hiredist::apns;

ApnsConfig cfg;
cfg.team_id = "TEAM123456";
cfg.key_id = "ABC123DEFG";
cfg.private_key_pem = readFile("AuthKey_ABC123DEFG.p8");  // .p8 内容
cfg.topic = "com.example.app";
// 沙箱：cfg.host = "api.sandbox.push.apple.com";

ApnsClient client;
client.init(cfg);

ApnsNotification note;
note.device_token = "a1b2c3...";
note.payload = R"({"aps":{"alert":"hello","sound":"default"}})";
note.push_type = "alert";
note.priority = "10";

client.send(note, [](const ApnsResponse& r) {
    if (r.ok()) {
        // 成功：r.apns_id 为 APNs 生成的推送 ID
    } else if (r.retryable()) {
        // 传输错误 / 429 / 5xx，可退避后重试
    } else {
        // 业务错误：r.status + r.reason（如 BadDeviceToken、Unregistered）
    }
});

client.shutdown();
```

- `send()` 线程安全，可从任意线程调用；回调在客户端内部 IO 线程执行。
- 多次 `send()` 会自动复用同一条连接，按 stream 并发（受
  `SETTINGS_MAX_CONCURRENT_STREAMS` 限制），不会为每个 token 新建连接。
- 回调运行在内部 IO 线程，**不要在其中执行阻塞操作**；回调里可以再次调用 `send()`。

#### 示例 2：批量推送（复用同一条连接）

```cpp
#include <cstdio>
#include <string>
#include <vector>

std::vector<std::string> tokens = loadTokens();   // 从数据库/文件读取

for (std::size_t i = 0; i < tokens.size(); ++i) {
    ApnsNotification note;
    note.device_token = tokens[i];
    note.payload = R"({"aps":{"alert":"batch push"}})";

    client.send(note, [token = tokens[i]](const ApnsResponse& r) {
        if (!r.ok()) {
            std::printf("token=%s status=%d reason=%s error=%s\n",
                        token.c_str(), r.status, r.reason.c_str(),
                        r.error.c_str());
        }
    });
}
// 所有推送共享同一条 TLS 连接，无需为每个 token 建连
```

#### 示例 3：根据响应决定重试与 token 清理

```cpp
void pushWithRetry(ApnsClient& client, ApnsNotification note, int retries) {
    client.send(note, [&client, note, retries](const ApnsResponse& r) {
        if (r.ok()) {
            return;   // 成功
        }

        if (!r.retryable()) {
            // 业务错误：失效 token 应从设备表清理，不要重试
            if (r.reason == "BadDeviceToken" || r.reason == "Unregistered") {
                removeDeviceToken(note.device_token);
            }
            return;
        }

        if (retries > 0) {
            // 传输错误 / 429 / 5xx：退避后重试（示例省略等待）
            pushWithRetry(client, note, retries - 1);
        }
    });
}
```

> 生产环境建议对 429/5xx 做指数退避；回调里不要 `sleep`，可把重试任务投递到业务线程池。

#### 示例 4：同步封装（命令行 / 批量脚本）

```cpp
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

struct SyncResult {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    ApnsResponse resp;
};

ApnsResponse sendSync(ApnsClient& client, const ApnsNotification& note,
                      int wait_ms = 10000) {
    std::shared_ptr<SyncResult> result = std::make_shared<SyncResult>();

    const bool submitted = client.send(note, [result](const ApnsResponse& r) {
        std::lock_guard<std::mutex> lk(result->m);
        result->resp = r;
        result->done = true;
        result->cv.notify_all();
    });
    if (!submitted) {
        ApnsResponse e;
        e.error = "client not running";
        return e;
    }

    std::unique_lock<std::mutex> lk(result->m);
    if (!result->cv.wait_for(lk, std::chrono::milliseconds(wait_ms),
                             [&] { return result->done; })) {
        ApnsResponse e;
        e.error = "wait timeout";
        return e;
    }
    return result->resp;
}

// 用法
ApnsNotification note;
note.device_token = "a1b2c3...";
note.payload = R"({"aps":{"alert":"sync push"}})";
ApnsResponse resp = sendSync(client, note);
if (!resp.ok()) {
    std::printf("push failed: status=%d reason=%s error=%s\n",
                resp.status, resp.reason.c_str(), resp.error.c_str());
}
```

#### 示例 5：自定义推送头（优先级 / 过期 / 合并 / 自定义 ID）

```cpp
#include <ctime>

ApnsNotification note;
note.device_token = "a1b2c3...";
note.payload = R"({"aps":{"content-available":1}})";
note.push_type = "background";         // alert / background / voip ...
note.priority = "5";                   // 10 立即，5 节能
note.expiration = std::time(nullptr) + 3600;   // 1 小时后过期
note.collapse_id = "chat-42";          // 同 collapse-id 的旧通知被替换
note.apns_id = "7f2c1a9e-...";         // 可选，自定义推送 ID
note.timeout_ms = 3000;                // 覆盖 cfg.request_timeout_ms
```

#### 示例 6：只生成 JWT（不发送推送）

```cpp
#include "apns_jwt.h"
#include <ctime>

std::string error;
std::string jwt = hiredist::apns::createApnsJwt(
    "TEAM123456", "ABC123DEFG", p8_pem, std::time(nullptr), &error);
if (jwt.empty()) {
    std::printf("jwt failed: %s\n", error.c_str());
}
// 可用于自建 HTTP/2 客户端，或放到 authorization: bearer <jwt>
```

#### 示例 7：沙箱环境与超时配置

```cpp
ApnsConfig cfg;
cfg.team_id = "TEAM123456";
cfg.key_id = "ABC123DEFG";
cfg.private_key_pem = p8_pem;
cfg.topic = "com.example.app";

// 沙箱（TestFlight / 开发环境）
cfg.host = "api.sandbox.push.apple.com";
cfg.port = "443";

cfg.connect_timeout_ms = 3000;   // TCP + TLS 建连超时
cfg.request_timeout_ms = 5000;   // 单条推送默认超时
// cfg.verify_peer = false;      // 仅本地自签证书调试时可关闭，生产必须为 true
```

### 12.3 响应处理

| 情况 | `status` | `error` | `reason` | 建议 |
|---|---|---|---|---|
| 成功 | 200 | 空 | 空 | 记录 `apns_id` |
| Token 无效 | 400 | 空 | `BadDeviceToken` | 清理 token，不重试 |
| Token 已注销 | 410 | 空 | `Unregistered` | 清理 token，不重试 |
| 限流 | 429 | 空 | `TooManyRequests` | 退避后重试 |
| 服务端错误 | 500/503 | 空 | `InternalServerError` / `ServiceUnavailable` | 退避后重试 |
| 连接/协议失败 | 0 | 非空 | 空 | 可重试（`retryable()` 为 true） |

`ApnsResponse::ok()` 表示 `status == 200` 且无传输错误；
`retryable()` 覆盖传输错误、429 和 5xx。

### 12.4 JWT 生成

`apns_jwt.h` 提供独立的 token 生成接口：

```cpp
std::string jwt = hiredist::apns::createApnsJwt(
    team_id, key_id, p8_pem, std::time(nullptr), &error);
```

- 算法固定 `ES256`（ECDSA P-256 + SHA-256），header 为
  `{"alg":"ES256","kid":"..."}`，payload 为 `{"iss":"...","iat":...}`。
- **关键转换**：OpenSSL 的 ECDSA 输出是 DER（约 70-72 字节），APNs 要求
  固定 64 字节 `r(32) || s(32)`，内部通过 `d2i_ECDSA_SIG` + `BN_bn2binpad` 转换。
- `ApnsClient` 内部缓存 token，超过 50 分钟自动重新生成（APNs 要求 1 小时内有效）。

### 12.5 测试与示例

```bash
# JWT 单元测试（本地生成 P-256 密钥，验证 DER->raw 与验签）
./build_beast/apns_jwt_tests

# 真实推送（需要 .p8、Team ID、Key ID、Bundle ID 与 device token）
APNS_TEAM_ID=... APNS_KEY_ID=... APNS_P8_FILE=AuthKey_XXX.p8 \
APNS_TOPIC=com.example.app ./build_beast/apns_demo <device-token> [more...]
```

沙箱环境加 `APNS_SANDBOX=1`。

### 12.6 当前限制

- 仅支持 token 认证（.p8），未实现证书认证；
- 不支持 APNs 的 JWT token 吊销接口；
- 连接断开后仅回调错误，不自动重连重发（需要调用方按 `retryable()` 决定）。
- 响应体上限 64KB，APNs 错误响应远小于该值。

---

## 13. 限制与扩展

### 当前限制

1. **HTTP/1.1 客户端仅支持明文**：未集成 TLS；HTTPS 需引入 `boost::asio::ssl` + OpenSSL
   （APNs 模块已在内部单独使用 TLS，见第 12 节）
2. **连接池无主动健康探测**：不发送 PING 校验空闲连接，仅靠请求时的 stale 重试兜底
3. **重试范围有限**：仅对复用连接、且未收到任何响应字节的失败重试一次；普通请求失败不重试
4. **无流式响应**：响应体一次性读入内存，不适合超大响应

### 扩展方向

- **HTTPS 支持**：将 `beast::tcp_stream` 替换为 `beast::ssl_stream<beast::tcp_stream>`，链接 OpenSSL
- **连接池健康探测**：空闲超时前主动探测（如 `MSG_PEEK` 判断对端是否已关闭），减少一次重试开销
- **请求级重试策略**：对幂等请求（GET/PUT/DELETE）配置失败重试次数与退避
- **流式 API**：使用 `http::async_read_some` 分片读取，支持边读边处理

---

## 附录 A：常见问题

**Q: 回调一直不触发？**
A: 检查 `isRunning()` 是否为 `true`。若客户端已 `shutdown()`，`request()` 会静默丢弃请求。

**Q: `shutdown()` 卡住不返回？**
A: 确保没有在回调中调用 `shutdown()`（会死锁）。所有 in-flight 请求的回调会在 `shutdown()` 中通过 `io_context.stop()` 收敛。

**Q: 超时后回调收到 `Operation canceled` 是正常的吗？**
A: 是的。`steady_timer` 到期后调用 `socket.cancel()`，所有在途 IO 操作以 `operation_canceled` 错误完成。

**Q: 可以同时发起多个请求吗？**
A: 可以。每个请求有独立的 `RequestSession`，互不影响。所有请求串行在同一 strand 上执行。

**Q: 如何关闭连接复用？**
A: 调用 `setPoolConfig` 并将 `enabled` 置为 `false`，此后每个请求新建连接、响应后关闭（等价于旧行为）。

---

*文档生成日期：2026-11-12（2026-11-16 更新：连接池）*
