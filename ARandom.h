//
// Created by jacob on 2025/9/12.
//

#ifndef AKN_RANDOM_H_
#define AKN_RANDOM_H_

#include <random>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace akn{

/*
 * ---- 线程安全模型 ----
 *
 * 每个线程有自己的 mt19937_64 引擎（thread_local），所以 rand01() /
 * randint() / ... 可以在任意多个线程里并发调用，彼此之间零竞争、零锁。
 *
 * 全局配置（种子 + 是否确定性）是真正被多线程共享的部分，所以它由三个
 * 原子变量 + 一个"世代号(generation)"组成:
 *
 *   init(seed) 把 seed 和 deterministic 标志写进去，最后用 release 语义
 *   把 generation 自增一次。每个线程在取引擎时先用 acquire 读 generation，
 *   发现和自己记住的不一样，就重新播种。
 *
 *   这样做有两个好处:
 *     1. acquire/release 配对保证了"看到新 generation"的线程一定也能看到
 *        新的 seed 值，不会读到半旧半新的配置。
 *     2. init() 能影响**所有**线程，包括那些已经建好引擎的线程 —— 旧版本
 *        的 init() 只重播种了调用者自己的引擎。
 *
 * ---- 旧版本的具体缺陷（已修正）----
 *   1. g_is_deterministic / g_user_seed 是普通的 bool 和 uint64_t。
 *      init() 在一个线程里写它们，而别的线程在 get_thread_seed() 里读它们，
 *      这是数据竞争，是未定义行为（不是"读到旧值"这么温和的事情：
 *      编译器可以把这个 bool 提升到寄存器，或者直接假设它不会变）。
 *      现已全部改为 std::atomic。
 *   2. init() 里 `g_thread_counter = 0` 把线程计数器清零。如果此时还有线程
 *      在跑，它们之后 fetch_add 拿到的序号会和已经存在的线程**重复**，
 *      于是两个线程产生完全相同的随机序列 —— 对蒙特卡洛/采样是灾难性的。
 *      现在线程序号一经分配就固定，永不回收、永不重置。
 *   3. init() 只对调用线程生效；其它已存在的线程仍用旧种子。
 *      现在用 generation 让所有线程都惰性地重新播种。
 *
 * ---- 使用约定 ----
 *   * init() 建议在创建工作线程**之前**、由单个线程调用一次。
 *     并发调用多次 init() 不是未定义行为（全是原子操作），但"哪个种子
 *     最终生效"是不确定的。
 *   * 确定性复现的粒度是"线程序号"：序号 0 的线程总是得到同一条序列。
 *     而哪个 OS 线程拿到序号 0，取决于它们**第一次调用本模块的顺序**。
 *     所以可复现的前提是你的任务划分本身是确定的（例如固定线程数 +
 *     按序号切分数据），而不能依赖 OS 的调度顺序。
 *   * get_engine() 返回的引用是**线程局部**的。不要把它传给别的线程。
 */

namespace detail {
    constexpr uint64_t splitmix64(uint64_t x) noexcept {
        x += 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
    }

    // 全局原子计数器，为每个线程分配一个**永久**的序号，确保每个线程拿到不同的种子。
    // 注意: 绝不重置。重置会让新线程和老线程撞号，从而产生相同的随机流。
    inline std::atomic<uint64_t> g_thread_counter{0};

    // 确定性模式控制 —— 这三个变量被所有线程共享，必须是原子的。
    inline std::atomic<uint64_t> g_user_seed{0};
    inline std::atomic<uint32_t> g_is_deterministic{0};
    // 配置世代号。init() 自增它来"发布"新配置；各线程靠它判断是否需要重播种。
    inline std::atomic<uint64_t> g_generation{0};

    // 本线程的永久序号（第一次调用时分配，之后固定不变）。
    inline uint64_t thread_index() noexcept {
        static thread_local const uint64_t idx =
            g_thread_counter.fetch_add(1, std::memory_order_relaxed);
        return idx;
    }

    // 非确定性模式下的熵源。random_device 本身可能很慢（Linux 上可能读
    // /dev/urandom 或走 RDRAND），所以只在播种时调用，绝不在每次取数时调用。
    inline uint64_t entropy() {
        std::random_device rd;
        uint64_t e = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        return e ^ static_cast<uint64_t>(now);
    }

    // 计算当前线程种子的帮助函数。
    // 调用者必须**先**用 acquire 读过 g_generation，这样这里的 relaxed 读
    // 一定能看到对应那一代的 seed/flag（acquire/release 配对）。
    inline uint64_t compute_thread_seed() {
        const uint64_t idx = thread_index();
        if (g_is_deterministic.load(std::memory_order_relaxed) != 0) {
            const uint64_t seed = g_user_seed.load(std::memory_order_relaxed);
            // 先把序号打散再和种子混合，避免 "seed+0, seed+1, seed+2" 这种
            // 相邻种子在 mt19937 的状态空间里过于接近（相关性流)。
            // 注意这里**不**混入 generation：这样用同一个 seed 再 init() 一次，
            // 各线程会回到完全相同的序列起点，可复现。
            return splitmix64(seed ^ splitmix64(idx + 0x9e3779b97f4a7c15ULL));
        }
        return splitmix64(entropy() ^ splitmix64(idx));
    }

    // 线程局部状态包装器
    struct ThreadRNG {
        std::mt19937_64 engine;
        uint64_t generation;

        ThreadRNG()
            : generation(g_generation.load(std::memory_order_acquire)) {
            engine.seed(compute_thread_seed());
        }
    };

} // namespace detail

// --- API ---

/**
 * @brief 取得**本线程**的随机引擎。
 * @note 返回的引用是线程局部的，禁止跨线程传递/保存。
 */
inline std::mt19937_64& get_engine() {
  static thread_local detail::ThreadRNG t_rng_wrapper;
  // 检查全局配置是否在本线程建好引擎之后变过（即有人调用了 init()）。
  // 这是一条 relaxed/acquire 的原子读，几乎零成本，但让 init() 能作用于所有线程。
  const uint64_t gen = detail::g_generation.load(std::memory_order_acquire);
  if (t_rng_wrapper.generation != gen) {
      t_rng_wrapper.generation = gen;
      t_rng_wrapper.engine.seed(detail::compute_thread_seed());
  }
  return t_rng_wrapper.engine;
}

/**
 * @brief 初始化全局种子，进入确定性模式。
 *
 * 调用后，**所有**线程（已存在的和后续创建的）都会在下一次取随机数时
 * 重新播种，产生确定性的随机序列。
 *
 * @note 建议在创建工作线程之前调用一次。并发调用是安全的（无数据竞争），
 *       但最终生效的种子不确定。
 */
inline void init(uint64_t seed) noexcept {
    detail::g_user_seed.store(seed, std::memory_order_relaxed);
    detail::g_is_deterministic.store(1, std::memory_order_relaxed);
    // release: 保证任何以 acquire 读到新 generation 的线程，
    // 都必然能看到上面两行写入的值。必须放在最后。
    detail::g_generation.fetch_add(1, std::memory_order_release);
}

/**
 * @brief 退出确定性模式，让所有线程重新用熵源播种。
 */
inline void init_nondeterministic() noexcept {
    detail::g_is_deterministic.store(0, std::memory_order_relaxed);
    detail::g_generation.fetch_add(1, std::memory_order_release);
}

/**
 * @brief 返回一个均匀分布的 64 位无符号整数（全 64 位都有效）。
 * @note 这是最快的入口：直接取引擎输出，不经过任何 distribution。
 */
inline uint64_t rand_u64() {
  return get_engine()();
}

/**
 * @brief 返回 [0, 1) 范围内的双精度浮点数
 */
inline double rand01() {
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  return dist(get_engine());
}

/**
 * @brief 返回 [min, max) 范围内的双精度浮点数
 */
inline double randRange(double min, double max) {
  std::uniform_real_distribution<double> dist(min, max);
  return dist(get_engine());
}

/**
 * @brief 返回 [lo, hi] 闭区间内的整数
 * @note lo > hi 时会自动交换；标准库的 uniform_int_distribution 在
 *       lo > hi 时是未定义行为，这里兜住。
 */
inline int randint(int lo, int hi) {
  if (lo > hi) { const int t = lo; lo = hi; hi = t; }
  std::uniform_int_distribution<int> dist(lo, hi);
  return dist(get_engine());
}

/**
 * @brief 伯努利，以概率 p 返回 true
 */
inline bool bernoulli(double p) {
  if (p>=1)return true;
  if (p<=0)return false;

  std::bernoulli_distribution dist(p);
  return dist(get_engine());
}

/**
 * @brief 返回符合正态分布 N(mean, stddev) 的浮点数
 * @param mean 均值
 * @param stddev 标准差
 * @note normal_distribution 内部有状态（Box-Muller 会缓存第二个值），
 *       所以这里每次新建一个 dist 对象，等于丢掉缓存值、少量浪费；
 *       但换来的是"无共享状态"，可安全并发调用。若对性能敏感，
 *       改为 `static thread_local std::normal_distribution<double>` 并
 *       用 dist.reset() 管理 —— 仍然是线程局部的，依旧安全。
 */
inline double randNormal(double mean, double stddev) {
  std::normal_distribution<double> dist(mean, stddev);
  return dist(get_engine());
}

} // namespace akn

#endif
