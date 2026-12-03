# 附录 · 参考源码地图 / 论文 / 常见坑总表

---

## A. 四份参考实现的定位与"该学什么"

| 实现 | 定位 | 最该学的 | 不该学的 |
|---|---|---|---|
| **SerenityOS AK** | 一个真实内核的标准库，无异常、简洁、可读性第一 | 整体 API 设计哲学、`ErrorOr`/`TRY`、`RefPtr`/`OwnPtr`、`IntrusiveList`、`Format`、`StringView` 的命名哲学、`Checked<T>` | 容器的性能（AK 的 `HashTable` 是线性探测，`Vector` 没有 relocate 优化，`RedBlackTree` 而非 B 树）|
| **folly** | Facebook 的生产级库，性能至上，和 jemalloc 深度配合 | `FBVector` 的 relocate + realloc、`FBString` 的三类布局、`F14` 哈希表、`Traits.h` 的 detection idiom、`small_vector`、`sorted_vector_types`、`Benchmark.h` | 整体体量（依赖多、编译慢）、过度的宏、依赖 `boost` 的部分 |
| **EASTL** | 游戏业的 STL 替代，关注确定性内存、无异常、编译期可控 | `type_traits.h` 的详尽注释、`sort.h` 的算法全集（radix/tim/comb/bucket）、`fixed_*` 容器族、allocator 模型、`config.h` 的编译器探测 | 比较老的 C++03 遗留风格、有些容器的实现不如 abseil |
| **abseil** | Google 的现代 C++ 库，算法最先进 | **`raw_hash_set`（Swiss Table）**、**`btree`**、`hash` 框架的 ADL 扩展点、`Span`、`InlinedVector` | 对异常的依赖（部分）、整体不是为 freestanding 设计的 |

### 建议的阅读顺序

```
1. AK 全部（约 1.5 万行，两周能读完）  ← 建立整体感觉
2. abseil 的 raw_hash_set + btree      ← 学最先进的算法
3. folly 的 FBVector + FBString + Traits ← 学极致优化
4. EASTL 的 type_traits + sort          ← 查资料时读
5. libstdc++ / libc++                   ← 作为"标准要求是什么"的参照
```

### 各仓库地址

```
SerenityOS   https://github.com/SerenityOS/serenity         (AK/ 目录)
folly        https://github.com/facebook/folly
EASTL        https://github.com/electronicarts/EASTL
abseil       https://github.com/abseil/abseil-cpp
libstdc++    gcc 源码的 libstdc++-v3/include/
libc++       https://github.com/llvm/llvm-project (libcxx/include/)
```

---

## B. 按主题的精确文件索引

### 类型特性 / 元编程
```
AK/StdLibExtras.h              move/forward/swap/declval
AK/TypeList.h                  类型列表元编程
EASTL/type_traits.h            + internal/type_{fundamental,transformations,
                               properties,compound,pod}.h   ← 注释最详尽
folly/Traits.h                 detection idiom, IsRelocatable
libc++ include/__type_traits/  每个 trait 一个文件，最清晰的组织
```

### 错误处理
```
AK/Error.h, AK/Try.h           Error / ErrorOr / TRY / MUST
AK/Optional.h                  Optional（含引用特化）
AK/Variant.h                   Variant（递归 visit + CRTP 构造器）
folly/Expected.h               带 niche 优化的 Expected
folly/ScopeGuard.h             SCOPE_EXIT / SCOPE_FAIL
libc++ include/variant         switch 展开式 visit
```

### 迭代器
```
AK/Iterator.h                  SimpleIterator
EASTL/iterator.h               + config.h 的 EASTL_ITERATOR_IS_POINTER
libstdc++ bits/stl_iterator.h  __normal_iterator 包装
libstdc++ bits/stl_iterator_base_funcs.h   标签分发的 distance/advance
libstdc++ bits/stl_algobase.h  __niter_base（"退化到指针"的 hack）
libstdc++ include/debug/safe_iterator.h    调试迭代器
```

### 算法
```
pdqsort/pdqsort.h              ★ pattern-defeating quicksort（必读）
EASTL/sort.h                   ★ 算法全集 + 每种的适用场景注释
EASTL/bonus/sort_extra.h       更多排序
libstdc++ bits/stl_algo.h      __introsort_loop, __unguarded_linear_insert
libstdc++ bits/stl_heap.h      __adjust_heap（Floyd 优化）
libstdc++ bits/stl_uninitialized.h
rust library/core/src/slice/sort.rs    pdqsort 的工程化 + driftsort
arraylayout (patmorin)         Eytzinger / B-tree / van Emde Boas 布局的二分
```

### 分配器
```
tlsf/tlsf.c                    ★ O(1) 实时分配器（必读）
mimalloc/src/{alloc,page,segment}.c   ★ 最现代的通用分配器
tcmalloc/docs/design.md        size class + 线程缓存的设计文档
Linux mm/page_alloc.c          Buddy（__rmqueue_smallest / __free_one_page）
Linux mm/slub.c                SLUB（现在的内核 slab）
SerenityOS Kernel/Heap/Heap.h  最简内核堆
EASTL/allocator.h              allocator 模型（name + flags + offset）
folly/memory/Arena.h           Arena
folly/memory/Malloc.h          aligned_malloc, goodMallocSize
```

### 智能指针
```
AK/RefCounted.h, RefPtr.h, NonnullRefPtr.h, OwnPtr.h, NonnullOwnPtr.h  ★
AK/Weakable.h, WeakPtr.h       侵入式弱引用
libstdc++ bits/shared_ptr_base.h   ★ _Sp_counted_base::_M_release 的内存序注释
libc++ include/__memory/shared_ptr.h   __shared_ptr_emplace（单次分配）
boost/smart_ptr/intrusive_ref_counter.hpp   可配置原子性的策略设计
rust library/alloc/src/sync.rs     Arc 的内存序注释
folly/IntrusivePtr.h
```

### 字符串
```
AK/StringView.h, String.h, StringData.h, FlyString.h, ByteString.h,
   StringBuilder.h, Format.h, Utf8View.h      ★ 最适合内核的设计
folly/FBString.h               ★ 三类 SSO 布局（文件头 300 行注释）
folly/Range.h                  StringPiece + qfind 的 SSE4.2 实现
libc++ include/string          libc++ 的 24 字节布局
fmtlib include/fmt/core.h      ★ 格式化的类型擦除
fast_float/                    正确且快的浮点解析
```

### 容器
```
--- Vector ---
AK/Vector.h                    ★ 最易读
folly/FBVector.h               ★ relocate + realloc
folly/small_vector.h           capacity 高位做标记
EASTL/fixed_vector.h
absl/container/inlined_vector.h

--- 哈希表 ---
absl/container/internal/raw_hash_set.h   ★★ Swiss Table（本计划核心）
absl/container/internal/hash_function_defaults.h   透明哈希
absl/hash/internal/hash.h      AbslHashValue 的 ADL 扩展点
folly/container/detail/F14Table.h + folly/container/F14.md   ★ F14
AK/HashTable.h, HashMap.h      线性探测（好的起点）
robin_hood.h (martinus)        Robin Hood，单头文件
EASTL/internal/hashtable.h     拉链（对比用）
wyhash/wyhash.h                ★ 哈希函数
xxHash/xxh3.h
smhasher/                      哈希质量测试

--- 有序容器 ---
absl/container/internal/btree.h    ★★ B 树
rust library/alloc/src/collections/btree/node.rs   SoA 布局的 B 树
AK/RedBlackTree.h, IntrusiveRedBlackTree.h   ★ 侵入式红黑树
folly/sorted_vector_types.h    ★ SortedVector
libstdc++ bits/stl_tree.h      红黑树（对比用）

--- 侵入式 / 队列 / 位图 ---
AK/IntrusiveList.h             ★ C++17 成员指针模板参数
Linux include/linux/list.h     ★ container_of + 循环哨兵
Linux include/linux/llist.h    无锁单链表
boost/intrusive/               策略化的侵入式容器
rigtorp/SPSCQueue              ★ SPSC（100 行，注释极好）
folly/ProducerConsumerQueue.h
1024cores.net bounded-mpmc-queue   ★ Vyukov MPMC
AK/Bitmap.h, BitmapView.h      ★ 位图（find_first_fit）
AK/CircularQueue.h, CircularBuffer.h
EASTL/bonus/ring_buffer.h, segmented_vector.h
```

### 并发
```
本仓库 SpinLock.h              自适应退避自旋锁
folly/MicroSpinLock.h          1 字节自旋锁（本仓库的参考）
Linux kernel/locking/qspinlock.c + mcs_spinlock.h   ★ MCS / qspinlock
Linux include/linux/seqlock.h  ★ SeqLock
folly/synchronization/Hazptr.h Hazard Pointer
crossbeam-epoch/               ★ Epoch-based reclamation
Linux kernel/rcu/              ★ RCU
AK/Atomic.h                    __atomic_* 的封装
```

### 测试 / 基准
```
SerenityOS Tests/LibTest/TestCase.h   极简测试框架
folly/Benchmark.h              ★ 基准框架（自动校准循环开销）
google/benchmark               DoNotOptimize 的多平台实现
llvm/docs/LibFuzzer.html       libFuzzer
Linux lib/ubsan.c              内核 UBSAN 的 handler 实现
```

---

## C. 必读的论文与演讲（按优先级）

### 第一优先（直接影响你的设计决策）

1. **Matt Kulukundis, "Designing a Fast, Efficient, Cache-friendly Hash Table,
   Step by Step"** (CppCon 2017)
   → Swiss Table 的设计过程。阶段 10 的入门必看。
2. **Ulrich Drepper, "What Every Programmer Should Know About Memory"** (2007)
   → 缓存、TLB、NUMA 的系统性讲解。本计划"缓存友好"的理论基础。
   114 页，值得通读。
3. **Herb Sutter, "atomic<> Weapons"** (C++ and Beyond 2012，2 部分共 3 小时)
   → 内存模型最好的讲解。阶段 6、13 必看。
4. **Andrei Alexandrescu, "std::allocator Is to Allocation what std::vector
   Is to Vexation"** (CppCon 2015)
   → 分配器组合器的思想。阶段 5 必看。
5. **Orson Peters, "pdqsort" 博客 + 代码**
   → 阶段 4 的核心。

### 第二优先（算法本身）

6. **Masmano et al., "TLSF: a New Dynamic Memory Allocator for Real-Time
   Systems"** (ECRTS 2004) → 阶段 5
7. **Jeff Bonwick, "The Slab Allocator"** (USENIX 1994) +
   **"Magazines and Vmem"** (USENIX 2001) → 阶段 5
8. **Leijen et al., "Mimalloc: Free List Sharding in Action"** (2019) → 阶段 5
9. **Comer, "The Ubiquitous B-Tree"** (1979) → 阶段 11
10. **Khuong & Morin, "Array Layouts for Comparison-Based Searching"** (2017)
    → 阶段 4 的无分支二分 + Eytzinger
11. **Kim et al., "FAST: Fast Architecture Sensitive Tree Search"** (SIGMOD 2010)
    → 阶段 11 的 SIMD 节点内搜索
12. **Celis, "Robin Hood Hashing"** (1986) → 阶段 10 的背景
13. **Lemire & Downs, "Number Parsing at a Gigabyte per Second"** (2021)
    → 阶段 7/9 的浮点解析
14. **Mellor-Crummey & Scott, "Algorithms for Scalable Synchronization on
    Shared-Memory Multiprocessors"** (TOCS 1991) → 阶段 13 的 MCS 锁

### 第三优先（方法论）

15. **Ahmad Yasin, "A Top-Down Method for Performance Analysis and Counters
    Architecture"** (ISPASS 2014) → 阶段 14
16. **Emery Berger, "Performance Matters"** (Strange Loop 2019)
    → 为什么大多数性能测量是错的
17. **Paul McKenney, "Is Parallel Programming Hard, And, If So, What Can You
    Do About It?"**（免费电子书）→ RCU 的权威讲解
18. **Crosby & Wallach, "Denial of Service via Algorithmic Complexity
    Attacks"** (USENIX 2003) → 阶段 10 的哈希随机化
19. **Chandler Carruth, "Efficiency with Algorithms, Performance with Data
    Structures"** (CppCon 2014) → "为什么 std::map 是错的数据结构"的经典论述

### 相关的标准提案（理解"标准为什么这样"）

```
P0031  constexpr for iterator operations / iterator_traits SFINAE
P0184  range-for 允许 begin/end 不同类型（哨兵）
P0608  variant 转换构造的修正（为什么我们不实现那套规则）
P0919  异构 unordered 查找（is_transparent）
P1144  trivially relocatable（我们的 IsTriviallyRelocatable 的标准化尝试）
N2534  为什么 std::string 不能 COW
P0132  非分配的容器接口（try_ 风格，和我们的 ErrorOr 同源的思路）
```

---

## D. 常见坑总表（速查）

| # | 坑 | 阶段 | 症状 |
|---|---|---|---|
| 1 | `reinterpret_cast` 做类型双关，违反严格别名 | 0 | `-O2` 下读到旧值（本仓库原 `SpinLock` 的 bug）|
| 2 | `-ffreestanding` 下忘了提供 `memcpy` 等符号 | 0 | 链接失败 |
| 3 | 自实现 `memcpy` 里写循环 → 被优化成 `memcpy` 调用 | 0 | 无限递归，栈溢出 |
| 4 | 忘了 `__builtin_mul_overflow` 检查分配大小 | 0,8 | 堆溢出（安全漏洞）|
| 5 | 忘了 `-fno-threadsafe-statics` | 0 | 链接缺 `__cxa_guard_acquire` |
| 6 | `RemovePointer` 只写一个偏特化，漏了 cv 组合 | 1 | trait 给错答案 |
| 7 | `Conjunction` 用折叠表达式而非短路 | 1 | 硬错误而非 SFINAE |
| 8 | `forward` 的参数写成 `T&&`（可推导）| 1 | 永远返回左值引用 |
| 9 | 容器内部用 `&x` 而非 `addressof(x)` | 1 | 重载了 `operator&` 的类型崩 |
| 10 | 重复的空类做基类，EBO 失效 | 1 | `sizeof` 变大 |
| 11 | `Optional`/`Variant` 原地重建对象后没 `launder` | 2 | `-O2` 下读到旧值 |
| 12 | `TRY` 宏对表达式求值两次 | 2 | 副作用执行两次 |
| 13 | `ErrorOr` 没加 `[[nodiscard]]` | 2 | 静默忽略错误 |
| 14 | `IteratorTraits` 主模板硬报错而非空 | 3 | 无法 SFINAE |
| 15 | `ReverseIterator` 不错开一位 | 3 | `rend()` 形成无效指针（UB）|
| 16 | `copy` 用 `memcpy` 而非 `memmove` | 4 | 重叠时结果错 |
| 17 | `memmove(p, nullptr, 0)` | 4 | UBSan 报错 |
| 18 | `memcmp` 用于 `int` 数组的字典序比较 | 4 | 小端机上结果错 |
| 19 | `default_construct` 对 `int` 置零（应该不置）| 4 | 性能损失 / 语义错 |
| 20 | `IsRelocatable` 自动推导为 `is_trivially_copyable` 之外的类型 | 1,8 | UAF（自引用对象）|
| 21 | 分配器指针算术：在 `void*` 上做位运算 | 5 | UB |
| 22 | TLSF 的 `mapping_search` 忘了向上取整 | 5 | 返回的块比请求小 → 堆溢出 |
| 23 | Slab 的 free list 用 FIFO 而非 LIFO | 5 | 缓存局部性差 |
| 24 | 多线程分配器的 per-thread cache 没 `alignas(64)` | 5 | 伪共享，比加锁还慢 |
| 25 | `unref()` 用 `relaxed` | 6 | 析构函数读到旧数据 |
| 26 | `WeakPtr::lock()` 用"load 后 fetch_add" | 6 | 复活已死对象 |
| 27 | `RefPtr` 赋值用"先 unref 后 ref" | 6 | 自赋值/别名赋值 UAF |
| 28 | `RefPtr` 移动构造碰引用计数 | 6 | 性能损失（不是 bug）|
| 29 | `StringView` 从 `char*` 隐式构造 | 7 | 非 NUL 结尾时 `strlen` 越界 |
| 30 | `StringView::operator==` 不先比长度 | 7 | 性能损失 |
| 31 | `Vector` 的 `size`/`capacity` 用 `size_t` | 8 | `sizeof` 从 16 变 24 |
| 32 | `SmallVector` 被标记为 relocatable | 8 | 内联数据被 memcpy 后指针失效 |
| 33 | `swap` 两个不同分配器的容器 | 8 | 用错分配器释放 → 崩 |
| 34 | `String` 的 SSO union 布局假设小端 | 9 | 大端机上完全错 |
| 35 | `vformat` 是模板而非类型擦除 | 9 | 代码体积膨胀几百 KB |
| 36 | `std::hash<int>` 是恒等函数 | 10 | 2 的幂取模的表全部碰撞 |
| 37 | Swiss Table 忘了镜像控制字节 | 10 | ASAN 堆越界 / 页边界 segfault |
| 38 | 探测序列不用三角数 | 10 | 死循环或漏掉空槽 |
| 39 | 插入时在 find 过程中顺便用 deleted 槽 | 10 | 插入重复 key |
| 40 | 哈希种子不随机化 | 10 | Hash DoS 漏洞 |
| 41 | 三种 Group 实现的掩码语义混用（1/4/8 位每槽）| 10 | 下标算错 |
| 42 | B 树忘了"借位"优化 | 11 | 顺序插入填充率只有 50% |
| 43 | B 树叶子节点越界访问 `m_children` | 11 | 手工布局的典型 bug |
| 44 | `IntrusiveListNode` 析构时不自动摘除 | 12 | 链表悬垂指针 |
| 45 | 侵入式链表不用循环哨兵 | 12 | 多 4 个分支，代码更长 |
| 46 | 环形队列用 `%` 而非掩码 | 12 | 每次一次整数除法（20–40 周期）|
| 47 | 位图的 `1ULL << 64` | 12 | 移位 UB |
| 48 | SPSC 队列的 head/tail 同 cacheline | 12 | 伪共享，吞吐差 3–10 倍 |
| 49 | SPSC 队列不缓存对侧索引 | 12 | 每次跨核读，吞吐差 2–3 倍 |
| 50 | 混淆 `volatile` 和 `Atomic` | 13 | 没有原子性/内存序保证 |
| 51 | `RwLock` 用在短临界区上 | 13 | 比 `Mutex` 还慢 |
| 52 | `SeqLock` 保护含指针的结构 | 13 | 读者跟到失效指针 → 崩 |
| 53 | 无锁结构没有内存回收方案 | 13 | UAF |
| 54 | 基准测试忘了 `do_not_optimize` | 14 | 测出 0 ns |
| 55 | 基准只报平均值而非最小值 | 14 | 被系统噪声淹没 |
| 56 | 差分 fuzz 的 `Clear` 权重太高 | 14 | 容器永远很小，测不到扩容 |
| 57 | 没测 OOM 路径 | 5,8,14 | 分配失败时泄漏/崩溃 |

---

## E. 一张"选哪个容器"的决策表

| 需求 | 用这个 | 不要用 |
|---|---|---|
| 一堆同类对象，顺序遍历 | `Vector` | `List` |
| 元素数通常 ≤ N，偶尔更多 | `SmallVector<T,N>` | `Vector` |
| 元素数有硬上限，不能分配 | `FixedVector<T,N>` | `Vector` |
| 大小固定，编译期已知 | `Array<T,N>` | `Vector` |
| 大小固定，运行期确定，需要稳定引用 | `FixedArray<T>` | `Vector` |
| 需要稳定引用 + 可增长 | `SegmentedVector<T,N>` | `Deque` / `List` |
| key→value 查找 | `HashMap`（Swiss Table）| `std::unordered_map` |
| 需要有序遍历 / 范围查询，n > 1000 | `BTreeMap` | `std::map` |
| 需要有序，n ≤ 1000 | `SortedVector` | `BTreeMap` / `std::map` |
| 对象已有，要放进队列且不能分配 | `IntrusiveList` | `List` / `Vector<T*>` |
| 对象已有，要有序且不能分配 | `IntrusiveRedBlackTree` | `BTreeMap` |
| 定容 FIFO | `CircularQueue<T,N>` | `Deque` |
| 字节流缓冲 | `RingBuffer<u8>` | `Vector<u8>` |
| 1 生产者 1 消费者跨线程 | `SpscQueue` | 加锁队列 |
| 多生产者 1 消费者 | 侵入式 `MpscQueue` | MPMC |
| 多生产者多消费者，有界 | Vyukov `MpmcQueue` | 自己发明 |
| 位集合 / 空闲位查找 | `Bitmap` / `BitSet<N>` | `Vector<bool>` |
| 不可变文本 | `String` | `Vector<char>` |
| 文本视图（不拥有）| `StringView` | `char*` + len |
| 字节视图 | `Bytes` / `ReadonlyBytes` | `void*` + len |
| 大量重复的短字符串 | `FlyString` | `String` |
| 文本拼接 | `StringBuilder` | `String` 的 `+` |

---

## F. 进度跟踪表（打印出来贴墙上）

```
阶段  主题                        开始日期   完成日期   验收通过   笔记
───────────────────────────────────────────────────────────────────────
 0    工程基建                    ____      ____      [ ]       docs/notes/00.md
 1    TypeTraits + Utility        ____      ____      [ ]       01.md
 2    错误处理                    ____      ____      [ ]       02.md
 3    迭代器                      ____      ____      [ ]       03.md
 4    算法 + pdqsort              ____      ____      [ ]       04.md
 5    分配器                      ____      ____      [ ]       05.md
 6    智能指针                    ____      ____      [ ]       06.md
 7    StringView / Span           ____      ____      [ ]       07.md
 8    Vector                      ____      ____      [ ]       08.md
 9    String + Format             ____      ____      [ ]       09.md
10    HashTable（Swiss Table）    ____      ____      [ ]       10.md
11    BTree                       ____      ____      [ ]       11.md
12    侵入式 / 队列 / 位图        ____      ____      [ ]       12.md
13    并发（可选）                ____      ____      [ ]       13.md
14    测试 / 基准（贯穿）         ____      ____      [ ]       14.md
───────────────────────────────────────────────────────────────────────
里程碑
 M1 能编译 (0–2)        [ ]      M5 能查表 (10)        [ ]
 M2 能装东西 (3–5,8)    [ ]      M6 能排序 (4,11)      [ ]
 M3 能管资源 (6)        [ ]      M7 内核可用 (5,12)    [ ]
 M4 能处理文本 (7,9)    [ ]
```

**每个阶段的笔记必须回答**：
1. 我本来以为 ___，实际是 ___。
2. 这里为什么不能用更简单的写法？
3. 如果重做一次，我会先做什么？
4. 这一阶段的性能数字（和基线的对比表）。
