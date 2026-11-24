# 阶段 12 · 侵入式容器 / 环形队列 / 位图

> 难度 ★★★☆☆ · 预估 1.5 周 · 依赖：阶段 1、2（**不依赖分配器**）

## 目标

* `IntrusiveList<T, &T::member>`：**零分配**的双向链表。内核调度器、
  等待队列、脏页链表全靠它。
* `RingBuffer<T, N>` / `CircularQueue<T, N>`：定容环形缓冲。
* `Bitmap` / `BitSet<N>`：位图，内核的 PID 分配、页帧分配、文件系统的块位图。
* `Deque<T>`：分段数组（并且理解为什么你大概不需要它）。
* `Array<T,N>` / `FixedArray<T>`。

## 为什么这一章可以提前做

**它不依赖分配器。** 如果你的内核急需调度器队列或者页帧位图，
可以在阶段 1 结束后立刻插进来做。
这一章的东西是"内核专用"的 —— 标准库里全都没有
（`std::list` 不是侵入式的，`std::bitset` 不能动态调整大小，
`std::deque` 的实现不可控）。

---

## 1. `IntrusiveList`：内核最重要的数据结构

### 1.1 为什么必须是侵入式

```cpp
// std::list<Thread*>：节点是单独分配的
std::list<Thread*> ready_queue;
ready_queue.push_back(thread);     // ← 这里会 malloc！
```
问题：
1. **会分配内存。** 在中断处理、页错误处理、OOM killer 里，
   **你不能分配内存**（分配器可能正持着锁，或者内存已经耗尽）。
2. 一次额外的 cache miss（节点和 `Thread` 对象在不同地址）。
3. **无法从 `Thread*` 反查它在哪些链表里 / O(1) 移除它。**
   调度器要把一个线程从就绪队列移到阻塞队列，用 `std::list`
   必须先 O(n) 找到迭代器。

侵入式链表把 `prev`/`next` 放进对象自己：
```cpp
class Thread {
    IntrusiveListNode<Thread> m_scheduler_node;    // 就绪队列用
    IntrusiveListNode<Thread> m_wait_queue_node;   // 等待队列用
    // ↑ 同一个对象可以同时在多个链表里！
};
using ReadyQueue = IntrusiveList<&Thread::m_scheduler_node>;
```
* `push_back` / `remove`：**零分配，O(1)**。
* 从 `Thread*` 直接 `remove()`（节点就在对象里，知道 prev/next）。
* 一个对象同时属于 N 个链表（N 个节点成员）。

### 1.2 C++17 的实现：成员指针作非类型模板参数

C++17 允许 `auto` 非类型模板参数，所以可以写：

```cpp
template <typename T, typename Container, IntrusiveListNode<T, Container> T::*Member>
class IntrusiveList;

// 用法（AK 风格）
using ReadyQueue = IntrusiveList<&Thread::m_scheduler_node>;
// ↑ 需要一个辅助模板从成员指针推导 T 和 node 类型
```

推导的做法：
```cpp
template <auto Member> struct IntrusiveListMemberTraits;
template <typename T, typename NodeT, NodeT T::*M>
struct IntrusiveListMemberTraits<M> {
    using Owner = T;
    using Node = NodeT;
    static Node& node(T& t) { return t.*M; }
    // ★ 从 Node* 反推 Owner*：这是关键
    static T* owner(Node* n) {
        // 不能用 offsetof（T 可能非标准布局）
        // AK 的做法：在 Node 里存一个 Owner* 回指针（多 8 字节但完全安全）
        return n->m_owner;
    }
};
```

> **从 Node 反推 Owner 的三种方法**：
> 1. **指针算术 + `offsetof`**（Linux 的 `container_of` 宏）：
>    `(T*)((char*)node - offsetof(T, member))`。
>    零空间开销，但对非标准布局类型是 UB，而且 `offsetof` 在
>    有虚基类的类上不可用。**C 里用，C++ 里慎用。**
> 2. **成员指针算术**：理论上可以从 `T::*M` 算偏移，
>    但 C++ 没有标准方法把成员指针转成整数偏移。
> 3. **Node 里存 `T* m_owner`**（AK 的做法）：每个节点多 8 字节，
>    但完全合法、支持任何类型、调试友好。
>
> **建议：方法 3。** 8 字节在一个 `Thread` 对象（几百字节）上无关紧要，
> 而换来的是零 UB。AK 的 `IntrusiveList` 就是这样，用在真实内核里。
> 如果你真的在意那 8 字节（比如节点在 `Page` 结构里，有百万个），
> 再退回方法 1 并用 `static_assert(IsStandardLayout<T>)` 保护。

### 1.3 实现要点

```cpp
template <typename T, typename Container>
struct IntrusiveListNode {
    IntrusiveListNode* m_prev = nullptr;
    IntrusiveListNode* m_next = nullptr;
    T* m_owner = nullptr;           // 方法 3

    bool is_in_list() const { return m_prev != nullptr; }
    void remove();                   // ★ 节点自己能把自己摘下来
    ~IntrusiveListNode() { if (is_in_list()) remove(); }   // ★ 析构时自动摘除
};
```

> **坑 1：析构时必须自动摘除。**
> 如果一个 `Thread` 被销毁而它还在就绪队列里，链表就有了悬垂指针。
> 让 `IntrusiveListNode` 的析构函数自动 `remove()` ——
> 这把一类极难调试的 bug 变成了自动正确。**AK 这么做，必须抄。**
>
> **坑 2：哨兵节点（sentinel）。**
> 用一个嵌在 `IntrusiveList` 里的哨兵节点，让链表变成**循环**的，
> 这样 `insert`/`remove` 完全无分支（不需要判断"是不是头/尾"）：
> ```cpp
> class IntrusiveList {
>     IntrusiveListNode<T, C> m_sentinel;   // m_sentinel.next = 头，prev = 尾
>     // 空链表时 m_sentinel.next == m_sentinel.prev == &m_sentinel
> };
> ```
> 这是 libstdc++ `std::list` 和 Linux `list_head` 的共同做法。
> **省掉 4 个分支，代码还更短。**
>
> **坑 3：`IntrusiveList` 不能拷贝、不能移动**（节点里的 owner 指针
> 和哨兵地址会失效）。`= delete` 掉。
>
> **坑 4：所有权。** 侵入式链表**不拥有**元素。
> 要表达所有权，用 `IntrusiveList<NonnullRefPtr<T>>` 式的变体
> （AK 有 `IntrusiveList` 和一个会 ref 的版本）。
> **一定要在文档里写清楚谁负责销毁元素。**

### 1.4 配套：`IntrusiveRedBlackTree`

同样的思路用在红黑树上 —— 见阶段 11 第 4 节。
内核的 VMA 树、定时器树需要它。

---

## 2. `RingBuffer` / `CircularQueue`

### 2.1 基本实现：容量为 2 的幂 + 掩码

```cpp
template <typename T, size_t Capacity>
class CircularQueue {
    static_assert(is_power_of_two(Capacity), "容量必须是 2 的幂");
    alignas(T) unsigned char m_storage[Capacity * sizeof(T)];
    size_t m_head = 0;       // 读位置（单调递增，不回绕）
    size_t m_tail = 0;       // 写位置（单调递增，不回绕）

    size_t index(size_t i) const { return i & (Capacity - 1); }   // ★ 掩码，不是 %
public:
    size_t size() const { return m_tail - m_head; }      // ★ 无分支，无需 full 标志
    bool is_empty() const { return m_head == m_tail; }
    bool is_full() const { return size() == Capacity; }
};
```

**三个关键技巧**：
1. **容量是 2 的幂**，`% Capacity` 变成 `& (Capacity-1)` —— 省掉一次除法
   （整数除法 20–40 周期，AND 是 1 周期）。
2. **head/tail 单调递增不回绕**，`size()` 就是 `tail - head`。
   这解决了经典的"head == tail 是空还是满"的歧义，
   不需要额外的 `m_full` 标志或者浪费一个槽。
   > 溢出问题：`size_t` 要 2^64 次操作才回绕。即使每纳秒一次也要 584 年。
   > 但如果用 `u32`，42 亿次操作就回绕 —— **仍然正确**，
   > 因为无符号减法的回绕语义正好给出正确的差值。
   > （前提是 size 永远 ≤ 2^31。加 `AKN_ASSERT`。）
3. **不要用 `m_head % Capacity` 存储，要存单调值再按需取模。**

### 2.2 SPSC 无锁队列（单生产者单消费者）

这是**唯一不需要任何原子 RMW 操作**的无锁队列，极快。

```cpp
template <typename T>
class SpscQueue {
    T* m_buffer;
    size_t m_capacity;
    alignas(AKN_CACHELINE_SIZE) Atomic<size_t> m_write {0};   // 只有生产者写
    alignas(AKN_CACHELINE_SIZE) Atomic<size_t> m_read  {0};   // 只有消费者写

    // ★ 缓存读到的对侧索引，减少跨核读取
    alignas(AKN_CACHELINE_SIZE) size_t m_cached_read  {0};    // 生产者私有
    alignas(AKN_CACHELINE_SIZE) size_t m_cached_write {0};    // 消费者私有
public:
    bool try_push(T&& v) {
        const size_t w = m_write.load(MemoryOrder::relaxed);  // 自己写的，relaxed
        if (w - m_cached_read == m_capacity) {
            m_cached_read = m_read.load(MemoryOrder::acquire); // ★ 只在必要时跨核读
            if (w - m_cached_read == m_capacity) return false;
        }
        new (&m_buffer[w & (m_capacity - 1)]) T(move(v));
        m_write.store(w + 1, MemoryOrder::release);           // ★ 发布
        return true;
    }
    bool try_pop(T& out) {
        const size_t r = m_read.load(MemoryOrder::relaxed);
        if (r == m_cached_write) {
            m_cached_write = m_write.load(MemoryOrder::acquire);
            if (r == m_cached_write) return false;
        }
        out = move(m_buffer[r & (m_capacity - 1)]);
        m_buffer[r & (m_capacity - 1)].~T();
        m_read.store(r + 1, MemoryOrder::release);
        return true;
    }
};
```

**三个关键点**：
1. **`alignas(64)` 分开 `m_write` 和 `m_read`。**
   不分开会伪共享：生产者写 `m_write` 会让消费者缓存的 `m_read` 所在
   cacheline 失效。**实测吞吐差 3–10 倍。**
   这是本仓库 `PaddedSpinLock` 同一个道理。
2. **缓存对侧索引**（`m_cached_read`/`m_cached_write`）。
   每次 push 都读 `m_read` 要跨核（~100 周期）。
   缓存起来，只在"看起来满了"时才真的去读。
   **这让吞吐再提升 2–3 倍。** 这是 `rigtorp/SPSCQueue` 的核心优化。
3. **只需要 load/store，没有 CAS、没有 fetch_add。**
   因为每个索引只有一个写者。这就是 SPSC 快的根本原因。

> **MPMC 队列**要复杂得多（CAS 循环 + ABA 问题 + 内存回收）。
> 放到阶段 13。**但先想清楚：你真的需要 MPMC 吗？**
> 很多场景可以用"N 个 SPSC 队列 + 固定分派"替代，快得多。

### 2.3 `RingBuffer<u8>`：字节环形缓冲

串口、键盘、网络、管道都需要它。
特殊优化：**`read(span)` / `write(span)` 批量操作用两次 memcpy**
（因为环形缓冲最多分成两段），而不是逐字节。
```cpp
size_t write(ReadonlyBytes data) {
    const size_t first = min(data.size(), m_capacity - index(m_tail));
    memcpy(m_buffer + index(m_tail), data.data(), first);
    if (first < data.size())
        memcpy(m_buffer, data.data() + first, data.size() - first);
    m_tail += ...;
}
```
逐字节 vs 两次 memcpy：对 4 KB 的写入差 **20–50 倍**。

---

## 3. `Bitmap` / `BitSet`

内核里到处都是：页帧分配、PID 分配、文件系统块位图、中断掩码、CPU 亲和性掩码。

```cpp
class Bitmap {
    u64* m_data;
    size_t m_size;            // 位数
public:
    bool get(size_t i) const { return m_data[i / 64] & (1ULL << (i % 64)); }
    void set(size_t i, bool v);
    void set_range(size_t start, size_t count, bool value);   // ★ 批量，用 memset + 边界掩码

    Optional<size_t> find_first_set() const;
    Optional<size_t> find_first_unset() const;
    Optional<size_t> find_next_set(size_t from) const;
    // ★ 最重要的一个：找连续 N 个空闲位（页帧分配器用）
    Optional<size_t> find_first_fit(size_t count) const;

    size_t count_set() const;      // popcount
};
```

### 核心：用位扫描指令，不要循环

```cpp
Optional<size_t> find_first_unset() const {
    const size_t words = (m_size + 63) / 64;
    for (size_t w = 0; w < words; ++w) {
        const u64 inverted = ~m_data[w];
        if (inverted) {
            const size_t bit = w * 64 + static_cast<size_t>(__builtin_ctzll(inverted));
            //                                              ^ 一条 TZCNT 指令
            return bit < m_size ? Optional<size_t>(bit) : Optional<size_t>{};
        }
    }
    return {};
}
```
**`__builtin_ctzll` 对比逐位循环：快 10–30 倍。**
一次检查 64 位，`ctz` 一条指令定位。
这是整个计划里"必须用编译器内建"最无争议的地方。

### `find_first_fit(count)`：连续空闲块

页帧分配器的核心操作。朴素实现 O(n·count)，优化：
```
1. 用 find_first_unset 找到第一个空闲位
2. 从那里开始，用 find_next_set 找到下一个占用位
3. 中间的空隙长度 = 候选。够了就返回，不够就从占用位之后重新开始
```
这样复杂度是 O(空闲块个数) 而不是 O(位数)。
对"大部分已分配"的位图快几十倍。

### 边界掩码：`set_range` 的正确实现

```cpp
void set_range(size_t start, size_t count, bool value) {
    // 三段：① 第一个不完整的 word；② 中间的完整 words（memset）；
    //       ③ 最后一个不完整的 word
    // 关键是构造边界掩码：
    //   前缀掩码（设置 [bit, 64)）: ~0ULL << bit
    //   后缀掩码（设置 [0, bit)）  : (1ULL << bit) - 1  ← bit == 64 时 UB！
    // ★ bit == 64 的情况必须特殊处理，否则是移位 UB（UBSan 会报）
}
```
> **这是位图实现里最常见的 bug**：`1ULL << 64` 是未定义行为
> （x86 上实际结果是 `1`，因为移位量取模 64）。
> 写法：`count == 64 ? ~0ULL : ((1ULL << count) - 1)`。
> **穷举测试 start ∈ [0,128), count ∈ [0,128) 的所有组合。**

### `BitSet<N>`（编译期大小）vs `Bitmap`（运行期）
前者在栈上/对象内，零分配，`N` 已知时能完全展开循环。
内核的中断掩码、CPU 掩码用前者。页帧位图用后者。**两个都要。**

---

## 4. `Deque<T>`：以及为什么你大概不需要它

`std::deque` 的实现：一个"指针数组（map）"指向固定大小的块（libstdc++ 是 512 字节）。
* 两端 O(1) 插入，**引用稳定**（除了被插入端）。
* 随机访问 O(1) 但需要**两次间接**（map → block → element）。
* 遍历比 vector 慢 2–3 倍。
* 内存开销：每个块的指针 + 块末尾的浪费。

**替代方案（几乎总是更好）**：
| 需求 | 用这个 |
|---|---|
| 定容的 FIFO | `CircularQueue<T, N>` ★ |
| 不定容的 FIFO | `RingBuffer<T>`（可扩容的环形缓冲）|
| 只需要两端 push/pop，不需要引用稳定 | 两个 `Vector`（一个反向）|
| 需要引用稳定的随机访问 | `SegmentedVector<T, N>`（EASTL 有）——
  比 deque 简单，块更大（4 KB），只支持尾部增长 |

> **建议：不实现 `Deque`。** 实现 `CircularQueue` + `RingBuffer` +
> `SegmentedVector`，覆盖所有实际需求且每个都更快。
> 在文档里写明这个决策和理由。

### `SegmentedVector<T, SegmentSize>`（值得做）
```
segments: Vector<T*>     ← 每个指向一个 SegmentSize 个元素的块
```
* 尾部 push：O(1)，**引用永不失效**（块不搬移）。
* 随机访问：`segments[i / N][i % N]`，两次访问但 `/` 和 `%` 对 2 的幂是位运算。
* 遍历：按块顺序，每块内连续 → 接近 `Vector` 的速度。
* **用途**：需要稳定引用的大容器（内核的进程表、inode 缓存）。
  `Vector<T>` 扩容会让所有 `T&` 失效，这常常是问题。
  `SegmentedVector` 解决它而不像 `Deque` 那样慢。

---

## 5. `Array<T,N>` / `FixedArray<T>`

```cpp
template <typename T, size_t N>
struct Array {                     // 聚合类型，可以 Array<int,3> a{1,2,3}
    T m_data[N];
    constexpr T& operator[](size_t i) { AKN_ASSERT(i < N); return m_data[i]; }
    constexpr size_t size() const { return N; }
    constexpr Span<T> span() { return { m_data, N }; }
    // begin/end/front/back/fill/data
};
// N == 0 的特化（不能有 T m_data[0]）

template <typename T>
class FixedArray {                 // 运行期确定大小，但之后不变
    T* m_data = nullptr;
    size_t m_size = 0;
public:
    static ErrorOr<FixedArray> create(size_t n);
    // 没有 push_back / resize —— 这是它和 Vector 的区别，也是它的价值
};
```
> `FixedArray` 的价值：**类型层面表达"大小不会变"** ⇒
> 引用/指针永不失效 ⇒ 调用者可以放心持有指针。
> 而且 `sizeof` 是 16 而不是 Vector 的 16+（没有 capacity 字段的语义负担）。
> AK 有 `FixedArray`，用在内核里存"启动时确定数量"的东西（CPU 列表、NUMA 节点）。

---

## 验收标准

- [ ] `IntrusiveList`：
      ① 一个对象同时在 3 个链表里，各自操作互不影响；
      ② 对象析构时自动从所有链表摘除（用 `Tracked` + 链表完整性检查验证）；
      ③ `objdump` 确认 `append` / `remove` **没有任何 allocate 调用**，
         且因为哨兵节点，`remove` 里没有 null 检查分支；
      ④ 差分 fuzz：和 `std::list<T*>` 对比 10^6 次随机
         append/prepend/remove/遍历。
- [ ] `CircularQueue`：
      ① 穷举测试 Capacity ∈ {1,2,4,8}，所有 push/pop 序列；
      ② `size()` 在 head/tail 回绕（用 `u32` 版本，手动设到 2^32-5）后仍正确；
      ③ `objdump` 确认用的是 AND 而不是 DIV。
- [ ] `SpscQueue`：
      ① TSAN 干净，1 生产者 + 1 消费者传 10^8 个元素，
         **顺序和内容完全正确、无丢失**；
      ② 吞吐 ≥ 50 M ops/s（现代 x86 上 100M+ 是可达的）；
      ③ 去掉 `alignas(64)` 后重测，记录伪共享造成的差距（应该 3 倍以上）；
      ④ 去掉"缓存对侧索引"优化后重测，记录差距。
      **③④ 这两个对比实验是本章最有价值的收获。**
- [ ] `Bitmap`：
      ① `set_range` 穷举测试 start ∈ [0,128), count ∈ [0,128)；
      ② `find_first_fit` 与朴素 O(n·count) 实现的差分测试（10^6 轮随机位图）；
      ③ UBSan 干净（移位 UB 是这里的头号问题）；
      ④ `find_first_unset` 在 10^6 位的位图上 ≤ 1 μs
         （证明用了 ctz 而不是循环）。
- [ ] `SegmentedVector`：push 10^6 个元素后，第 0 个元素的地址不变
      （证明引用稳定）；遍历速度 ≥ `Vector` 的 80%。
- [ ] `static_assert(sizeof(Array<int,4>) == 16)`（无额外开销）。

## 参考源码

| 内容 | 位置 |
|---|---|
| `IntrusiveList` ★ 主要参考 | `AK/IntrusiveList.h`（看它怎么用 `auto` 模板参数 + `m_owner` 回指针）；SerenityOS 内核里的用法见 `Kernel/Scheduler.cpp` |
| C 风格的侵入式链表（经典）| Linux `include/linux/list.h`（`container_of` 宏 + 循环哨兵的教科书实现，必读一次）|
| 工业级侵入式容器 | `boost/intrusive/list.hpp`（有 `link_mode`、`constant_time_size` 等策略，设计值得学）；`folly/IntrusiveList.h` |
| SPSC 队列 ★ 必读 | https://github.com/rigtorp/SPSCQueue （~100 行，注释解释了每个 `alignas` 和每个内存序）；`folly/ProducerConsumerQueue.h` |
| 环形缓冲 | `AK/CircularQueue.h`、`AK/CircularBuffer.h`；`EASTL/bonus/ring_buffer.h` |
| 位图 ★ | `AK/Bitmap.h` + `AK/BitmapView.h`（`find_first_fit` 的实现很值得读）|
| SegmentedVector | `EASTL/bonus/segmented_vector.h`；`folly/container/F14` 里 Vector 变体的 chunk 管理思路类似 |
| 伪共享的测量 | `perf c2c` 的文档；Intel 的 "Avoiding and Identifying False Sharing Among Threads" |

## 练习

1. 先实现 `IntrusiveList`（带哨兵 + 自动摘除），
   用它写一个玩具调度器：N 个"线程"在就绪/阻塞/睡眠三个队列间迁移 10^6 次。
   确认零分配。和用 `std::list<Thread*>` 的版本对比
   ① 耗时；② 分配次数；③ `perf stat -e cache-misses`。
2. 实现 `Linux` 的 `container_of` 版本（方法 1）和 `m_owner` 版本（方法 3），
   对比 `sizeof(Node)` 和性能。然后用一个有虚基类的类型试试方法 1 ——
   你会看到 `offsetof` 的编译错误或 UBSan 报告。
   **这个实验是方法 3 的正当性证明。**
3. SPSC 队列的"三步优化实验"：
   ① 朴素版本（head/tail 在同一 cacheline，每次都读对侧）；
   ② 加 `alignas(64)`；
   ③ 加缓存对侧索引。
   测三次吞吐。预期：① 10M ops/s → ② 40M → ③ 100M+。
   **用 `perf c2c record` 在 ① 上看到 cacheline 弹跳。**
4. 位图的 `set_range` 穷举测试。这个测试会在 30 秒内抓到你所有的边界 bug，
   包括那个 `1ULL << 64`。**先写测试再写实现。**
5. 实现 `find_first_fit` 的两个版本（朴素 vs 跳跃），
   在"90% 已分配"的 10^6 位位图上对比。预期差 20 倍以上。
6. 测量 `RingBuffer<u8>::write` 的逐字节版本 vs 两次 memcpy 版本，
   在写入长度 = {1, 16, 256, 4096} 上对比。
   找出交叉点（通常在 8–16 字节，之后 memcpy 碾压）。
7. （设计题，不写代码）你的内核需要一个"定时器队列"：
   支持插入（带到期时间）、取最早到期、删除任意定时器。
   在 ① 侵入式红黑树；② 侵入式最小堆（但堆不能 O(1) 删除任意元素）；
   ③ 时间轮（timer wheel，Linux 用的）；④ 分层时间轮
   之间做选择，写出你的理由和复杂度分析。
   **这是把本章和阶段 11 的知识综合起来的好练习。**
