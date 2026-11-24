# 阶段 9 · String（SSO）+ StringBuilder + 格式化

> 难度 ★★★★☆ · 预估 2 周 · 依赖：阶段 7、8

## 目标

* `String`：带短字符串优化（SSO），`sizeof == 24`，SSO 容量 ≥ 22。
* 理解三种主流 SSO 布局的取舍，知道为什么 COW 死了。
* `StringBuilder`：高效拼接（这是实际代码里最常用的字符串操作）。
* `Format`：类型安全的格式化（替代 `printf`，因为 `-fno-exceptions`
  环境下你还需要在内核里打日志）。
* 可选但强烈建议：不可变 + 引用计数的 `FlyString`（字符串驻留）。

## 为什么现在做

`HashMap<String, V>`（阶段 10）需要 `String`。
日志/调试输出需要 `Format`。
而且 `String` 是 `Vector<char>` 的一个变体 —— 复用阶段 8 的扩容逻辑。

---

## 1. SSO 布局：三种设计的详细对比

**核心思想**：短字符串直接存在对象内部，不分配堆内存。
因为实测中字符串长度的分布极度偏向短 —— folly 的统计显示
生产代码里超过 80% 的字符串短于 24 字节。

### 1.1 libstdc++ 的 `__cxx11::basic_string`（32 字节）

```
┌────────────────┬────────────────┬─────────────────────────────┐
│ char* m_p (8)  │ size_t len (8) │ union { size_t cap (8);     │
│                │                │         char buf[16];     } │
└────────────────┴────────────────┴─────────────────────────────┘
SSO 容量 = 15        sizeof = 32
```
* `m_p` 总是有效（指向 `buf` 或堆）→ `data()` / `operator[]` **无分支**。
* 判断是否 SSO：`m_p == buf`。
* **缺点**：32 字节太大，SSO 只有 15 字符。
  `Vector<string>` 里一条 cacheline 只能放 2 个。
* **致命缺点（对我们）**：`m_p` 指向对象内部 → **不可平凡重定位**。
  memcpy 之后 `m_p` 还指向旧对象。这就是阶段 1 讲过的那个例子。

### 1.2 libc++ 的布局（24 字节）★ 推荐基准

```
长字符串:
┌─────────────────────┬──────────────┬──────────────┐
│ size_t cap (8)      │ size_t sz(8) │ char* ptr(8) │
│  最低位 = 1 (long)  │              │              │
└─────────────────────┴──────────────┴──────────────┘

短字符串:
┌───┬───────────────────────────────────────────────┐
│sz │ char buf[23]                                  │
│(1)│  (最后一个字节是 NUL 时, 容量用满 22)          │
└───┴───────────────────────────────────────────────┘
  ^ 第一个字节: (size << 1) | 0，最低位 = 0 (short)
SSO 容量 = 22        sizeof = 24
```
* 用 **capacity 的最低位**（长）/ **size 字节的最低位**（短）做标记。
  因为 capacity 总是偶数（分配粒度），最低位免费。
* `data()` 有一个分支：`is_long() ? m_long.ptr : m_short.buf`。
  在 `-O2` 下是一个 `test` + `cmov`，约 2 周期。
* **优点**：24 字节、22 字符 SSO、**可平凡重定位**（短时数据在对象内，
  memcpy 整个对象后数据跟着走，没有自指针）。

### 1.3 folly `fbstring`（24 字节，三类）★ 最精巧

```
Small  (≤ 23 字符): char buf[24]，最后一个字节存 (23 - size)
                    ★ 当 size == 23 时，最后字节 = 0 = NUL 终止符！
                      一个字节同时当长度和终止符用，所以 SSO 容量是 23 而不是 22
Medium (< 255 字符): 堆分配，eager copy（拷贝时真的拷贝）
Large  (≥ 255 字符): 堆分配 + 原子引用计数的 COW（拷贝时只加计数）
```
`fbstring` 的 small 类别那个技巧值得单独记：
```cpp
// 存的是"剩余容量"而不是"长度"
bytes_[kMaxSmallSize] = static_cast<char>(kMaxSmallSize - size);
// size == 23 时存 0，正好是 NUL；size < 23 时第 size 位也要手动写 NUL
```

它的 Large 类别**仍然用 COW**，因为 ≥ 255 字节时
"一次 `fetch_add`" 确实比 "memcpy 255+ 字节" 便宜。
这是在 C++11 禁止 `std::string` 用 COW 之后，
folly 作为非标准库仍然保留 COW 的唯一场景。

### 1.4 为什么 `std::string` 的 COW 死了

1. **C++11 的迭代器/引用失效规则**：`operator[]`、`data()`、`begin()`
   返回的非 const 引用必须在不修改容器的情况下保持有效。
   COW 要求"写时检查引用计数并可能分离"，而 `operator[]` 返回引用后
   写入发生在 `String` 之外，无法插入检查点。
   → **COW 在 C++11 的接口下不可能正确实现**。
2. **多线程**：引用计数必须原子，每次拷贝一次 `lock xadd`（~20–40 周期）。
   而短字符串的 memcpy 只要 2–5 周期。**COW 在短字符串上纯亏。**
3. **缓存**：COW 让两个"逻辑独立"的字符串共享一条 cacheline，
   一个线程写就让另一个线程的缓存失效（伪共享）。

> **结论**：我们**不做 COW**。
> 如果需要"便宜地共享不可变字符串"，用单独的 `FlyString`（见第 4 节）——
> 语义上明确不可变，不会有 COW 的那些陷阱。

### 1.5 我们的选择

**采用 libc++ 风格的 24 字节布局，SSO 容量 22**，理由：
* 可平凡重定位（和阶段 8 的 `Vector<String>` 优化配合）。
* 24 字节让 `Vector<String>` 在一条 cacheline 里放 2.67 个。
* 实现复杂度适中（fbstring 的三类布局要处理 Medium→Large 的转换，代码量大一倍）。

```cpp
class String {
    struct Long {
        size_t capacity;      // 最低位 = 1
        size_t size;
        char*  data;
    };
    struct Short {
        unsigned char size_and_flag;   // (size << 1)，最低位 = 0
        char data[sizeof(Long) - 1];   // 23 字节
    };
    union { Long m_long; Short m_short; };

    static constexpr size_t kMaxSmall = sizeof(Long) - 2;  // 22（留 1 字节给 NUL）
    bool is_long() const { return m_short.size_and_flag & 1; }
};
static_assert(sizeof(String) == 24);
```

> **坑 1：大小端。** 上面的布局假设 `Short::size_and_flag` 和
> `Long::capacity` 的最低有效字节在**同一个地址**。
> 在小端机上，`capacity` 的最低位就在 `&m_long` 的第 0 个字节 —— 和
> `size_and_flag` 重合 ✓。
> 在**大端机**上，`capacity` 的最低位在第 7 个字节 —— 不重合 ✗。
> libc++ 用 `#ifdef _LIBCPP_BIG_ENDIAN` 把 Short 的 size 字节挪到末尾。
> 你的内核是 x86-64/aarch64（都可以小端），但**写一个
> `static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)` 把它钉死**，
> 以后移植到大端时会立刻报错而不是静默出错。

> **坑 2：`is_long()` 读的是 union 的非激活成员。**
> 严格来说这是 UB（type punning）。实践中所有编译器都接受
> （因为两个成员是 common initial sequence 的变体），
> 但最安全的写法是把标记位**单独拿出来**：
> ```cpp
> union { Long m_long; Short m_short; char m_first_byte; };
> bool is_long() const { return m_first_byte & 1; }   // char 访问总是合法的
> ```
> 或者直接用 `__builtin_memcpy` 读那一个字节。
> **一定要加 `[[gnu::no_sanitize("...")]]` 吗？不需要** —— 用 char 访问是合法的。

---

## 2. API 设计：不可变 String 还是可变 String

这是一个重要决策。AK 走过两条路：

* **早期**：`AK::String` 是**不可变**的（构造后不能改），
  可变操作用 `StringBuilder`。
* **后期**（2022 重构）：`AK::String`（新的）是不可变 + 引用计数 + UTF-8 验证，
  `AK::ByteString`（旧的 `String` 改名）保留可变语义，
  `AK::StringBuilder` 做拼接。

### 建议：不可变 `String` + `StringBuilder`

```cpp
class String {                      // 不可变
public:
    static ErrorOr<String> from_utf8(StringView);
    static ErrorOr<String> formatted(StringView fmt, auto&&... args);
    static ErrorOr<String> repeated(char, size_t);
    static ErrorOr<String> join(char sep, ReadonlySpan<StringView>);

    StringView view() const;        // 隐式转 StringView
    operator StringView() const;
    size_t byte_count() const;
    char const* characters() const; // ★ 保证 NUL 结尾（和 StringView 的区别）

    // 所有"修改"操作返回新 String
    ErrorOr<String> to_lowercase() const;
    ErrorOr<String> replace(StringView, StringView) const;
    // 没有 operator[] 的非 const 版本，没有 append，没有 resize
};
```

**为什么不可变更好**：
1. **`operator==` 和哈希可以缓存**。不可变 → 哈希算一次存起来
   （`HashMap<String,V>` 的查找省掉重复哈希）。
2. **可以安全共享**（引用计数，无 COW 的陷阱 —— 因为没有写操作）。
3. **消除一大类 bug**："我把这个 string 传给了别人，然后改了它"。
4. **`StringView` 指向 `String` 时，只要 `String` 活着就安全**，
   不会因为 `append` 导致重分配而悬垂。**这一条价值最大。**

**代价**：拼接必须用 `StringBuilder`，稍微啰嗦。但那本来就是正确的写法
（`s = s + a + b + c` 会产生 3 个临时对象和 3 次分配）。

> 同时提供一个 `ByteBuffer`（= `Vector<u8>`）处理"可变字节序列"的需求
> （读文件、网络缓冲区）。**文本和字节要分开**，这是 AK 后期重构的核心洞见。

---

## 3. `StringBuilder`：拼接的正确方式

```cpp
class StringBuilder {
    Vector<char, InlineStorage<256>> m_buffer;   // 256 字节内联，不分配
public:
    ErrorOr<void> try_append(char);
    ErrorOr<void> try_append(StringView);
    ErrorOr<void> try_append_repeated(char, size_t);
    ErrorOr<void> try_appendff(StringView fmt, auto&&... args);   // 格式化追加
    ErrorOr<void> try_append_code_point(u32);                     // UTF-8 编码

    ErrorOr<String> to_string();        // 消费 builder，可能移动而不拷贝
    StringView string_view() const;     // 零拷贝查看当前内容
    void clear();
};
```

### 性能要点

1. **内联缓冲区 256 字节**：绝大多数拼接（一行日志、一个路径）
   在 256 字节内完成 → **零分配**。
   AK 的 `StringBuilder` 内联容量是 256，实测很合适。
2. **`to_string()` 的移动优化**：
   如果 builder 的 buffer 已经在堆上且长度 > SSO 容量，
   可以把堆指针直接**转移**给 `String`，省掉一次拷贝。
   需要 `String` 有一个 `adopt(char* data, size_t size, size_t capacity)` 的
   私有构造 + `friend class StringBuilder`。
   **这个优化很值钱**（省掉最后一次 memcpy）。
3. **预估容量**：提供 `try_reserve(n)`。拼接前知道大致长度时能省掉扩容。
4. `try_appendff` 直接往 builder 写，**不产生中间 String**。
   这是格式化的主要入口。

---

## 4. `FlyString`：字符串驻留（可选但推荐）

**场景**：内核里大量重复的字符串 —— 文件系统路径分量、
设备名、sysfs 属性名、符号名。同一个 `"eth0"` 可能存在几百份。

```cpp
class FlyString {
    // 全局驻留表：HashTable<String>（阶段 10）
    // FlyString 只持有一个指向表项的引用计数指针
    RefPtr<StringData> m_data;
public:
    static ErrorOr<FlyString> from_utf8(StringView);   // 查表，命中则共享
    bool operator==(FlyString const& o) const { return m_data == o.m_data; }
    //  ^ ★ 指针比较！O(1) 而不是 O(n)
    u32 hash() const { return m_data->cached_hash; }   // 已缓存
};
```
收益：
* **`operator==` 是一次指针比较**。`HashMap<FlyString, V>` 的查找极快。
* 内存去重。
* 哈希已缓存。

代价：
* 需要一个全局表 + 锁（或分片锁）。
* 驻留表里的字符串永不释放（或者需要引用计数归零时从表中移除 ——
  这需要表和 `StringData` 配合，有点绕）。

> **AK 有 `FlyString`，SerenityOS 内核大量使用。**
> 建议：阶段 10 做完 `HashTable` 之后再回来实现它。
> 在计划里先占个位置。

---

## 5. 格式化：`Format`

`printf` 的问题：不类型安全（`%d` 配 `long` 就 UB）、
不可扩展（自定义类型没法打）、变参函数在内核里麻烦。
`std::format`（C++20）不可用。

### 设计（学 AK 的 `AK/Format.h`，它本质是 fmtlib 的简化版）

```cpp
// 用户为自己的类型特化这个
template <typename T>
struct Formatter;

template <>
struct Formatter<int> {
    ErrorOr<void> format(FormatBuilder&, int value);
    // 解析过的格式说明符存在成员里（宽度、精度、进制、填充）
    ErrorOr<void> parse(StringView spec);
};

// 入口
ErrorOr<void> vformat(StringBuilder&, StringView fmt, Span<TypeErasedParameter>);

template <typename... Args>
ErrorOr<void> format(StringBuilder& b, StringView fmt, Args const&... args) {
    TypeErasedParameter params[] = { make_parameter(args)... };
    return vformat(b, fmt, params);
}

// 便捷宏/函数
void dbgln(StringView fmt, auto&&... args);     // 内核调试输出
void outln(StringView fmt, auto&&... args);
```

### 关键设计点

1. **类型擦除参数**：`TypeErasedParameter { void const* value;
   ErrorOr<void> (*formatter)(FormatBuilder&, void const*, StringView spec); }`。
   这样 `vformat` **不是模板** → 只实例化一次 → **代码体积大幅减小**。
   fmtlib 的核心洞见就是这个（它叫 "type erasure for the formatting function"）。
   内核里代码体积很重要 —— 如果 `format` 整个是模板，
   每个调用点都实例化一份，内核会膨胀几百 KB。

2. **编译期格式串检查**：C++17 做不到 `std::format` 那种
   （需要 `consteval` 和编译期字符串参数）。
   退而求其次：运行期检查，格式串错误时输出
   `"{INVALID FORMAT}"` 而不是崩溃或 UB。
   > 或者用一个宏 + `constexpr` 函数做部分检查：
   > 在 `constexpr` 上下文里数一下 `{}` 的个数，和 `sizeof...(Args)` 对比。
   > 这能抓到最常见的"参数个数不匹配"。**值得做，20 行代码。**

3. **格式说明符语法**：抄 Python/fmtlib 的
   `{[index][:[[fill]align][sign][#][0][width][.precision][type]]}`。
   不要自创。
   常用的：`{}`（默认）、`{:x}`（十六进制）、`{:08x}`（补零宽度 8）、
   `{:p}`（指针）、`{:.3}`（精度）、`{:>10}`（右对齐）。

4. **整数转字符串**：不要用 `sprintf`。自己实现：
   ```cpp
   // 两位一组查表（itoa 的经典优化）
   static constexpr char kDigits[201] =
       "0001020304050607080910111213...9899";
   // 每次循环处理 2 位数字，循环次数减半
   while (value >= 100) {
       const auto idx = (value % 100) * 2;
       *--p = kDigits[idx + 1]; *--p = kDigits[idx];
       value /= 100;
   }
   ```
   比逐位 `% 10` 快 2 倍（除法次数减半）。
   更快的做法是用乘法-移位代替除法（编译器通常会自动做）。

5. **浮点格式化**：和解析一样难。
   选项：① 不支持（内核里通常不需要）；
   ② 简化实现（整数部分 + 固定小数位）；
   ③ 移植 Ryu 或 Grisu（正确的最短表示算法）。
   **建议 ① 或 ②**，在注释里写明。

---

## API 清单

**必须**
`String`（不可变，24 字节 SSO，`from_utf8` / `view` / `characters` / 比较 / 哈希）
`StringBuilder`（内联 256 字节，`try_append*` / `to_string` / `string_view`）
`Formatter<T>` + `format` / `vformat`（类型擦除）+ `dbgln`
整数的 `Formatter`（十进制/十六进制/二进制/带宽度和填充）
`StringView` / `char` / `bool` / 指针 / `Error` 的 `Formatter`
`IsTriviallyRelocatableTrait<String> : TrueType`

**建议**
格式串的编译期参数个数检查
`String::formatted(...)`（一步到位）
`String::join` / `repeated` / `number`
`ByteBuffer`（= `Vector<u8>` 的别名 + 一些便捷方法）
`Formatter` 的容器支持（`{}` 打印 `Vector<T>` → `[a, b, c]`）—— 调试时极有用

**可选**
`FlyString` + 全局驻留表（阶段 10 之后做）
`Utf8View` / `Utf16View`
浮点 `Formatter`（简化版）
`CaseInsensitiveString` 相关工具

---

## 验收标准

- [ ] `static_assert(sizeof(String) == 24)`
      `static_assert(String::max_small_size() >= 22)`
      `static_assert(IsTriviallyRelocatable<String>::value)`
- [ ] **可重定位性实证**：构造一个 SSO `String`，`memcpy` 到新地址，
      不析构原对象，验证新对象的 `view()` 正确。
      （这是 libc++ 布局相对 libstdc++ 的核心优势，必须验证。）
- [ ] 边界长度穷举：对 length = 0..30 的每一个值构造 String，
      验证 ① `is_long()` 的切换点正确；② `characters()` NUL 结尾；
      ③ `byte_count()` 正确；④ 拷贝/移动后内容不变。
      **SSO 的 bug 99% 都在这个边界上。**
- [ ] 与 `std::string` 的差分 fuzz：10^6 轮随机构造/拼接/比较/子串，
      内容一致。
- [ ] `StringBuilder` 拼接总长 ≤ 256 时，分配次数为 **0**
      （`StatsAllocator` 验证）。
- [ ] `format` 的代码体积：有 100 个不同的 `dbgln` 调用点时，
      `size` 显示的 `.text` 增量 ≤ 20 KB
      （证明类型擦除生效 —— 如果 `vformat` 是模板，这个数会是几百 KB）。
- [ ] `format("{:08x}", 0xabc)` → `"00000abc"`，
      以及一组覆盖所有说明符的表驱动测试（和 Python 的 `format` 对答案）。
- [ ] 格式串错误（`"{}"` 配 0 个参数、`"{"` 未闭合、`"{:zz}"`）
      不崩溃、不 UB，输出可识别的错误标记。
- [ ] ASAN/UBSAN 干净；特别是 union 读取路径下 UBSan 无
      "member access within misaligned/wrong-type" 报告。

## 参考源码

| 内容 | 位置 |
|---|---|
| libc++ 的 SSO 布局 ★ 主要参考 | libc++ `include/string`，搜 `__short` / `__long` / `__is_long` / `__set_short_size`。注意它的大小端分支 |
| fbstring 的三类布局 ★ 必读一次 | `folly/FBString.h`（文件头有一段 300 行的注释详细解释三个类别的设计和那个"剩余容量当 NUL"的技巧）|
| 不可变 String + FlyString | `AK/String.h`、`AK/FlyString.h`、`AK/StringData.h`（2022 重构后的新设计，是四份实现里最适合内核的）|
| 可变 String | `AK/ByteString.h`（旧的 AK::String）|
| StringBuilder | `AK/StringBuilder.h`（看它的 inline capacity 和 `to_string` 的移动优化）|
| 格式化 ★ 主要参考 | `AK/Format.h` + `Format.cpp`（它是 fmtlib 的精简移植，约 1000 行，直接可抄）|
| 格式化的类型擦除设计 | fmtlib 的 `include/fmt/core.h` 的 `basic_format_args` / `value` union；论文式讲解见 Victor Zverovich 的博客 "A quest for the fastest formatting library" |
| 整数转字符串的两位查表 | fmtlib `format-inl.h` 的 `data::digits`；或 Andrei Alexandrescu 的 "Three Optimization Tips for C++" 演讲（里面讲了 itoa 的优化，很精彩）|
| 为什么 COW 死了 | N2534 "Concurrency Modifications to Basic String"；Herb Sutter 的 "Optimizations That Aren't (In a Multithreaded World)" |

## 练习

1. **先实现 SSO 布局和边界穷举测试**，不要先写 API。
   把 length 0..30 的测试跑绿之后再加功能。
2. 写一个"SSO 容量实验"：把你的 `String` 的 `kMaxSmall`
   分别设成 7 / 15 / 22 / 23，然后用真实数据
   （比如你内核源码里所有的标识符，或者 `/usr/share/dict/words`）
   统计分配次数。画一条"SSO 容量 vs 分配次数"的曲线。
   你会看到 22 附近有明显的收益递减点 —— 这解释了为什么大家都选 22/23。
3. 实现 fbstring 那个"最后一个字节存剩余容量"的技巧，
   把 SSO 容量从 22 提到 23。验证 `size == 23` 时 `characters()`
   仍然 NUL 结尾。体会这个技巧的精妙。
4. 实现 `StringBuilder::to_string()` 的移动优化，
   用 `StatsAllocator` 对比优化前后"拼接 10 KB 字符串"的分配次数和 memcpy 字节数。
5. 做格式化的代码体积实验：写 100 个不同类型组合的 `dbgln` 调用，
   ① `vformat` 是模板的版本；② 类型擦除的版本。
   用 `size -A` 对比 `.text`。预期差 10–30 倍。
   **这个实验会让你理解"为什么 fmtlib 比 iostream 的二进制体积小"。**
6. 实现整数转字符串的三个版本（逐位 `%10` / 两位查表 / 乘法-移位），
   对 10^7 个随机 `u64` 测吞吐。和 `snprintf` 对比
   （预期：你的版本快 5–15 倍 —— `snprintf` 要解析格式串）。
7. （硬核）实现 `FlyString` + 驻留表，解决"引用计数归零时从表中移除"的
   并发问题：表里持有的是弱引用还是强引用？
   如果是强引用，字符串永不释放；如果是弱引用，
   "最后一个 FlyString 析构"和"另一个线程正在查表命中它"会竞争。
   想清楚方案（提示：和阶段 6 的 `WeakPtr::lock()` 是同一个 CAS 问题），
   用 TSAN 验证。
