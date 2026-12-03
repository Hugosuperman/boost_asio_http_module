// 单元测试：SharedMutex（pthread_rwlock / SRWLOCK 封装的读写锁）
//
//   cmake --build build_beast --target beast_http_shared_mutex_tests
//   ctest --test-dir build_beast --output-on-failure
#include "shared_mutex.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using hiredist::beast_http::ReadLockGuard;
using hiredist::beast_http::SharedMutex;
using hiredist::beast_http::WriteLockGuard;

namespace {

int g_total  = 0;
int g_failed = 0;

void expect(bool actual, bool expected, const std::string& name) {
    ++g_total;
    const bool ok = (actual == expected);
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
}

// 在另一个线程中尝试加锁：POSIX 对“同线程重复加锁”的行为未定义，
// 用独立线程测试才能得到可移植的结论（同时也能验证跨线程互斥）。
template <class Fn>
bool attemptInThread(Fn fn) {
    bool result = false;
    std::thread t([&] { result = fn(); });
    t.join();
    return result;
}

// 1) 写锁互斥：4 线程各自增 20000 次，最后必须是 80000
void testWriteExclusion() {
    SharedMutex mtx;
    long counter = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&mtx, &counter] {
            for (int n = 0; n < 20000; ++n) {
                WriteLockGuard lock(mtx);
                ++counter;
            }
        });
    }
    for (std::size_t i = 0; i < threads.size(); ++i) threads[i].join();
    expect(counter == 80000, true, "write lock is mutually exclusive (80000)");
}

// 2) 读锁并发：4 个读者同时持锁，必须能全部进入临界区
//    （用栅栏等待而不是计时，避免机器负载导致的偶发失败）
void testReaderConcurrency() {
    SharedMutex mtx;
    const int kReaders = 4;
    std::atomic<int> arrived(0);
    std::atomic<int> overlapped(0);
    std::vector<std::thread> threads;
    for (int i = 0; i < kReaders; ++i) {
        threads.emplace_back([&] {
            ReadLockGuard lock(mtx);
            arrived.fetch_add(1);
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (arrived.load() < kReaders &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (arrived.load() >= kReaders) overlapped.fetch_add(1);
            // 等待其余读者也完成判断
            const auto drain =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (overlapped.load() < kReaders &&
                   std::chrono::steady_clock::now() < drain) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    for (std::size_t i = 0; i < threads.size(); ++i) threads[i].join();
    expect(overlapped.load() == kReaders, true,
           "read lock allows concurrent readers");
}

// 3) try_lock / try_lock_shared 的互斥语义
void testTryLock() {
    SharedMutex mtx;
    // try 成功后必须立刻释放，否则会污染后续断言
    auto tryWrite = [&] {
        const bool ok = mtx.try_lock();
        if (ok) mtx.unlock();
        return ok;
    };
    auto tryRead = [&] {
        const bool ok = mtx.try_lock_shared();
        if (ok) mtx.unlock_shared();
        return ok;
    };

    mtx.lock();
    expect(attemptInThread(tryWrite), false,
           "try_lock fails while writer held");
    expect(attemptInThread(tryRead), false,
           "try_lock_shared fails while writer held");
    mtx.unlock();

    mtx.lock_shared();
    expect(attemptInThread(tryWrite), false,
           "try_lock fails while reader held");
    expect(attemptInThread(tryRead), true,
           "try_lock_shared succeeds while reader held");
    mtx.unlock_shared();

    expect(tryWrite(), true, "try_lock succeeds when unlocked");
}

// 4) RAII 守卫：离开作用域后锁必须释放
void testGuards() {
    SharedMutex mtx;
    {
        WriteLockGuard lock(mtx);
        expect(attemptInThread([&] { return mtx.try_lock(); }), false,
               "WriteLockGuard holds exclusive lock");
    }
    expect(mtx.try_lock(), true, "WriteLockGuard releases on destruction");
    mtx.unlock();

    {
        ReadLockGuard lock(mtx);
        expect(attemptInThread([&] { return mtx.try_lock(); }), false,
               "ReadLockGuard holds shared lock");
    }
    expect(mtx.try_lock_shared(), true,
           "ReadLockGuard releases on destruction");
    mtx.unlock_shared();
}

// 5) 与标准 RAII 模板兼容（SharedMutex 满足 Lockable）
void testStdLockable() {
    SharedMutex mtx;
    {
        std::lock_guard<SharedMutex> lock(mtx);
        expect(attemptInThread([&] { return mtx.try_lock(); }), false,
               "std::lock_guard works with SharedMutex");
    }
    expect(mtx.try_lock(), true, "std::lock_guard releases SharedMutex");
    mtx.unlock();
}

} // namespace

int main() {
    testWriteExclusion();
    testReaderConcurrency();
    testTryLock();
    testGuards();
    testStdLockable();

    std::printf("\n%s (passed=%d, failed=%d)\n",
                g_failed == 0 ? "ALL UNIT TESTS PASSED" : "UNIT TESTS FAILED",
                g_total - g_failed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
