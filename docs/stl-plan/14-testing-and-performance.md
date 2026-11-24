# 阶段 14 · 测试 / 差分 fuzz / 基准 / 性能分析方法论

> 难度 ★★★☆☆ · **贯穿全程，建议在阶段 0 之后就先读完本章**

## 目标

* 建立**差分测试（differential testing）**体系：
  同一串随机操作同时跑在 `akn::X` 和 `std::X` 上，比结果。
  **这是你能快速建立信心的唯一手段。**
* 故障注入：分配失败、OOM 路径全覆盖。
* 基准测试的方法论：怎么量、量什么、怎么避免自欺。
* 用 `perf` 回答"为什么慢"，而不只是"慢多少"。
* 内核环境下（没有 sanitizer）的替代手段。

---

## 1. 差分 fuzz：本计划最重要的工程手段

### 1.1 基本框架

```cpp
// test/DifferentialFuzz.h
template <typename Mine, typename Reference, typename OpGenerator>
void differential_fuzz(u64 seed, size_t iterations) {
    Mine mine;
    Reference reference;
    akn::init(seed);                      // 用本仓库的 ARandom，可复现

    for (size_t i = 0; i < iterations; ++i) {
        const Op op = OpGenerator::next();
        apply(mine, op);                   // 两边施加同一个操作
        apply(reference, op);
        if (!equivalent(mine, reference)) {
            // ★ 关键：失败时必须能复现
            print("FAIL at iteration {} with seed {}\n", i, seed);
            dump_op_log();                 // 打印最近 N 个操作
            minimize_and_report(seed, i);  // 见 1.3
            abort();
        }
    }
}
```

### 1.2 每个容器的操作生成器

```cpp
struct VectorOps {
    enum Kind { Append, Insert, Remove, UnstableRemove, Resize, Reserve,
                Clear, ClearWithCapacity, Take, TakeLast, Assign, Index,
                Extend, ShrinkToFit, Swap };
    // ★ 权重要调：Append 应该最高（才能长到有意义的规模），
    //   Clear 应该很低（否则容器永远很小，测不到扩容路径）
    static constexpr int weights[] = { 40, 10, 10, 5, 8, 5, 1, 2, 5, 5, 3, 10, 5, 2, 1 };
};
```

> **权重调整是差分 fuzz 最容易做错的地方。**
> 如果 `Clear` 的权重是 10%，那容器的平均 size 就只有 10 ——
> 你永远测不到"容量从 1024 扩到 1536"这条路径。
> **做法**：跑完一轮后打印 size 的直方图，确认它覆盖了
> {0, 1, 2, 小, 中, 大} 各个量级，且覆盖了每个容量边界（2^n 附近）。

### 1.3 失败最小化（delta debugging）

fuzz 在第 8,471,203 次操作失败，你不可能手工定位。
**必须**实现最小化：
```
1. 记录完整的操作序列（或者 seed + 迭代次数）
2. 二分：只重放前半部分 —— 还失败吗？
3. 逐个删除操作，只要仍然失败就保留删除
4. 最终得到一个 5–10 步的最小复现序列
```
实现约 80 行，但它把"调试一个 fuzz 失败"从一天变成十分钟。
**在跑第一次 fuzz 之前就把它写好。**

### 1.4 比较函数的设计

```cpp
bool equivalent(akn::Vector<T> const& a, std::vector<T> const& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (!(a[i] == b[i])) return false;
    // ★ capacity 不能直接比（增长策略不同），但可以比下界：
    if (a.capacity() < a.size()) return false;
    return true;
}

// 对哈希表：遍历顺序不同，要先排序
bool equivalent(akn::HashMap<K,V> const& a, std::unordered_map<K,V> const& b) {
    if (a.size() != b.size()) return false;
    for (auto const& [k, v] : b) {
        auto found = a.get(k);
        if (!found.has_value() || !(*found == v)) return false;
    }
    return true;
}
```

### 1.5 对每个容器的差分参照

| 我们的 | 参照 | 注意 |
|---|---|---|
| `Vector` | `std::vector` | capacity 只能比下界 |
| `SmallVector` | `std::vector` | 同上 |
| `String` | `std::string` | SSO 边界要专门测 |
| `StringView` | `std::string_view` | `find` 的返回值语义（`npos` vs `Optional`）|
| `HashMap` | `std::unordered_map` | 遍历顺序不可比 |
| `BTreeMap` | `std::map` | **顺序可比**，直接比遍历序列 |
| `SortedVector` | `std::set` / `std::map` | 同上 |
| `Optional` | `std::optional` | |
| `Variant` | `std::variant` | 我们没有 valueless 状态 |
| `OwnPtr` / `SharedPtr` | `std::unique_ptr` / `std::shared_ptr` | 比 `use_count` |
| `sort` | `std::sort` | 排序后逐元素比 |
| `Bitmap` | `std::vector<bool>` | |
| `IntrusiveList` | `std::list<T*>` | |
| `RingBuffer` | `std::deque` | |
| 分配器 | 一个朴素的"区间集合"模型 | 检查不重叠 + 对齐 |

> **用 `std::` 当参照不是"依赖标准库"。** 测试代码在宿主环境编译，
> 用什么都行。生产代码（内核）完全不链接它。
> 把测试分成两个目标：`test_host`（用 std 做参照）和
> `test_freestanding`（只跑自洽性检查）。

### 1.6 用 libFuzzer 做覆盖率引导

```cpp
// fuzz/vector_fuzz.cpp
extern "C" int LLVMFuzzerTestOneInput(const u8* data, size_t size) {
    // 把输入字节流解释成操作序列
    OpStream stream(data, size);
    akn::Vector<u32> mine; std::vector<u32> ref;
    while (stream.has_more()) {
        auto op = stream.next_op();
        apply(mine, op); apply(ref, op);
        AKN_ASSERT(equivalent(mine, ref));
    }
    return 0;
}
```
编译：`clang++ -fsanitize=fuzzer,address,undefined`
（GCC 没有 libFuzzer，这里需要 clang —— 测试用 clang、生产用 gcc 完全可以）。

**覆盖率引导的价值**：随机 fuzz 可能永远生成不到
"reserve 到恰好 2^31 然后 append" 这种路径，
而 libFuzzer 会根据覆盖率反馈自动找到它。
**对 `String` 的 SSO 边界、`HashMap` 的 rehash 路径特别有效。**

---

## 2. 故障注入：OOM 路径

```cpp
class FailingAllocator final : public Allocator {
    Allocator* m_upstream;
    size_t m_countdown;           // 第 N 次分配失败
public:
    void* allocate(size_t s, size_t a) override {
        if (m_countdown == 0) return nullptr;
        --m_countdown;
        return m_upstream->allocate(s, a);
    }
};

// 测试模式：遍历每一个可能的失败点
void test_oom_exhaustive(auto&& operation) {
    for (size_t fail_at = 0; fail_at < 200; ++fail_at) {
        StatsAllocator stats(&default_allocator());
        FailingAllocator failing(&stats, fail_at);
        {
            auto result = operation(&failing);     // 可能返回 Error
            // 不管成功失败，都要检查：
        }
        AKN_ASSERT(stats.live_bytes() == 0);        // ★ 无泄漏
        AKN_ASSERT(stats.live_allocations() == 0);
        if (fail_at > stats.total_allocations()) break;   // 已覆盖全部失败点
    }
}
```

**这个测试会抓到什么**（真实的 bug 类型）：
* `grow()` 分配新块成功但中途失败，旧块泄漏。
* `insert` 分配成功后元素构造失败，部分构造的元素没析构。
* `ErrorOr` 的 `release_value()` 在错误路径上被调用。
* 容器在分配失败后处于不一致状态（size > capacity）。

> **这是 `ErrorOr` 模型最核心的承诺**："分配失败后容器仍然有效可用"。
> 不测它，这个承诺就是空话。
> **每个容器的每个 `try_` 方法都要跑这个遍历测试。**

---

## 3. 基准测试的方法论

### 3.1 必须做的七件事

1. **阻止优化**：
   ```cpp
   template <typename T> [[gnu::always_inline]]
   inline void do_not_optimize(T const& v) { asm volatile("" : : "r,m"(v) : "memory"); }
   template <typename T> [[gnu::always_inline]]
   inline void do_not_optimize(T& v)       { asm volatile("" : "+r,m"(v) : : "memory"); }
   ```
   **忘了这个，你会测出"0 纳秒"**，然后以为自己写出了光速容器。
2. **取最小值，不是平均值。** 噪声（中断、调度、频率变化）只会让
   时间变长。最小值最接近"纯计算时间"。
   同时报告中位数和 p99 —— 如果最小值和中位数差很多，说明有系统噪声。
3. **固定频率 + 绑核**：
   ```bash
   sudo cpupower frequency-set -g performance
   sudo sh -c 'echo 0 > /sys/devices/system/cpu/cpufreq/boost'   # 关 turbo
   taskset -c 3 ./bench
   ```
   不做这些，你测到的差异 30% 都是频率波动。
4. **预热**：第一次运行有 page fault、TLB miss、分支预测器冷。
   跑 ≥ 3 次丢掉第一次。
5. **冷缓存 / 热缓存两套数据**。
   `HashMap` 在表能进 L2 时和表 10 倍于 L3 时，**结论可能相反**
   （小表时哈希函数成本主导，大表时 cache miss 主导）。
   **必须两个都报。**
6. **真实的数据分布**。用均匀随机的 `u64` 做哈希表的 key，
   和用真实的字符串（文件路径、标识符）结果完全不同。
   建议准备几个真实数据集：
   * 你内核源码里的所有标识符（`ctags` 导出）
   * `/usr/share/dict/words`
   * 随机 u64
   * 顺序 u64（测哈希函数的扩散）
   * 对抗性 key（阶段 10 练习 10 构造的）
7. **报告的不是一个数字，而是一条曲线**。
   n 从 1 到 10^8 的曲线能告诉你交叉点在哪 ——
   这远比"我的比 std 快 3 倍"有用。

### 3.2 必须避免的四个自欺

1. **测到的是分配器而不是容器。**
   `Vector::push_back` 的基准如果不预先 `reserve`，
   你测的主要是 `malloc`。两种都要测，并分别标注。
2. **编译器把整个循环优化掉了。** 检查方法：
   ① 看耗时是否随 n 线性增长（如果 n 翻倍耗时不变，就是被优化了）；
   ② `objdump -d` 看一眼。
3. **基准代码自己成了瓶颈。** 比如用 `rand()` 生成随机下标，
   而 `rand()` 比你要测的操作还慢。
   解决：**预先生成**随机数据到一个数组，基准里只做顺序读。
4. **只测了快路径。** 哈希表只测"全部命中"，但真实负载有 50% 未命中。
   队列只测"从不满"，但真实负载会满。
   **把工作负载的混合比例写进基准的名字里。**

### 3.3 基准报告模板

```
=== HashMap<u64,u64> lookup, hit rate 100%, n=1e6 (16 MB >> L3) ===
                    time/op    cycles/op  cache-miss/op  branch-miss/op   IPC
akn::HashMap          21 ns        63          1.08           0.02        2.9
absl::flat_hash_map   19 ns        57          1.05           0.02        3.1
std::unordered_map    78 ns       234          2.61           0.31        0.9
```
**报告 cycles/op、cache-miss/op、IPC，不只报时间。**
IPC（每周期指令数）告诉你"是在算还是在等内存"：
IPC < 1 ⇒ 内存受限；IPC > 2 ⇒ 计算受限。
**知道自己受限于什么，才知道该优化什么。**

---

## 4. 用 `perf` 回答"为什么"

### 4.1 常用命令

```bash
# 总览：先看这个
perf stat -e cycles,instructions,cache-references,cache-misses,\
L1-dcache-load-misses,LLC-load-misses,branch-instructions,branch-misses,\
dTLB-load-misses ./bench

# 热点函数
perf record -g ./bench && perf report

# 哪一行代码在 miss
perf record -e cache-misses:pp -g ./bench && perf annotate

# ★ 伪共享检测（本仓库 PaddedSpinLock 的验证工具）
perf c2c record ./bench && perf c2c report
#   看 "HITM"（Hit Modified）—— 高 HITM 就是伪共享

# 前端/后端瓶颈分解（Top-Down 分析）
perf stat --topdown ./bench
#   或用 Intel 的 toplev.py，分解成
#   Frontend Bound / Bad Speculation / Retiring / Backend Bound
```

### 4.2 诊断表：看到什么现象 → 大概是什么问题

| 现象 | 可能原因 | 怎么办 |
|---|---|---|
| IPC < 0.5，LLC-load-misses 高 | 内存受限，随机访问 | 改数据结构（这正是本计划的主题）、预取、减小元素 |
| IPC < 1，dTLB-load-misses 高 | 工作集大于 TLB 覆盖 | 用大页（2 MB）、减小内存占用 |
| branch-misses / branch-instructions > 5% | 不可预测分支 | 无分支改写（cmov、算术代替分支）|
| IPC 高但总时间长 | 指令数太多 | 算法问题，不是缓存问题 |
| `perf c2c` 的 HITM 高 | **伪共享** | `alignas(64)` 分开热字段 |
| Frontend Bound 高 | 代码体积过大、I-cache miss | 减少内联、减少模板实例化（这是阶段 9 类型擦除的理由）|
| Bad Speculation 高 | 分支预测失败或内存序违例 | 见上；x86 上 spin-wait 循环里加 `pause` |
| 单线程快、多线程不扩展 | 锁争抢或伪共享 | `perf c2c` + 分片 |

### 4.3 更细的工具

* **`llvm-mca`**：静态分析一段汇编的吞吐和端口压力。
  适合分析一个小循环（比如你的 `hash_bytes` 内循环）为什么达不到理论吞吐。
* **`uiCA`**（uops.info 的在线工具）：比 `llvm-mca` 更准。
* **`cachegrind`**（valgrind 的一部分）：精确的缓存模拟，
  给出每行代码的 L1/LL miss 数。慢 100 倍，但**结果确定性可复现**
  —— 这对"验证一个优化是否真的减少了 miss"非常有用
  （`perf` 有噪声，cachegrind 没有）。
* **`massif`**：堆内存剖析，看峰值内存和分配热点。
* **`heaptrack`**：比 massif 快，能看分配次数和调用栈。

---

## 5. 内核环境（没有 sanitizer）怎么办

ASAN/UBSAN/TSAN 在你的内核里基本不可用（需要运行时支持）。
替代手段：

| 宿主工具 | 内核替代 |
|---|---|
| ASAN（堆越界）| `DebugAllocator`：红区 guard bytes（`0xAB`）+ 释放后填充（`0xDD`）+ 延迟复用 + quarantine 队列 |
| ASAN（栈越界）| `-fstack-protector-all` + 栈金丝雀；栈底放一个 magic 值，上下文切换时检查 |
| ASAN（UAF）| 延迟复用（quarantine）+ 填充 `0xDD`（解引用 `0xDDDDDDDD` 会立刻 page fault）|
| UBSAN | `-fsanitize=undefined -fsanitize-undefined-trap-on-error`
  ★ **这个在内核里可用！** 它不需要运行时库，
  违例时直接 `ud2`（trap），你在 `#UD` 处理函数里打印位置 |
| TSAN | 无替代。只能靠代码审查 + 把并发代码在宿主环境下单独测 |
| 泄漏检测 | `StatsAllocator` + 定期打印"按调用点分组的存活分配" |
| 断言 | 自己的 `VERIFY` / `AKN_ASSERT`，panic 时打印寄存器 + 栈回溯 |

> **`-fsanitize=undefined -fsanitize-undefined-trap-on-error` 是内核开发的
> 一个巨大但常被忽略的工具。** 它能抓到：整数溢出、移位 UB、
> 空指针解引用、未对齐访问、数组越界（部分）、枚举越界。
> **零运行时依赖。** Linux 内核的 UBSAN 就是这个思路。
> **强烈建议你的内核 debug 构建默认开启它。**

### 内核里的"宿主先测"策略

**本计划的核心测试策略**：
容器代码是**纯算法 + 分配器接口**，不依赖任何内核设施。
所以：
```
container/Vector.h  →  在宿主环境下用 std 做差分 fuzz + ASAN  →  信心
                    →  在内核里只需要验证"分配器接入正确"
```
**把 95% 的 bug 在宿主环境抓掉**，内核里只剩下集成问题。
这就是为什么阶段 0 要做"双模式构建" —— 它不是为了好看，
而是整个测试策略的基础。

---

## 6. 验收标准（这一章的"验收"是基础设施本身）

- [ ] 差分 fuzz 框架 + 失败最小化，对每个容器都有操作生成器。
- [ ] 每个容器的 fuzz 能跑 10^7 次操作而不失败，
      且 size 的直方图覆盖了 {0,1,2,...,2^n 边界,...,10^5}。
- [ ] `test_oom_exhaustive` 对每个容器的每个 `try_` 方法都跑过。
- [ ] libFuzzer 目标（clang 构建）：每个容器一个，
      跑 1 小时无崩溃，且 coverage 达到稳定（新路径发现率 < 1/分钟）。
- [ ] 基准框架：`do_not_optimize` + 最小值统计 + 自动绑核 +
      自动读 `perf` 计数器（用 `perf_event_open`）。
- [ ] 一个 `bench/report.md` 自动生成的报告，包含每个容器
      vs `std::` vs `absl::`/`folly::` 的对比表（含 cycles/op、
      cache-miss/op、IPC），冷热缓存各一份。
- [ ] 内核 debug 构建开启 `-fsanitize=undefined-trap`，
      并有一个 `#UD` 处理函数能打印出 UB 的源码位置。
- [ ] `DebugAllocator` 能抓到：堆越界写、double free、UAF
      （写三个故意的 bug 验证）。

## 参考源码

| 内容 | 位置 |
|---|---|
| 差分测试的思路 | abseil 的 `*_test.cc` 里大量用 "oracle" 模式；
  Rust 的 `quickcheck` / `proptest` 的 shrinking 机制 |
| 基准框架 | `folly/Benchmark.h`（看它的 `BENCHMARK_SUSPEND` 和自动的
  "减去循环开销"校准）；Google benchmark 的 `DoNotOptimize` |
| libFuzzer 教程 | https://llvm.org/docs/LibFuzzer.html + `FuzzingInProcess.md`；
  Google 的 fuzzing-101 |
| 故障注入 | `folly/memory/` 下的测试 allocator；
  Linux 的 `CONFIG_FAILSLAB` / `fault-injection` 框架 |
| perf 使用 | Brendan Gregg 的 "perf Examples" 页面；
  他的《Systems Performance》第 13 章 |
| Top-Down 分析 ★ | Ahmad Yasin, "A Top-Down Method for Performance Analysis
  and Counters Architecture" (ISPASS 2014)；Intel 的 `toplev` 工具 |
| 缓存分析 | valgrind `cachegrind` 手册；
  Ulrich Drepper, "What Every Programmer Should Know About Memory"（必读）|
| 基准测试的陷阱 | Emery Berger, "Performance Matters" (strange loop 2019)
  —— 讲为什么大多数性能测量是错的，以及 `coz` 因果剖析器 |
| 内核 UBSAN | Linux `lib/ubsan.c` + `Documentation/dev-tools/ubsan.rst` |

## 练习

1. **第一件事**：实现差分 fuzz 框架 + 失败最小化，
   用它测试一个**故意写错的** `Vector`（比如 `grow` 里少拷贝一个元素）。
   验证最小化能把 10^6 步的失败缩到 3 步。
   **做完这个，你后面每个阶段都会快一倍。**
2. 实现 `do_not_optimize`，然后写一个"不加它"的基准，
   验证测出 0 ns。再加上，看到真实数字。
   **每个人都应该亲手踩一次这个坑。**
3. 用 `perf stat` 对比 `std::map` 和你的 `BTreeMap` 的查找
   （阶段 11 练习 8），确认你能从计数器解释性能差异。
4. 用 `perf c2c` 复现伪共享：写一个两线程各自递增相邻 `u64` 的程序，
   然后 `alignas(64)` 分开。对比吞吐（通常 5–10 倍）并在
   `perf c2c report` 里看到具体的 cacheline。
5. 用 `cachegrind` 测量你的 `HashMap` 查找的 L1/LL miss 数，
   和理论值（1 次 ctrl + 1 次 slot ≈ 2 次 miss）对比。
   如果实测明显更高，找出原因（通常是 ctrl 数组和 slots 数组
   在地址上冲突，映射到同一个 cache set —— 解决：
   在两者之间加一个随机偏移，叫 "cache coloring"）。
   **这是一个很漂亮的真实优化，值得做。**
6. 给内核 debug 构建接上 `-fsanitize=undefined-trap`，
   然后在某个地方写 `1 << 64`，确认 `#UD` 处理函数能打印出文件和行号
   （提示：trap 指令本身不带信息，你需要
   `-fsanitize-undefined-trap-on-error` + 从 trap 的返回地址
   反查调试信息，或者改用带 handler 的 UBSAN 并自己实现
   `__ubsan_handle_*` 函数 —— 后者更实用，Linux 就是这么做的）。
7. 写一个"性能回归检测"脚本：每次 commit 跑一遍基准，
   和上一次的结果对比，差异 > 5% 就报警。
   存进 `bench/history.json`。
   **这是唯一能防止"优化了一个月，结果整体变慢了"的手段。**
