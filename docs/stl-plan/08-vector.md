# 阶段 8 · Vector / SmallVector

> 难度 ★★★★☆ · 预估 1.5 周 · 依赖：阶段 1–5

## 目标

* `Vector<T>`：动态数组，`sizeof` 最小、扩容走 relocate、全部 `try_` 版本返回 `ErrorOr`。
* `SmallVector<T, N>` / `FixedVector<T, N>`：内联存储，小尺寸零分配。
* 彻底理解**增长因子**的取舍、`realloc` 的价值、迭代器失效规则。
* 这是你第一个"真正的容器"，会把阶段 1–5 的东西全部串起来。

## 为什么现在做

`Vector` 是所有容器的原型。做完它，你会对
"trait 驱动的优化"、"分配器接口是否够用"、"错误传播是否顺手"
有第一手判断，可以回头修正前面阶段的设计。
**而且后面的 `String`、`HashMap`、`BTree` 都会复用它的扩容逻辑。**

---

## 1. 内存布局：三个字段还是两个

```cpp
// 方案 A：ptr + size + capacity（libstdc++ 用 3 个指针）
T* m_data; u32 m_size; u32 m_capacity;      // 16 字节（有 padding）

// 方案 B：ptr + size + capacity，但 size/capacity 用 u32
T* m_data; u32 m_size; u32 m_capacity;      // 16 字节 ✓
```

> **用 `u32` 而不是 `size_t`。** 理由：
> ① `sizeof(Vector<T>)` 从 24 降到 16 → 一条 cacheline 能放 4 个而不是 2 个。
>   `Vector<Vector<int>>` 这种嵌套结构收益翻倍。
> ② 40 亿个元素的 vector 不存在（10^9 个 `int` 已经 4 GB）。
> ③ 内核里更不可能。
> **AK 用的就是 `u32`**（`AK/Vector.h` 的 `m_size` / `m_capacity` 是 `size_t`，
> 但 `AK/Array` 和很多地方都用 u32；EASTL 可配置）。
> 加一个 `static_assert` + 在 `reserve` 里检查上限。
>
> **但要留一个 `LargeVector<T>`（u64 版本）别名**，万一你要做页表之类的东西。

`sizeof(Vector<int>) == 16`，加上 `HeapStorage` 的 allocator 指针是 24。
**默认用 `GlobalHeapStorage`（0 字节）→ 16 字节。**

---

## 2. 增长因子：1.5 还是 2

### 2.1 内存复用论证（经典但不完整）

扩容时旧块被释放。能否复用它取决于增长因子 k：

```
已释放的总量: cap, k·cap, k²·cap, ... 累加 = cap·(kⁿ-1)/(k-1)
下一次需要:   cap·kⁿ⁺¹ ... 实际是下一次分配 cap·kⁿ

能复用的条件: cap·(kⁿ⁻¹-1)/(k-1) >= cap·kⁿ
→ k² - k - 1 <= 0  →  k <= φ ≈ 1.618（黄金比例）
```
所以 **k = 2 永远无法复用之前释放的内存**（和恰好差 1 个单位），
k = 1.5 可以。这是 folly `fbvector` 和 MSVC STL 选 1.5 的论据。

### 2.2 但这个论证在现代分配器下很弱

* 现代分配器（jemalloc/tcmalloc/mimalloc）按**尺寸类**分配，
  释放的 1024 字节块进的是 1024 类的 free list，
  新要的 1536 字节从 1536 类拿 —— **根本不会复用那块**。
  黄金比例的论证假设了一个"地址连续、首次适配"的分配器。
* k = 1.5 需要更多次 realloc（log_1.5(n) ≈ 1.7 × log_2(n)），
  每次都要拷贝全部元素 → 总拷贝量是 `n·k/(k-1)`：
  k=2 → 2n，k=1.5 → 3n。**k=1.5 的总拷贝量多 50%。**

### 2.3 真正的赢法：`realloc` / `try_resize_in_place`

```cpp
bool grow_in_place(size_t new_cap) {
    return m_allocator->try_resize_in_place(m_data, m_capacity * sizeof(T),
                                            new_cap * sizeof(T), alignof(T));
}
```
如果分配器能原地扩（后面有空闲、或者是 mmap 的大块可以 `mremap`），
**拷贝量就是 0**。这时 k 多小都无所谓。
jemalloc 的 `xallocx`、Linux 的 `mremap`、你自己的 TLSF（检查下一个物理块是否空闲）
都能支持。这是 `fbvector` 真正快于 `std::vector` 的地方（`std::vector`
的接口不允许它用 realloc，因为必须调移动构造函数）。

> **决策**：
> ① 增长因子用 **1.5**（`new_cap = cap + cap/2 + 1`，注意 +1 避免 cap=1 时不增长）；
> ② **优先尝试 `try_resize_in_place`**；
> ③ 小容量时用绝对增量而不是比例（cap 从 0 → 4 → 8 → 12 → 18 → 27…，
>   避免 0→1→2→3 的频繁 realloc）。
> ④ 提供 `reserve_exact()` 让调用者控制（`ensure_capacity` 的精确版本）。
>
> **用 `__builtin_mul_overflow` 检查 `new_cap * sizeof(T)`**（阶段 0 的教训）。

---

## 3. 扩容的核心：`relocate` vs `move`

```cpp
ErrorOr<void> grow_to(u32 new_capacity) {
    if (new_capacity <= m_capacity) return {};

    size_t bytes;
    if (__builtin_mul_overflow(size_t(new_capacity), sizeof(T), &bytes))
        return Error::from_errno(EOVERFLOW);

    // 路径 1：原地扩容（零拷贝）
    if (m_data && try_resize_in_place(bytes)) {
        m_capacity = new_capacity;
        return {};
    }

    // 路径 2：新分配 + 搬迁
    void* raw = allocator().allocate(bytes, alignof(T));
    if (!raw) return Error::from_errno(ENOMEM);
    T* new_data = static_cast<T*>(raw);

    if (m_data) {
        uninitialized_relocate(m_data, m_data + m_size, new_data);
        //  ^ 对可重定位类型：一次 memcpy，不调析构
        //    否则：逐个 move 构造 + 析构
        allocator().deallocate(m_data, size_t(m_capacity) * sizeof(T), alignof(T));
    }
    m_data = new_data;
    m_capacity = new_capacity;
    return {};
}
```

### 性能对比（10^6 个元素，从 0 开始 push_back 到满）

| T | std::vector | 我们（无 relocate）| 我们（有 relocate）| 我们（realloc 命中）|
|---|---|---|---|---|
| `int` | 基线 | ≈ 基线 | ≈ 基线（本来就是 memcpy）| **快 2–3 倍** |
| `String`（SSO）| 基线 | ≈ 基线 | **快 3–5 倍** | **快 5–8 倍** |
| `Vector<int>` | 基线 | ≈ 基线 | **快 4–6 倍** | **快 6–10 倍** |
| `RefPtr<T>` | 基线 | ≈ 基线 | **快 10 倍+**（省掉 N 次原子操作）| 更快 |

> **`RefPtr` 那一行是最惊人的**：`std::vector<shared_ptr<T>>` 扩容时
> 每个元素一次 `fetch_add` + 一次 `fetch_sub`（如果走拷贝）或者至少
> 一次移动构造 + 一次析构（检查 null）。relocate 让它变成 memcpy。

---

## 4. 迭代器失效规则（必须写进文档）

| 操作 | 失效范围 |
|---|---|
| `push_back` / `append` / `emplace_back` | **容量变化时**：全部迭代器、指针、引用；否则只有 `end()` |
| `insert(pos, x)` | `[pos, end()]`；容量变化时全部 |
| `erase(pos)` | `[pos, end()]` |
| `remove_first_matching` / `remove_all_matching` | 全部（实现用 remove-erase）|
| `pop_back` | 只有 `end()` 和被移除元素的引用 |
| `resize` 变大 | 容量变化时全部 |
| `resize` 变小 | 被移除部分 |
| `clear` | 全部 |
| `shrink_to_fit` | 全部（可能重分配）|
| `reserve` | 容量变化时全部 |
| `swap` | 两个容器的全部（或都不失效，取决于实现 —— **写明！**）|

> 把这张表作为 doxygen 注释放在类上面。然后在**调试模式**用
> 阶段 3 的 generation counter **真正强制**它：
> 每次容量变化 `++m_generation`，迭代器记住创建时的 generation。
> 这会抓到你自己使用容器时的大量 bug。

### `swap` 的一个微妙决策

```cpp
void swap(Vector& other) {
    akn::swap(m_data, other.m_data);
    akn::swap(m_size, other.m_size);
    akn::swap(m_capacity, other.m_capacity);
    // 分配器怎么办？
}
```
如果两个 vector 用不同的分配器，交换指针后各自的 `deallocate` 会调错分配器 → 崩。
三种处理：
① 交换分配器指针（标准的 `propagate_on_container_swap`）—— 简单，选这个；
② 要求分配器相同（`VERIFY(m_allocator == other.m_allocator)`）；
③ 退化为逐元素移动。
**选 ①**，并在 `SmallVector`（有内联存储）时特殊处理（见下）。

---

## 5. `SmallVector<T, N>`：内联存储

```cpp
template <typename T, size_t InlineCapacity>
class SmallVector {
    T* m_data;              // 指向 m_inline 或堆
    u32 m_size;
    u32 m_capacity;
    alignas(T) unsigned char m_inline[InlineCapacity * sizeof(T)];

    bool is_inline() const { return m_data == inline_ptr(); }
};
```

### 设计要点

1. **`m_data` 总是有效**（指向内联区或堆），这样 `operator[]` 和 `data()`
   **无分支**。代价：`sizeof` 多 8 字节。
   **替代方案**（folly `small_vector` 用的）：用 capacity 的最高位做标记，
   `data()` 返回 `is_inline() ? inline_ptr() : m_heap_ptr`（一个分支）。
   省 8 字节，但每次访问一个分支。
   **建议：保留 `m_data`（无分支优先）。** 除非 `sizeof` 真的是瓶颈。

2. **移动语义不能简单 memcpy。**
   ```cpp
   SmallVector(SmallVector&& other) {
       if (other.is_inline()) {
           // 必须逐元素搬（或 relocate），因为新对象的内联区地址不同
           m_data = inline_ptr();
           uninitialized_relocate(other.begin(), other.end(), m_data);
           m_size = other.m_size; other.m_size = 0;
       } else {
           m_data = other.m_data;      // 堆：直接偷指针
           ...
       }
   }
   ```
   **这意味着 `SmallVector` 本身不是可平凡重定位的**（当数据在内联区时）。
   所以：
   ```cpp
   template <typename T, size_t N>
   struct IsTriviallyRelocatableTrait<SmallVector<T, N>> : FalseType {};
   ```
   > 这是一个真实的权衡：`SmallVector` 省了小尺寸的分配，
   > 但让 `Vector<SmallVector<T,N>>` 的扩容变慢。
   > **如果你要做 `Vector<SmallVector<...>>`，用 `Vector<Vector<...>>`。**

3. **`N` 的选择**：目标是让 `sizeof(SmallVector<T,N>)` 落在
   一条 cacheline（64 字节）或者半条（32 字节）内。
   `SmallVector<int, 4>` = 16 + 16 = 32 字节 ✓
   `SmallVector<void*, 6>` = 16 + 48 = 64 字节 ✓
   提供一个辅助：
   ```cpp
   template <typename T>
   constexpr size_t inline_capacity_for_cacheline = (64 - 16) / sizeof(T);
   ```

4. **`FixedVector<T, N>`（EASTL 的 `fixed_vector` 带 `bEnableOverflow=false`）**：
   容量上限 N，满了就返回错误，**永不分配**。
   内核的中断上下文里这是唯一可用的"动态"数组。必须有。

---

## 6. 完整的 API 设计（错误处理是重点）

```cpp
template <typename T, typename Storage = GlobalHeapStorage>
class Vector {
public:
    // ---- 构造 ----
    Vector() = default;
    static ErrorOr<Vector> create_with_capacity(u32 n);
    static ErrorOr<Vector> create_filled(u32 n, T const& value);
    Vector(Vector&&) noexcept;
    Vector& operator=(Vector&&) noexcept;
    Vector(Vector const&) = delete;              // ★ 见下
    ErrorOr<Vector> clone() const;               // 显式拷贝

    // ---- 可能失败的操作：try_ 前缀，返回 ErrorOr ----
    ErrorOr<void> try_append(T&& value);
    ErrorOr<void> try_append(T const& value);
    template <typename... Args> ErrorOr<T&> try_emplace(Args&&... args);
    ErrorOr<void> try_reserve(u32 capacity);
    ErrorOr<void> try_resize(u32 size);
    ErrorOr<void> try_resize_uninitialized(u32 size);   // ★ 不初始化，读 IO 用
    ErrorOr<void> try_insert(u32 index, T&& value);
    ErrorOr<void> try_extend(ReadonlySpan<T> other);

    // ---- 不会失败的操作 ----
    void unchecked_append(T&& value);     // 前置条件：size < capacity
    //    ^ 这个很重要：reserve 之后的循环里用它，省掉每次的容量检查
    void remove(u32 index);               // 保序，O(n)
    void unstable_remove(u32 index);      // 和末尾交换，O(1) ★ 必须有
    T    take(u32 index);
    T    take_last();
    void clear();                          // 析构 + 释放内存
    void clear_with_capacity();            // 只析构，保留内存 ★ 必须有

    // ---- 访问 ----
    T& operator[](u32 i);                 // 带断言
    T& at(u32 i);                          // 或 Optional<T&>
    T& first(); T& last();
    Span<T> span();
    T* data();
    // begin/end/rbegin/rend
    u32 size() const; u32 capacity() const; bool is_empty() const;

    // ---- 查找（成员版本比全局算法好用）----
    Optional<u32> find_first_index(T const& value) const;
    bool contains_slow(T const& value) const;   // ★ 名字带 slow，提醒是 O(n)
};
```

### 关键 API 决策

* **禁止隐式拷贝构造**（`= delete`），改为显式 `clone()`。
  理由：拷贝一个 `Vector` 要分配内存，**可能失败**，构造函数不能报错。
  而且禁止隐式拷贝能消除大量意外的 O(n) 拷贝。
  AK 后期就是这么做的（`AK::Vector` 还有拷贝构造，但新代码用 `clone`）。
  > **这一条会让你写代码时略微不方便，但会抓到大量意外拷贝。强烈建议。**

* **`unchecked_append`**：reserve 之后的热循环里用。
  ```cpp
  TRY(v.try_reserve(n));
  for (u32 i = 0; i < n; ++i) v.unchecked_append(compute(i));  // 零检查
  ```
  实测比每次 `try_append` 快 1.5–2 倍（省掉分支 + ErrorOr 的检查）。

* **`unstable_remove`**：和末尾元素交换再 pop。O(1) 而不是 O(n)。
  当顺序不重要时（大多数情况！）这是巨大的优化。
  `std::vector` 没有这个，是真实的缺失。

* **`clear_with_capacity`**：只析构元素，不释放内存。
  循环复用同一个 vector 时必须有（否则每轮一次 malloc/free）。

* **`try_resize_uninitialized`**：读文件/网络时省掉一次 memset。
  对 `read(fd, buf, 1MB)` 这种调用，省掉 1 MB 的 memset
  （~30 μs，和 syscall 本身同量级）。
  用 `static_assert(IsTriviallyDefaultConstructible<T>)` 保护。

---

## 验收标准

- [ ] `static_assert(sizeof(Vector<int>) == 16)`
      `static_assert(IsTriviallyRelocatable<Vector<int>>::value)`
      `static_assert(sizeof(SmallVector<int, 4>) == 32)`
- [ ] **差分 fuzz 与 `std::vector`**：10^7 次随机操作
      （append/insert/remove/resize/clear/reserve/take/operator[]），
      每步比对 size、capacity 下界、全部元素内容。
      用 `Tracked` 作为元素类型，同时比对构造/析构计数。
      **这是本阶段最重要的交付物。**
- [ ] 用 `FailingAllocator`（第 N 次分配失败）遍历 N = 1..100：
      每种失败点下都 ① 返回正确的 Error；② 容器保持有效状态
      （size/capacity 自洽，元素未损坏）；③ 无泄漏。
      **"分配失败后容器仍然可用"是 `ErrorOr` 模型的核心承诺，必须测。**
- [ ] `Tracked` 验证：`Vector<Tracked>` 从 cap 4 扩到 8
      （8 个元素），移动构造次数 = 4（非 relocatable）或 0（relocatable）。
- [ ] `Vector<RefPtr<T>>` 扩容时 ref/unref 次数为 0。
- [ ] ASAN/UBSAN 干净，包括 `operator[]` 越界（debug 下断言）、
      `erase` 后用旧迭代器（debug 下断言）。
- [ ] 性能：`push_back` 10^6 个 `int`（预先 reserve）≤ `std::vector` 的 110%；
      不预 reserve 时 ≤ 90%（realloc 的收益）。
- [ ] `FixedVector<T, N>` 的 `objdump` 里**没有任何 allocate 调用**。

## 参考源码

| 内容 | 位置 |
|---|---|
| 最易读的 Vector ★ 先读这个 | `AK/Vector.h`（~900 行，包含 inline capacity 支持）|
| relocate + realloc 优化 ★ 核心参考 | `folly/FBVector.h`（~1700 行，读 `reserve` / `relocate_move` / `smartRealloc` / `computePushBackCapacity`。注释里有大量关于增长因子和 jemalloc 交互的讨论）|
| fixed / small vector | `EASTL/include/EASTL/fixed_vector.h`、`folly/small_vector.h`（folly 的版本用 capacity 高位做标记，省 8 字节的技巧在这里）|
| 标准实现基线 | libstdc++ `include/bits/stl_vector.h` + `vector.tcc`（看 `_M_realloc_insert` 的异常安全处理 —— 我们不需要，对比一下代码量差距）|
| 增长因子的讨论 | folly 的 `FBVector.h` 文件头注释；MSVC STL 的 issue #1203 |
| `unstable_remove` 的来源 | `AK/Vector.h` 的 `remove(index, /* keep_order */ false)`；EASTL 的 `erase_unsorted` |

## 练习

1. **先写最小版本**：只有 `try_append` / `operator[]` / `size` / 析构。
   用 `NullAllocator` 测 OOM，用 `Tracked` 测生命周期。**然后立刻跑差分 fuzz。**
   在这个最小版本上把 fuzz 跑绿，再加功能 —— 不要一次写完 50 个方法。
2. 测量三种增长策略（k=1.5 / k=2 / k=1.5+realloc）在
   "从 0 push_back 到 10^7 个 `int`" 时的
   ① 总耗时；② 总分配字节数（`StatsAllocator`）；③ 峰值 RSS。
   然后换成 `Vector<String>` 再测一次。
   **做完这个实验你会对增长因子有自己的判断，而不是背结论。**
3. 实现 `try_resize_in_place`（在你的 TLSF 里：检查下一个物理块是否空闲且足够大，
   是则合并），测量它在上面实验里的命中率。
   典型结果：顺序 push_back 场景命中率可以到 70%+，
   因为 vector 是唯一的活跃分配者。
4. 构造一个 `Vector<SelfRef>`（阶段 0 的探测类型 10），
   故意把它标记为 relocatable，然后扩容。观察 `self` 指针指向旧地址 → UAF。
   用 ASAN 抓到。**这个实验会让你永远记住 relocatable 必须 opt-in。**
5. 对比 `remove(i)` 和 `unstable_remove(i)` 在 n = 10^6、
   随机删除 10^5 次时的耗时。预期差 2–3 个数量级。
6. 给 `Vector` 加 generation counter 的调试迭代器，
   写 5 个"迭代器失效"的错误用法，确认都能被抓到：
   ① `for (auto& x : v) v.append(...)`；
   ② `auto it = v.begin(); v.reserve(100); *it;`
   ③ `auto& ref = v[0]; v.append(...); ref = 1;`
   ④ `auto it = v.begin(); v.remove(0); ++it;`
   ⑤ 两个 vector `swap` 后用旧迭代器。
7. （硬核）实现 `Vector::try_insert` 的"一次搬移"版本：
   当需要扩容且要在中间插入时，朴素实现是
   "扩容（搬全部）+ 右移（搬一半）"，而最优是
   "分配新块 + 把 [0,pos) 和 [pos,size) 分两段 relocate 到新位置"。
   省掉一次 n/2 的搬移。测量收益。
   （`std::vector::_M_realloc_insert` 就是这么做的，去读一下。）
