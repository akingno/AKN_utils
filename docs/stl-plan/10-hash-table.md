# 阶段 10 · 哈希函数 + HashTable（Swiss Table）

> 难度 ★★★★★ · 预估 2–3 周 · 依赖：阶段 1–8
> **这是整个计划技术含量最高的一章。慢慢做，值得。**

## 目标

* 一个**好的**哈希函数（wyhash 风格），而不是 `std::hash` 那种恒等映射。
* `HashTable<T>` / `HashMap<K,V>` / `HashSet<T>`：基于 **Swiss Table**
  （SIMD 组探测 + 控制字节），达到 `absl::flat_hash_map` 水平。
* 完整理解哈希表的**五代设计**：拉链 → 线性探测 → Robin Hood →
  Hopscotch → SIMD 组探测。知道每一代解决了上一代的什么问题。
* SWAR 回退实现（无 SIMD 平台）+ 两者互为差分验证。

---

## 1. 为什么你要的"更快的算法"是 Swiss Table

你的直觉是对的：**拉链很慢，朴素开放寻址也慢**。原因都在缓存。

### 1.1 第一代：拉链法（`std::unordered_map`）

```
bucket[0] → Node{hash, key, value, next*} → Node{...} → null
bucket[1] → null
bucket[2] → Node{...} → null
```

**查找一次的代价**：
1. 读 `bucket[h % n]` → **1 次 cache miss**（桶数组很大，随机访问）
2. 跟 `next` 指针到第一个节点 → **1 次 cache miss**（节点是单独 malloc 的，
   地址完全随机）
3. 链表平均长度 1（load factor 1.0）但分布是泊松的，
   ~26% 的查找要走 ≥ 2 个节点 → 更多 miss

**总计约 2–3 次 cache miss**，每次 ~80–100 周期（L3 miss 到内存约 200+ 周期）。
**所以一次查找 200–300 周期。**

额外成本：
* 每个元素一次 `malloc`（~50–100 周期）+ 每个节点 8–16 字节的 `next` 指针开销。
* **`std::unordered_map` 被 ABI 锁死必须是拉链**（标准要求引用稳定 +
  要求 bucket 接口），所以 libstdc++/libc++ 永远不可能改进它。
  **这就是你必须自己写哈希表的根本原因。**

### 1.2 第二代：开放寻址 + 线性探测

```
slots: [ _ | K1,V1 | K2,V2 | _ | K3,V3 | _ ... ]      全部在一个连续数组里
```
查找：从 `h % n` 开始线性扫描，直到找到 key 或遇到空槽。

**好处**：数据连续，一次 cache miss 带回整条 cacheline（64 字节），
后续探测大概率命中缓存。
**所以线性探测比拉链快 2–3 倍** —— 这已经是很大的进步了。

**但它仍然慢，有三个问题**：

1. **每次探测都要完整比较 key**。`slot[i].key == key`
   对 `String` 来说是一次函数调用 + memcmp。
   平均探测 2–3 次 ⇒ 2–3 次 key 比较。
2. **primary clustering（主聚集）**：
   相邻的占用槽会连成一片，而任何哈希到这片区域的 key
   都要扫完整片。load factor 0.75 时平均探测长度就开始爆炸。
   理论值：成功查找 `(1 + 1/(1-α))/2`，失败查找 `(1 + 1/(1-α)²)/2`。
   α = 0.9 时失败查找平均 **50 次**探测。
3. **删除需要墓碑（tombstone）**。不能直接置空（会截断探测链），
   必须标记 `DELETED`。墓碑积累后查找性能持续退化，
   需要定期 rehash 清理。

### 1.3 第三代：Robin Hood 探测

**核心思想**："抢富济贫"。每个元素记录自己的"探测距离"（
离理想位置多远）。插入时如果遇到一个探测距离**更小**的元素，
就把它踢出去，自己占位，然后继续为被踢的元素找位置。

**效果**：让探测距离的**方差**极小（所有元素的探测距离趋于相等）。
最大探测距离从 O(log n) 降到 O(log log n)。

**附带优化**：因为知道探测距离，查找时
`if (probe_distance > slot.probe_distance) return not_found;`
—— **可以提前终止**，不用扫到空槽。

**但仍然有问题**：
* 插入时的"踢出"链是一串内存写，比线性探测的插入慢。
* 每个槽要存探测距离（或从 hash 推算）。
* **key 比较次数没有减少** —— 这是关键。

### 1.4 第四代：Hopscotch

每个槽有一个 bitmap 标记"属于这个桶的元素落在附近哪些槽里"。
查找时一次读 bitmap 就知道要检查哪几个槽。
**优点**：查找只需检查少量槽。
**缺点**：插入复杂（要搬移元素进入 neighborhood），bitmap 占空间。
实践中不如 Swiss Table 简单且快。

### 1.5 第五代：Swiss Table（SIMD 组探测）★ 我们要做的

**核心洞见**：慢的不是"探测次数"，而是"**完整 key 比较的次数**"
和"**随机内存访问的次数**"。

两个设计：

#### ① 控制字节数组（metadata）与数据分离

```
ctrl:  [ 0x80 | 0x37 | 0x7A | 0xFE | 0x12 | 0x80 | ... ]   每槽 1 字节
slots: [ empty | K,V  | K,V  | del  | K,V  | empty| ... ]   每槽 sizeof(K,V)
```
控制字节的编码：
```
0b1000_0000 = 0x80 = kEmpty      （最高位 1）
0b1111_1110 = 0xFE = kDeleted    （最高位 1）
0b1111_1111 = 0xFF = kSentinel   （表尾哨兵，给迭代器用）
0b0hhh_hhhh        = 已占用，低 7 位 = 哈希的 H2（最高位 0）
```
**关键**：一条 64 字节的 cacheline 能装 **64 个控制字节**。
一次 cache miss 就能检查 64 个槽的状态 + 7 位哈希。

#### ② 用 SIMD 一次比较 16 个控制字节

```cpp
// 把哈希拆成两部分
H1 = hash >> 7;          // 高位：决定从哪个 group 开始探测
H2 = hash & 0x7F;        // 低 7 位：存进控制字节

// 一次探测：加载 16 个控制字节，并行比较
__m128i ctrl_group = _mm_loadu_si128((__m128i const*)(ctrl + pos));
__m128i match      = _mm_cmpeq_epi8(ctrl_group, _mm_set1_epi8(H2));
u32     mask       = _mm_movemask_epi8(match);     // 16 位掩码，每位 = 一个匹配

// 只对 mask 里置位的槽做完整 key 比较
while (mask) {
    u32 i = __builtin_ctz(mask);
    if (slots[pos + i].key == key) return &slots[pos + i];
    mask &= mask - 1;                                // 清除最低位
}
// 组里有空槽 ⇒ 元素不存在，结束
if (_mm_movemask_epi8(_mm_cmpeq_epi8(ctrl_group, _mm_set1_epi8(kEmpty))))
    return nullptr;
// 否则继续探测下一组
```

**为什么快到飞起**：
* H2 是 7 位 ⇒ 不匹配的 key 被过滤掉的概率是 **127/128 ≈ 99.2%**。
  也就是说，**平均每次查找只做 1.0x 次完整 key 比较**（几乎没有浪费的 memcmp）。
* 一次 SIMD 指令比较 16 个槽 ⇒ 探测"次数"变成探测"组数"，通常 1 组就够。
* ctrl 数组很小（n 字节），对 10^6 个元素只有 1 MB ⇒ 大部分能进 L2/L3。
  **元数据和数据分离让元数据的局部性极好**，这是核心价值。

**实测**（absl 的公开数据 + 社区复现）：
查找吞吐是 `std::unordered_map` 的 **3–5 倍**，
内存占用是其 **50–60%**。

---

## 2. Swiss Table 的完整实现细节

### 2.1 容量与 load factor

```cpp
// 容量总是 2^n - 1（absl 的选择），槽数组实际分配 capacity + Group::kWidth
// 多出 kWidth 个槽是为了让最后一组的 unaligned load 不越界（镜像前面的控制字节）
static constexpr size_t kGroupWidth = 16;
size_t m_capacity;          // = 2^n - 1
size_t m_size;              // 实际元素数
size_t m_growth_left;       // 还能插入多少个才需要扩容

// 最大 load factor = 7/8 = 0.875
static size_t capacity_to_growth(size_t cap) { return cap - cap / 8; }
```
> **为什么能用到 7/8 这么高的 load factor**：
> 因为 SIMD 探测让"探测长度"的代价大幅降低。线性探测在 0.875 时
> 失败查找要 ~32 次探测，而 Swiss Table 是 ~32/16 = 2 组 SIMD 探测。
> 高 load factor 直接意味着**内存省得多**。

### 2.2 探测序列：三角数（quadratic probing over groups）

```cpp
class ProbeSeq {
    size_t m_mask, m_offset, m_index = 0;
public:
    ProbeSeq(size_t hash, size_t mask) : m_mask(mask), m_offset(hash & mask) {}
    size_t offset() const { return m_offset; }
    void next() {
        m_index += kGroupWidth;
        m_offset = (m_offset + m_index) & m_mask;    // ★ 三角数步长
    }
};
```
步长序列是 `16, 32, 48, ...` 的累加，即偏移为 `0, 16, 48, 96, 160, ...`
（三角数 × 16）。

> **为什么是三角数**：当 mask = 2^n - 1 时，
> 三角数序列 `T_k = k(k+1)/2` 对 2^n 取模能**遍历所有残余类**
> （这是一个数论结论）。所以探测序列保证能访问到每一个组，
> 不会死循环，也不会漏掉空槽。
> 普通的二次探测 `i²` 只能覆盖一半的槽。**这一点必须用三角数，不能随便改。**

### 2.3 查找

```cpp
template <typename K>
Slot* find(K const& key) const {
    const size_t hash = m_hasher(key);
    const u8 h2 = static_cast<u8>(hash & 0x7F);
    ProbeSeq seq(hash >> 7, m_capacity);
    for (;;) {
        Group g(m_ctrl + seq.offset());
        for (u32 i : g.match(h2)) {                 // 候选槽（99.2% 准确）
            const size_t idx = (seq.offset() + i) & m_capacity;
            if (AKN_LIKELY(m_equal(m_slots[idx].key(), key)))
                return &m_slots[idx];
        }
        if (AKN_LIKELY(g.match_empty()))             // 组内有空槽 ⇒ 不存在
            return nullptr;
        seq.next();
    }
}
```

### 2.4 插入

```cpp
// 找插入位置：第一个 Empty **或** Deleted 的槽
size_t find_first_non_full(size_t hash) const {
    ProbeSeq seq(hash >> 7, m_capacity);
    for (;;) {
        Group g(m_ctrl + seq.offset());
        auto mask = g.match_empty_or_deleted();
        if (mask) return (seq.offset() + lowest_bit(mask)) & m_capacity;
        seq.next();
    }
}
```
> **坑 1**: 插入必须**先完整走一遍 find**（确认 key 不存在），
> **再** `find_first_non_full`。不能在 find 的过程中顺便记住第一个
> deleted 槽然后插进去 —— 那样如果 key 其实存在于更远的位置，就会插入重复 key。
> （Robin Hood 和线性探测的实现里经常有这个优化，但 Swiss Table 的
> `match_empty_or_deleted` 语义下必须分两步。）

### 2.5 删除：墓碑还是直接清空

```cpp
void erase_at(size_t index) {
    destroy_slot(index);
    --m_size;
    // ★ 关键优化：如果"index 所在组"里有 Empty，说明探测链在这里就断了，
    //    那么可以直接把这个槽标记为 Empty 而不是 Deleted —— 不产生墓碑！
    //    判断条件（absl 的 ConvertDeletedToEmptyAndFullToDeleted 逻辑的简化）:
    const size_t group_start = index & ~(kGroupWidth - 1);
    Group g_before(m_ctrl + ((group_start - kGroupWidth) & m_capacity));
    Group g_here(m_ctrl + group_start);
    const bool was_never_full = g_before.match_empty() && g_here.match_empty()
                                /* 更精确的判定见 absl 源码的 WasNeverFull */;
    if (was_never_full) { set_ctrl(index, kEmpty); ++m_growth_left; }
    else                { set_ctrl(index, kDeleted); }
}
```
> absl 的精确判定是：
> "index 之前的空槽位置" 和 "index 之后的空槽位置" 之间的距离 < kGroupWidth
> ⇒ 这个槽从来不曾是任何探测链的中间，可以直接置空。
> **这个优化很重要**：它让"插入删除交替"的工作负载不会无限积累墓碑。
> 第一版可以先全部用墓碑（简单且正确），测出墓碑积累问题后再加这个优化。

### 2.6 扩容 / rehash

```cpp
void resize(size_t new_capacity) {
    // 1. 分配新的 ctrl + slots
    // 2. 全部 ctrl 置 kEmpty（memset 0x80）
    // 3. 遍历旧表的每个 full 槽，重算 hash，find_first_non_full，relocate 过去
    // 4. 释放旧内存
}
```
触发条件：
```cpp
if (m_growth_left == 0) {
    if (m_size <= capacity_to_growth(m_capacity) / 2) {
        // 墓碑太多（元素数还没到一半但没空间了）⇒ 原地 rehash，不扩容
        rehash_in_place();
    } else {
        resize(next_capacity(m_capacity));   // 2*cap + 1
    }
}
```
> `rehash_in_place`（absl 的 `drop_deletes_without_resize`）：
> 把所有 Deleted 变 Empty、所有 Full 变 Deleted，然后逐个重新放置。
> 省掉一次分配 + 一次全量搬移。**第一版可以跳过，直接扩容。**

### 2.7 "镜像槽"技巧：避免 unaligned load 越界

槽数组和 ctrl 数组实际分配 `capacity + 1 + kGroupWidth` 个元素。
`ctrl[capacity]` = `kSentinel`，`ctrl[capacity+1 .. capacity+kWidth]`
是 `ctrl[0 .. kWidth-1]` 的**副本**。

这样 `_mm_loadu_si128(ctrl + capacity - 3)` 读 16 字节不会越界，
而且读到的内容逻辑上正确（环绕）。
> **这是 absl 实现里最容易漏的一点**，不做的话 ASAN 会报
> heap-buffer-overflow，或者在页边界上真的 segfault。
> 每次 `set_ctrl(i, c)` 时也要同步更新镜像：
> ```cpp
> void set_ctrl(size_t i, u8 c) {
>     m_ctrl[i] = c;
>     m_ctrl[((i - kGroupWidth) & m_capacity) + (kGroupWidth & m_capacity)] = c;
> }
> ```
> （这一行很绕，直接抄 absl 的 `SetCtrl`，并写一个穷举测试验证镜像一致。）

---

## 3. Group 的三种实现

### 3.1 SSE2 版本（x86-64 基线，必有）

```cpp
struct GroupSse2 {
    static constexpr size_t kWidth = 16;
    __m128i ctrl;

    explicit GroupSse2(u8 const* pos)
        : ctrl(_mm_loadu_si128(reinterpret_cast<__m128i const*>(pos))) {}

    u32 match(u8 h2) const {
        return static_cast<u32>(_mm_movemask_epi8(
            _mm_cmpeq_epi8(_mm_set1_epi8(static_cast<char>(h2)), ctrl)));
    }
    u32 match_empty() const {
        // kEmpty = 0x80，是唯一最高位为 1 且低位全 0 的值
        // SSE3 有 _mm_sign_epi8 的技巧；SSE2 下直接比较
        return match(static_cast<u8>(kEmpty));
    }
    u32 match_empty_or_deleted() const {
        // Empty(0x80) 和 Deleted(0xFE) 的最高位都是 1，Full(0x0h) 是 0
        // 所以"最高位为 1"就是 empty-or-deleted
        return static_cast<u32>(_mm_movemask_epi8(ctrl));
        //     ^ movemask 直接取每字节最高位 —— 一条指令！
    }
    u32 count_leading_empty_or_deleted() const { ... }
};
```
> **`match_empty_or_deleted` 只需要一条 `pmovmskb`** ——
> 这是控制字节编码（Empty/Deleted 最高位 1，Full 最高位 0）的全部意义所在。
> 这个编码设计非常值得欣赏。

### 3.2 NEON 版本（aarch64）

NEON 没有 `movemask`。做法：比较得到每字节 0x00/0xFF，
然后用 `vshrn_n_u16(..., 4)` 把 16×8 位压成 8×8 位（每个 nibble 代表一字节），
再 `vget_lane_u64` 取出 64 位掩码。此时每个匹配占 4 位，
`ctz(mask) >> 2` 得到下标。

```cpp
u64 match(u8 h2) const {
    uint8x16_t eq = vceqq_u8(vdupq_n_u8(h2), ctrl);
    return vget_lane_u64(vreinterpret_u64_u8(
               vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0) & 0x8888...8ULL;
}
```
（抄 absl 的 `GroupAArch64Impl`，注意它的 mask 语义和 SSE2 不同 ——
每个槽 4 位而不是 1 位，遍历时要 `>> 2`。这个差异很容易写错。）

### 3.3 SWAR 版本（通用回退）★ 必须实现

一次处理 **8** 个控制字节（一个 `u64`）。

```cpp
struct GroupPortable {
    static constexpr size_t kWidth = 8;
    u64 ctrl;

    explicit GroupPortable(u8 const* pos) {
        __builtin_memcpy(&ctrl, pos, sizeof(ctrl));   // 不要 reinterpret_cast！
    }

    static constexpr u64 kMsbs = 0x8080808080808080ULL;
    static constexpr u64 kLsbs = 0x0101010101010101ULL;

    u64 match(u8 h2) const {
        // 经典的 "has zero byte" 技巧
        const u64 x = ctrl ^ (kLsbs * h2);     // 匹配的字节变成 0x00
        return (x - kLsbs) & ~x & kMsbs;        // 每个 0 字节在结果里置 0x80
    }
    u64 match_empty() const {
        // kEmpty = 0x80 = 0b10000000，kDeleted = 0xFE = 0b11111110
        // Empty 的特征：最高位 1 且第 6 位 0
        return (ctrl & ~(ctrl << 6)) & kMsbs;
    }
    u64 match_empty_or_deleted() const {
        return (ctrl & ~(ctrl << 7)) & kMsbs;
        //  最高位 1 且 bit0 == ... 实际是：Full 的最高位是 0，
        //  所以 ctrl & kMsbs 就够了？不 —— absl 用 ~(ctrl<<7) 是为了
        //  排除 kSentinel(0xFF)。务必照抄并写穷举测试验证。
    }
};
```

> **`match` 的位技巧详解**（务必理解，这是本阶段的智力核心）：
> * `kLsbs * h2` 把 h2 复制到 8 个字节：`0x0101..01 * 0x37 = 0x3737..37`。
> * `ctrl ^ that`：匹配 h2 的字节变成 `0x00`，其他变成非零。
> * `(x - kLsbs)`：每个字节减 1。原本为 0 的字节变成 `0xFF`（借位），
>   最高位变 1。原本为 1 的字节变 0，最高位 0。
> * `& ~x`：排除"原本最高位就是 1"的字节（它们减 1 后最高位还是 1，
>   会假阳性）。
> * `& kMsbs`：只保留每字节的最高位作为标志。
>
> **已知的假阳性**：如果某字节 = `h2 + 1`，它的最高位判定会出错吗？
> 不会 —— 因为 `x` 在该字节是 `0x01`，`x - 1 = 0x00`，最高位 0。✓
> 真正的边界是跨字节借位：`x - kLsbs` 是整个 u64 的减法，
> 一个字节为 0 时会从**上一个**字节借位，可能污染它。
> absl 的实现接受这个（罕见的）假阳性 —— **反正后面还要做完整 key 比较**，
> 假阳性只是多一次比较，不影响正确性。这个"允许假阳性"的设计很重要。

> **SWAR 版本的掩码语义**：每个槽占 8 位（一个字节），
> 所以 `ctz(mask) >> 3` 得到槽下标。
> **这三种 Group 的掩码语义各不相同（1 位 / 4 位 / 8 位每槽）**，
> 一定要用一个统一的 `BitMask<MaskType, kBitsPerSlot>` 抽象包起来，
> 否则必写错。absl 就是这么做的（`BitMask<uint32_t, 16, 0>` 等）。

---

## 4. 哈希函数：`std::hash` 为什么不够

### 4.1 `std::hash<int>` 是恒等函数

libstdc++ 和 libc++ 的 `std::hash<int>(x)` 直接 `return x;`。
对拉链表（`h % prime`）还凑合，对 **2 的幂取模的开放寻址表是灾难**：
`h & mask` 只取低位，而连续整数的低位连续 ⇒ 全部挤在一起。
而 Swiss Table 的 H1 用 `hash >> 7`，H2 用低 7 位 ——
**整数 key 的高位必须有熵**。

所以：**必须自己 mix**。

### 4.2 整数的 mix：splitmix64 / murmur finalizer

你的仓库里 `ARandom.h` 已经有 `splitmix64` 了，直接用：

```cpp
constexpr u64 hash_u64(u64 x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
```
成本：3 次乘法 + 几次移位异或 ≈ **5–8 周期**。
更便宜的选项（absl 用的，质量稍差但够用）：
```cpp
constexpr u64 hash_u64_fast(u64 x) {
    const u64 k = 0x9ddfea08eb382d69ULL;
    u128 m = static_cast<u128>(x) * k;
    return static_cast<u64>(m) ^ static_cast<u64>(m >> 64);   // "wymix"
}
```
一次 64×64→128 乘法（x86 上 `mulx`，3 周期）+ 一次 xor。
**这是目前最高性价比的整数 mix**，质量足以通过 SMHasher 的雪崩测试。

### 4.3 字节串的哈希：wyhash 风格

不要用 FNV-1a 或 djb2（逐字节，一个字节一次乘法 ⇒ 对 32 字节的 key 要 32 次乘法）。
现代做法：**一次读 8/16 字节，用 64×64→128 乘法混合**。

```cpp
inline u64 mix(u64 a, u64 b) {
    const u128 m = static_cast<u128>(a) * static_cast<u128>(b);
    return static_cast<u64>(m) ^ static_cast<u64>(m >> 64);
}

inline u64 hash_bytes(u8 const* p, size_t len, u64 seed = kDefaultSeed) {
    // 四个随机常数（取自 wyhash）
    constexpr u64 s0 = 0xa0761d6478bd642full, s1 = 0xe7037ed1a0b428dbull,
                  s2 = 0x8ebc6af09c88c6e3ull, s3 = 0x589965cc75374cc3ull;
    u64 a, b;
    seed ^= s0;
    if (len <= 16) {
        if (len >= 4) {
            // ★ 重叠读取：两次 4 或 8 字节覆盖 4..16 的任意长度，无分支
            a = (read32(p) << 32) | read32(p + ((len >> 3) << 2));
            b = (read32(p + len - 4) << 32) | read32(p + len - 4 - ((len >> 3) << 2));
        } else if (len > 0) {
            a = (u64(p[0]) << 16) | (u64(p[len >> 1]) << 8) | p[len - 1];
            b = 0;
        } else { a = b = 0; }
    } else {
        size_t i = len;
        if (i > 48) {                       // 主循环：每轮 48 字节，3 路并行
            u64 see1 = seed, see2 = seed;
            do {
                seed = mix(read64(p)      ^ s1, read64(p + 8)  ^ seed);
                see1 = mix(read64(p + 16) ^ s2, read64(p + 24) ^ see1);
                see2 = mix(read64(p + 32) ^ s3, read64(p + 40) ^ see2);
                p += 48; i -= 48;
            } while (i > 48);
            seed ^= see1 ^ see2;             // 3 路合并
        }
        while (i > 16) { seed = mix(read64(p) ^ s1, read64(p + 8) ^ seed);
                         i -= 16; p += 16; }
        a = read64(p + i - 16);              // ★ 尾部也用重叠读取
        b = read64(p + i - 8);
    }
    return mix(s1 ^ len, mix(a ^ s1, b ^ seed));
}
```

要点：
* **`read64` 必须用 `memcpy`**，不能 `*(u64*)p`（严格别名 + 未对齐 UB）。
  `__builtin_memcpy(&v, p, 8)` 在 `-O1` 以上编译成一条 `mov`，零成本。
* **三路并行**（`seed`/`see1`/`see2`）让乘法的依赖链断开，
  利用 CPU 的多个乘法单元 ⇒ 长字符串吞吐接近 10 GB/s。
* **重叠读取处理尾部**（阶段 0 讲过的技巧）：无分支。
* 短字符串（≤ 16 字节，覆盖绝大多数 key）走无循环的快路径，**约 10–15 周期**。

> **性能对比**（32 字节 key）：
> FNV-1a ≈ 40 周期；std::hash（libstdc++ 用 MurmurHash2）≈ 25 周期；
> wyhash ≈ 10 周期。**对哈希表来说哈希函数常常是第二大开销**（第一是 cache miss）。

### 4.4 哈希质量验证

**必须跑 SMHasher**（https://github.com/rurban/smhasher）：
雪崩测试（单比特翻转应影响输出的每一位，概率 50%±0.5%）、
碰撞测试、分布测试、稀疏键测试。
> 自己发明哈希函数几乎总是会在某个测试上失败。**不要发明，照抄 wyhash 或
> xxh3，并跑 SMHasher 确认你抄对了。**

### 4.5 接口设计

```cpp
template <typename T> struct Hash;                      // 用户特化

template <> struct Hash<u64> { u64 operator()(u64 v) const { return hash_u64(v); } };
template <> struct Hash<StringView> {
    using IsTransparent = void;                         // ★ 阶段 7 的透明标记
    u64 operator()(StringView sv) const { return hash_bytes(sv.bytes()); }
};
template <typename T> struct Hash<T*> {
    u64 operator()(T* p) const {
        // ★ 指针的低位是对齐位（全 0），必须先移掉再 mix
        return hash_u64(reinterpret_cast<uptr>(p) >> log2(alignof(T)));
    }
};

// 组合多个字段的 hash —— 不要用 h1 ^ h2（交换律导致 (a,b) 和 (b,a) 同哈希）
inline u64 hash_combine(u64 a, u64 b) { return mix(a ^ kSeed, b); }
```

> **一定要支持"随机化种子"**（每个进程/每次启动一个随机 seed）。
> 否则攻击者能构造大量碰撞 key，把你的哈希表退化到 O(n²) ——
> 这就是 2011 年的 "Hash DoS" 漏洞，影响了几乎所有语言。
> 内核处理不可信输入（文件名、网络包）时**必须**随机化。
> 用你的 `ARandom.h` 在启动时生成一次全局 seed。

---

## 5. 容器封装

```cpp
// 底层：只管槽位和控制字节
template <typename Slot, typename Hasher, typename Equal, typename Policy>
class RawHashTable;

// Policy 决定槽里存什么、怎么取 key
struct SetPolicy { using Slot = T;          static K const& key(Slot const& s); };
struct MapPolicy { using Slot = Pair<K, V>; static K const& key(Slot const& s); };

template <typename T, typename H = Hash<T>, typename E = EqualTo<T>>
class HashSet;
template <typename K, typename V, typename H = Hash<K>, typename E = EqualTo<K>>
class HashMap;
```

### 关键 API（和 `std::unordered_map` 的差异）

```cpp
// 1. 插入返回 ErrorOr（可能分配失败）
ErrorOr<HashSetResult> try_set(K key, V value);     // AK 风格
enum class HashSetResult { InsertedNewEntry, ReplacedExistingEntry, KeptExistingEntry };

// 2. 查找支持异构 key（阶段 7 的透明比较器）
template <typename Key> Iterator find(Key const& k);
Optional<V&> get(K const& k);            // ★ 比 find + != end() 好用

// 3. ★ 不提供引用稳定性保证，必须写进文档
//    扩容后所有引用/指针/迭代器失效（flat 表的固有代价）
//    如果需要稳定性：HashMap<K, OwnPtr<V>>，或者提供一个 NodeHashMap 变体

// 4. 不提供 bucket 接口（bucket_count / bucket_size / load_factor 的
//    具体语义是拉链表专有的）。提供 capacity() / size() 就够。

// 5. ★ 遍历顺序是未定义的，而且**插入会改变顺序**。
//    绝对不要让任何代码依赖遍历顺序。
//    建议在 debug 构建里**故意**随机化遍历起点，强制暴露这类依赖
//    （absl 真的这么做，叫 "hash randomization"）。
```

### 三种变体（按需实现）

| 变体 | 槽里存什么 | 引用稳定 | 遍历速度 | 对应 absl/folly |
|---|---|---|---|---|
| **Flat**（默认）| `Pair<K,V>` 本体 | ✗ | 快但有空洞 | `flat_hash_map` / `F14ValueMap` |
| **Node** | `Pair<K,V>*` | ✓ | 慢（指针追逐）| `node_hash_map` / `F14NodeMap` |
| **Vector** | `u32` 索引，数据在一个 dense `Vector` 里 | ✗（但顺序稳定）| **最快**（纯顺序）| `F14VectorMap` |

> **Vector 变体值得特别注意**：数据在一个**连续无空洞**的数组里，
> 哈希表的槽只存 32 位索引。
> ① 遍历是纯顺序访问（比 Flat 快，因为 Flat 要跳过空槽）；
> ② 槽只占 4 字节，ctrl + 槽 = 5 字节/元素，**元数据的缓存局部性极好**；
> ③ **插入顺序稳定**（删除时用末尾元素填补，顺序会变 —— folly 文档有说明）。
> 对"存一次、遍历很多次"的场景（内核的设备列表、符号表）这是最优选择。
> **建议作为第二个实现的变体。**

---

## 6. 验收标准

- [ ] **三种 Group 实现的差分测试**：对所有 2^16 种控制字节组合
      （或随机 10^7 组）+ 所有 128 个 h2 值，验证
      `GroupSse2::match` / `GroupNeon::match` / `GroupPortable::match`
      给出的**槽下标集合**一致（注意掩码语义不同，要先归一化）。
      **这是保证位技巧写对的唯一手段，不可跳过。**
- [ ] 镜像控制字节的穷举测试：对每个 capacity = 2^n - 1（n = 1..16）
      和每个 index，`set_ctrl` 后验证 `ctrl[index]` 和其镜像位置一致。
- [ ] **与 `std::unordered_map` 的差分 fuzz**：10^7 次随机操作
      （insert/erase/find/clear/reserve，key 用 `u64` 和 `String` 各跑一遍），
      每步比对 size 和全部键值对内容（用排序后的 vector 比）。
- [ ] 墓碑压力测试：交替 insert/erase 10^7 次，验证
      ① capacity 不无限增长；② 查找耗时不随操作数退化。
- [ ] 哈希质量：`hash_bytes` 通过 SMHasher 的 Avalanche、
      Sparse、Zeroes、TwoBytes、Cyclic 测试。
- [ ] 异构查找：`HashMap<String,int>::find("key"sv)` 的分配次数为 **0**
      （`StatsAllocator` 验证）。
- [ ] 性能（10^6 个 `u64` key，load factor 0.7，表 >> L3）：
      | 操作 | 目标 |
      |---|---|
      | 查找命中 | ≤ `std::unordered_map` 的 35% 时间 |
      | 查找未命中 | ≤ `std::unordered_map` 的 25% 时间 |
      | 插入 | ≤ `std::unordered_map` 的 50% 时间 |
      | 遍历全部 | ≤ `std::unordered_map` 的 30% 时间 |
      | 内存占用（RSS）| ≤ `std::unordered_map` 的 60% |
      与 `absl::flat_hash_map` 对比：各项达到它的 80% 以上。
- [ ] `perf stat` 验证：查找的 `cache-misses` ≤ `std::unordered_map` 的 40%，
      `branch-misses` 显著更低。**这是"为什么快"的证据。**
- [ ] ASAN 干净（镜像槽的 unaligned load 是最容易 ASAN 报错的地方）。
- [ ] 哈希种子随机化开启时，两次运行的遍历顺序不同（证明没人依赖顺序）。

## 参考源码

| 内容 | 位置 |
|---|---|
| **Swiss Table 原始实现** ★★ 必读 | `absl/container/internal/raw_hash_set.h`（~2500 行，是本阶段的主要参考。重点读：`GroupSse2Impl` / `GroupPortableImpl` / `probe` / `find_first_non_full` / `EraseMetaOnly` / `resize` / `DropDeletesWithoutResize` / `SetCtrl`）|
| Swiss Table 的设计讲解 ★★ 必看 | Matt Kulukundis, "Designing a Fast, Efficient, Cache-friendly Hash Table, Step by Step" (CppCon 2017)。**这个演讲是本阶段最好的入门材料，先看它再读代码** |
| absl 的设计文档 | https://abseil.io/about/design/swisstables |
| folly F14（另一种 chunk 设计）| `folly/container/detail/F14Table.h` + `folly/container/F14.md`。F14 用 14 槽的 chunk + 2 字节 overflow 计数，避免了墓碑。**F14Vector 变体特别值得学** |
| 哈希表基线（拉链）| libstdc++ `include/bits/hashtable.h`（看它为什么必须是拉链 —— `_M_before_begin` 那个单链表）|
| 最易读的拉链/开放寻址实现 | `AK/HashTable.h`（AK 用的是带墓碑的线性探测 + 2 的幂容量，~600 行，是理解开放寻址的好起点。**建议先实现一个 AK 风格的版本跑通，再升级到 Swiss Table**）|
| Robin Hood | https://github.com/martinus/robin-hood-hashing（`robin_hood.h`，单头文件，注释极好）；原论文 Celis 1986 |
| wyhash ★ | https://github.com/wangyi-fudan/wyhash 的 `wyhash.h`（~200 行，直接可抄）|
| xxh3（另一个选择，更复杂但有 SIMD 版）| https://github.com/Cyan4973/xxHash |
| 哈希质量测试 | https://github.com/rurban/smhasher |
| absl 的哈希框架 | `absl/hash/internal/hash.h`（看它怎么做 `AbslHashValue` 的 ADL 扩展点 —— 比 `std::hash` 特化优雅得多，值得借鉴）|
| Hash DoS | Crosby & Wallach, "Denial of Service via Algorithmic Complexity Attacks" (USENIX 2003)；2011 年的 oCERT-2011-003 |

## 练习（这一章的练习就是实施路线，按顺序做）

1. **第一步：实现一个 AK 风格的线性探测表**（2 的幂容量 + 墓碑 +
   完整 key 比较）。跑通差分 fuzz。
   测性能，和 `std::unordered_map` 对比。
   预期：已经快 2–3 倍了。**记下这个数字作为基线。**

2. **第二步：加控制字节数组**，但 Group 只用标量循环
   （逐个比较 16 个控制字节）。
   再测。预期：又快 30–50%（key 比较次数大幅下降）。
   **这一步证明了"元数据分离 + 7 位哈希过滤"本身就是主要收益，
   SIMD 只是锦上添花。**这个认识很重要。

3. **第三步：加 SWAR Group**（8 槽）。再测。预期再快 20–30%。

4. **第四步：加 SSE2 Group**（16 槽）。再测。预期再快 20–40%。
   跑三种 Group 的差分测试。

5. **第五步：加三角数探测 + 7/8 load factor + 镜像槽**。
   测内存占用。

6. **第六步：加删除优化（避免不必要的墓碑）+ rehash_in_place**。
   跑墓碑压力测试。

7. **第七步：实现 Vector 变体**（dense 数据 + u32 索引槽）。
   对比遍历性能。预期比 Flat 快 1.5–2 倍。

8. 做一张完整的"七步性能演进表"。
   **这张表是你学完这一章的证明，也是以后给别人讲哈希表的材料。**

9. 哈希函数练习：实现 FNV-1a、MurmurHash2、wyhash 三个版本，
   在 key 长度 = {4, 8, 16, 32, 64, 256, 4096} 上测吞吐，
   并全部跑 SMHasher。
   你会发现 FNV-1a **通不过**雪崩测试（它的扩散太弱）。

10. （硬核）Hash DoS 实验：固定哈希种子，用你的哈希函数**构造**
    1000 个 H1 相同的 key（暴力搜索即可，H1 是 57 位但你只需要
    低 n 位相同，n = log2(capacity)）。
    插入它们，测量查找耗时。然后开启随机种子，再测。
    **这个实验会让你理解为什么内核的哈希表必须随机化种子。**
