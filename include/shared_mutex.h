// 读写锁（C++14 可用的 std::shared_mutex 替代品）
//
// 背景：boost::shared_mutex 在 POSIX 平台依赖 Boost.Thread 编译库
//       （libboost_thread），与工程“只内嵌 Asio/Beast 头文件子集、
//       不引入额外编译库”的约束冲突。
//       本头文件用系统原语实现同等的读写锁语义，无需任何额外依赖：
//         - POSIX：pthread_rwlock_t
//         - Windows：SRWLOCK
//
// 用法与 std::shared_mutex 一致：
//   SharedMutex mtx;
//   { WriteLockGuard w(mtx); /* 独占写 */ }
//   { ReadLockGuard  r(mtx); /* 共享读 */ }
//
// 也可与标准 RAII 模板配合（SharedMutex 满足 Lockable）：
//   std::lock_guard<SharedMutex>  w(mtx);
//   std::unique_lock<SharedMutex> u(mtx);
#ifndef HIREDIST_BEAST_HTTP_SHARED_MUTEX_H
#define HIREDIST_BEAST_HTTP_SHARED_MUTEX_H

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace hiredist {
namespace beast_http {

// 读写锁：多个读者可同时持有，写者独占
class SharedMutex {
public:
    SharedMutex() {
#if defined(_WIN32)
        InitializeSRWLock(&rw_);
#else
        pthread_rwlock_init(&rw_, nullptr);
#endif
    }

    ~SharedMutex() {
#if !defined(_WIN32)
        pthread_rwlock_destroy(&rw_);
#endif
    }

    SharedMutex(const SharedMutex&) = delete;
    SharedMutex& operator=(const SharedMutex&) = delete;

    // 独占（写）锁
    void lock() {
#if defined(_WIN32)
        AcquireSRWLockExclusive(&rw_);
#else
        pthread_rwlock_wrlock(&rw_);
#endif
    }

    bool try_lock() {
#if defined(_WIN32)
        return TryAcquireSRWLockExclusive(&rw_) != 0;
#else
        return pthread_rwlock_trywrlock(&rw_) == 0;
#endif
    }

    void unlock() {
#if defined(_WIN32)
        ReleaseSRWLockExclusive(&rw_);
#else
        pthread_rwlock_unlock(&rw_);
#endif
    }

    // 共享（读）锁
    void lock_shared() {
#if defined(_WIN32)
        AcquireSRWLockShared(&rw_);
#else
        pthread_rwlock_rdlock(&rw_);
#endif
    }

    bool try_lock_shared() {
#if defined(_WIN32)
        return TryAcquireSRWLockShared(&rw_) != 0;
#else
        return pthread_rwlock_tryrdlock(&rw_) == 0;
#endif
    }

    void unlock_shared() {
#if defined(_WIN32)
        ReleaseSRWLockShared(&rw_);
#else
        pthread_rwlock_unlock(&rw_);
#endif
    }

private:
#if defined(_WIN32)
    SRWLOCK rw_;
#else
    pthread_rwlock_t rw_;
#endif
};

// 写锁 RAII：构造加锁，析构解锁
class WriteLockGuard {
public:
    explicit WriteLockGuard(SharedMutex& mtx) : mtx_(&mtx) { mtx_->lock(); }
    ~WriteLockGuard() { mtx_->unlock(); }

    WriteLockGuard(const WriteLockGuard&) = delete;
    WriteLockGuard& operator=(const WriteLockGuard&) = delete;

private:
    SharedMutex* mtx_;
};

// 读锁 RAII：构造加共享锁，析构解锁
class ReadLockGuard {
public:
    explicit ReadLockGuard(SharedMutex& mtx) : mtx_(&mtx) { mtx_->lock_shared(); }
    ~ReadLockGuard() { mtx_->unlock_shared(); }

    ReadLockGuard(const ReadLockGuard&) = delete;
    ReadLockGuard& operator=(const ReadLockGuard&) = delete;

private:
    SharedMutex* mtx_;
};

} // namespace beast_http
} // namespace hiredist

#endif // HIREDIST_BEAST_HTTP_SHARED_MUTEX_H
