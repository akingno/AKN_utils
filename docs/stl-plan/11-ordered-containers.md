# 阶段 11 · 有序容器：B 树（而不是红黑树）

> 难度 ★★★★★ · 预估 2 周 · 依赖：阶段 4、8、10

## 目标

* `BTreeMap<K,V>` / `BTreeSet<T>`：缓存友好的有序关联容器。
* 彻底理解为什么**红黑树在现代 CPU 上是错误的数据结构**。
* `SortedVector<T>`：小数据量下最快的"有序容器"。
* 可选：`IntrusiveRedBlackTree`（内核的 VM 区间树需要节点不分配）。

## 为什么现在做

你的哈希表（阶段 10）已经覆盖了 90% 的关联容器需求。
有序容器只在需要**范围查询 / 有序遍历 / 前驱后继**时才用：
内核的虚拟内存区间（VMA）、定时器队列、文件系统的 extent 树、
调度器的 CFS 红黑树。
做完这一章你就有了完整的容器库。

---

## 1. 红黑树为什么不行

`std::map` / `std::set` 是红黑树。分析 `map<u64, u64>`（16 字节数据）：

```cpp
struct _Rb_tree_node {
    _Rb_tree_color  m_color;    // 4 字节（+ 4 padding）
    _Base_ptr       m_parent;   // 8
    _Base_ptr       m_left;     // 8
    _Base_ptr       m_right;    // 8
    pair<u64, u64>  m_value;    // 16
};                              // = 48 字节，其中 32 字节是开销（67%！）
```

**查找 10^6 个元素**：
* 树高 ≈ 1.4 × log2(10^6) ≈ **28 层**（红黑树的高度上界是 2log2(n+1)）。
* 每层一个节点，节点是单独 malloc 的 ⇒ 地址随机 ⇒ **每层一次 cache miss**。
* 一个 48 字节的节点占一条 cacheline 的 3/4，但你只用到其中的
  `m_left`/`m_right`/`m_value.first` ⇒ **带回来的 64 字节里只有 24 字节有用**。
* **28 次 cache miss × ~100 周期 = 2800 周期**。

对比：**一次 Swiss Table 查找约 1–2 次 cache miss**。
红黑树比哈希表慢 15–20 倍不是夸张。

---

## 2. B 树：把"指针追逐"换成"数组内查找"

### 2.1 核心思想

一个节点存**很多个** key，而不是 1 个。

```
节点大小目标 ≈ 256 字节（4 条 cacheline）
对 u64 key：256 / 8 ≈ 32 个 key 一个节点

树高 = log_32(10^6) ≈ 4 层   ← 而不是 28 层！
```

每层：1 次 cache miss（节点的第一条 cacheline）+ 节点内查找
（扫 32 个 key，顺序访问，剩下 3 条 cacheline 被硬件预取器自动带进来）。

**4 层 × ~100 周期 ≈ 400 周期**，比红黑树快 **7 倍**。
而且内存开销：每个 key 平均摊到的指针开销从 32 字节降到 ~1 字节。

### 2.2 absl::btree 的具体布局

```cpp
// 内部节点和叶子节点用**不同**的大小（叶子不需要 child 指针）
template <typename Params>
struct btree_node {
    btree_node* m_parent;
    u32 m_position;        // 在父节点中的下标
    u32 m_start, m_finish; // 本节点内有效 key 的 [start, finish)
    u32 m_max_count;       // 本节点容量（叶子和内部不同）

    // 以下是变长部分（手工布局）：
    K   m_keys[kNodeSlots];
    V   m_values[kNodeSlots];        // 或 Pair<K,V> m_slots[]
    btree_node* m_children[kNodeSlots + 1];   // 仅内部节点有
};
```

**关键设计决策**：

1. **kNodeSlots 的选择**。absl 的公式：
   ```
   目标节点大小 = 256 字节
   kNodeSlots = max(4, min(64, (256 - 头部开销) / sizeof(slot)))
   ```
   对 `sizeof(slot) == 16`（u64 key + u64 value）：约 14 个 slot。
   对 `sizeof(slot) == 8`：约 30 个。

   > **为什么是 256 而不是 64（一条 cacheline）**：
   > 因为硬件预取器能识别顺序访问，4 条连续 cacheline 的代价
   > 远小于 4 次随机访问。而更大的节点（1024 字节）会让
   > 插入时的元素搬移（memmove）成本上升。256 是实测的甜点。
   > **你应该自己在目标硬件上实测这个参数。**

2. **key 和 value 分开存（SoA）还是放一起（AoS）**？
   * **AoS**（`Pair<K,V> slots[]`）：简单，一次访问拿到 key 和 value。
   * **SoA**（`K keys[]; V values[]`）：节点内查找只扫 keys 数组
     ⇒ 一条 cacheline 能装更多 key ⇒ 查找更快。
     但找到后要再访问 values（可能另一次 cache miss）。
   > **决策**：如果 `sizeof(V) >> sizeof(K)`（比如 `BTreeMap<u32, BigStruct>`），
   > SoA 收益巨大。否则 AoS 更简单。
   > **建议：第一版 AoS，然后把 SoA 做成一个编译期策略开关并实测。**
   > absl 用 AoS；Rust 的 `BTreeMap` 用 SoA。两者都有道理。

3. **叶子节点和内部节点分开分配不同大小**。
   叶子不需要 `m_children` 数组（kNodeSlots+1 个指针 = 120+ 字节），
   所以叶子能装更多 key，或者占更少内存。
   **而 B 树的 90% 以上节点都是叶子**（分支因子 32 时，叶子占 31/32）。
   > 这个优化让内存占用降低约 40%。**absl 做了，一定要做。**

### 2.3 节点内查找：线性还是二分

```cpp
template <typename K>
SearchResult search(K const& key) const {
    if constexpr (kUseLinearSearch) {
        // 线性：无分支预测失败的模式（总是扫到底或提前退出）
        // 对 trivial 的 key + 便宜的比较器，这更快
        for (u32 i = m_start; i < m_finish; ++i)
            if (!m_comp(m_keys[i], key)) return { i, m_keys[i] == key };
        return { m_finish, false };
    } else {
        // 二分：比较次数 log2(32) = 5 次 vs 线性平均 16 次
        // 对昂贵的比较器（String、自定义 comparator）更快
        return binary_search_impl(key);
    }
}
```

**absl 的判定规则**（`btree_params::kIsKeyCompareLinear`）：
```
如果 key 是算术类型或指针，且比较器是默认的 less  →  线性
否则（String、自定义比较器）                      →  二分
```
> **理由**：线性扫描 32 个 `u64` 是 32 次 `cmp` + 一个可预测的循环，
> 全部在 L1 里，约 15–30 周期，而且**可以向量化**。
> 二分是 5 次比较但每次都是不可预测分支，5 × 15 = 75 周期的预测失败。
> **对便宜的比较，线性赢。**
> 对 `String` 比较（每次一个 memcmp 调用），比较次数才是主导，二分赢。
>
> 这是阶段 4 "小 n 用线性扫描" 的直接应用。**务必实测确定阈值。**

**进阶：SIMD 节点内查找**。
对 `u32` / `u64` key，可以用 SSE2/AVX2 一次比较 4/8 个 key：
```cpp
__m256i k = _mm256_set1_epi64x(key);
__m256i v = _mm256_loadu_si256((__m256i const*)(keys + i));
u32 mask = _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(v, k)));
u32 idx = i + __builtin_ctz(mask);     // 第一个 > key 的位置
```
这让节点内查找降到 ~8 周期。**是 B 树相对哈希表唯一能追赶的地方。**
作为可选优化。

### 2.4 插入与分裂

```
1. 从根向下查找，找到目标叶子（记住路径）
2. 如果叶子未满 → memmove 腾位 + 插入，结束
3. 如果叶子满了：
   a. 先尝试向左/右兄弟"借位"（rebalance）—— ★ 这是重要优化
      如果兄弟有空位，把一部分 key 挪过去，不需要分裂
   b. 否则分裂成两个节点，中位数 key 上移到父节点
   c. 父节点可能也满 → 递归向上，最坏到根（树高 +1）
```

> **"借位"优化（absl 的 `try_shift_to_left/right`）非常重要**：
> 它让顺序插入（最常见的模式！）的节点填充率从 50% 提升到接近 100%。
> 不做这个优化，B 树在顺序插入下每个节点只有一半满 ⇒ 内存翻倍、树高 +1。
> **第一版就要做。**

**顺序插入的特殊优化**：absl 检测"插入位置在节点末尾"的情况，
直接新建一个节点而不是对半分裂。这让顺序构建的 B 树填充率接近 100%。

### 2.5 删除与合并

```
1. 找到元素，从叶子删（如果在内部节点，先和前驱/后继交换）
2. 如果节点元素数 < kMinSlots（通常 kNodeSlots/2）：
   a. 尝试从兄弟借
   b. 否则和兄弟合并，父节点删一个 key，递归向上
3. 根节点只剩 1 个 child → 树高 -1
```
> B 树的删除是最容易写错的部分。**建议策略**：
> 第一版实现"**惰性删除**"——只标记删除不合并，
> 元素数降到容量一半时整体重建。简单得多，而且
> 对"插入远多于删除"的实际负载完全够用。
> 测出问题再实现完整的合并。**不要一开始就写完整删除。**

### 2.6 迭代器

```cpp
struct Iterator {
    btree_node* m_node;
    u32 m_position;
    void increment() {
        if (m_node->is_leaf() && ++m_position < m_node->finish()) return;  // 快路径
        increment_slow();   // 跨节点：向上找父节点，或向下到右子树最左
    }
};
```
> **`++it` 的平均成本**：在叶子内移动（概率 ~(n-1)/n）是 1 条指令；
> 跨节点（概率 1/n）要走 O(log n)。**摊销 O(1)。**
> 顺序遍历整棵树：每个叶子一次 cache miss，总共 n/kNodeSlots 次 miss，
> **比红黑树少 30 倍**。这是 B 树最大的优势之一。

### 2.7 迭代器失效（必须写明）

| 操作 | `std::map` | 我们的 `BTreeMap` |
|---|---|---|
| insert | **不失效任何迭代器/引用** | **全部失效** |
| erase | 只失效被删的 | **全部失效** |

这是用缓存友好性换来的代价。
**对策**：
* 文档里用大写字体写明。
* 调试模式用 generation counter 强制检查（阶段 3）。
* 如果调用方确实需要稳定引用：`BTreeMap<K, OwnPtr<V>>`
  （value 稳定，key 和迭代器仍然不稳定）。

---

## 3. `SortedVector<T>`：n 小的时候它最快

```cpp
template <typename T, typename Compare = Less<T>>
class SortedVector {
    Vector<T> m_data;        // 始终保持有序
public:
    Iterator find(T const& v) const;        // lower_bound，O(log n) 但无分支
    ErrorOr<void> insert(T v);              // lower_bound + memmove，O(n)
    void erase(Iterator);                   // memmove，O(n)
};
```

**什么时候它是最优选择**：
* n ≤ 100（甚至 ≤ 1000）：O(n) 的 memmove 是 **SIMD 的连续内存操作**，
  对 n = 100 个 16 字节元素只是 1600 字节的 memmove，约 50 周期。
  而 B 树的插入要走 log 层 + 可能分裂，也是几十到几百周期。
* **内存占用最小**（零开销，就是一个数组）。
* **遍历最快**（纯顺序）。
* **构建最快**（全部 append + 一次 sort，O(n log n) 但常数极小）。

> **实测经验**：在 n < 500 时 `SortedVector` 的查找和插入**都**比
> `absl::btree_map` 快；n < 10000 时查找仍然不输（因为纯连续内存）。
> **内核里的绝大多数有序集合都在这个规模内。**
> folly 的 `sorted_vector_map` / `sorted_vector_set` 就是为此存在的。
>
> **强烈建议：先实现 `SortedVector`（半天工作量），
> 它可能就满足了你内核里 80% 的有序容器需求。** 再决定是否要 B 树。

---

## 4. `IntrusiveRedBlackTree`：内核真正需要红黑树的地方

虽然 B 树更快，但有一个场景红黑树不可替代：
**节点不能动态分配，且节点必须嵌在被管理的对象里**。

```cpp
// 内核的虚拟内存区域（VMA）树：
class Region : public IntrusiveRedBlackTreeNode<FlatPtr, Region> {
    VirtualRange m_range;
    // ... 节点指针就在 Region 自己身上，不需要额外分配
};
IntrusiveRedBlackTree<FlatPtr, Region> m_regions;
```
为什么不能用 B 树：B 树的节点存的是 key 的**副本**，
而且 B 树的节点要分配 —— 在"处理页错误时不能分配内存"的路径上不可用。
侵入式红黑树的插入/删除**完全不分配**。

> SerenityOS 内核的 `AddressSpace` 就是用 `IntrusiveRedBlackTree<FlatPtr, Region>`。
> `AK/IntrusiveRedBlackTree.h` 是很好的参考。
>
> **建议：推迟到你内核真正需要的时候再做。**
> 但要在设计上留意：侵入式容器（阶段 12）和这个是一类东西。

---

## 5. 验收标准

- [ ] **与 `std::map` 的差分 fuzz**：10^7 次随机操作
      （insert/erase/find/lower_bound/upper_bound/遍历），
      key 用 `u64` 和 `String` 各跑一遍。
      每步比对 ① size；② 全量有序遍历结果；
      ③ `lower_bound`/`upper_bound` 的返回位置。
- [ ] **B 树不变式检查器**（debug 构建每次修改后调用）：
      ① 每个非根节点的元素数在 `[kMinSlots, kNodeSlots]` 内；
      ② 所有叶子在同一深度；
      ③ 每个节点内 key 有序；
      ④ 父节点的 key 严格分隔子节点的 key 范围；
      ⑤ `m_parent` / `m_position` 自洽。
      **这个检查器是 B 树唯一可行的调试手段，必须先写它。**
- [ ] 内存占用：10^6 个 `(u64, u64)`
      | 容器 | 目标 |
      |---|---|
      | `std::map` | 基线（约 48 MB）|
      | 我们的 `BTreeMap` | **≤ 基线的 40%**（约 19 MB）|
      | `absl::btree_map` | 对比参考 |
- [ ] 性能（10^6 元素，表 >> L3）：
      | 操作 | 目标 |
      |---|---|
      | 查找 | ≤ `std::map` 的 25% 时间 |
      | 顺序遍历 | ≤ `std::map` 的 10% 时间 |
      | 随机插入 | ≤ `std::map` 的 60% 时间 |
      | 顺序插入 | ≤ `std::map` 的 30% 时间 |
      与 `absl::btree_map` 对比达到 80% 以上。
- [ ] 顺序插入 10^6 个元素后，节点平均填充率 ≥ 90%
      （证明"借位"和"末尾插入"优化生效）。
      不做优化的话这个数是 50%。
- [ ] `kNodeSlots` 参数扫描：在 {4, 8, 16, 32, 64, 128} 下测查找性能，
      画出曲线，确认你选的值在最优点附近。
- [ ] 线性 vs 二分节点内查找的交叉点实测（对 `u64` 和 `String` 两种 key）。
- [ ] `SortedVector` 在 n ≤ 500 时查找性能 ≥ `BTreeMap`
      （验证"小数据量用数组"的判断）。
- [ ] ASAN/UBSAN 干净；特别注意手工布局的变长节点
      （`m_children` 在叶子节点上不存在，越界访问它是最容易犯的错）。

## 参考源码

| 内容 | 位置 |
|---|---|
| **absl B 树** ★★ 主要参考 | `absl/container/internal/btree.h` + `btree_container.h`（~2800 行。重点读：`btree_node` 的布局计算、`btree_params::kNodeSlots` 的推导、`linear_search_impl` / `binary_search_impl`、`try_shift_to_left_and_merge`、`split`、`rebalance_or_split`）|
| absl B 树的设计说明 | https://abseil.io/docs/cpp/guides/container（"btree" 一节）+ `btree.h` 的文件头注释 |
| SoA 布局的 B 树 | Rust `library/alloc/src/collections/btree/node.rs`（key 和 value 分开数组，注释非常详细）|
| 侵入式红黑树 ★ | `AK/IntrusiveRedBlackTree.h` + `AK/RedBlackTree.h`（AK 的实现很干净，~500 行）|
| 红黑树基线 | libstdc++ `include/bits/stl_tree.h`（看 `_Rb_tree_node` 的 48 字节布局，和 `_M_insert_and_rebalance`）|
| SortedVector ★ | `folly/sorted_vector_types.h`（注释里有一段关于"什么时候该用它"的讨论，很值得读）；EASTL 的 `vector_map.h` / `vector_set.h` |
| B 树的理论 | Comer, "Ubiquitous B-Tree" (1979)；更现代的缓存分析见 "Cache-Oblivious B-Trees" (Bender et al.) |
| 节点内 SIMD 搜索 | 论文 "FAST: Fast Architecture Sensitive Tree Search on Modern CPUs and GPUs" (Kim et al., SIGMOD 2010) |

## 练习（按顺序，这就是实施路线）

1. **先实现 `SortedVector`**（半天）。跑差分 fuzz。
   测性能。**然后认真评估：你的内核真的需要 B 树吗？**
   如果所有有序集合都 < 1000 个元素，答案可能是"不需要"，
   你可以把这两周投到阶段 12 或 13。**这是一个真实的工程决策。**

2. 实现 B 树的**不变式检查器**（在还没有 B 树的时候先写它的签名和文档）。
   然后实现**只有插入和查找**的 B 树（不支持删除）。
   每次插入后调用检查器。跑 fuzz。

3. 加"借位 + 末尾插入"优化。测量顺序插入的填充率变化（50% → 90%+）。

4. 实现惰性删除（标记 + 阈值重建）。跑删除的差分 fuzz。

5. 实现完整的删除（借位 + 合并）。
   **这一步最容易出 bug**，依赖不变式检查器 + fuzz。

6. `kNodeSlots` 参数扫描实验，画曲线。
   同时测"节点大小 = 64 / 128 / 256 / 512 / 1024 字节"的影响。
   用 `perf stat -e cache-misses,LLC-load-misses` 解释曲线形状。

7. 实现线性和二分两种节点内查找，对 `u64` key 和 `String` key
   分别找出交叉点。和 absl 的判定规则（算术类型 → 线性）对比，
   看你的结论是否一致。

8. **"红黑树 vs B 树"的完整对比实验**，这是本章的核心收获：
   对 10^6 个 `(u64,u64)`，测量并用 `perf stat` 解释：
   | 指标 | std::map | BTreeMap |
   |---|---|---|
   | 查找耗时 | | |
   | `cache-misses` | | |
   | `LLC-load-misses` | | |
   | `instructions` | | |
   | IPC | | |
   | RSS | | |
   你会看到一个有意思的现象：**B 树执行的指令数可能更多**
   （节点内要扫 32 个 key），但耗时少 4 倍 ——
   因为它的 IPC 高得多（没在等内存）。
   **"指令数不等于性能"这个认识，是整个计划想教给你的核心思想。**

9. （可选，硬核）实现 AVX2 的节点内搜索，对 `u64` key 测量提升。
   然后思考：如果节点内搜索降到 8 周期，而每层的 cache miss 是 100 周期，
   这个优化的上限是多少？（答案：树高 4 层，总 400 周期里节点内搜索
   原本占 4×25=100 周期，优化到 4×8=32 周期 ⇒ 总体快 17%。
   **做这个估算比做优化本身更重要** —— 它告诉你优化的天花板在哪。）
