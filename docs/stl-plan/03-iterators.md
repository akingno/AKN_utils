# 阶段 3 · 迭代器体系

> 难度 ★★★☆☆ · 预估 1 周 · 依赖：阶段 1

## 目标

* `IteratorTraits` + 五种类别标签，能同时处理裸指针和自定义迭代器。
* 标签分发（tag dispatch）实现 `distance` / `advance` / `next` / `prev`。
* `ReverseIterator` / `MoveIterator` / `BackInsertIterator` / `CountedIterator`。
* 定下**整套库的迭代器设计策略**：哪些容器用裸指针，哪些用包装类型，为什么。
* 调试迭代器（generation counter）的设计。

## 为什么现在做

算法（阶段 4）的全部多态性都建立在迭代器类别上：
`sort` 要求随机访问、`rotate` 对前向和双向有不同实现、
`distance` 对随机访问是 O(1) 否则 O(n)。
容器（阶段 8+）要暴露迭代器才能被 range-for 和算法使用。
这一层很薄，但错了之后所有算法都要改。

---

## 1. `IteratorTraits`：必须用 SFINAE 而不是硬编码

```cpp
struct InputIteratorTag {};
struct OutputIteratorTag {};
struct ForwardIteratorTag       : InputIteratorTag {};
struct BidirectionalIteratorTag : ForwardIteratorTag {};
struct RandomAccessIteratorTag  : BidirectionalIteratorTag {};
struct ContiguousIteratorTag    : RandomAccessIteratorTag {};   // C++20 的，但我们现在就要
```

> **为什么现在就加 `ContiguousIteratorTag`**: 这是 C++17 标准库的一个真实缺陷。
> 算法无法区分"随机访问"和"内存连续"，所以 `std::copy` 必须靠
> `__niter_base` 之类的内部 hack 才能对 `vector<int>::iterator` 走 `memmove`。
> 我们自己定标签，`copy` 就能干净地问一句"是不是连续？能不能 memcpy？"。
> **这是一个免费的、实打实的性能来源。**

### 实现

```cpp
template <typename It, typename = void>
struct IteratorTraits {};                 // 不是迭代器 → 空（SFINAE 友好）

template <typename It>
struct IteratorTraits<It, VoidT<
        typename It::IteratorCategory,
        typename It::ValueType,
        typename It::DifferenceType,
        typename It::Pointer,
        typename It::Reference>> {
    using IteratorCategory = typename It::IteratorCategory;
    using ValueType        = typename It::ValueType;
    using DifferenceType   = typename It::DifferenceType;
    using Pointer          = typename It::Pointer;
    using Reference        = typename It::Reference;
};

// 裸指针特化 —— 连续迭代器
template <typename T>
struct IteratorTraits<T*> {
    using IteratorCategory = ContiguousIteratorTag;
    using ValueType        = RemoveCv<T>;
    using DifferenceType   = ptrdiff_t;
    using Pointer          = T*;
    using Reference        = T&;
};
```
> **坑 1**: 主模板必须是**空的**而不是报错。这样
> `template <typename It, typename = typename IteratorTraits<It>::ValueType>`
> 可以用来 SFINAE 掉"不是迭代器"的重载。这是 `std::iterator_traits` 在
> C++17 (P0031) 才修正的行为，之前是硬错误。

> **坑 2**: 不要继承已废弃的 `std::iterator` 基类，自己写 5 个 typedef。
> 而且**不要**像标准那样把它们叫 `iterator_category`（snake_case）——
> 除非你希望 `std::` 的算法能直接吃你的迭代器。
> **建议：两套都给。** 主用 `IteratorCategory`（我们的风格），
> 同时提供 `iterator_category` 等 5 个 std 风格别名，
> 这样 `std::sort(my_vec.begin(), my_vec.end())` 能工作 —— 这对
> 阶段 14 的差分测试太有用了，值得多写 5 行。

---

## 2. 标签分发：`distance` / `advance`

这是 C++17 时代实现"按迭代器能力特化算法"的标准手法。

```cpp
namespace detail {
template <typename It>
constexpr auto distance_impl(It first, It last, InputIteratorTag) {
    typename IteratorTraits<It>::DifferenceType n = 0;
    while (first != last) { ++first; ++n; }
    return n;                                        // O(n)
}
template <typename It>
constexpr auto distance_impl(It first, It last, RandomAccessIteratorTag) {
    return last - first;                             // O(1)
}
}

template <typename It>
constexpr auto distance(It first, It last) {
    return detail::distance_impl(first, last,
        typename IteratorTraits<It>::IteratorCategory{});
}
```
**原理**：`RandomAccessIteratorTag` 继承自 `InputIteratorTag`，
所以传 random access 标签时两个重载都可行，但"精确匹配"优于"基类转换"，
重载决议自动选中更特化的那个。**标签的继承关系就是能力的偏序关系。**

> 对比 C++20 的做法：`if constexpr (random_access_iterator<It>)`。
> 更直白，但 C++17 没有 concepts。`if constexpr` + trait 也能做：
> ```cpp
> if constexpr (IsBaseOf<RandomAccessIteratorTag, Cat>::value) ...
> ```
> **两种都可以，建议用 `if constexpr` + `IsBaseOf`**：代码集中在一处，
> 比到处散落 `_impl` 重载好读。标签分发留给需要"第三方可扩展"的场合。

`advance` 同理，三个版本：input（只能 ++）、bidirectional（n<0 时 --）、
random access（`it += n`）。

---

## 3. `ReverseIterator`：那个经典的 off-by-one

```cpp
template <typename It>
class ReverseIterator {
    It m_base;          // 注意：m_base 指向的是"逻辑当前元素的下一个"
public:
    Reference operator*() const { It tmp = m_base; return *--tmp; }
    //                            ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
    ReverseIterator& operator++() { --m_base; return *this; }
    It base() const { return m_base; }
};
```
**为什么要错开一位**：`rend()` 必须等于 `ReverseIterator(begin())`。
如果 `*ri` 就是 `*m_base`，那么 `rend()` 就要指向 `begin() - 1`，
而"容器首元素之前的位置"是**无效指针**，连形成都是 UB。
错开一位让所有有效位置都落在 `[begin(), end()]` 内。

代价：`operator*` 多一次减法。编译器在 `-O2` 下通常能消掉，但不总是 ——
这就是"反向遍历有时比正向慢"的原因。对性能敏感的内层循环，
手写 `for (size_t i = n; i-- > 0;)` 比 `rbegin/rend` 可靠。

> **坑 3**: `ReverseIterator` 的比较、减法必须方向取反：
> `ri1 - ri2 == ri2.base() - ri1.base()`，`ri1 < ri2` ⟺ `ri1.base() > ri2.base()`。
> 写一组穷举测试（n ≤ 5 的所有下标组合）和 `std::reverse_iterator` 对比。

---

## 4. 整套库的迭代器策略（关键决策）

### 4.1 连续容器：裸指针 vs 包装类型

| | 裸指针 `T*` | 薄包装 `struct It { T* p; }` |
|---|---|---|
| 代码量 | 0 | ~80 行/容器 |
| 优化 | 最好（编译器完全理解）| 同等（trivially copyable，寄存器传参）|
| 类型安全 | **差**：`Vector<int>::iterator` 就是 `int*`，可以和任何 `int*` 比较、可以隐式转 `void*` | 好 |
| 重载区分 | **不能**：`f(Vector<int>::iterator)` 和 `f(int*)` 是同一个函数 | 能 |
| 调试检查 | 不可能加 | 可以加 generation counter |
| ADL | 找不到你命名空间里的辅助函数 | 能 |

EASTL 默认用**裸指针**（`EASTL_VECTOR_ITERATOR_IS_POINTER`），AK 用**包装**，
libstdc++ 用包装（`__normal_iterator`），libc++ 用包装。

> **建议：用薄包装。** 理由：
> ① 你要做 `ContiguousIteratorTag`，裸指针特化只能走 `IteratorTraits<T*>`，
>    自己的包装可以精确控制；
> ② 调试模式的越界检查对写内核太重要了；
> ③ 包装类型只要是 trivially copyable 且只含一个指针，ABI 上就是一个指针，
>    **零运行期成本**（写 `static_assert` 钉死这一点）。
>
> 但**同时提供 `data()`**，让需要裸指针的地方（syscall、DMA）能拿到。
> 并且在算法里做"退化到指针"的优化：
> ```cpp
> template <typename It> constexpr auto to_raw_pointer(It it) {
>     if constexpr (IsContiguousIterator<It>::value) return addressof(*it);
>     else return it;
> }
> ```

### 4.2 调试迭代器：generation counter

```cpp
#if AKN_ITERATOR_DEBUG
template <typename T>
struct CheckedIterator {
    T* m_ptr;
    ContainerBase const* m_owner;
    u32 m_generation;        // 容器每次重分配/清空就 ++

    T& operator*() const {
        AKN_ASSERT(m_owner && m_generation == m_owner->generation(),
                   "迭代器已失效");
        AKN_ASSERT(m_ptr >= m_owner->begin_raw() && m_ptr < m_owner->end_raw(),
                   "迭代器越界");
        return *m_ptr;
    }
};
#endif
```
成本：调试模式下迭代器从 8 字节变成 24 字节，每次解引用两次比较。
**只在 debug 构建开启**。`-D_GLIBCXX_DEBUG` 就是这个思路。

**这个功能的价值被严重低估。** "迭代器失效导致的内存损坏"是容器使用者
最常犯的错误，而且症状出现在离错误很远的地方。你自己写容器，
就一定要同时给出这个检查，否则你会花掉大量时间 debug 自己的容器
（而其实是用法错了）。

### 4.3 C++17 允许 `begin()` 和 `end()` 返回不同类型

C++17 放宽了 range-for 的规则（P0184R0），`__begin` 和 `__end` 可以是不同类型，
只要 `__begin != __end` 合法。这让**哨兵（sentinel）**模式可用：

```cpp
struct NullSentinel {};
struct CStrIterator {
    const char* p;
    char operator*() const { return *p; }
    CStrIterator& operator++() { ++p; return *this; }
    bool operator!=(NullSentinel) const { return *p != '\0'; }
};
// 现在 for (char c : CStrRange("hello")) 能工作，而且**不需要先 strlen**
```
对 C 字符串、链表、生成器非常有用。你的 `StringView::split()`
（阶段 7）应该返回一个带哨兵的惰性 range，而不是 `Vector<StringView>` ——
**零分配的 split**，这是很漂亮的一步。

---

## 5. 其他适配器

### `MoveIterator`
`*it` 返回 `T&&`。让 `copy(move_iter(b), move_iter(e), out)` 变成移动。
Vector 扩容的实现会用到（也可以直接写 `uninitialized_move`，见阶段 4）。

### `BackInsertIterator` / `InsertIterator`
`*it = v` 转成 `container.push_back(v)`。
**在无异常环境下要小心**：`push_back` 可能失败，但 `operator=` 没法返回错误。
**建议：不要提供它。** 改为提供 `ErrorOr<void> try_extend(Container&, Range)`。
标准库的 insert iterator 是为异常世界设计的，在我们的模型里是个陷阱。

### `CountedIterator` / `TakeIterator`
惰性 range 的基础。可选，等到你真的需要链式 range 时再做。

### 不要做 `IteratorFacade`（CRTP 基类自动生成所有运算符）
Boost.Iterator 有这个，看起来省代码，实际上：
① 编译错误信息变成天书；② 调试器里多一层基类；③ 编译慢。
每个迭代器手写 10 个运算符，用宏辅助：

```cpp
#define AKN_DEFINE_RANDOM_ACCESS_OPS(It)                                  \
    It operator++(int) { It t = *this; ++*this; return t; }               \
    It operator--(int) { It t = *this; --*this; return t; }               \
    It operator+(DifferenceType n) const { It t = *this; t += n; return t;}\
    It operator-(DifferenceType n) const { It t = *this; t -= n; return t;}\
    It& operator-=(DifferenceType n) { return *this += -n; }              \
    Reference operator[](DifferenceType n) const { return *(*this + n); } \
    bool operator> (It const& o) const { return o < *this; }              \
    bool operator<=(It const& o) const { return !(o < *this); }           \
    bool operator>=(It const& o) const { return !(*this < o); }           \
    bool operator!=(It const& o) const { return !(*this == o); }
```
只需要手写 `++`、`--`、`+=`、`*`、`==`、`<`、`-`，其余宏生成。

---

## API 清单

**必须**
6 个类别标签 + `IteratorTraits`（含 `T*` 特化）
`distance` `advance` `next` `prev`
`IsInputIterator` / `IsForwardIterator` / ... / `IsContiguousIterator` 这组 trait
`ReverseIterator` + `make_reverse_iterator`
`to_raw_pointer`

**建议**
std 风格别名（`iterator_category` 等）以便和 `std::` 算法互操作
`MoveIterator`
哨兵支持 + 一个示例 range（`CStrRange` 或 `SplitRange`）
`CheckedIterator`（调试模式）
`AKN_DEFINE_*_OPS` 宏

**可选**
`CountedIterator` / `FilterIterator` / `TransformIterator`（惰性 range 的开端，
可以推迟到整套库写完之后作为 bonus）

---

## 验收标准

- [ ] `static_assert(IsSame<IteratorTraits<int*>::IteratorCategory, ContiguousIteratorTag>::value)`
- [ ] `static_assert(sizeof(Vector<int>::Iterator) == sizeof(int*))`
      且 `static_assert(IsTriviallyCopyable<Vector<int>::Iterator>::value)`
      （保证寄存器传参，零成本）
- [ ] `distance` 对 `int*` 编译出**一条 `sub` 指令**（`objdump` 确认），
      对单向链表迭代器编译出循环。
- [ ] `ReverseIterator` 与 `std::reverse_iterator` 在 n ≤ 5 的所有
      `(i, j)` 组合上行为一致（比较、差、`base()`）。
- [ ] 一个哨兵 range 能被 range-for 使用，且 `for (char c : CStrRange(s))`
      编译出的代码**不包含 strlen 调用**。
- [ ] 调试模式下，对一个已被 `push_back` 导致重分配的 `Vector` 的旧迭代器
      解引用会触发断言（而不是静默读野指针）。

## 参考源码

| 内容 | 位置 |
|---|---|
| 最易读的迭代器包装 | `AK/Iterator.h`（`SimpleIterator` 只有 100 行，CRTP 式但很克制）|
| 裸指针 vs 包装的开关 | `EASTL/include/EASTL/internal/config.h` 搜 `EASTL_ITERATOR_IS_POINTER`；`EASTL/iterator.h` |
| 标签分发的教科书实现 | libstdc++ `include/bits/stl_iterator_base_funcs.h`（`__distance` / `__advance`）|
| `__normal_iterator` 包装 | libstdc++ `include/bits/stl_iterator.h` |
| 算法里"退化到指针"的 hack | libstdc++ `include/bits/stl_algobase.h` 搜 `__niter_base` —— 看完你就明白为什么我们要自己定 `ContiguousIteratorTag` |
| 调试迭代器 | libstdc++ `include/debug/safe_iterator.h` |
| 哨兵与 range-for | 提案 P0184R0 |

## 练习

1. 实现一个**单向链表迭代器**（只有 `++`），然后对它调用
   `distance`、`advance(it, 5)`、`sort`。前两个要能编过（走 O(n) 路径），
   `sort` 要给出**清晰的** `static_assert` 错误信息，而不是 200 行模板报错。
   写好这个错误信息本身就是一项值得练的技能。
2. 写 `CStrRange` + 哨兵，用 `objdump -d` 证明没有 `strlen`。
   然后用它实现一个零分配的 `split`：
   `for (StringView part : split(sv, ','))`。
3. 对比实验：同一个数组，用 `for (auto x : v)`、
   `for (auto it = v.rbegin(); it != v.rend(); ++it)`、
   `for (size_t i = v.size(); i-- > 0;)` 三种方式求和，
   看 `-O2` 下的汇编是否一致。如果不一致，找出 `ReverseIterator`
   的哪一步没被优化掉。
4. 给 `Vector::Iterator` 加 generation counter，构造一个"push_back 后
   使用旧迭代器"的 bug，确认断言能抓到。然后统计调试模式下
   遍历 10^7 元素的额外开销（通常 2–3 倍，这就是为什么只在 debug 开）。
