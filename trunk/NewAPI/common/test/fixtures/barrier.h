// fixtures/barrier.h
#pragma once
//
// 多线程同步屏障（C++20 std::barrier 不可用前的替代）：
//   thread_barrier b(N);
//   b.wait();    // 所有 N 个线程到齐才继续
//
// 简易 join thread（RAII）：
//   join_thread t([]{ ... });
//   // 析构自动 join
//
#include <pthread.h>
#include <cerrno>
#include <cstdio>
#include <utility>
#include <memory>

class thread_barrier {
public:
    explicit thread_barrier(unsigned count) {
        if (::pthread_barrier_init(&b_, nullptr, count) != 0) {
            std::perror("pthread_barrier_init");
        }
    }
    ~thread_barrier() { ::pthread_barrier_destroy(&b_); }
    int wait() { return ::pthread_barrier_wait(&b_); }
private:
    pthread_barrier_t b_;
};

class join_thread {
public:
    join_thread() = default;
    template <class F>
    join_thread(F&& f) {
        auto* pf = new F(std::forward<F>(f));
        ::pthread_create(&t_, nullptr, &trampoline<F>, pf);
    }
    join_thread(const join_thread&) = delete;
    join_thread& operator=(const join_thread&) = delete;
    join_thread(join_thread&& other) noexcept : t_(other.t_), joined_(other.joined_) {
        other.t_ = pthread_t{};
        other.joined_ = true;
    }
    join_thread& operator=(join_thread&& other) noexcept {
        if (this != &other) {
            if (!joined_) join();
            t_ = other.t_; joined_ = other.joined_;
            other.t_ = pthread_t{}; other.joined_ = true;
        }
        return *this;
    }
    ~join_thread() {
        if (!joined_) join();
    }
    void join() {
        if (joined_) return;
        ::pthread_join(t_, nullptr);
        joined_ = true;
    }
    pthread_t native() const { return t_; }
private:
    template <class F>
    static void* trampoline(void* p) {
        std::unique_ptr<F> pf(static_cast<F*>(p));
        (*pf)();
        return nullptr;
    }
    pthread_t t_{};
    bool joined_ = false;
};