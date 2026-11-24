# 阶段 4 · 算法基石 + 排序（pdqsort）

> 难度 ★★★★☆ · 预估 2 周 · 依赖：阶段 1、3

## 目标

* 内存操作层：`copy` / `move` / `fill` / `uninitialized_*` / `destroy`，
  带 `memcpy` 快路径。这是**所有容器的共用底座**。
* 比较与查找：`min/max/clamp` / `equal` / `lexicographical_compare` /
  `lower_bound` / `upper_bound` / 分支预测友好的二分查找。
* 变换：`rotate`（三种算法）/ `reverse` / `partition` / `unique`。
* 排序：**pdqsort**（pattern-defeating quicksort）+ 插入排序 + 堆排序 +
  排序网络 + 整数专用的基数排序。
* 搞懂"为什么无分支代码在现代 CPU 上常常赢"。

## 为什么现在做

`Vector`（阶段 8）扩容时需要 `uninitialized_move_or_relocate`；
`String`（阶段 9）需要 `copy` 的 memcpy 快路径；
`HashTable`（阶段 10）rehash 需要 `relocate`；
`BTree`（阶段 11）节点内查找需要线性/二分混合搜索。
**这些都在这一阶段打好。** 先写算法后写容器，否则容器里会散落大量重复代码。

---

## 1. 内存操作层：`memcpy` 快路径的正确判定条件

这是整个库最赚钱的一处优化，也是最容易写错的一处。

```cpp
// algo/MemoryOps.h
template <typename In, typename Out>
constexpr Out copy(In first, In last, Out out) {
    using T = typename IteratorTraits<In>::ValueType;
    using U = typename IteratorTraits<Out>::ValueType;

    if constexpr (IsContiguousIterator<In>::value
               && IsContiguousIterator<Out>::value
               && IsSame<RemoveCv<T>, RemoveCv<U>>::value
               && IsTriviallyCopyable<T>::value) {
        // 常量求值里不能 memcpy，必须回退
        if (!is_constant_evaluated()) {
            const size_t n = static_cast<size_t>(last - first);
            if (n) __builtin_memmove(to_raw_pointer(out), to_raw_pointer(first),
                                     n * sizeof(T));
            return out + n;
        }
    }
    for (; first != last; ++first, ++out) *out = *first;
    return out;
}
```

### 四个条件，缺一不可

1. **两端都连续**。随机访问不够 —— `deque::iterator` 是随机访问但不连续。
2. **值类型相同（去 cv 后）**。`copy(int*, int*, long*)` 不能 memcpy。
   注意 `copy(const int*, const int*, int*)` **可以**。
3. **trivially copyable**。
4. **不在常量求值中**。用 `__builtin_is_constant_evaluated()`（GCC 9+）。
   GCC 8 及以下没有，那就放弃 `constexpr` 版本。

> **坑 1：用 `memmove` 而不是 `memcpy`。**
> `copy` 的前置条件只禁止"out 落在 [first,last) 内"，但允许
> `out < first` 的重叠（这正是 `copy` 用于向前搬移元素的场景）。
> `memcpy` 要求**完全不重叠**，用它是 UB，而且 glibc 的 memcpy
> 在某些长度上真的会给出错误结果。`copy_backward` 用 `memmove` 同理。
> **只有在你能证明完全不重叠时**（比如 `uninitialized_copy` 到新分配的内存）
> 才用 `memcpy`。

> **坑 2**: `n` 为 0 时不要调 `memmove(dst, nullptr, 0)`。
> 虽然实践中无害，但标准说指针必须有效，UBSan 会报
> "null pointer passed as argument"。加 `if (n)`。

### `uninitialized_*` 系列：异常安全 vs 无异常

```cpp
template <typename In, typename Out>
Out uninitialized_copy(In first, In last, Out out) {
    using T = typename IteratorTraits<Out>::ValueType;
    if constexpr (/* 同上四条件 */) { memcpy 快路径; }

    Out cur = out;
#if AKN_HAS_EXCEPTIONS
    try {
#endif
        for (; first != last; ++first, ++cur)
            new (static_cast<void*>(addressof(*cur))) T(*first);
#if AKN_HAS_EXCEPTIONS
    } catch (...) { destroy(out, cur); throw; }
#endif
    return cur;
}
```
我们 `-fno-exceptions`，所以**回滚逻辑可以全部删掉** ——
这让 `uninitialized_copy` 的代码量减半。但要注意：
构造函数不会抛，**但可能 panic**。如果你的 panic 是可恢复的（不是），
才需要回滚。实践中直接不处理。

必须实现的完整清单：
```
uninitialized_default_construct   // 调默认构造；平凡类型时什么都不做（不是置零！）
uninitialized_value_construct     // 调 T()；平凡类型时 memset 0
uninitialized_fill / fill_n
uninitialized_copy / copy_n
uninitialized_move / move_n
uninitialized_relocate            // ★ 我们独有的，见下
destroy / destroy_n / destroy_at
```

> **坑 3**: `default_construct` 对 `int` **不置零**（`new int` 是未初始化的），
> `value_construct` 对 `int` 置零（`new int()` 是 0）。
> `Vector<int> v(10)` 对应哪一个？标准 `vector` 用 value_construct（全 0）。
> 你可以选择提供 `Vector::resize_uninitialized(n)`（AK 有
> `resize_and_keep_capacity`，folly 的 fbvector 有
> `resize(n, folly::fbvector_detail::uninitialized_t{})`）——
> 读文件到 buffer 的场景能省掉一次 memset，吞吐差别很明显。**建议提供。**

### `uninitialized_relocate`：本库的杀手特性

```cpp
template <typename T>
T* uninitialized_relocate(T* first, T* last, T* out) {
    if constexpr (IsTriviallyRelocatable<T>::value) {
        const size_t n = last - first;
        if (n) __builtin_memcpy(out, first, n * sizeof(T));  // 完全不重叠，memcpy 可用
        return out + n;                                      // 不调析构！
    } else {
        T* cur = out;
        for (; first != last; ++first, ++cur) {
            new (cur) T(move(*first));
            first->~T();
        }
        return cur;
    }
}
```
这一个函数让 `Vector<String>` 的扩容从
"N 次移动构造 + N 次析构"变成"一次 memcpy"。
对 `Vector<Vector<int>>` 这种嵌套结构，提速可以到 5–10 倍。

> `std::vector` **永远做不到这件事**，因为标准要求它调用移动构造函数。
> 这是 folly 的 `fbvector` 存在的主要理由。
> （C++26 的 P1144 "trivially relocatable" 提案试图把它标准化。）

---

## 2. 二分查找：分支预测是主要成本

教科书二分：

```cpp
while (lo < hi) {
    auto mid = lo + (hi - lo) / 2;
    if (cmp(a[mid], key)) lo = mid + 1; else hi = mid;
}
```
问题：每次循环有一个**完全不可预测**的分支（50% 概率），
每次预测失败 15–20 周期。查 10^6 元素要 20 层 → 约 300 周期全花在错误预测上。

### 优化 1：无分支二分（分支变 cmov）

```cpp
template <typename T, typename Cmp>
const T* lower_bound_branchless(const T* base, size_t n, const T& key, Cmp cmp) {
    while (n > 1) {
        const size_t half = n / 2;
        // 关键：用条件**赋值**而不是条件**跳转**
        base += cmp(base[half - 1], key) ? half : 0;
        n -= half;
    }
    return base + (n == 1 && cmp(*base, key) ? 1 : 0);
}
```
GCC 在 `-O2` 下会把 `? half : 0` 编成 `cmov`。
要点：循环次数变成**固定的** `ceil(log2(n))`，与数据无关 → 零分支预测失败。
实测在 n ≥ 1000 时比教科书版本快 2–3 倍。

> **验证方法**：`objdump -d` 确认循环体里没有 `jne`/`je`，只有 `cmovae`。
> 如果编译器仍然生成跳转，试试把三元运算符换成
> `base += half * static_cast<size_t>(cmp(...))`（乘法也是无分支的）。

### 优化 2：预取（prefetch）

无分支二分的问题是**无法乱序预取** —— 下一次访问的地址依赖本次比较结果。
解决：同时预取两个可能的下一个位置。

```cpp
__builtin_prefetch(base + half / 2);
__builtin_prefetch(base + half + half / 2);
```
两条预取里有一条必然是对的。在 n 大到超过 L2 时能再快 30–50%。
这是 "Array Layouts for Comparison-Based Searching" (Khuong & Morin) 论文的结论。

### 优化 3：对小 n 用线性扫描

n ≤ 16（或 cacheline 内）时，线性 `memchr` 式扫描更快：
没有分支预测失败、能向量化、一条 cacheline 全命中。
B 树节点内查找（阶段 11）就靠这个。

```cpp
if (n <= kLinearThreshold) {
    for (size_t i = 0; i < n; ++i) if (!cmp(base[i], key)) return base + i;
    return base + n;
}
```
`kLinearThreshold` 通常取 8–32，**必须实测确定**（取决于 sizeof(T) 和比较器成本）。

### 优化 4（高级）：Eytzinger 布局

把数组按"完全二叉树的层序"重排（根在 [0]，左右子在 [1],[2]…），
二分变成 `i = 2*i + (cmp ? 2 : 1)`。
好处：根和前几层永远在缓存里，访问局部性大幅提升；且下标计算无分支。
坏处：需要预处理，且不支持原地插入。
**适用场景**：只读的查找表（符号表、系统调用表、页表索引）。
在你的内核里这是真实有用的 —— 建议作为 bonus 实现。

---

## 3. 排序：从 introsort 到 pdqsort

这是本阶段的技术核心。

### 3.1 候选算法对比

| 算法 | 平均 | 最坏 | 已排序输入 | 大量重复 | 稳定 | 额外空间 | 评价 |
|---|---|---|---|---|---|---|---|
| 朴素快排 | O(n log n) | **O(n²)** | O(n²) | O(n²) | 否 | O(log n) | 不可用 |
| introsort（`std::sort`）| O(n log n) | O(n log n) | O(n log n) | O(n log n) | 否 | O(log n) | 基线 |
| 归并（`std::stable_sort`）| O(n log n) | O(n log n) | O(n) 可优化 | O(n log n) | **是** | **O(n)** | 要额外内存，内核里慎用 |
| 堆排序 | O(n log n) | O(n log n) | O(n log n) | O(n log n) | 否 | O(1) | 常数大、缓存极差（跳跃访问），只做 fallback |
| **pdqsort** | O(n log n) | O(n log n) | **O(n)** | **O(n·k)** | 否 | O(log n) | ★ 首选 |
| timsort | O(n log n) | O(n log n) | **O(n)** | O(n log n) | **是** | O(n) | 需要稳定时的首选 |
| 基数排序（LSD）| **O(n·w)** | O(n·w) | O(n·w) | O(n·w) | 是 | O(n) | 整数/定长键专用，n 大时完胜比较排序 |

> **结论**：主力用 **pdqsort**，稳定版本用 **timsort**（或归并），
> 整数数组提供 **基数排序** 专用入口。

### 3.2 pdqsort 的五个关键改进

pdqsort（Orson Peters, 2015）是在 introsort 基础上的五处改进。
现在是 Rust 的 `sort_unstable` 和 Boost.Sort 的默认实现。**务必逐条理解。**

#### 改进 1：小区间用插入排序 + "无哨兵检查"版本

```
n <= 24  →  插入排序
```
为什么 24 而不是 16：现代 CPU 的插入排序在 n=24 时仍然比递归快
（无函数调用、顺序访问、短循环）。阈值要实测。

**`unguarded_insertion_sort`**：在快排的递归子区间里，
左边界左侧必然存在一个 ≤ 所有元素的值（上一轮的 pivot），
所以内循环的 `j > begin` 边界检查可以**去掉**：

```cpp
// 普通版本：两个条件
while (j > begin && cmp(*j, *(j-1))) { swap(*j, *(j-1)); --j; }
// 无哨兵版本：一个条件（左边有哨兵保证不会越界）
while (cmp(*j, *(j-1))) { swap(*j, *(j-1)); --j; }
```
省掉一半的循环条件判断。这个技巧在 `std::sort` 里也有
（`__unguarded_linear_insert`）。

#### 改进 2：pivot 选择 —— 中位数 / ninther

```
n <= 128  →  median of 3（begin, mid, end-1）
n >  128  →  ninther（median of medians of 3 groups of 3）
```
ninther（Tukey's ninther）：取 9 个样本，分 3 组各取中位数，再取这 3 个的中位数。
成本 ~13 次比较，但大幅降低选到极端 pivot 的概率。

实现 `sort3`（3 元素排序网络，用于求中位数）：
```cpp
template <typename It, typename Cmp>
void sort2(It a, It b, Cmp c) { if (c(*b, *a)) iter_swap(a, b); }
template <typename It, typename Cmp>
void sort3(It a, It b, It d, Cmp c) { sort2(a,b,c); sort2(b,d,c); sort2(a,b,c); }
```

#### 改进 3：Hoare 分区 + **块式无分支分区**（BlockQuicksort）

这是 pdqsort 最大的性能来源。朴素 Hoare 分区的内循环：
```cpp
while (cmp(*++l, pivot));     // 分支不可预测
while (cmp(pivot, *--r));
```
每个元素一次 50/50 的分支 → 大量预测失败。

块式做法：一次处理 64 个元素，**先把"该交换的下标"收集到小数组里，再统一交换**：

```cpp
constexpr size_t kBlock = 64;
unsigned char offsets_l[kBlock], offsets_r[kBlock];
size_t num_l = 0, num_r = 0;

// 收集阶段：完全无分支
for (size_t i = 0; i < kBlock; ++i) {
    offsets_l[num_l] = static_cast<unsigned char>(i);
    num_l += !cmp(begin[i], pivot);        // ← bool 转 size_t，无分支！
}
// 同理收集 offsets_r（从右往左）

// 交换阶段：次数 = min(num_l, num_r)，分支可预测（循环）
size_t n = min(num_l, num_r);
for (size_t i = 0; i < n; ++i)
    iter_swap(begin + offsets_l[i], end - 1 - offsets_r[i]);
```

**原理**：`num_l += !cmp(...)` 把一个"不可预测的跳转"换成
"一次比较 + setcc + add"。预测失败 15 周期 vs 无分支 2 周期。
实测对随机 int 数组提速 50–80%。

> 这段代码的 `offsets` 用 `unsigned char`（块 ≤ 256），
> 两个数组共 128 字节 = 2 条 cacheline，常驻 L1。

#### 改进 4："pattern-defeating" —— 检测并打破恶意/特殊模式

朴素快排的 O(n²) 来自特定输入模式。pdqsort 的做法：

```cpp
// 分区后，如果某一侧的大小 < n/8（极度不平衡）
if (l_size < n / 8) {
    ++bad_partitions;
    // 不是直接换堆排序，而是在子区间里做几次"随机"交换来打破模式
    // （实际是确定性的：交换固定位置的元素，足以破坏已知的 adversarial 输入）
    if (l_size >= kInsertionThreshold) {
        iter_swap(begin,              begin + l_size / 4);
        iter_swap(pivot_pos - 1,      pivot_pos - l_size / 4);
        if (l_size > 128) { /* 再交换两对 */ }
    }
    if (bad_partitions > limit) { heap_sort(begin, end, cmp); return; }
}
```
* 小量交换 → 打破模式，继续享受快排的速度。
* 累计太多次坏分区 → 退化到堆排序，保证 O(n log n) 上界。
  `limit = bit_width(n)`（约 log2(n)）。

#### 改进 5：处理大量相等元素 —— `partition_left`

如果当前 pivot 和**父调用的 pivot 相等**，说明左区间里全是等于 pivot 的值。
此时用"左分区"（把 `== pivot` 的放左边）一次性消掉它们：

```cpp
// 调用方传入 leftmost 标记和前一个 pivot
if (!leftmost && !cmp(*(begin - 1), *begin)) {
    // *(begin-1) 是上一轮的 pivot，它 == *begin ⇒ 大量相等
    begin = partition_left(begin, end, cmp) + 1;
    continue;
}
```
效果：对 k 个不同值的数组，复杂度是 **O(n·k)** 而不是 O(n log n)。
`sort` 一个只含 0/1 的 10^7 数组，pdqsort 是 O(n)，`std::sort` 是 O(n log n)。

#### 改进 6（pdqsort 有，别漏）：已近乎排序时的提前退出

```cpp
// 分区后如果两侧都很平衡，且前面没有坏分区，尝试"部分插入排序"：
// 允许最多 8 次移动，超了就放弃回到快排
if (already_partitioned && partial_insertion_sort(begin, end, cmp))
    return;    // 整个区间已经有序，直接结束
```
让**已排序输入变成 O(n)**。这是最常见的实际输入模式（追加数据后重排），
值得单独优化。

### 3.3 排序网络：n ≤ 16 的终极优化

对固定的小 n，可以用**完全无分支**的比较交换网络。
`sort4`、`sort8`、`sort16` 可以用已知的最优网络（Batcher / Bose-Nelson）：

```cpp
#define CSWAP(i, j) { auto t = min(a[i], a[j]); a[j] = max(a[i], a[j]); a[i] = t; }
// sort4 的最优网络：5 次比较，深度 3
inline void sort4(int* a) { CSWAP(0,1) CSWAP(2,3) CSWAP(0,2) CSWAP(1,3) CSWAP(1,2) }
```
`min`/`max` 对整数编成 `cmovl`，对浮点编成 `minps`/`maxps` → **零分支**。
对 `int` 的 n=8 排序，网络版本比插入排序快 2–4 倍。

**注意**：只有当"比较交换"能无分支实现时才有意义。
对 `String` 这种比较器昂贵且不能 cmov 的类型，网络没有优势
（因为比较次数比插入排序多）。所以：

```cpp
if constexpr (IsArithmetic<T>::value && IsSame<Cmp, Less<T>>::value) {
    if (n <= 16) { sorting_network(begin, n); return; }
}
```

### 3.4 基数排序：整数数组的降维打击

比较排序的下界是 Ω(n log n)，但基数排序不比较，是 O(n·w/d)。

**LSD 基数排序**（8 位一轮，4 轮排完 32 位整数）：
```
for pass in 0..3:
    统计 256 个桶的计数（一次扫描）
    前缀和得到每个桶的起始偏移
    按桶散布到临时数组（一次扫描）
    交换 src/dst
```
* 2 次 pass 可以合并计数（一次扫描统计所有 4 轮的直方图），省 3 次读。
* **有符号整数**：最高位取反（`x ^ 0x80000000`）后按无符号排。
* **浮点数**：正数 `x ^ 0x80000000`，负数 `~x` —— IEEE754 的巧妙性质，
  变换后按无符号整数排序即得正确的浮点序。
* 空间：O(n) 额外内存。内核里要小心。

**实测**：n = 10^6 的 `uint32_t` 数组，基数排序约 4–6 ms，
pdqsort 约 60–80 ms。**10 倍以上差距。**

> **建议**：提供 `radix_sort(Span<u32>)` / `radix_sort(Span<u64>)` /
> `radix_sort_by_key(Span<T>, KeyFn)` 作为独立入口，
> 并在 `sort` 里加一个判断：
> ```cpp
> if constexpr (IsIntegral<T>::value && sizeof(T) <= 8 && IsDefaultLess<Cmp>)
>     if (n > kRadixThreshold /* ~2000 */ && 有临时内存可用) return radix_sort(...);
> ```
> EASTL 的 `sort.h` 里就有 `radix_sort`，非常值得读。

### 3.5 稳定排序：timsort 还是归并

* 归并排序：简单、O(n) 额外内存、`std::stable_sort` 在内存不足时退化为
  O(n log²n) 的原地归并（`__inplace_stable_sort`）。
* **timsort**：检测输入中已有的"run"（递增或递减序列），
  用栈维护 run 的归并顺序（满足特定不变式以保证平衡），
  对已部分排序的输入是 O(n)。Python / Java 的默认排序。
  对**真实世界数据**（日志、时间序列）通常比归并快 2–5 倍。

**建议**：第一版实现"自底向上归并 + 对已有 run 的检测 +
小块用插入排序"，即 timsort 的简化版。完整 timsort 的
"galloping merge" 和 run 栈不变式比较繁琐，可以作为可选扩展。

---

## 4. 其他必须实现的算法

### `rotate`：三种算法，按迭代器类别选

```
Forward       → 逐个交换法（swap_ranges 循环）     O(n) swap，n + gcd 次
Bidirectional → 三次 reverse                      3n/2 次 swap，缓存友好
RandomAccess  → gcd 循环置换（juggling）           n 次 move，最少移动次数
```
> 有趣的是：**理论上移动次数最少的 gcd 算法在实践中常常最慢**，
> 因为它的访问步长是 gcd，跳跃式访问，缓存极差。
> 三次 reverse 虽然移动 1.5n 次，但全是顺序访问 → 实测更快。
> **这是"缓存友好 > 渐进复杂度"的最好教学例子，务必自己测一遍。**

### `unique` / `remove` / `partition`
标准的 erase-remove 惯用法。`partition` 要有无分支版本（和 pdqsort 共用）。

### `nth_element`
Quickselect（introselect）：用 pdqsort 的分区，只递归包含目标的一侧。
O(n) 平均。中位数查找、TOP-K 都靠它。

### `make_heap` / `push_heap` / `pop_heap` / `sort_heap`
堆排序的 fallback 需要。注意 `sift_down` 的"bottom-up" 优化：
标准 sift_down 每层 2 次比较，Floyd 的改进是先一路下沉到叶子（每层 1 次比较），
再往上回溯 —— 比较次数从 2log n 降到 log n + O(1)。

### `equal` / `lexicographical_compare` / `mismatch`
都要有 `memcmp` 快路径（条件和 `copy` 类似，但还要求类型是
"字节序比较 == 值比较"，即 `unsigned char` / `char`（实现定义）/
或你手工标注的类型）。

> **坑 4**: `memcmp` 对 `int` 数组**不能**用于 `lexicographical_compare`，
> 因为小端机上字节序比较 ≠ 数值比较。只有 1 字节无符号类型安全。

---

## API 清单

**必须**
`copy` `copy_n` `copy_backward` `move` `move_backward` `fill` `fill_n`
`uninitialized_{default,value}_construct{,_n}` `uninitialized_{copy,move,fill}{,_n}`
`uninitialized_relocate` `destroy{,_at,_n}`
`min` `max` `min_element` `max_element` `minmax` `clamp` `iter_swap` `swap_ranges`
`equal` `mismatch` `lexicographical_compare` `find` `find_if` `count` `all/any/none_of`
`lower_bound` `upper_bound` `equal_range` `binary_search`（均为无分支版本）
`reverse` `rotate` `partition` `stable_partition` `unique` `remove{,_if}`
`sort`（pdqsort）`stable_sort` `partial_sort` `nth_element` `is_sorted`
`make_heap` `push_heap` `pop_heap` `sort_heap`
`Less` / `Greater` / `EqualTo` 等函数对象（透明比较器，见阶段 10）

**建议**
`radix_sort` + `radix_sort_by_key`
排序网络 `sort2..sort16`
`lower_bound_eytzinger` + 布局转换函数
`includes` `set_union/intersection/difference`（在 `sorted_vector` 上很有用）
`for_each_chunked`（手动展开 4/8 路，供数值计算用）

**可选**
`inplace_merge`（无额外内存的归并，timsort 的完整版需要）
`shuffle`（需要阶段 13 的随机数；或直接用本仓库的 `ARandom.h`）

---

## 验收标准

- [ ] `copy` 对 `int*` 在 `-O2` 下编译成 `memmove` 调用；
      对 `Tracked*` 编译成逐元素循环。用 `objdump` 确认。
- [ ] `uninitialized_relocate` 对声明了 relocatable 的类型只产生一次 memcpy，
      且 `Tracked` 的析构计数为 **0**（证明没调析构）。
- [ ] `sort` 在以下 6 种输入上都正确且性能达标（n = 10^6 `int`）：
      | 输入 | 要求 |
      |---|---|
      | 随机 | ≤ `std::sort` 的 70% 时间 |
      | 已升序 | **O(n)**，≤ 随机输入的 5% 时间 |
      | 已降序 | ≤ 随机输入的 15% 时间 |
      | 全部相等 | **O(n)**，≤ 随机输入的 5% 时间 |
      | 只有 2 个不同值 | ≤ 随机输入的 20% 时间 |
      | "organ pipe"（升后降）| 不退化到 O(n²) |
      | 对抗性输入（见练习 3）| 不退化到 O(n²) |
- [ ] `sort` 与 `std::sort` 的**差分测试**：10^6 轮随机长度随机内容的数组，
      排序后结果逐元素相同。
- [ ] `lower_bound` 的循环体在 `objdump` 里**无条件跳转**（只有 cmov）。
- [ ] `radix_sort(10^6 个 u32)` ≤ pdqsort 时间的 20%。
- [ ] 全部算法在 ASAN+UBSAN 下干净，且对 n = 0、1、2 的退化输入正确。

## 参考源码

| 内容 | 位置 |
|---|---|
| **pdqsort 原始实现** ★ 必读 | https://github.com/orlp/pdqsort 的 `pdqsort.h`（约 500 行，注释极好，建议逐行读完再自己写）；配套的博客文章解释了每个改进的动机 |
| pdqsort 在 Rust 里的工程化 | `rust/library/core/src/slice/sort.rs` |
| introsort 基线 | libstdc++ `include/bits/stl_algo.h`，搜 `__introsort_loop` / `__final_insertion_sort` / `__unguarded_linear_insert` |
| 基数排序 + tim sort | `EASTL/include/EASTL/sort.h`（EASTL 的 sort.h 是四份实现里算法种类最全的：insertion/shell/heap/merge/quick/radix/bubble/selection/comb/bucket，附带每种的适用场景注释）|
| memcpy 快路径的判定 | libstdc++ `include/bits/stl_algobase.h` 的 `__copy_move` 偏特化族 |
| `uninitialized_*` | libstdc++ `include/bits/stl_uninitialized.h`；对比 `AK/Vector.h` 里内联的简化版 |
| relocate 优化 | `folly/FBVector.h` 搜 `relocate_move` / `relocate_done`；`folly/Traits.h` 的 `IsRelocatable` |
| 无分支二分 + Eytzinger | 论文 "Array Layouts for Comparison-Based Searching" (Khuong, Morin 2017)；代码 https://github.com/patmorin/arraylayout |
| 排序网络 | https://bertdobbelaere.github.io/sorting_networks.html （各 n 的已知最优网络）|
| Floyd 的 sift_down 优化 | libstdc++ `include/bits/stl_heap.h` 的 `__adjust_heap` |

## 练习

1. **先只实现 introsort**（quick + insertion + heap fallback），
   跑通上面的 6 种输入基准，记录数字。
   然后**逐个加入 pdqsort 的 6 个改进**，每加一个重新跑基准并记录。
   你会得到一张"每个改进贡献多少性能"的表 —— 这张表是本阶段最有价值的产出。
   典型结果：块式分区 +50%，部分插入排序让已排序输入提速 20 倍，
   `partition_left` 让大量重复输入提速 5 倍。
2. 三种 `rotate` 实现都写出来，在 n = {10, 1000, 10^6}、
   旋转量 = {1, n/2, n-1} 下测量，用 `perf stat -e cache-misses` 看缓存失效数。
   验证"gcd 算法移动最少但最慢"。
3. 写一个**对抗 `std::sort` 的输入生成器**（median-of-3 killer）：
   利用 libstdc++ 的 median-of-3 pivot 策略，构造让它每次都选到极值的数组。
   验证它能把 `std::sort` 拖到 O(n²)（实际上 introsort 会在 2log n 层后
   切到堆排序，所以是 O(n log n) 但常数极大 —— 测一下慢多少倍）。
   再验证你的 pdqsort 因为有 pattern-defeating 不受影响。
   这个练习会让你真正理解那 5 个改进在防什么。
4. 测量无分支二分 vs 教科书二分，在 n 从 16 到 10^8 的范围内画曲线。
   你会看到交叉点（小 n 时教科书版更快，因为分支预测器能记住模式）。
5. 实现浮点数的基数排序（用上面那个 IEEE754 变换），
   对 10^6 个随机 `float` 排序，与 pdqsort 对比，并验证 `-0.0` / `NaN`
   的处理（提示：NaN 在任何比较下都是 false，基数排序会把它排到末尾 ——
   想清楚这是否是你要的语义）。
