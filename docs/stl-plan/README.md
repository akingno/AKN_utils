# 从零实现一套缓存友好的 C++17 STL —— 分阶段实施计划

> 目标读者: 魔法师Akingno（本仓库作者）
> 目标: 为自研操作系统 / 无标准库环境，实现一套**缓存友好、快速、标准、专业**的容器与基础设施库。
> 约束: C++17 + GCC，`-ffreestanding -fno-exceptions -fno-rtti`，尽量不依赖编译器扩展与标准库。
> 参考实现: Facebook **folly**、**EASTL**、SerenityOS **AK**、Google **abseil**。

---

## 0. 这份计划怎么用

这不是一份"照抄就能跑"的代码清单，而是一份**学习路线 + 设计决策说明书**。
每个阶段的结构固定为：

| 小节 | 作用 |
|---|---|
| 目标 | 这一阶段结束时你能做到什么 |
| 为什么现在做 | 依赖关系，为什么不能提前/推后 |
| 背景知识 | 需要先理解的硬件/语言机制 |
| 算法选择 | **候选方案对比 + 为什么选它**（这是本计划的核心价值） |
| API 清单 | 要实现的接口，按"必须 / 建议 / 可选"分级 |
| 实现要点与坑 | 真正会卡住你的地方 |
| 验收标准 | 可量化的 Definition of Done |
| 参考源码 | folly / EASTL / AK / abseil 的对应文件，读哪一段 |
| 练习 | 做完能真正加深理解的小任务 |

**建议节奏**: 一个阶段 1～2 周（每天 2～3 小时）。总计约 6～9 个月。
**不要跳阶段**。第 9 阶段（哈希表）之所以能写得又快又短，完全依赖第 1、3、5 阶段
打下的 `type_traits`、迭代器、分配器基础。跳过去你会把三件事混在一起 debug。

---

## 1. 设计哲学：我们和 std:: 的分歧点

在动手之前必须先把立场定下来，否则写到一半会反复推翻设计。
以下是**刻意偏离标准**的地方，每一条都有明确理由。

### 1.1 不抛异常，用 `ErrorOr<T>`

内核里没有 unwinder，`-fno-exceptions` 是硬约束。因此：

* 所有可能失败的操作（分配、IO、解析）返回 `ErrorOr<T>`，**不是** `bool` + 输出参数。
* 构造函数不能失败。凡是需要分配的类型，都提供
  `static ErrorOr<Self> create(...)`，构造函数只做不会失败的事。
  这是 AK 后期大重构的方向（`try_create` / `MUST` / `TRY`），非常值得学。
* `Vector::push_back` 分两套：`ErrorOr<void> try_append(T)` 和
  `void append(T)`（后者在分配失败时直接 panic）。内核代码用前者，
  测试和确定不会失败的路径用后者。

> **这一条会影响每一个容器的签名，所以必须在第 2 阶段就定下来。**

### 1.2 不做"任意 Allocator 模板参数"，但要可换分配器

`std::vector<T, A>` 把分配器塞进类型里，导致 `vector<int, Arena>` 和
`vector<int>` 是**两个无法互相赋值的类型**，还要配一整套
`allocator_traits` / `rebind` / `propagate_on_container_copy_assignment`。
这套机制的复杂度占了标准库容器代码量的三成以上，而 99% 的使用者只用默认分配器。

我们的方案（接近 EASTL + `std::pmr` 的折中）：

* 容器默认持有一个 `Allocator*`（类型擦除，虚函数或函数指针表）。
  `Vector<T>` 是**一个**类型，可以在运行期换分配器。
* 对性能极端敏感的场合，提供 `Vector<T, InlineStorage<N>>` 这种
  **静态分配策略**特化（EASTL 的 `fixed_vector`）。
* 分配器接口是 **sized + aligned deallocate**：
  `deallocate(ptr, size, align)`。这让 arena / slab 分配器不必在每块内存前面
  挂一个 header 来记录大小 —— 每次分配省 8～16 字节，并且小对象不再被挤到
  cacheline 边界外。这是对 `std::allocator` 最重要的一处改进。

### 1.3 缓存友好优先于"渐进复杂度优先"

这是整套库最重要的取向。几条铁律：

* **链式结构能换成数组就换**。
  `std::map`（红黑树）→ **B 树**；`std::unordered_map`（拉链）→ **Swiss Table**；
  `std::list` → 侵入式链表（只在不能分配时用）或 `Vector`。
* **小尺寸内联**。`SmallVector<T, N>`、SSO 字符串：N 个元素以内不碰堆。
  实测中绝大多数容器的 size 都很小（folly 内部统计 `vector` 的中位数 size 是 0～4）。
* **数据与元数据分离**。哈希表把 1 字节的"控制字节"单独放一个数组，
  一次 cacheline 能扫 64 个槽位的存在性，而不是 64/sizeof(slot) 个。
* **把"指针追逐"换成"下标计算"**。
  能用 `uint32_t` 索引就不用 64 位指针（省一半内存 = 省一半 cache miss）。

### 1.4 迭代器失效规则可以比标准更宽松

`std::map` 承诺"插入不失效任何迭代器/引用"，这个承诺直接判定了它必须是
节点式容器，也就判死了它的性能。我们的 `BTreeMap` **不做这个承诺**。
作为交换，它快 3～5 倍、省 3 倍内存。

但**必须把失效规则写进文档和注释**。宽松不等于随便。

### 1.5 不要"尽量兼容 std"，要"刻意可替换"

API 命名与语义尽量贴 `std::`（`begin/end/size/push_back`），
这样标准算法、range-for、结构化绑定都能直接用，而且你能写
**差分测试**：同一串随机操作同时跑在 `akn::Vector` 和 `std::vector` 上比结果。
这是第 14 阶段的核心手段，也是你能快速建立信心的唯一办法。

但不要为了 ABI 兼容做任何妥协 —— 那是 libstdc++ 身上最重的枷锁
（`std::unordered_map` 之所以必须是拉链，就是因为 ABI 冻结了）。

---

## 2. 路线图总览

```
   ┌─ 阶段 0  工程基建：freestanding 环境 / 构建 / 测试框架 / 不可避免的内建
   │
   ├─ 阶段 1  TypeTraits + Utility          ← 一切的地基
   │
   ├─ 阶段 2  错误处理：Optional / ErrorOr / TRY / Variant
   │
   ├─ 阶段 3  迭代器体系
   │
   ├─ 阶段 4  算法基石 + 排序（pdqsort）
   │
   ├─ 阶段 5  分配器：Arena / Slab / SizeClass / TLSF / Buddy   ★ 内核核心
   │
   ├─ 阶段 6  智能指针：OwnPtr / RefPtr(侵入式) / SharedPtr + WeakPtr
   │
   ├─ 阶段 7  StringView + Span
   │
   ├─ 阶段 8  Vector / SmallVector（可重定位优化）
   │
   ├─ 阶段 9  String（SSO）+ StringBuilder + 格式化
   │
   ├─ 阶段 10 哈希函数 + HashTable（Swiss Table）        ★ 本计划技术含量最高
   │
   ├─ 阶段 11 有序容器：BTreeMap / BTreeSet
   │
   ├─ 阶段 12 侵入式容器 + 队列 + 位图                    ★ 内核专用
   │
   ├─ 阶段 13 并发容器（可选）：Atomic 封装 / SPSC / MPMC / Epoch 回收
   │
   └─ 阶段 14 测试 / 差分 fuzz / 基准 / 性能分析方法论     ← 贯穿全程，建议提前读
```

### 依赖关系（哪些可以并行）

```
0 → 1 → 2 → 3 → 4
          ↓    ↓
          5 ───┴→ 6
          ↓       ↓
          7 → 8 → 9
                  ↓
              10 → 11
                  ↓
                  12 → 13
```

* 阶段 **7（StringView）** 只依赖 1 和 3，可以在做 5/6 的时候穿插写完，难度低、提振信心。
* 阶段 **12（侵入式容器）** 只依赖 1，不依赖分配器 —— 如果你的内核急着要调度器队列，
  可以在阶段 1 之后立刻插进去做。
* 阶段 **14** 的内容（测试框架、差分 fuzz）建议在阶段 0 就先搭一半，否则后面每个阶段都在裸奔。

---

## 3. 里程碑与验收

| 里程碑 | 包含阶段 | 可量化的完成标志 |
|---|---|---|
| **M1 能编译** | 0–2 | `-ffreestanding -fno-exceptions -fno-rtti -Wall -Wextra -Werror` 下零警告编过；测试框架能在宿主环境跑起来 |
| **M2 能装东西** | 3–5, 8 | `Vector<int>` 通过与 `std::vector` 的差分 fuzz（10^7 次随机操作）；ASAN/UBSAN 干净 |
| **M3 能管资源** | 6 | `RefPtr` 在 TSAN 下 8 线程 10^7 次收发无竞争；引用计数内存序经过 litmus test |
| **M4 能处理文本** | 7, 9 | `String` 的 SSO 容量 ≥ 22，`sizeof(String) == 24`；`StringView` 全部接口 `constexpr` |
| **M5 能查表** | 10 | `HashMap<String,int>` 在 10^6 条目下查找吞吐达到 `absl::flat_hash_map` 的 80%，且 ≥ `std::unordered_map` 的 2.5 倍 |
| **M6 能排序** | 4, 11 | `sort` 在已排序/逆序/全等/随机四种输入上都 ≥ `std::sort`；`BTreeMap` 内存占用 ≤ `std::map` 的 40% |
| **M7 内核可用** | 5, 12 | 分配器在无 libc 环境下自举成功；侵入式链表零分配；全库无任何 `.init_array` 条目 |

> **关于 M5 / M6 的数字**: 这些不是拍脑袋定的，是 abseil 和 folly 公开 benchmark 里
> Swiss Table / B 树相对拉链表 / 红黑树的典型倍数。你第一版大概只能到 50%，
> 那是正常的；文档里的"调优清单"告诉你差距通常在哪。

---

## 4. 目录结构建议

```
akn/
├── base/              # 阶段 0–2
│   ├── Platform.h         # 编译器/架构探测、属性宏、assert、panic
│   ├── Types.h            # u8/u16/.../usize，不用 <cstdint> 也能活
│   ├── Builtins.h          # 对编译器内建的唯一封装层（见阶段 0）
│   ├── TypeTraits.h
│   ├── Utility.h          # move/forward/swap/exchange/declval/pair/tuple
│   ├── Assertions.h
│   ├── Error.h            # Error / ErrorOr / TRY / MUST
│   ├── Optional.h
│   └── Variant.h
├── mem/               # 阶段 5–6
│   ├── Allocator.h        # 接口
│   ├── ArenaAllocator.h
│   ├── SlabAllocator.h
│   ├── SizeClassAllocator.h
│   ├── TlsfAllocator.h
│   ├── BuddyAllocator.h
│   ├── MemoryOps.h        # copy/move/fill/uninitialized_*，memcpy 快路径
│   ├── OwnPtr.h
│   ├── RefCounted.h / RefPtr.h / NonnullRefPtr.h / WeakPtr.h
│   └── SharedPtr.h
├── iter/              # 阶段 3
│   ├── IteratorTraits.h
│   ├── ReverseIterator.h
│   └── Ranges.h
├── algo/              # 阶段 4
│   ├── MinMax.h / Copy.h / Fill.h / Rotate.h
│   ├── Sort.h             # pdqsort + 插入排序 + 堆排序 + 排序网络
│   ├── BinarySearch.h
│   └── Hash.h             # 阶段 10：wyhash 风格
├── text/              # 阶段 7, 9
│   ├── StringView.h
│   ├── String.h
│   ├── StringBuilder.h
│   └── Format.h
├── container/         # 阶段 8, 10–12
│   ├── Span.h
│   ├── Array.h / FixedArray.h
│   ├── Vector.h / SmallVector.h
│   ├── HashTable.h / HashMap.h / HashSet.h
│   ├── BTree.h / BTreeMap.h
│   ├── IntrusiveList.h / IntrusiveRedBlackTree.h
│   ├── RingBuffer.h / Deque.h
│   └── Bitmap.h
├── concurrent/        # 阶段 13
│   ├── Atomic.h
│   ├── SpinLock.h         ← 本仓库已有，可直接搬
│   ├── SpscQueue.h / MpmcQueue.h
│   └── EpochGc.h
└── test/              # 阶段 0, 14
    ├── TestSuite.h
    ├── Benchmark.h
    └── Fuzz.h
```

**命名规范**（建议，和 AK 一致，比 std 风格更易读）：
类型 `UpperCamelCase`，函数/变量 `lower_snake_case`，
成员变量 `m_foo`，常量 `kFoo` 或 `FOO`，模板参数 `T` / `Traits`。
标准算法名保持 snake_case 以便和 `std::` 互换。

---

## 5. 阶段索引

| # | 文档 | 主题 | 难度 | 预估 |
|---|---|---|---|---|
| 0 | [00-infrastructure.md](00-infrastructure.md) | freestanding 环境、构建、编译器内建的边界 | ★★☆☆☆ | 3–5 天 |
| 1 | [01-type-traits.md](01-type-traits.md) | TypeTraits + Utility | ★★★☆☆ | 1 周 |
| 2 | [02-error-handling.md](02-error-handling.md) | Optional / ErrorOr / Variant | ★★★★☆ | 1.5 周 |
| 3 | [03-iterators.md](03-iterators.md) | 迭代器体系 | ★★★☆☆ | 1 周 |
| 4 | [04-algorithms.md](04-algorithms.md) | 算法基石 + pdqsort | ★★★★☆ | 2 周 |
| 5 | [05-allocators.md](05-allocators.md) | 分配器全家桶 | ★★★★★ | 2–3 周 |
| 6 | [06-smart-pointers.md](06-smart-pointers.md) | 智能指针 + 原子引用计数 | ★★★★☆ | 1.5 周 |
| 7 | [07-string-view-and-span.md](07-string-view-and-span.md) | StringView / Span | ★★☆☆☆ | 4–5 天 |
| 8 | [08-vector.md](08-vector.md) | Vector / SmallVector | ★★★★☆ | 1.5 周 |
| 9 | [09-string.md](09-string.md) | String（SSO）+ 格式化 | ★★★★☆ | 2 周 |
| 10 | [10-hash-table.md](10-hash-table.md) | 哈希函数 + Swiss Table | ★★★★★ | 2–3 周 |
| 11 | [11-ordered-containers.md](11-ordered-containers.md) | B 树 | ★★★★★ | 2 周 |
| 12 | [12-intrusive-and-queues.md](12-intrusive-and-queues.md) | 侵入式容器 / 环形队列 / 位图 | ★★★☆☆ | 1.5 周 |
| 13 | [13-concurrency.md](13-concurrency.md) | 原子封装 / 无锁队列 / 内存回收 | ★★★★★ | 2–3 周（可选）|
| 14 | [14-testing-and-performance.md](14-testing-and-performance.md) | 测试 / 差分 fuzz / 基准 / perf | ★★★☆☆ | 贯穿全程 |
| A | [appendix-references.md](appendix-references.md) | 参考源码地图、论文、常见坑总表 | — | — |

---

## 6. 开始之前的三条忠告

1. **先读代码，再写代码。** 每个阶段的"参考源码"小节都精确到文件和函数名。
   建议把 folly、EASTL、serenity、abseil 四份源码 clone 到本地，配好 ctags/clangd。
   自己写一遍 `Vector` 之前，先把 `AK/Vector.h` 完整读一遍（它只有 ~700 行，
   是四份实现里最易读的），再去看 `folly/FBVector.h`（看它怎么用 `realloc`）。

2. **每个阶段结束时写一篇笔记**，回答三个问题：
   "我本来以为 X，实际是 Y"、"这里为什么不能用更简单的写法"、
   "如果让我重做一次，我会先做什么"。这比多写 500 行代码值钱。

3. **不要在前期追求零 overhead。** 第一版允许用 `std::` 的东西当脚手架
   （在宿主环境下测），甚至允许用 `malloc`。先让语义对、测试绿，
   再一个一个阶段地把脚手架拆掉。**正确性 → 可测性 → 性能**，顺序不能反。

