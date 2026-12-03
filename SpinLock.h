//
// Created by jacob on 2026/4/18.
//

#ifndef AKN_LOCK_SPINLOCK_H
#define AKN_LOCK_SPINLOCK_H

#include <atomic>
#include <cstdint>

//
// 可移植的 yield 钩子。
// 宿主环境下用 std::this_thread::yield() 把时间片交还给调度器；
// freestanding（内核 / 裸机）环境下没有 <thread>，退化为继续执行 CPU 暂停提示。
// 你可以在包含本头文件之前定义 AKN_SPIN_YIELD() 来接入自己的调度器，例如:
//     #define AKN_SPIN_YIELD() my_kernel::scheduler::yield()
//
#if !defined(AKN_SPIN_YIELD)
#  if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#    include <thread>
#    define AKN_SPIN_YIELD() (::std::this_thread::yield())
#  else
#    define AKN_SPIN_YIELD() (::akn::detail::cpu_relax())
#  endif
#endif

// 典型 cacheline 大小。用于 PaddedSpinLock 消除伪共享(false sharing)。
#if !defined(AKN_CACHELINE_SIZE)
#  define AKN_CACHELINE_SIZE 64
#endif

namespace akn {

namespace detail {
    /*
     * cpu_relax - 向 CPU 发出"我在忙等"的提示。
     *
     * 作用不是"睡一会儿"，而是:
     *   1. x86: PAUSE 会提示流水线这是一个 spin-wait，避免退出循环时的
     *      memory-order violation 导致的几十周期流水线清空；同时降低功耗，
     *      并让同一物理核上的另一个 SMT 线程拿到发射槽。
     *   2. ARM: YIELD 是给 SMT/虚拟化层的调度提示。
     *   3. 其他架构: 退化为一个纯编译期屏障，至少阻止编译器把循环优化掉。
     *
     * 用 __builtin_ia32_pause() 而不是 <immintrin.h>，避免为了一条指令
     * 拉进整个 intrinsics 头文件（freestanding 下通常不可用）。
     */
    inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        __asm__ __volatile__("yield" ::: "memory");
#else
        // 没有暂停指令可用：至少放一个编译期屏障，防止循环被优化掉。
        std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
    }
} // namespace detail

    /*
     * akn::SpinLock - 极简自旋锁 (参考 folly::MicroSpinLock 实现)
     *
     * 轻量，实例只占 1 字节；内部采用 TTAS 模式与自适应分段退避。
     * 无内核态切换开销；但在高冲突或长临界区下，会因繁忙等待严重浪费CPU吞吐量。
     * 仅适用于临界区极短（纳秒），且保证单点并发冲突极低的底层结构。
     * 常规多线程同步及高频争抢的全局队列，请默认使用 std::mutex。
     *
     * ---- 线程安全保证 ----
     *   * lock() / try_lock() / unlock() 可从任意线程并发调用。
     *   * unlock() 只能由当前持有者调用（本锁不记录 owner，不可递归；
     *     同一线程重复 lock() 会死锁）。
     *   * 内存序: try_lock() 成功时为 acquire，unlock() 为 release，
     *     因此临界区内的写入对下一个获得锁的线程可见（happens-before）。
     *   * 构造是常量初始化(constexpr)的，静态存储期实例在任何动态初始化
     *     之前即处于 FREE 状态，不存在静态初始化顺序竞争。
     *   * 不可拷贝、不可移动（移动一个正在被别的线程争抢的锁没有意义）。
     *
     * ---- 相对旧版本的修正 ----
     *   1. 原来用 `uint8_t _lock` + reinterpret_cast 成 std::atomic<uint8_t>*。
     *      这是严格别名(strict aliasing)违例，也不保证 atomic 的对齐要求，
     *      是未定义行为 —— 在 -O2 下编译器完全可以把普通 uint8_t 的读写
     *      缓存进寄存器。现在直接把成员声明为 std::atomic<uint8_t>，
     *      sizeof 仍然是 1（见下方 static_assert）。
     *   2. 原来 _lock 没有初始化器，默认构造出来的锁状态是垃圾值，
     *      有 50% 概率一上来就是 LOCKED。现在默认为 FREE。
     *   3. 原来用了 `u_int8_t`（BSD/glibc 的非标准 typedef），freestanding
     *      下不存在。改为标准的 uint8_t。
     *   4. atom_cast() / _exchange() 原本是 public 的，任何人都能绕过协议
     *      直接改锁状态。现已移除。
     *   5. 退避到 yield 阶段后不再把计数器清零（否则会无限重做 fast spin，
     *      在长临界区下持续烧 CPU）；现在进入 yield 阶段后就留在那里。
     */
    class SpinLock {
    public:
        constexpr SpinLock() noexcept = default;

        SpinLock(const SpinLock&)            = delete;
        SpinLock& operator=(const SpinLock&) = delete;
        SpinLock(SpinLock&&)                 = delete;
        SpinLock& operator=(SpinLock&&)      = delete;

        // 退避阶段的阈值（单位: 循环次数）
        static constexpr uint32_t FAST_ITERATION = 5;    // 纯读自旋
        static constexpr uint32_t MID_ITERATION  = 20;   // 1 次 pause
        static constexpr uint32_t SLOW_ITERATION = 3000; // 10 次 pause
        // >= SLOW_ITERATION 之后: 交还时间片

        // 自适应分段退避 + TTAS
        void lock() noexcept {
            // 快路径: 无争抢时就是一条 lock xchg，不进任何循环。
            if (try_lock()) {
                return;
            }
            for (;;) {
                uint32_t spin_count = 0;
                // Test-and-Test-And-Set: 先用 relaxed load 只读地等，
                // 让 cacheline 停在 Shared 态。如果直接循环做 exchange，
                // 每个等待者都会把 cacheline 抢成 Exclusive，
                // 在 N 个核上争抢会产生 O(N^2) 的一致性流量。
                while (_lock.load(std::memory_order_relaxed) == LOCKED) {
                    if (spin_count < FAST_ITERATION) {
                        // fast spin: 只自旋，什么都不做，期望几纳秒内拿到
                    }
                    else if (spin_count < FAST_ITERATION + MID_ITERATION) {
                        detail::cpu_relax();
                    }
                    else if (spin_count < SLOW_ITERATION) {
                        for (uint32_t i = 0; i < 10; ++i) {
                            detail::cpu_relax();
                        }
                    }
                    else {
                        // 三种自旋后都拿不到：临界区显然不短，交还时间片。
                        // 注意不重置 spin_count —— 一旦判定为"长等待"，
                        // 就一直走 yield，不要再回去烧 CPU 做 fast spin。
                        AKN_SPIN_YIELD();
                        continue;
                    }
                    ++spin_count;
                }
                // 看起来空闲了，真正去抢。抢不到就回到只读自旋。
                if (try_lock()) {
                    return;
                }
            }
        }

        // 成功时带 acquire 语义：之后对共享数据的读能看到上一个持有者的写。
        bool try_lock() noexcept {
            return _lock.exchange(LOCKED, std::memory_order_acquire) == FREE;
        }

        // release 语义：临界区内的所有写入在这之前完成并对外可见。
        void unlock() noexcept {
            _lock.store(FREE, std::memory_order_release);
        }

        /*
         * 仅用于断言 / 诊断。
         * 不要用它做"先查后抢"——返回 false 的下一纳秒锁就可能被别人拿走。
         */
        [[nodiscard]] bool is_locked() const noexcept {
            return _lock.load(std::memory_order_relaxed) == LOCKED;
        }

    private:
        enum : uint8_t { FREE = 0, LOCKED = 1 };
        std::atomic<uint8_t> _lock{FREE}; // 1

        static_assert(sizeof(std::atomic<uint8_t>) == 1,
                      "akn::SpinLock 的卖点就是只占 1 字节");
        static_assert(std::atomic<uint8_t>::is_always_lock_free,
                      "本平台上 atomic<uint8_t> 需要锁实现，SpinLock 无意义");
    };

    static_assert(sizeof(SpinLock) == 1, "SpinLock 必须是 1 字节");

    /*
     * akn::SpinLockGuard - RAII 守卫。
     *
     * 手写 lock()/unlock() 在提前 return 或抛异常时会漏掉 unlock，
     * 导致全进程死锁。临界区请一律用守卫。
     * （SpinLock 满足标准 Lockable 概念，所以 std::lock_guard<akn::SpinLock>
     *   同样可用；这里提供一个不依赖 <mutex> 的版本，方便 freestanding。）
     */
    class SpinLockGuard {
    public:
        explicit SpinLockGuard(SpinLock& lock) noexcept : _lock(lock) {
            _lock.lock();
        }
        ~SpinLockGuard() noexcept { _lock.unlock(); }

        SpinLockGuard(const SpinLockGuard&)            = delete;
        SpinLockGuard& operator=(const SpinLockGuard&) = delete;
        SpinLockGuard(SpinLockGuard&&)                 = delete;
        SpinLockGuard& operator=(SpinLockGuard&&)      = delete;

    private:
        SpinLock& _lock;
    };

    /*
     * akn::PaddedSpinLock - 独占一整条 cacheline 的自旋锁。
     *
     * 为什么需要它: SpinLock 只有 1 字节，很容易和它保护的数据、
     * 或者和"另一把锁"落在同一条 cacheline 上。那样即使两个线程
     * 争的是两把不同的锁，也会因为伪共享(false sharing)互相把
     * cacheline 来回弹，性能可能比用一把锁还差。
     *
     * 规则: 锁数组、或者每个分片(shard)一把锁的结构，用 PaddedSpinLock；
     *       单个对象内部的一把锁（反正要和数据一起访问），用 SpinLock。
     */
    struct alignas(AKN_CACHELINE_SIZE) PaddedSpinLock {
        SpinLock lock;
    private:
        char _pad[AKN_CACHELINE_SIZE - sizeof(SpinLock)]{};
    };

    static_assert(sizeof(PaddedSpinLock) == AKN_CACHELINE_SIZE,
                  "PaddedSpinLock 必须正好占一条 cacheline");

} // namespace akn

#endif //AKN_LOCK_SPINLOCK_H
