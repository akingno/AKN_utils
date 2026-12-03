// 并发正确性测试。
//
// 这些测试的价值主要体现在 sanitizer 下 —— 单纯"跑通了"说明不了什么，
// 数据竞争在未加压的情况下大概率不会表现出来。
//
// 构建 & 运行:
//   g++ -std=c++17 -O2 -pthread -fsanitize=thread   tests/thread_safety_test.cpp -o /tmp/t_tsan  && /tmp/t_tsan
//   g++ -std=c++17 -O2 -pthread -fsanitize=address,undefined tests/thread_safety_test.cpp -o /tmp/t_asan && /tmp/t_asan
//   g++ -std=c++17 -O2 -pthread tests/thread_safety_test.cpp -o /tmp/t && /tmp/t

#include "../SpinLock.h"
#include "../ARandom.h"
#include "../AVector2d.h"
#include "../AMathUtils.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("  [FAIL] %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

// ---------------------------------------------------------------- SpinLock

// 静态存储期实例：验证 constexpr 构造，不依赖任何动态初始化。
static akn::SpinLock g_static_lock;

static void test_spinlock_mutual_exclusion() {
  std::printf("test_spinlock_mutual_exclusion\n");

  constexpr int kThreads = 8;
  constexpr int kIters = 20000;

  akn::SpinLock lock;
  // 刻意用非原子的 long long: 任何互斥或内存序的错误都会被 TSAN 抓到，
  // 并且大概率直接让计数对不上。
  long long counter = 0;

  std::vector<std::thread> ts;
  ts.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&] {
      for (int i = 0; i < kIters; ++i) {
        akn::SpinLockGuard guard(lock);
        counter += 1;
      }
    });
  }
  for (auto& th : ts) th.join();

  CHECK(counter == static_cast<long long>(kThreads) * kIters);
  CHECK(!lock.is_locked());
}

static void test_spinlock_try_lock() {
  std::printf("test_spinlock_try_lock\n");

  akn::SpinLock lock;
  CHECK(!lock.is_locked());
  CHECK(lock.try_lock());
  CHECK(lock.is_locked());
  // 已被持有，另一个线程必须抢不到。
  std::atomic<bool> second_attempt{true};
  std::thread([&] { second_attempt.store(lock.try_lock()); }).join();
  CHECK(second_attempt.load() == false);
  lock.unlock();
  CHECK(!lock.is_locked());

  // 静态实例必须初始为 FREE（旧版本未初始化成员，这里有 50% 概率失败）。
  CHECK(!g_static_lock.is_locked());
  CHECK(g_static_lock.try_lock());
  g_static_lock.unlock();
}

static void test_spinlock_layout() {
  std::printf("test_spinlock_layout\n");
  static_assert(sizeof(akn::SpinLock) == 1, "");
  static_assert(sizeof(akn::PaddedSpinLock) == AKN_CACHELINE_SIZE, "");
  static_assert(alignof(akn::PaddedSpinLock) == AKN_CACHELINE_SIZE, "");
  // 不可拷贝 / 不可移动
  static_assert(!std::is_copy_constructible<akn::SpinLock>::value, "");
  static_assert(!std::is_move_constructible<akn::SpinLock>::value, "");
  // 满足标准 Lockable，可直接喂给 std::lock_guard / std::unique_lock
  akn::SpinLock lock;
  { std::lock_guard<akn::SpinLock> g(lock); }
  CHECK(!lock.is_locked());
}

static void test_spinlock_padded_array() {
  std::printf("test_spinlock_padded_array\n");

  // 分片计数器：每个分片一把独占 cacheline 的锁。
  constexpr int kShards = 4;
  constexpr int kThreads = 8;
  constexpr int kIters = 5000;

  struct Shard {
    akn::PaddedSpinLock lk;
    long long value = 0;
  };
  std::vector<Shard> shards(kShards);

  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&, t] {
      for (int i = 0; i < kIters; ++i) {
        Shard& s = shards[(t + i) % kShards];
        akn::SpinLockGuard guard(s.lk.lock);
        s.value += 1;
      }
    });
  }
  for (auto& th : ts) th.join();

  long long total = 0;
  for (auto& s : shards) total += s.value;
  CHECK(total == static_cast<long long>(kThreads) * kIters);
}

// ---------------------------------------------------------------- ARandom

static void test_random_concurrent_use() {
  std::printf("test_random_concurrent_use\n");

  constexpr int kThreads = 8;
  constexpr int kIters = 5000;

  std::vector<std::thread> ts;
  std::atomic<uint64_t> checksum{0};
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&] {
      uint64_t local = 0;
      for (int i = 0; i < kIters; ++i) {
        local ^= akn::rand_u64();
        local += static_cast<uint64_t>(akn::randint(-5, 5));
        local ^= static_cast<uint64_t>(akn::rand01() * 1000.0);
        local += akn::bernoulli(0.5) ? 1u : 0u;
        local ^= static_cast<uint64_t>(akn::randNormal(0.0, 1.0) * 100.0);
        local += static_cast<uint64_t>(akn::randRange(-1.0, 1.0) * 100.0);
      }
      checksum.fetch_add(local, std::memory_order_relaxed);
    });
  }
  for (auto& th : ts) th.join();
  std::printf("  checksum=%llu (值本身无意义，只为阻止优化)\n",
              static_cast<unsigned long long>(checksum.load()));
}

static void test_random_init_races_with_consumers() {
  std::printf("test_random_init_races_with_consumers\n");

  // 这是旧实现的核心缺陷场景: 一个线程反复调用 init()，
  // 其它线程同时取随机数。旧版本里 g_is_deterministic / g_user_seed /
  // g_thread_counter 都是非原子读写，TSAN 会直接报 data race。
  std::atomic<bool> stop{false};
  std::vector<std::thread> ts;

  for (int t = 0; t < 6; ++t) {
    ts.emplace_back([&] {
      uint64_t sink = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        sink ^= akn::rand_u64();
      }
      if (sink == 0xDEADBEEF) std::printf("%s", "");  // 防优化
    });
  }
  std::thread initer([&] {
    for (int i = 0; i < 200; ++i) {
      akn::init(static_cast<uint64_t>(i));
      std::this_thread::yield();
    }
    akn::init_nondeterministic();
  });

  initer.join();
  stop.store(true);
  for (auto& th : ts) th.join();
}

static void test_random_determinism() {
  std::printf("test_random_determinism\n");

  // 同一线程内：用同一种子重新 init 必须回到完全相同的序列起点。
  akn::init(42);
  std::vector<uint64_t> first;
  for (int i = 0; i < 16; ++i) first.push_back(akn::rand_u64());

  akn::init(42);
  std::vector<uint64_t> second;
  for (int i = 0; i < 16; ++i) second.push_back(akn::rand_u64());

  CHECK(first == second);

  // 不同种子必须给出不同序列。
  akn::init(43);
  std::vector<uint64_t> third;
  for (int i = 0; i < 16; ++i) third.push_back(akn::rand_u64());
  CHECK(first != third);

  akn::init_nondeterministic();
}

static void test_random_init_reaches_other_threads() {
  std::printf("test_random_init_reaches_other_threads\n");

  // 旧版本的 init() 只重播种调用者自己的引擎；一个**已经建好引擎**的
  // 工作线程完全不受影响。这里验证新的 generation 机制能惰性波及到它。
  akn::init_nondeterministic();

  akn::SpinLock lk;
  uint64_t before = 0, after_same_seed_1 = 0, after_same_seed_2 = 0;
  std::atomic<int> phase{0};

  std::thread worker([&] {
    // phase 0: 先建好引擎（非确定性种子）
    before = akn::rand_u64();
    phase.store(1, std::memory_order_release);

    while (phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
    after_same_seed_1 = akn::rand_u64();   // init(7) 之后
    phase.store(3, std::memory_order_release);

    while (phase.load(std::memory_order_acquire) != 4) std::this_thread::yield();
    after_same_seed_2 = akn::rand_u64();   // 再次 init(7) 之后
    phase.store(5, std::memory_order_release);
  });

  while (phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
  akn::init(7);
  phase.store(2, std::memory_order_release);

  while (phase.load(std::memory_order_acquire) != 3) std::this_thread::yield();
  akn::init(7);
  phase.store(4, std::memory_order_release);

  while (phase.load(std::memory_order_acquire) != 5) std::this_thread::yield();
  worker.join();

  // 同一个线程 + 同一个种子 => 同一个起点。证明 init() 波及到了工作线程。
  CHECK(after_same_seed_1 == after_same_seed_2);
  (void)before;

  akn::init_nondeterministic();
}

static void test_random_threads_get_distinct_streams() {
  std::printf("test_random_threads_get_distinct_streams\n");

  // 旧版本 init() 里 g_thread_counter = 0 会让新线程和老线程撞号，
  // 从而产生**完全相同**的随机流。这里检查 32 个线程的首个输出互不相同。
  akn::init(12345);

  constexpr int kThreads = 32;
  std::vector<uint64_t> firsts(kThreads);
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&firsts, t] { firsts[t] = akn::rand_u64(); });
  }
  for (auto& th : ts) th.join();

  std::set<uint64_t> uniq(firsts.begin(), firsts.end());
  CHECK(uniq.size() == firsts.size());

  akn::init_nondeterministic();
}

// ------------------------------------------------- Vector2d / MathUtils

static void test_vector2d_constants_are_constant_initialized() {
  std::printf("test_vector2d_constants_are_constant_initialized\n");

  // 若 Zero/UnitX/UnitY 不是常量初始化的，下面这些 static_assert 编不过。
  // 这正是"无静态初始化顺序竞争"的编译期证明。
  static_assert(akn::Zero.x == 0.0f && akn::Zero.y == 0.0f, "");
  static_assert(akn::UnitX.x == 1.0f && akn::UnitX.y == 0.0f, "");
  static_assert(akn::UnitY.x == 0.0f && akn::UnitY.y == 1.0f, "");
  static_assert(akn::UnitX + akn::UnitY == akn::Vector2d(1.0f, 1.0f), "");

  // 多线程只读同一份常量：安全。
  std::vector<std::thread> ts;
  std::atomic<int> ok{0};
  for (int t = 0; t < 8; ++t) {
    ts.emplace_back([&] {
      float acc = 0;
      for (int i = 0; i < 10000; ++i) {
        acc += (akn::UnitX * 2.0f + akn::UnitY).length2();
      }
      if (acc > 0) ok.fetch_add(1, std::memory_order_relaxed);
    });
  }
  for (auto& th : ts) th.join();
  CHECK(ok.load() == 8);
}

static void test_mathutils_pure() {
  std::printf("test_mathutils_pure\n");

  static_assert(akn::floor_div(-7, 3) == -3, "");
  static_assert(akn::floor_mod(-7, 3) == 2, "");
  static_assert(akn::floor_div(7, 3) == 2, "");
  static_assert(akn::floor_mod(7, 3) == 1, "");
  static_assert(akn::floor_div(-7, -3) == 2, "");
  static_assert(akn::floor_mod(-7, -3) == -1, "");
  static_assert(akn::floor_div<long long>(-1, 4) == -1, "");
  static_assert(akn::floor_mod<long long>(-1, 4) == 3, "");

  // 纯函数：并发调用必须给出一致结果。
  std::vector<std::thread> ts;
  std::atomic<int> mismatches{0};
  for (int t = 0; t < 8; ++t) {
    ts.emplace_back([&] {
      for (int a = -1000; a < 1000; ++a) {
        for (int b : {-7, -3, -1, 1, 3, 7}) {
          const int m = akn::floor_mod(a, b);
          // 结果必须与除数同号（或为 0），且 a == b*q + m
          const bool sign_ok = (b > 0) ? (m >= 0 && m < b) : (m <= 0 && m > b);
          if (!sign_ok || akn::floor_div(a, b) * b + m != a) {
            mismatches.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (auto& th : ts) th.join();
  CHECK(mismatches.load() == 0);
}

int main() {
  test_spinlock_layout();
  test_spinlock_try_lock();
  test_spinlock_mutual_exclusion();
  test_spinlock_padded_array();

  test_random_determinism();
  test_random_threads_get_distinct_streams();
  test_random_init_reaches_other_threads();
  test_random_concurrent_use();
  test_random_init_races_with_consumers();

  test_vector2d_constants_are_constant_initialized();
  test_mathutils_pure();

  if (g_failures == 0) {
    std::printf("\nALL TESTS PASSED\n");
    return 0;
  }
  std::printf("\n%d CHECK(s) FAILED\n", g_failures);
  return 1;
}
