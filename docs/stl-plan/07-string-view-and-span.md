# 阶段 7 · StringView 与 Span

> 难度 ★★☆☆☆ · 预估 4–5 天 · 依赖：阶段 1、3、4

## 目标

* `Span<T>` / `ReadonlySpan<T>`：指针 + 长度的轻量视图，全 `constexpr`。
* `StringView`：非拥有的字符串视图，`find` 系列用正确的算法。
* `Bytes` / `ReadonlyBytes`：字节视图（内核里到处都是）。
* 定下**异构/透明查找**的基础设施（给阶段 10 的 HashMap 用）。
* 零分配的 `split` / `trim` / `starts_with` 等文本处理。

## 为什么现在做

这一阶段是整个计划里"性价比最高"的：难度低、代码量小、立刻就能用，
而且 `String`（阶段 9）和 `HashMap`（阶段 10）都依赖它。
做完这一阶段，你的内核就能开始处理路径、命令行、配置了。

---

## 1. `Span<T>`：先做它，`StringView` 是它的特化

```cpp
template <typename T>
class Span {
    T* m_data = nullptr;
    size_t m_size = 0;
public:
    constexpr Span() = default;
    constexpr Span(T* data, size_t size) : m_data(data), m_size(size) {}
    template <size_t N> constexpr Span(T (&arr)[N]) : m_data(arr), m_size(N) {}

    constexpr T* data() const { return m_data; }
    constexpr size_t size() const { return m_size; }
    constexpr bool is_empty() const { return m_size == 0; }

    constexpr T& operator[](size_t i) const {
        AKN_ASSERT(i < m_size);                  // ★ 一定要有
        return m_data[i];
    }
    constexpr T& at(size_t i) const;             // 带检查的版本（返回 Optional<T&>？）

    constexpr Span slice(size_t offset) const;
    constexpr Span slice(size_t offset, size_t count) const;
    constexpr Span first(size_t n) const;
    constexpr Span last(size_t n) const;
    constexpr Span trim(size_t max) const;       // AK 风格：min(size, max)

    constexpr T* begin() const { return m_data; }
    constexpr T* end()   const { return m_data + m_size; }

    void copy_to(Span<RemoveConst<T>> dest) const;   // 带长度检查的 memcpy
    void fill(T const& value) const;
};

using Bytes         = Span<u8>;
using ReadonlyBytes = Span<u8 const>;
```

### 设计决策

1. **不做 `extent` 模板参数**（`std::span<T, N>` 的静态长度）。
   它带来 `dynamic_extent` 的一堆特化和转换规则，收益很小
   （编译期已知长度的场景用 `Array<T,N>` 就够了）。
   `std::span` 的大部分复杂度来自这个参数。**砍掉。**

2. **`operator[]` 必须有断言。** 这是 `Span` 最大的价值 ——
   把"裸指针 + 长度两个参数"合成一个对象，顺便获得边界检查。
   在 release 构建里 `AKN_ASSERT` 编译掉，零成本。
   在 debug 构建里，它会抓住你内核里大量的越界。

3. **`slice` 的越界行为**：
   * `slice(offset)` 当 `offset > size` → 断言失败（编程错误）。
   * `trim(max)` 当 `max > size` → 返回全部（不是错误，是"最多取 max 个"）。
   两个语义都需要，命名要区分清楚。AK 就是这么分的。

4. **`ReadonlySpan<T>` = `Span<T const>`**，不要做成独立类型。
   提供 `Span<T> → Span<T const>` 的隐式转换
   （通过一个额外的模板构造函数 + `EnableIf<IsConvertible<U*, T*>>`）。

5. **声明为可平凡重定位**，并且 `static_assert(sizeof(Span<int>) == 16)`。

---

## 2. `StringView`

```cpp
class StringView {
    char const* m_characters = nullptr;
    size_t m_length = 0;
public:
    constexpr StringView() = default;
    constexpr StringView(char const* s, size_t len) : m_characters(s), m_length(len) {}

    // ★ 从字面量构造：constexpr strlen
    template <size_t N>
    constexpr StringView(char const (&literal)[N]) : m_characters(literal), m_length(N - 1) {}

    // 从 char* 构造必须是 explicit 或者单独命名，见坑 1
    static constexpr StringView from_cstring(char const* s);
    ...
};

// 用户定义字面量，让 "foo"sv 可用
constexpr StringView operator""sv(char const* s, size_t len) { return { s, len }; }
```

### 坑 1：`char const*` 的隐式构造是个陷阱

```cpp
// 如果允许 StringView(char const*) 隐式转换：
void log(StringView);
char buffer[1024];
read(fd, buffer, 1024);      // buffer 里没有 NUL！
log(buffer);                 // strlen 读越界
```
AK 的解决：**数组引用构造**（上面那个 `char const (&)[N]`）接受字面量，
`char const*` 必须显式 `from_cstring`。
> 但注意：`char buf[1024]` 也会匹配 `char const(&)[N]`，
> 得到 `length = 1023` 而不是实际字符串长度。
> 所以**更严格的做法**是只提供 `operator""sv` 和 `(ptr, len)` 两种构造，
> 数组构造也不要。写起来稍烦，但消除了整整一类 bug。
> **建议：保留数组构造（给字面量用），但在文档里明确警告**，
> 并提供 `-Wall` 下的辅助：如果你有 `[[gnu::nonstring]]`（GCC 15+）
> 就能区分，否则只能靠规范。

### 坑 2：`StringView` 不保证 NUL 结尾

```cpp
StringView path = full_path.substring_view(0, 5);
open(path.characters_without_null_termination());   // ← 名字就该这么长，提醒你
```
AK 把这个方法命名为 `characters_without_null_termination()` —— 极长的名字
就是刻意的，让你每次写都想一下。**抄这个做法。**
需要 NUL 结尾时，必须经过 `String`（阶段 9）或栈上 buffer。

### 坑 3：`operator==` 一定要先比长度

```cpp
constexpr bool operator==(StringView a, StringView b) {
    if (a.length() != b.length()) return false;              // ★ 先比长度
    if (a.characters() == b.characters()) return true;        // 同一指针，短路
    return __builtin_memcmp(a.characters(), b.characters(), a.length()) == 0;
}
```
"先比长度"把绝大多数不相等的情况变成一次整数比较。
在哈希表的 key 比较里，这一行能省掉 90% 的 memcmp 调用。

---

## 3. `find` 系列：算法选择

### 3.1 单字符查找

```cpp
Optional<size_t> find(char c) const {
    if (auto* p = __builtin_memchr(m_characters, c, m_length))
        return static_cast<size_t>(static_cast<char const*>(p) - m_characters);
    return {};
}
```
**一定要用 `memchr`**，不要手写循环。glibc 的 `memchr` 用 SIMD，
一次扫 32/64 字节，比朴素循环快 10–20 倍。
内核里你得自己实现 —— 用 SWAR：

```cpp
// 一次检查 8 字节里是否有等于 c 的字节
inline bool has_byte(u64 word, u8 c) {
    const u64 lsbs = 0x0101010101010101ULL;
    const u64 msbs = 0x8080808080808080ULL;
    const u64 x = word ^ (lsbs * c);        // 目标字节变 0
    return (x - lsbs) & ~x & msbs;          // "有零字节"判定
}
```
这个 `haszero` 位技巧（来自 Bit Twiddling Hacks）在阶段 10 还会再用一次。
**务必理解它为什么成立**：`x - lsbs` 会在零字节处产生借位，
`& ~x` 排除原本就 ≥ 0x80 的字节，`& msbs` 取出标志位。

### 3.2 子串查找：三种算法

| 算法 | 预处理 | 查找 | 最坏 | 适用 |
|---|---|---|---|---|
| 朴素（双循环）| 0 | O(nm) | O(nm) | m 很小（1–4）|
| **memchr + memcmp** | 0 | O(n + k·m) | O(nm) | **大多数实际情况** ★ |
| KMP | O(m) | O(n) | O(n) | 需要最坏保证、m 大 |
| Boyer-Moore-Horspool | O(m + σ) | O(n/m) 平均 | O(nm) | m 大（≥ 8）、字母表大 |
| Two-Way（glibc `memmem`）| O(m) | O(n) | O(n) | 通用最优，但实现复杂 |

**推荐实现（覆盖 95% 场景，代码只要 15 行）**：

```cpp
Optional<size_t> find(StringView needle) const {
    if (needle.is_empty()) return 0;
    if (needle.length() > m_length) return {};

    char const* p = m_characters;
    char const* const limit = m_characters + m_length - needle.length() + 1;
    const char first = needle[0];
    while (p < limit) {
        // ★ 用 memchr 跳到下一个可能的起点 —— 这一步是 SIMD 加速的
        p = static_cast<char const*>(__builtin_memchr(p, first, limit - p));
        if (!p) return {};
        // ★ memcmp 也是 SIMD 加速的
        if (__builtin_memcmp(p, needle.characters(), needle.length()) == 0)
            return static_cast<size_t>(p - m_characters);
        ++p;
    }
    return {};
}
```
为什么这个"朴素"算法实际很快：两个内层操作都是 SIMD 的，
而 KMP/BM 的内层是逐字节的标量循环。
**对真实文本，SIMD 朴素法通常打败 KMP。**
只有在对抗性输入（`"aaaa...a"` 里找 `"aaa...ab"`）下才退化。

> **进阶优化**：比较 needle 的**首字符和尾字符**再 memcmp
> （首尾两个字符一起过滤，候选数再降一个数量级）。
> 还可以用 "Quick Search" 的坏字符跳转表（256 字节表，m ≥ 8 时很划算）。
> 第一版不做，在注释里留 TODO。

### 3.3 必须实现的查找族

```
find(char) / find(StringView) / find_last(char) / find_last(StringView)
find_any_of(StringView set)        // 字符集合，用 256 位 bitmap 加速
find_first_not_of / find_last_not_of
contains(char) / contains(StringView)
starts_with / ends_with（带可选的大小写无关版本）
count(char)
```
`find_any_of` 的实现：先建一个 `u64 bitmap[4]`（256 位），
然后逐字节查表 —— 比对每个字符都循环 set 快得多。
这是 `strspn`/`strcspn` 的标准实现方式。

---

## 4. 零分配的 `split`：用惰性 range

这是阶段 3 的哨兵迭代器的第一个实战应用。

```cpp
class SplitIterator {
    StringView m_rest;
    char m_separator;
    StringView m_current;
    bool m_done = false;
public:
    StringView operator*() const { return m_current; }
    SplitIterator& operator++() { advance(); return *this; }
    bool operator!=(NullSentinel) const { return !m_done; }
};

struct SplitRange {
    StringView m_sv; char m_sep;
    SplitIterator begin() const { return { m_sv, m_sep }; }
    NullSentinel  end()   const { return {}; }
};

constexpr SplitRange split_view(StringView sv, char sep) { return { sv, sep }; }
```
用法：
```cpp
for (StringView part : split_view("a,b,,c"sv, ','))
    process(part);     // 零分配，零拷贝
```
对比 AK 的 `split_view()` 返回 `Vector<StringView>` —— 那要一次堆分配。
**我们的版本更好。** 在内核解析 `/proc` 或者命令行时，这个差别很实在。

> 要同时提供"保留空串"和"跳过空串"两种模式
> （`SplitBehavior::KeepEmpty` / `SkipEmpty`）。
> `"a,,b"` 按逗号 split 是 `["a","","b"]` 还是 `["a","b"]`？
> 两种需求都真实存在，用一个枚举参数而不是两个函数名。

同理实现 `lines()`（按 `\n` 切，处理 `\r\n`）。

---

## 5. 透明/异构比较：为阶段 10 做准备

**问题**：`HashMap<String, int> map;` 想用 `map.find("key"sv)` 查，
不希望构造一个临时的 `String`（那要一次堆分配！）。

**解决**：比较器和哈希器声明自己是"透明的"。

```cpp
struct StringHash {
    using IsTransparent = void;              // ★ 标记
    size_t operator()(StringView sv) const { return hash_bytes(sv.bytes()); }
    size_t operator()(String const& s) const { return hash_bytes(s.bytes()); }
    size_t operator()(char const* s) const { return (*this)(StringView::from_cstring(s)); }
};
struct StringEqual {
    using IsTransparent = void;
    bool operator()(StringView a, StringView b) const { return a == b; }
    // String 能隐式转 StringView，所以这一个重载就够
};
```
然后 `HashMap::find` 做成模板：

```cpp
template <typename K>
Iterator find(K const& key) {
    static_assert(IsDetected<IsTransparentOf, Hasher>::value || IsSame<K, Key>::value,
                  "异构查找需要透明的 Hasher/Equal");
    ...
}
```
**关键不变式**：透明哈希必须满足
`hash(StringView("abc")) == hash(String("abc"))`。
如果不等，异构查找会静默找不到。**写一个穷举测试钉死这一点。**

这就是 `std::map::find` 在 C++14 加入 `is_transparent` 的原因，
以及 `std::unordered_map` 直到 C++20 才有（P0919）的原因。
**我们一开始就做对。**

---

## 6. 文本工具函数

```
trim(StringView chars, TrimMode mode)   // Left / Right / Both
trim_whitespace(TrimMode)
to_lowercase / to_uppercase             // 需要分配 → 返回 ErrorOr<String>
equals_ignoring_ascii_case(StringView)  // 不分配
to_int<T>() / to_uint<T>() -> Optional<T>   // ★ 不要用 strtol
to_double() -> Optional<double>         // 这个很难写对，见下
hash() -> u32                           // 转给阶段 10
substring_view(start, length)
replace / count_occurrences
```

### 整数解析：自己写，不要用 `strtol`

```cpp
template <typename T>
Optional<T> StringView::to_number(int base = 10) const {
    // 要处理：空串、符号、前导空白（要不要跳？决定一个语义并写明）、
    //        base 前缀（0x/0b/0）、溢出（★ 用 __builtin_mul_overflow）、
    //        尾部垃圾字符（严格模式应该失败）
}
```
> `strtol` 的 API 是个灾难：靠 `errno` 报错、靠 `endptr` 报告位置、
> 空串返回 0 且不报错。**自己写 50 行，返回 `Optional<T>`**，
> 并且对溢出用 `__builtin_mul_overflow` 严格检测。
> 内核解析用户输入时，这个严格性是安全边界。

### 浮点解析：知难而退

正确的 `strtod` 是**非常难**的（要求"最近舍入"，涉及大整数运算）。
三条路：
① 用简化算法（累加 digit 然后乘 10^exp），精度误差最后一两位 —— 够用则选它；
② 移植 `fast_float`（Daniel Lemire 的库，单头文件，正确且快）；
③ 内核里干脆不支持浮点解析。
**建议：③ 或 ①，并在注释里写明精度限制。** 不要自己从零做正确的版本。

---

## API 清单

**必须**
`Span<T>` + `Bytes` / `ReadonlyBytes`：构造、`data/size/is_empty`、
`operator[]`（带断言）、`slice/first/last/trim`、`begin/end`、`copy_to`、`fill`
`StringView`：全部 `constexpr` 构造、`operator""sv`、`==`/`<=>`、
`find` 族、`starts_with`/`ends_with`/`contains`、
`substring_view`、`trim`、`split_view`（惰性）、`lines`、
`to_number<T>`、`characters_without_null_termination`、`bytes`
`StringHash` / `StringEqual`（透明）
`IsTriviallyRelocatableTrait` 特化

**建议**
`find_any_of` 的 256 位 bitmap 实现
`equals_ignoring_ascii_case`
`CaseInsensitiveStringHash`（注意不变式！）
SWAR 版 `memchr` / `memcmp`（freestanding 用）
`Utf8View`（UTF-8 码点迭代器）—— 如果你的内核要显示文本，这个迟早要写。
AK 的 `Utf8View` 是很好的参考，但可以推迟。

**可选**
Boyer-Moore-Horspool 的坏字符表（m ≥ 8 时启用）
`FixedStringBuffer<N>`（栈上定长字符串，用于 NUL 结尾的临时需求，零分配）

---

## 验收标准

- [ ] `static_assert(sizeof(Span<int>) == 16)`、`sizeof(StringView) == 16`。
- [ ] **全部** `StringView` 的只读接口在 `constexpr` 上下文可用：
      ```cpp
      static_assert("hello,world"sv.find(',') == 5);
      static_assert("hello"sv.starts_with("he"sv));
      static_assert("  x "sv.trim_whitespace() == "x"sv);
      static_assert("-42"sv.to_number<int>() == -42);
      ```
      这组 `static_assert` 本身就是最好的测试。
- [ ] `find(StringView)` 与 `strstr`/`memmem` 的**差分 fuzz**：
      10^6 轮随机 haystack/needle（含空串、全相同字符、needle 比 haystack 长
      等边界），结果一致。
- [ ] `to_number<int>` 的穷举/模糊测试：对所有边界值
      （`INT_MIN`、`INT_MAX`、`INT_MAX+1`、`"+"`、`"-"`、`""`、`" 1"`、`"1 "`、
      `"0x10"`、`"999999999999999999999"`）行为符合你定义的规范，
      且和 `strtol` 的差异都是**有意为之**并写进了文档。
- [ ] `split_view` 在 `objdump` 下确认**没有任何 allocate 调用**，
      且 range-for 循环被完全内联。
- [ ] 透明哈希不变式：对 10^5 个随机字符串，
      `StringHash{}(sv) == StringHash{}(String(sv))` 全部成立。
- [ ] `Span::operator[]` 越界在 debug 构建触发断言；
      release 构建下 `objdump` 确认没有比较指令（零成本）。

## 参考源码

| 内容 | 位置 |
|---|---|
| `StringView` ★ 首选 | `AK/StringView.h` + `StringView.cpp`（接口设计非常值得照抄，尤其是 `characters_without_null_termination` 的命名哲学）|
| `Span` | `AK/Span.h`（比 `std::span` 简洁得多，砍掉 extent 的范本）|
| 工业级 StringPiece | `folly/Range.h`（`folly::StringPiece`。里面有 qfind 的多种实现：`qfind_first_byte_of` 有 SSE4.2 `PCMPISTRI` 版本，值得一看）|
| `string_view` 的 find 实现 | libstdc++ `include/bits/basic_string_view.tcc` 的 `__str_find`（Two-Way 算法入口）|
| SWAR 位技巧 | Bit Twiddling Hacks (Sean Eron Anderson) 的 "Determine if a word has a zero byte" |
| 快速浮点解析 | https://github.com/fastfloat/fast_float + 论文 "Number Parsing at a Gigabyte per Second" |
| UTF-8 迭代 | `AK/Utf8View.h`；更快的验证器见 simdjson 的 `utf8_validation` |
| 透明比较器 | 提案 P0919R3（异构 unordered 查找）；`absl/container/internal/hash_function_defaults.h` 的 `StringHash` 是教科书范例 |

## 练习

1. 实现 SWAR 版 `memchr`，和 glibc 的对比性能，在长度
   {1, 8, 64, 1024, 1M} 上各测一次。你会发现 glibc 在长字符串上快 3–5 倍
   （AVX2），但在 ≤ 16 字节上你可能更快（无函数调用开销）。
   **结论：内核里对短字符串用自己的 SWAR，长的值得写 SIMD 版本。**
2. 实现惰性 `split_view`，然后写一个"解析 `/etc/passwd` 格式"的函数，
   确认全程零分配（用 `StatsAllocator` 验证分配次数为 0）。
3. 写一个"对抗性 find"测试：haystack = `"a" * 10000`，
   needle = `"a" * 100 + "b"`。测量你的 memchr+memcmp 实现的耗时，
   和 KMP 对比。这是唯一能看出 O(nm) 退化的场景。
   然后判断：你的内核会遇到这种输入吗？（答案：如果处理用户输入，会。
   这就是是否需要 KMP 的决策依据。）
4. 实现 `find_any_of` 的两个版本（循环 set vs 256 位 bitmap），
   在 set 大小 = {1, 4, 16, 64} 下对比。找出 bitmap 开始占优的阈值。
5. 给 `StringView` 加上 `[[gnu::nonnull]]` 和 `AKN_ASSERT`，
   然后故意传一个非 NUL 结尾的 `char[]` 给它，
   看能否在 debug 下抓到。体会"API 设计能消除一类 bug"这件事。
6. 实现 `FixedStringBuffer<N>`，用它改写一个需要 NUL 结尾的调用
   （比如 `open(path)`），确认全程不分配。
   想清楚：`N` 不够长时怎么办？（返回 `ErrorOr`，还是截断？——
   **绝不能截断路径**，那是安全漏洞。）
