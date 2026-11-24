# 阶段 5 · 分配器：接口设计 + Arena / Slab / SizeClass / TLSF / Buddy

> 难度 ★★★★★ · 预估 2–3 周 · 依赖：阶段 1、2、4

## 目标

* 定下一套**比 `std::allocator` 更好用、更快**的分配器接口。
* 实现五种分配器，每种都知道它的适用场景与失效场景：
  Arena（线性）、Slab（定长池）、SizeClass（通用小对象 + 线程缓存）、
  TLSF（O(1) 实时通用堆）、Buddy（页级）。
* 理解内存分配器的四个核心指标：**吞吐、延迟上界、碎片率、缓存局部性**。
* 为你的内核提供一条完整的内存栈：
  `物理页帧分配器(Buddy) → 内核堆(Slab + SizeClass) → 容器(Arena/默认)`。

## 为什么现在做

容器（阶段 8+）的第一行代码就要调 `allocate`。
如果接口设计错了（比如忘了 `alignment` 参数，或者 `deallocate` 不带 size），
后面每个容器都要改。而且分配器的性能直接决定容器的性能上限 ——
`Vector::push_back` 再怎么优化，如果 `malloc` 要 200 周期也白搭。

---

## 1. 接口设计：为什么不用 `std::allocator`

### 1.1 `std::allocator` 模型的七个问题

1. **分配器是类型的一部分。** `Vector<T, Arena>` 和 `Vector<T>` 是两个
   无法互转的类型。写一个接受"任何 vector"的函数需要模板。
2. **`rebind` 机制。** `list<T, A>` 需要分配 `Node<T>` 而不是 `T`，
   所以要 `A::rebind<Node<T>>::other`。这套机制加上
   `allocator_traits` 的 20 多个可选成员探测，是标准库里最复杂的部分之一。
3. **`deallocate(p, n)` 的 `n` 形同虚设。** 标准要求传，但
   `operator delete` 在 C++14 之前不接受大小，所以 `std::allocator`
   直接把 `n` 丢掉。于是 **malloc 必须自己在每块内存前存 size**
   （典型 8–16 字节头），这是通用分配器最大的空间浪费来源。
4. **对齐支持是后补的。** C++17 才有 `aligned new`。
   过对齐类型（`alignas(64)`）在老代码里要靠手动 over-allocate。
5. **传播语义（propagation）是地狱。**
   `propagate_on_container_copy_assignment` / `_move_assignment` / `_swap` /
   `select_on_container_copy_construction` 四个 trait，
   组合出的行为矩阵几乎没人能完整说清。
6. **无状态假设。** 很多代码隐含假设 `allocator == allocator`（总是 true），
   有状态分配器一旦混用就出错。
7. **`construct`/`destroy` 走分配器。** 为了支持
   `scoped_allocator_adaptor`（uses-allocator 构造），
   每次构造元素都要经过 `allocator_traits::construct` 的层层转发。

`std::pmr` 解决了 1 和 7（类型擦除 + `memory_resource`），
但引入了每次分配一次虚调用，且 `polymorphic_allocator` 仍然是模板参数。

### 1.2 我们的接口

```cpp
// mem/Allocator.h
struct AllocationRequest {
    size_t size;
    size_t alignment;          // 必须是 2 的幂，>= 1
};

class Allocator {
public:
    virtual ~Allocator() = default;

    // 失败返回 nullptr（不抛、不 panic）。调用者负责包成 ErrorOr。
    [[nodiscard]] virtual void* allocate(size_t size, size_t align) = 0;

    // ★ sized + aligned deallocate：必须传回与 allocate 一致的 size/align
    virtual void deallocate(void* ptr, size_t size, size_t align) = 0;

    // 可选：尝试原地扩/缩容。成功返回 true（指针不变）。
    // 这是 fbvector 快于 std::vector 的关键之一。
    [[nodiscard]] virtual bool try_resize_in_place(void* ptr, size_t old_size,
                                                   size_t new_size, size_t align) {
        (void)ptr; (void)old_size; (void)new_size; (void)align;
        return false;
    }

    // 可选：报告实际可用大小（分配器常常给得比要求的多）
    [[nodiscard]] virtual size_t usable_size(void* ptr, size_t size, size_t align) {
        (void)ptr; (void)align; return size;
    }
};

Allocator& default_allocator();          // 全局默认（内核里是 kmalloc 包装）
```

### 1.3 为什么 sized deallocate 这么重要

```
没有 size:  [8 字节 header: size][用户数据 24 字节]  →  实际占 32 字节
有    size:  [用户数据 24 字节]                      →  实际占 24 字节
```

* `Vector<u32>` 存 6 个元素（24 字节）：省 25% 内存。
* 更关键的是**缓存**：header 让每个小对象偏移 8 字节，
  本来能整齐塞进 cacheline 的对象开始跨行。
* Slab/SizeClass 分配器因为"同一 slab 内全是同尺寸"，
  **本来就不需要 header** —— 但如果接口不传 size，它就必须
  从指针反查所属 slab（一次额外的内存访问 + 可能的 cache miss）。

> **代价**：容器必须记住它分配了多少。这很简单
> （`Vector` 本来就有 `m_capacity`），而且是**正确的权衡**。
> `operator delete(void*, size_t)`（C++14）和 jemalloc 的 `sdallocx`
> 都是同一个结论。

### 1.4 容器怎么持有分配器

```cpp
template <typename T, typename Storage = HeapStorage>
class Vector;

// 默认：持有一个 Allocator*（8 字节），运行期可换
struct HeapStorage {
    Allocator* allocator = &default_allocator();
};

// 极致优化：用全局默认分配器，容器里什么都不存（0 字节，EBO）
struct GlobalHeapStorage {
    static Allocator& get() { return default_allocator(); }
};

// 固定容量，完全不分配（EASTL 的 fixed_vector）
template <size_t N> struct InlineStorage { alignas(...) char buf[N]; };
```
`sizeof(Vector<int>)` = 8(ptr) + 4(size) + 4(cap) + 8(allocator*) = **24**。
如果用 `GlobalHeapStorage` 则是 **16**。
> **建议**：默认用 `GlobalHeapStorage`（0 开销、`sizeof` 最小），
> 需要自定义分配器时显式写 `Vector<T, HeapStorage>`。
> 这和 AK 的做法一致（AK 的容器直接调全局 `kmalloc`）。
> 但一定要留出 `HeapStorage` 这条路，否则 arena 分配的容器无法实现。

> **坑 1**: 虚函数调用在热路径上是真实成本（一次间接跳转 + 无法内联）。
> 对 `Vector<int>::push_back` 这种 10 周期的操作，一次虚调用（5–20 周期）
> 很可观。**缓解手段**：
> ① 容器在 `grow` 时按 1.5 倍扩容，所以 `allocate` 的调用频率是 O(log n) 而不是 O(n)；
> ② 提供非虚的 `GlobalHeapStorage` 快路径，内部直接调 `kmalloc`（可内联）。

---

## 2. Arena / 线性分配器（Bump Allocator）

**最快的分配器**：一次指针加法。

```cpp
class ArenaAllocator final : public Allocator {
    u8* m_begin; u8* m_cur; u8* m_end;
    Allocator* m_upstream;           // 用完了向上游要新块
    struct Chunk { Chunk* next; size_t size; };
    Chunk* m_chunks = nullptr;

public:
    void* allocate(size_t size, size_t align) override {
        u8* p = align_up(m_cur, align);
        if (p + size > m_end) { if (!grow(size, align)) return nullptr;
                                p = align_up(m_cur, align); }
        m_cur = p + size;
        return p;
    }
    void deallocate(void*, size_t, size_t) override { /* 什么都不做 */ }
    void reset() { /* 回到第一个 chunk 的开头，一次性释放全部 */ }
};
```

* **allocate**: 3–5 条指令，无分支（除了溢出检查）。
* **deallocate**: 空操作。
* **reset**: O(1) 释放所有对象（如果元素可平凡析构）。

**适用场景（在内核里非常多）**：
* 每个系统调用/每帧/每个请求的临时内存 → 处理完 `reset()`。
* 解析器（AST 节点全在一个 arena，解析完整体丢弃）。
* 编译期/启动期的一次性数据结构。

**不适用**：对象生命周期不一致、长时间运行且不断分配释放。

**实现要点**：
* `align_up(p, a)` = `(uintptr_t(p) + a - 1) & ~(a - 1)`。
  要用 `uintptr_t` 做算术，**不要**在指针上做位运算（UB）。
* chunk 几何增长（每次 2 倍），避免小 chunk 过多。
* 提供 `Marker` / `ScopedMarker`（栈式回滚）：
  ```cpp
  auto marker = arena.mark();
  ... // 临时分配
  arena.release_to(marker);    // 回滚到标记点
  ```
  这就是"栈式分配器"，比 reset 更灵活。
* **必须**提供 `ArenaAllocator::allocate_object<T>(args...)` 并记录
  需要析构的对象链表（如果 `T` 不是平凡可析构）—— 否则 `reset` 会泄漏资源。
  更简单的做法：**只允许平凡可析构的类型进 arena**，用 `static_assert` 强制。
  这是 SerenityOS 和大多数游戏引擎的选择。

---

## 3. Slab / 定长池分配器

**第二快**：一次链表 pop。

```cpp
template <size_t ObjectSize, size_t ObjectAlign>
class SlabAllocator final : public Allocator {
    struct FreeNode { FreeNode* next; };   // ★ 存在空闲块**内部**，零额外空间
    FreeNode* m_free_list = nullptr;
    Allocator* m_upstream;

public:
    void* allocate(size_t size, size_t align) override {
        AKN_ASSERT(size <= ObjectSize && align <= ObjectAlign);
        if (!m_free_list) { if (!add_slab()) return nullptr; }
        FreeNode* n = m_free_list;
        m_free_list = n->next;
        return n;
    }
    void deallocate(void* p, size_t, size_t) override {
        auto* n = static_cast<FreeNode*>(p);
        n->next = m_free_list;
        m_free_list = n;
    }
private:
    bool add_slab() {
        // 向上游要一整页（4 KiB）或多页，切成 N 个 ObjectSize 的块，
        // 全部串进 free list
    }
};
```

**核心技巧：侵入式空闲链表。** `next` 指针存在**空闲块自己的内存里**。
空闲块的内容反正没人用，所以这不占额外空间 —— 零 overhead。

**适用**：内核里数量巨大、尺寸固定的对象：
`task_struct`、`inode`、`page descriptor`、网络 `sk_buff` 头、
容器的 `Node`（如果你写链表）。

**性能**：allocate/deallocate 各 ~3 条指令。比 malloc 快 10–20 倍。

**实现要点**：
* **free list 的顺序影响缓存。** LIFO（上面的实现）让刚释放的块
  立刻被复用 → **大概率还在 L1**。这是对的。
  FIFO 会让你遍历整个 slab，缓存很差。**一定用 LIFO。**
* 新 slab 切块时，应该让 free list 的顺序是**地址递增**的，
  这样连续分配出来的对象地址连续 → 遍历时顺序访问。
* **着色（cache coloring）**：如果每个 slab 都从页边界开始，
  且对象大小是 cacheline 的整数倍，那么所有 slab 的第 0 号对象
  都映射到同一个 cache set → set 冲突。
  解决：每个新 slab 的起始偏移错开一个随机/递增的量（典型 0–63 字节）。
  Linux 的 SLAB 分配器有这个机制（`colour_off`）。
  SLUB（现在的默认）取消了它，因为现代 CPU 的 cache 关联度足够高。
  **建议：先不做，在注释里留记录。**
* **多线程**：见第 4 节的 magazine 机制。单线程 slab 必须加锁，
  而锁的成本（即使是本仓库的 `SpinLock`，~20 周期）
  会**超过分配本身**。这是最重要的设计考量。

---

## 4. SizeClass 分配器 + 线程缓存（通用小对象分配器）

这是 tcmalloc / jemalloc / mimalloc 的核心架构，也是你的内核堆应该用的。

### 4.1 尺寸分级

把任意请求向上取整到预设的尺寸类：

```
8, 16, 24, 32, 40, 48, 56, 64,          // 8 字节步长（≤64）
80, 96, 112, 128,                        // 16 字节步长（≤128）
160, 192, 224, 256,                      // 32 字节步长（≤256）
320, 384, 448, 512, ...                  // 继续按 ~25% 递增
> 32 KiB  →  直接向页分配器要
```
每类一个 slab/free list。

* **内部碎片上界**：相邻类的比值决定。8→16 是 2 倍（请求 9 字节用 16，浪费 44%），
  这就是小尺寸用 8 字节线性步长的原因。大尺寸用 ~1.25 倍几何步长，
  浪费上界 20%。tcmalloc 用 ~88 个类覆盖到 256 KiB。
* **查表而不是计算**：`size → class` 用一个 `u8 size_to_class[kMaxSmall/8 + 1]`
  查表（≤ 32 KiB 时表大小 4 KiB，常驻 L2）。
  比一堆分支快得多，且**无分支**。
  ```cpp
  inline u8 class_of(size_t size) {
      return size <= kMaxSmall ? g_size_to_class[(size + 7) >> 3]
                               : kLargeClass;
  }
  ```

### 4.2 线程缓存（这是多线程性能的全部）

```
线程本地 (无锁)                     中央 (加锁)
┌──────────────────────┐           ┌─────────────────────────┐
│ ThreadCache          │           │ CentralFreeList[class]  │
│  free_list[class] ───┼──批量──→  │  spans / slabs          │
│  （每类一个单链表）   │  ←─批量── │  受 SpinLock 保护       │
└──────────────────────┘           └─────────────────────────┘
       ↑                                      ↑
  99% 的分配在这里                    只在线程缓存空/满时触及
  成本 ≈ 3 条指令，零原子操作           成本 ≈ 一次加锁 + 批量搬 N 个块
```

**关键设计**：
* `allocate`: 从 `tls.free_list[c]` pop。空了就一次从中央拿 **N 个**
  （典型 N = min(32, 批量上限)），**摊销锁成本到 N 次分配**。
* `deallocate`: push 到 `tls.free_list[c]`。
  链表长度超过阈值（典型 2N）就一次还 N 个给中央。
  这叫 **magazine** 机制（Bonwick 的论文）。
* 每个线程的 cache 要**独占 cacheline**（`alignas(64)`），
  否则两个线程的 cache 落在同一行 → 伪共享，比加锁还慢。
  这正是本仓库 `PaddedSpinLock` 要解决的同一类问题。

**跨线程释放的问题**：线程 A 分配、线程 B 释放。
块会进入 B 的 cache，然后可能还给中央。这是正确的，
但会导致"内存在线程间漂移"。mimalloc 用"free list sharding + 延迟归还"
解决得更优雅（每个 page 有一个 `thread_free` 原子链表，
由 owning thread 定期收割）。**第一版不要做这个优化。**

### 4.3 从指针反查尺寸类（当 size 不可知时）

如果你必须支持 `free(ptr)` 不带 size（比如要兼容 C 的 `free`）：
* **方案 A**：每块加 8 字节 header 存 class id。简单，浪费空间。
* **方案 B（推荐）**：页对齐 + 页描述表。
  所有 slab 都是页对齐的，且整页同一尺寸类。
  `ptr & ~0xFFF` 得到页基址，查一个全局的 `PageDescriptor[]`
  （按物理页号索引）得到 class。
  这是 tcmalloc 的 `PageMap`（基数树 / 直接数组）。
  **零 per-object overhead**，代价是一次额外的内存访问（通常 L2 命中）。
* **方案 C**：既然我们的接口是 sized deallocate，**根本不需要反查**。
  只在提供 C 兼容 `free` 时才需要 B。

---

## 5. TLSF：O(1) 最坏情况的通用堆分配器

**这是写内核堆最该学的算法。** Two-Level Segregated Fit（Masmano et al., 2004），
用于实时系统，`malloc`/`free` 都是**常数时间上界**，碎片率低。

### 5.1 核心思想：两级位图索引 + 立即合并

把空闲块按大小分类，分类索引用两级：

```
第一级 (FL) = floor(log2(size))                 → 幂次区间 [2^i, 2^(i+1))
第二级 (SL) = 把这个区间线性切成 2^J 份（典型 J=4 或 5，即 16/32 份）

例：size = 460, J = 4
  fl = floor(log2(460)) = 8          区间 [256, 512)
  sl = (460 - 256) / (256/16) = 12   第 12 个子区间
  → 落在 free_list[8][12]
```

两个位图：
```cpp
u32 m_fl_bitmap;              // 第 i 位 = 第 i 个一级区间是否有空闲块
u32 m_sl_bitmap[kFLCount];    // [i] 的第 j 位 = free_list[i][j] 是否非空
FreeBlock* m_free_list[kFLCount][kSLCount];
```

### 5.2 allocate 是 O(1)：靠位扫描指令

```cpp
void* allocate(size_t size, size_t align) {
    size = adjust_request(size, align);          // 向上取整到对齐 + 最小块
    auto [fl, sl] = mapping_search(size);        // ★ 注意是 search 不是 insert

    // 在 sl_bitmap[fl] 中找 >= sl 的第一个置位
    u32 sl_map = m_sl_bitmap[fl] & (~0u << sl);
    if (!sl_map) {
        // 本级没有，去更高的一级找
        u32 fl_map = m_fl_bitmap & (~0u << (fl + 1));
        if (!fl_map) return nullptr;             // OOM
        fl = __builtin_ctz(fl_map);              // ← O(1)：位扫描
        sl_map = m_sl_bitmap[fl];
    }
    sl = __builtin_ctz(sl_map);                  // ← O(1)

    FreeBlock* blk = m_free_list[fl][sl];        // 链表头，O(1)
    remove_free_block(blk, fl, sl);
    if (block_size(blk) >= size + kMinBlockSize + kHeaderSize)
        split(blk, size);                        // 切下剩余部分，放回对应链表
    mark_used(blk);
    return block_to_ptr(blk);
}
```
**全部操作都是 O(1)**：两次 `ctz`（1 周期）+ 几次链表操作。
没有任何循环、没有"遍历空闲链表找合适的块"。

> **`mapping_search` vs `mapping_insert` 的区别是 TLSF 最容易写错的地方。**
> 插入时按块的实际大小算 (fl, sl)（向下取整）。
> 查找时必须**向上取整**到子区间边界，否则可能选中一个
> "落在正确子区间但实际比请求小"的块：
> ```cpp
> if (size >= kSmallBlockSize) {
>     const size_t round = (1 << (bit_width(size) - 1 - kSLIndexCount)) - 1;
>     size += round;              // ← 关键的一行
> }
> ```

### 5.3 free 是 O(1)：靠边界标签立即合并

每个块有 header，包含"前一个物理块是否空闲"和"本块大小"：

```cpp
struct BlockHeader {
    BlockHeader* prev_phys_block;   // 仅当前块空闲时有效（存在前块的尾部）
    size_t size_and_flags;          // 低 2 位：bit0 = 本块空闲，bit1 = 前块空闲
    // 以下仅空闲块有：
    BlockHeader* next_free;
    BlockHeader* prev_free;
};
```
* 下一个物理块地址 = `(u8*)this + size`（大小存在 header 里 → O(1) 找到）。
* 前一个物理块地址 = `prev_phys_block`（**只在前块空闲时写入前块尾部**）。
* free 时：检查前后物理邻居的 free 标志，合并，重新算 (fl,sl) 插入链表。
  **最多两次合并，O(1)。**

> **空间开销**：每块 8–16 字节 header（64 位系统）。
> 空闲块额外需要 2 个链表指针，但它们存在空闲块体内，不额外占空间。
> 最小块大小 = `sizeof(BlockHeader)` ≈ 32 字节。
> **这就是为什么小对象不该用 TLSF**，要用 SizeClass/Slab。

### 5.4 TLSF 在你内核里的位置

```
┌─────────────────────────────────────────────┐
│ 容器 / 对象                                  │
├──────────────┬──────────────────────────────┤
│ ≤ 32 KiB     │ > 32 KiB                     │
│ SizeClass    │ TLSF（或直接页分配）          │
│ (+线程缓存)  │                              │
├──────────────┴──────────────────────────────┤
│ 页分配器：Buddy                              │
├─────────────────────────────────────────────┤
│ 物理内存 / E820 map                          │
└─────────────────────────────────────────────┘
```
也完全可以**只用 TLSF 当整个内核堆**（SerenityOS 的 kmalloc 更接近这个思路，
它是一个简化的 free-list + size class 混合）。
TLSF 的参考实现只有 ~700 行 C，是最值得完整读一遍的分配器代码。

---

## 6. Buddy 分配器：页级

```
阶 (order):  0=4KiB, 1=8KiB, 2=16KiB, ... , 10=4MiB
free_list[order] = 该阶的空闲块链表
```
* **allocate(order)**：若 `free_list[order]` 空，向上找到第一个非空的 `k > order`，
  取出一块，反复对半切（每切一次把"伙伴"放进下一阶的链表），直到得到 order。
  O(log N)，但 N 是阶数（≤ 11），所以实际是常数。
* **free(ptr, order)**：计算伙伴地址
  `buddy = ptr ^ (1 << (order + PAGE_SHIFT))` —— **一次 XOR！**
  如果伙伴也空闲且同阶，合并，升阶，递归。
* 用一个位图记录每块是否空闲（或者直接用链表 + 页描述符里的标志）。

**优点**：合并极快（XOR 找伙伴）、无外部碎片（所有块都是 2 的幂且对齐）、
天然满足"大块必须对齐"（DMA 需要）。
**缺点**：内部碎片最坏 2 倍（请求 5 页 → 给 8 页）。
所以它只做**页级**分配，上面再压一层 slab/sizeclass 处理小对象。
Linux 就是这个两层结构（Buddy + SLUB）。

**实现要点**：
* 伙伴的 XOR 公式要求整个被管理区域**按最大阶对齐**。
  如果你的物理内存起点不是 4 MiB 对齐，要先裁掉一截或者分区管理。
* 页描述符数组（`struct Page`）按物理页号索引，存 order、refcount、flags。
  这个数组本身也要内存 —— 启动期用 arena 从一块固定区域切出来。
* **这是你内核启动序列的核心难点**："还没有分配器的时候怎么给分配器分配内存"。
  标准答案：bootstrap arena（从内核镜像末尾线性切）→
  建页描述符数组 → 初始化 buddy → 把 bootstrap arena 剩余部分还给 buddy。

---

## 7. 多线程与分配器（必读）

本仓库的 `SpinLock.h` 就是为这里准备的。

| 分配器 | 并发策略 |
|---|---|
| Arena | 通常**每线程一个**（thread-local arena）。共享 arena 要加锁，但 bump 的临界区只有几条指令，`SpinLock` 合适。更好：用 `fetch_add` 原子 bump（无锁！）—— 但就没法 `split`，只能纯线性。 |
| Slab | 单线程用，或每线程一个 + 中央池（magazine） |
| SizeClass | 线程缓存无锁 + 中央 free list 加锁。**这是正解。** |
| TLSF | 单把锁。临界区较长（位扫描 + 链表 + 可能的 split），**用 `std::mutex` 风格的阻塞锁而不是自旋锁**，或者分区（每个 CPU 一个 TLSF 实例）。 |
| Buddy | 单把锁（分配频率低，页级分配本来就不频繁）。或 per-NUMA-node 一个。 |

**用本仓库 `SpinLock` 的注意事项**：
* `SpinLock` 的临界区必须是**纳秒级**。TLSF 的 `allocate` 在最坏情况
  （要 split + 更新两个位图 + 4 次链表操作）可能上百周期，
  在 16 核争抢下自旋锁会把 CPU 烧光。
* 用 `PaddedSpinLock` 保护每个尺寸类的中央链表，而不是一把大锁 ——
  **分片（sharding）是降低锁争抢最有效的手段**。

---

## API 清单

**必须**
`Allocator` 接口（`allocate` / `deallocate` / `try_resize_in_place` / `usable_size`）
`default_allocator()`
`align_up` / `align_down` / `is_aligned` / `is_power_of_two`
`ArenaAllocator` + `Marker` / `ScopedMarker`
`SlabAllocator<Size, Align>` + `TypedSlab<T>`
`NullAllocator`（永远失败，用于测试 OOM 路径）★ 别忘了
`FailingAllocator`（第 N 次分配失败，用于注入故障测试）★ 对容器测试极其重要

**建议**
`SizeClassAllocator` + `ThreadCache`
`TlsfAllocator`
`BuddyAllocator`
`StatsAllocator`（装饰器，统计分配次数/峰值/当前量，用于检测泄漏）
`DebugAllocator`（装饰器：红区 guard bytes、分配时填 0xCD、释放时填 0xDD、
                 延迟复用 —— 这是 ASAN 不可用时（内核里）唯一的堆检查手段）

**可选**
`AllocatorRef`（轻量非虚包装，用模板 + 函数指针代替虚表）
`SegregatedAllocator<SmallAlloc, LargeAlloc, Threshold>`（组合器）
`FallbackAllocator<Primary, Fallback>`（组合器）
> 组合器思路来自 Andrei Alexandrescu 的演讲 "std::allocator Is to Allocation
> what std::vector Is to Vexation"（CppCon 2015），强烈推荐看完 ——
> 它是"用小的分配器搭出大的分配器"这个思想最好的讲解。

---

## 验收标准

- [ ] 所有分配器通过一个**共用的一致性测试套件**：
      随机 10^6 次 `allocate(随机size, 随机align)` / `deallocate`，
      检查 ① 返回指针对齐正确；② 返回的区块互不重叠
      （用一个区间集合验证）；③ 写满再读回内容不变；
      ④ 全部释放后内部统计归零；⑤ ASAN 干净。
- [ ] `ArenaAllocator::allocate` 在 `-O2` 下**内联后 ≤ 6 条指令**
      （`objdump` 确认）。
- [ ] `SlabAllocator` 的 allocate+deallocate 往返 ≤ 10 周期
      （用 `rdtscp` 测 10^7 次取最小值）。
- [ ] `TlsfAllocator`：构造一个"最坏情况"的碎片场景
      （交替分配 10^5 个块再释放奇数号），验证 `allocate` 的
      **最大**耗时（不是平均）仍在 100 周期量级 → 证明 O(1)。
- [ ] `BuddyAllocator`：分配/释放 10^5 次随机 order 后，
      检查所有可合并的块都已合并（遍历验证不存在"两个相邻同阶空闲块"）。
- [ ] `SizeClassAllocator` 在 8 线程下的吞吐 ≥ 单线程的 6 倍
      （证明线程缓存有效，没有被锁串行化）。TSAN 干净。
- [ ] 用 `FailingAllocator` 让每个容器的每一处分配点都失败一次，
      验证没有泄漏（`StatsAllocator` 统计归零）、没有崩溃。
      **这是最容易被跳过、也最能暴露问题的测试。**
- [ ] 内存开销对比表：对 `Vector<u32>` 存 {1, 10, 100, 10^6} 个元素，
      记录 malloc / 你的 SizeClass / Arena 三者的 RSS。

## 参考源码

| 内容 | 位置 |
|---|---|
| **TLSF 参考实现** ★ 必读 | https://github.com/mattconte/tlsf 的 `tlsf.c`（~900 行，是全网最清晰的 O(1) 分配器实现，`mapping_insert`/`mapping_search`/`block_split`/`block_merge` 四个函数读完就懂）；论文 "TLSF: a New Dynamic Memory Allocator for Real-Time Systems" |
| Slab 与 magazine | Jeff Bonwick, "The Slab Allocator: An Object-Caching Kernel Memory Allocator" (1994) + "Magazines and Vmem" (2001)。两篇都不长，是分配器领域的奠基论文 |
| tcmalloc 的 size class + 线程缓存 | https://github.com/google/tcmalloc 的 `docs/design.md`（先读文档再读代码）|
| mimalloc（最现代、最易读的通用分配器）| https://github.com/microsoft/mimalloc + 论文 "Mimalloc: Free List Sharding in Action"。**如果只读一个通用分配器，读这个** |
| Buddy | Linux `mm/page_alloc.c` 的 `__rmqueue_smallest` / `__free_one_page`（搜 `__find_buddy_pfn` 看那个 XOR）|
| 内核 kmalloc 的最简实现 | SerenityOS `Kernel/Heap/Heap.h` + `kmalloc.cpp`（几百行，非常适合照着写第一版）|
| 分配器接口设计 | `EASTL/include/EASTL/allocator.h`（看它怎么用 `allocate(n, alignment, offset, flags)`）；`folly/memory/Arena.h`；`folly/memory/MallocImpl.h` |
| 分配器组合器 | Alexandrescu CppCon 2015 演讲 + `folly/memory/` 下的各种装饰器 |
| 对齐与 over-alignment | `folly/memory/Malloc.h` 的 `aligned_malloc` |

## 练习

1. **先只写 `ArenaAllocator` 和 `NullAllocator`**，然后立刻去做阶段 8 的
   `Vector`。用 `NullAllocator` 测 OOM 路径，用 `Arena` 测
   "容器在非默认分配器上能工作"。
   等 `Vector` 能跑了再回来写 TLSF —— **不要一次写五个分配器**。
2. 做一个"分配器性能横评"：对每个分配器，测
   ① 顺序分配 10^6 个 32 字节；② 顺序释放；③ 随机释放；
   ④ 交替分配/释放；⑤ 分配后遍历（测局部性，用 `perf stat -e cache-misses`）。
   和 glibc malloc 对比，做成一张表。
   你会发现：Arena 在 ① 快 20 倍、Slab 在 ④ 快 15 倍、
   但在 ⑤ 上**所有分配器的差距都来自局部性而不是分配速度本身**。
3. 实现 `DebugAllocator`（红区 + 填充 + 延迟复用），
   然后故意写一个越界写的 `Vector` bug，验证它能抓到。
   这是你在内核里（没有 ASAN）唯一的堆检查手段，值得做好。
4. 实现 TLSF 的 `mapping_insert` 和 `mapping_search`，
   写一个穷举测试：对 size 从最小块到 1 MiB 的**每一个值**，
   验证 `mapping_search(size)` 给出的 (fl,sl) 所对应的子区间下界 ≥ size。
   这个穷举能抓到那个"向上取整"的经典 bug。
5. 测量"伪共享"的真实代价：两个线程各自用自己的 `SlabAllocator`，
   先让两个 allocator 对象相邻（同一 cacheline），
   再用 `alignas(64)` 分开，对比吞吐。通常差 3–10 倍。
   然后用 `perf c2c record` 看到具体是哪一行在弹。
6. （硬核）给你的 arena 实现**无锁 bump**：
   `m_cur.fetch_add(size, relaxed)`，然后检查是否越界。
   想清楚：① 越界后怎么回退（提示：不能回退，只能让这次分配失败）；
   ② 对齐怎么处理（提示：先按最大对齐 bump，浪费一点）。
   对比它和"SpinLock + 普通 bump"在 8 线程下的吞吐。
