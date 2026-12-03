# 阶段 2 · 错误处理：Optional / ErrorOr / TRY / Variant

> 难度 ★★★★☆ · 预估 1.5 周 · 依赖：阶段 1

## 目标

* `Optional<T>`：零开销的"可能没有值"，支持引用特化，`constexpr` 友好。
* `Error` + `ErrorOr<T>`：无异常环境下的错误传播。
* `TRY()` / `MUST()` 宏：让错误传播的代码量接近异常。
* `Variant<Ts...>`：带标签的联合，`visit` 用跳转表而不是递归。
* 顺手实现 `Badge`（能力标记）和 `NonnullOwnPtr` 这类"把约束编码进类型"的技巧。

## 为什么现在做

这一阶段**决定了后面所有容器的函数签名**。如果你先写了 `Vector::push_back(T)`
返回 `void`，等到接内核分配器时发现要处理 OOM，就得把每个容器全部重写一遍。
SerenityOS 就经历过这场为期一年的大重构（`try_` 前缀 + `TRY` 宏的引入），
文档里反复强调"早知道就一开始这么做"。**你现在就这么做。**

---

## 1. `Optional<T>`：比标准库更好的设计空间

### 1.1 存储：为什么不能用 `union`

```cpp
// 天真写法 —— 在 C++17 里对非平凡类型不工作
template <typename T> struct Optional {
    union { T m_value; };     // 需要手写 ctor/dtor，而且 constexpr 支持很差
    bool m_has_value;
};
```

推荐做法（AK 的方式，也是 libstdc++ 的方式之一）：

```cpp
template <typename T>
class Optional {
    alignas(T) unsigned char m_storage[sizeof(T)];
    bool m_has_value { false };

    T*       ptr()       { return __builtin_launder(reinterpret_cast<T*>(m_storage)); }
    T const* ptr() const { return __builtin_launder(reinterpret_cast<T const*>(m_storage)); }
};
```

> **坑 1：`launder` 不是可选的。**
> 在 `-O2` 下，编译器可以假设"同一块内存里的对象生命周期不会悄悄更替"。
> 你 `destroy` 了一个 `T` 又在同一地址 `placement new` 了一个新的 `T`，
> 如果没有 `launder`，编译器可能复用旧对象缓存在寄存器里的 `const` 成员值。
> 这是一个真实会在高优化级别下炸的坑，`Variant` 里更严重。
>
> **坑 2**: `alignas(T) unsigned char[]` 而不是 `std::aligned_storage`。
> `aligned_storage` 在 C++23 被废弃，而且它的 `::type` 要求你再
> `reinterpret_cast`，没有任何好处。

### 1.2 `constexpr` 的两难

`reinterpret_cast` 在常量求值里是**非法的**。所以上面的实现不能 `constexpr`。
解决方案有两条：

**方案 A（推荐，C++17 可行）**：用 `union` + 针对平凡类型的特化。

```cpp
template <typename T, bool TrivialDtor = IsTriviallyDestructible<T>::value>
struct OptionalStorage {                      // 非平凡析构版本
    union { char m_dummy; T m_value; };
    bool m_engaged;
    constexpr OptionalStorage() : m_dummy(), m_engaged(false) {}
    ~OptionalStorage() { if (m_engaged) m_value.~T(); }
};

template <typename T>
struct OptionalStorage<T, true> {             // 平凡析构版本
    union { char m_dummy; T m_value; };
    bool m_engaged;
    constexpr OptionalStorage() : m_dummy(), m_engaged(false) {}
    ~OptionalStorage() = default;             // ← 关键：默认析构 ⇒ 可以是字面类型
};
```
`union` 的激活成员访问在 C++17 常量求值中**是允许的**（只要访问的是当前激活成员），
所以这个版本能完整 `constexpr`。代价是要写两个特化。

**方案 B**：接受"运行期专用"，用 `char[]`。实现简单，但 `Optional<int>` 不能
出现在 `constexpr` 上下文里。AK 长期是这样的。

> 建议：**方案 A**。多写 60 行，换来整个库的 constexpr 可用性，
> 而且 `Variant` 也要用同样的技巧，一次学会两处受益。

### 1.3 必须做的四件特化/优化

1. **引用特化 `Optional<T&>`**。标准库**没有**它（提案被否），但它极其有用：
   `Optional<Entry&> HashMap::find(Key)` 可以无拷贝返回。
   实现：内部存 `T*`，`m_has_value` 就是 `ptr != nullptr` → `sizeof == 8`。
   注意语义选择：赋值是"重绑定引用"还是"赋值给被引用对象"？
   **选重绑定**（和指针一致，不容易出错），并在文档里写明。

2. **空类型优化**。`sizeof(Optional<char>)` 应该是 2，`Optional<int>` 是 8
   （4 字节值 + 1 字节标记 + 3 字节填充）。这是不可避免的。
   但如果 `T` 有"不可能的值"（比如非空指针、枚举有哨兵值），可以做
   `Optional<T, Policy>` 让 `sizeof` 等于 `sizeof(T)`。
   参考 `folly::Expected` 的 `ExpectedStorage` 和 Rust 的 niche optimization。
   **第一版不要做**，但在注释里留个 TODO。

3. **`value_or` 的正确签名**：
   ```cpp
   template <typename U> T value_or(U&& fallback) const& ;
   template <typename U> T value_or(U&& fallback) &&;    // 右值重载！
   ```
   漏掉右值重载会让 `make_optional(BigObject{}).value_or(x)` 产生一次多余拷贝。

4. **`release_value()`**（AK 的命名）：移动出值并置空。
   比 `std::move(*opt)` 安全，因为它顺便把 `has_value` 置 false，
   避免"已被移走的 optional 还显示有值"这种半死状态。
   **我们的库里应该只提供 `release_value`，不提供可变的 `operator*`。**

---

## 2. `Error` 与 `ErrorOr<T>`

### 2.1 `Error` 的设计

内核里错误有三类来源：errno 风格的码、字符串字面量、以及某些
"带额外数据"的错误（比如页错误地址）。AK 的 `Error` 做得很克制：

```cpp
class Error {
public:
    static Error from_errno(int code) { return Error(code); }
    static Error from_string_literal(StringView literal) { return Error(literal); }

    bool is_errno() const { return m_code != 0; }
    int  code() const { return m_code; }
    StringView string_literal() const { return m_string_literal; }

private:
    int        m_code { 0 };
    StringView m_string_literal;   // 必须是**静态存储期**的字面量，不拥有
};
```
关键决策：**`Error` 永不分配内存**。
"分配失败"这个错误本身绝对不能需要分配。因此字符串只能是字面量。
需要动态描述时，用 `from_errno` + 调用者侧 log。

> `sizeof(Error)` 应该 ≤ 24。如果你希望 `ErrorOr<void>` 只占一个寄存器对，
> 可以把 `Error` 压成一个 `uintptr_t`：低位做 tag，高位放 errno 或
> 指向字面量的指针（指针对齐保证低 3 位空闲）。这是很值得做的优化，
> 因为 `ErrorOr` 会出现在**每一个**可能失败的函数签名里。

### 2.2 `ErrorOr<T>`：基于 `Variant` 还是手写

```cpp
template <typename T, typename E = Error>
class [[nodiscard]] ErrorOr {
public:
    ErrorOr(T&& value);              // 隐式转换，让 `return value;` 能用
    ErrorOr(E&& error);
    template <typename U> ErrorOr(U&& v) requires(/* 可转换 */);

    bool is_error() const;
    T&   value();
    T    release_value();            // 移动出值
    E    release_error();

private:
    Variant<T, E> m_value_or_error;  // 或手写 union
};

// void 特化不能忘 —— 它是最常用的
template <typename E> class ErrorOr<void, E> { Optional<E> m_error; };
```

要点：
* **`[[nodiscard]]` 是强制的**。忘记检查错误是这套方案的唯一软肋，
  靠编译器警告补上。再配 `-Werror=unused-result`。
* **不要**提供 `operator bool`。`if (result)` 到底是"成功"还是"有错"？
  歧义。只提供 `is_error()`。
* 构造函数要能从 `T` 和 `E` **隐式**转换，否则 `return Error::from_errno(ENOMEM);`
  写不出来。但这会在 `T` 和 `E` 可互转时产生歧义 —— 用 `EnableIf` 约束。

### 2.3 `TRY()` 宏：这是整个方案的灵魂

```cpp
// AK 的实现（依赖 GCC/Clang 的语句表达式扩展）
#define TRY(expression)                                     \
    ({                                                      \
        auto&& _temporary_result = (expression);            \
        if (_temporary_result.is_error()) [[unlikely]]       \
            return _temporary_result.release_error();        \
        _temporary_result.release_value();                   \
    })

#define MUST(expression)                                    \
    ({                                                      \
        auto&& _temporary_result = (expression);            \
        VERIFY(!_temporary_result.is_error());              \
        _temporary_result.release_value();                   \
    })
```

用法对比，体会代码量差异：

```cpp
// 没有 TRY
ErrorOr<void> load(StringView path) {
    auto file_or_error = File::open(path);
    if (file_or_error.is_error()) return file_or_error.release_error();
    auto file = file_or_error.release_value();
    auto buf_or_error = file->read_all();
    if (buf_or_error.is_error()) return buf_or_error.release_error();
    auto buf = buf_or_error.release_value();
    return parse(buf);
}

// 有 TRY
ErrorOr<void> load(StringView path) {
    auto file = TRY(File::open(path));
    auto buf  = TRY(file->read_all());
    return parse(buf);
}
```

**不依赖语句表达式的替代方案**（如果你坚持纯标准）：

```cpp
#define AKN_TRY_ASSIGN(var, expr)                                   \
    auto var##_or_error = (expr);                                   \
    if (var##_or_error.is_error()) return var##_or_error.release_error(); \
    auto var = var##_or_error.release_value()

// 用法：AKN_TRY_ASSIGN(file, File::open(path));
```
缺点：不能嵌套在表达式里（`foo(TRY(a()), TRY(b()))` 写不出来）。
**建议：用语句表达式版本。** 这是整个计划里唯一值得破例的 GCC 扩展，
Clang 也支持，而你的目标编译器就是 GCC。

> **坑 3**: `TRY` 里一定要用 `auto&&` 并且**只对 `expression` 求值一次**。
> 写成 `if ((expr).is_error()) return (expr).release_error();` 会求值两次，
> 对有副作用的表达式是灾难。
>
> **坑 4**: `TRY` 中的 `return _temporary_result.release_error()` 要求
> 外层函数的返回类型能从 `E` 构造。所以 `TRY` 只能在返回 `ErrorOr<...>` 或
> `Optional<...>` 的函数里用。给一个清晰的编译错误消息（用 `static_assert`）。

### 2.4 配套：构造函数不能失败

把它写进你的编码规范：

```cpp
class Buffer {
public:
    static ErrorOr<Buffer> create(size_t size) {
        auto* data = TRY(allocate(size, alignof(max_align_t)));
        return Buffer(static_cast<u8*>(data), size);   // 这一步不会失败
    }
private:
    Buffer(u8* d, size_t s) : m_data(d), m_size(s) {}  // private，不会失败
};
```
配套的还有 `NonnullOwnPtr<T>` / `NonnullRefPtr<T>`（阶段 6）：
`create` 返回 `ErrorOr<NonnullOwnPtr<Buffer>>`，调用者拿到的东西
**在类型层面就保证非空**，不需要再检查。这是 AK 最漂亮的设计之一。

---

## 3. `Variant<Ts...>`

### 3.1 存储与标签

```cpp
template <typename... Ts>
class Variant {
    static constexpr size_t Size  = max_of(sizeof(Ts)...);
    static constexpr size_t Align = max_of(alignof(Ts)...);
    alignas(Align) unsigned char m_data[Size];
    u8 m_index;            // 用最小够用的整数类型。256 个备选类型足够了。
};
```
> 用 `u8` 而不是 `size_t` 做 index。`Variant<int, Error>` 就能是 8+8=16 字节
> 而不是 8+8+8=24。标准库用 `size_t`（或自动选最小），你应该选最小。

### 3.2 核心难点：析构、拷贝、移动的"按当前类型分发"

需要一个"根据运行期 index 调用第 I 个类型的操作"的机制。三种实现：

**(a) 递归 if 链（AK 的做法）**
```cpp
template <typename F, typename T, typename... Rest>
void visit_impl(u8 index, void* data, F&& f) {
    if (index == 0) return f(*static_cast<T*>(data));
    if constexpr (sizeof...(Rest) > 0)
        visit_impl<F, Rest...>(index - 1, data, forward<F>(f));
    AKN_UNREACHABLE();
}
```
GCC 对小的 N（≤ 8）会把它优化成跳转表或条件链。简单、无额外代码段，
**推荐作为第一版**。缺点：N 大时是 O(N) 比较。

**(b) 函数指针表（libstdc++ `std::visit` 的做法）**
```cpp
template <typename R, typename F, typename... Ts>
inline constexpr R (*k_vtable[])(void*, F&&) = { &invoke_nth<Ts, R, F>... };
// 调用：k_vtable[index](data, forward<F>(f));
```
O(1)，但**是一次间接调用**：编译器无法内联，分支预测器要预测跳转目标。
在热路径上实测可能比 (a) 的 if 链还慢。这正是"`std::visit` 慢"的名声来源。

**(c) `switch` 展开（最快）**
```cpp
#define AKN_VISIT_CASE(N) case N: if constexpr (N < sizeof...(Ts)) \
    return f(*static_cast<NthType<N, Ts...>*>(data)); else AKN_UNREACHABLE();
switch (index) { AKN_VISIT_CASE(0) AKN_VISIT_CASE(1) ... AKN_VISIT_CASE(15) }
```
编译器生成真正的跳转表，且**每个分支体都能内联**。
libc++ 的 `std::visit` 用的就是展开到固定路数的策略。
代价：宏丑陋，限制了类型数量上限（16 或 32）。

> **决策建议**: 先写 (a)。等阶段 14 做了 benchmark，如果 `Variant` 真的在
> 热路径上（比如你的 AST 或 IPC 消息），再换成 (c)。
> **不要**一开始就上 (c)，宏会让你调试困难。

### 3.3 不要做的事

* **不要支持 `valueless_by_exception`**。那是标准库为了异常安全
  被迫引入的状态，让每个 `get` 都要多一次检查。我们 `-fno-exceptions`，
  赋值时如果新类型的构造不会抛（它不会），就永远有值。
  这一条让你的 `Variant` 比 `std::variant` 简单一半。
* **不要支持重复类型**（`Variant<int, int>`）。标准库支持它，
  代价是 `get<T>` 要变成 `get<I>`，索引计算复杂度暴涨。
  加一个 `static_assert(all_distinct<Ts...>)` 直接禁掉。
* **不要实现 `std::variant` 的转换构造重载决议规则**
  （那套"模拟函数重载决议来选最佳匹配"的机制 —— `std::variant<bool, string>`
  用 `"hi"` 构造会选 `bool`，这是著名的坑）。
  只接受**精确类型**或显式 `set<T>()`。更安全也更快。

### 3.4 `visit` 的两个实用重载

```cpp
// 1. 单一泛型 lambda
variant.visit([](auto& v) { ... });

// 2. 多个 lambda 重载集（overloaded idiom）—— 这是最好用的形式
variant.visit(
    [](int i)        { ... },
    [](StringView s) { ... },
    [](auto&)        { ... });   // 兜底

// 实现：C++17 的聚合继承 + 推导指引
template <typename... Fs> struct Overloaded : Fs... { using Fs::operator()...; };
template <typename... Fs> Overloaded(Fs...) -> Overloaded<Fs...>;
```
这 2 行实现了 C++ 最优雅的模式匹配近似。务必加上。

---

## 4. 顺手实现的小工具

### `Badge<T>`（能力标记）
```cpp
template <typename T> class Badge {
    friend T;
    Badge() = default;        // 只有 T 能构造
};
// 用法：void internal_api(Badge<Scheduler>);  只有 Scheduler 能调
```
比 `friend class Scheduler;` 粒度细得多 —— 不是"授予对所有私有成员的访问"，
而是"授予调用这一个函数的权限"。AK 的 `AK/Badge.h`，10 行代码，巨大收益。

### `ScopeGuard` / `ArmedScopeGuard`
```cpp
template <typename F> class ScopeGuard {
    F m_fn;
public:
    ScopeGuard(F fn) : m_fn(move(fn)) {}
    ~ScopeGuard() { m_fn(); }
};
```
无异常环境下的 RAII 补丁。写分配器和容器的"部分构造失败要回滚"时必需。
`ArmedScopeGuard` 多一个 `disarm()`，用于"成功时不回滚"。

### `NonnullOwnPtr` / `NonnullRefPtr`
放在阶段 6，但现在就在注释里规划好：所有 `create()` 返回
`ErrorOr<NonnullOwnPtr<T>>`，调用者零检查。

---

## API 清单

**必须**
`Optional<T>`（含 `T&` 特化）：`has_value/value/value_or/release_value/emplace/clear`
`Error`：`from_errno/from_string_literal/code/string_literal`
`ErrorOr<T>` + `ErrorOr<void>`：`is_error/value/release_value/release_error`
`TRY` / `MUST` / `VERIFY` / `VERIFY_NOT_REACHED` / `TODO`
`Variant<Ts...>`：`has<T>/get<T>/try_get<T>/set<T>/visit/index`
`Overloaded` + 推导指引
`ScopeGuard` / `ArmedScopeGuard`

**建议**
`Badge<T>`
`Optional` 的 monadic 接口：`map` / `and_then` / `or_else`
（C++23 才有，但自己写只要 20 行，写链式解析代码时非常好用）
`ErrorOr::map_error`

**可选**
niche optimization（让 `Optional<NonnullOwnPtr<T>>` 的 sizeof 等于 8）
—— 做完阶段 6 再回来加，收益很实在。

---

## 验收标准

- [ ] `static_assert(sizeof(Optional<int>) == 8)`、
      `static_assert(sizeof(Optional<int&>) == 8)`、
      `static_assert(sizeof(Variant<int, Error>) <= 16)`
- [ ] `constexpr Optional<int> o = 42; static_assert(*o == 42);` 编过
      （证明走了 union 路线）。
- [ ] 用 `Tracked` 探测类型验证：`Optional` 在赋值、`emplace`、移动、
      自赋值时的构造/析构次数**精确等于**预期（写一张期望表）。
      这是最容易出 bug 也最容易漏测的地方。
- [ ] 一个嵌套 5 层 `TRY` 的函数，在中间任一层返回错误时，
      前面已构造的对象都被正确析构（用 `Tracked` 验证）。
- [ ] `Variant` 在 `-O2` 下的 `visit` 不产生间接调用
      （`objdump -d` 确认没有 `call *%rax`）。
- [ ] UBSan 下 `Optional<T>` 的所有生命周期操作干净
      （`-fsanitize=undefined` 会抓到缺 `launder` 之外的大部分生命周期错误；
      缺 `launder` 的问题 sanitizer **抓不到**，只能靠代码审查）。

## 参考源码

| 内容 | 位置 |
|---|---|
| `Optional` / `Error` / `ErrorOr` / `TRY` ★ 首选参考 | `AK/Optional.h`、`AK/Error.h`、`AK/Try.h`。总共不到 500 行，是这套方案最干净的实现，直接读完 |
| `Variant` 的递归 visit | `AK/Variant.h`（注意它的 `VariantConstructors` CRTP 技巧）|
| 带 niche 优化的 Expected | `folly/Expected.h`（复杂但值得看它怎么压缩存储）|
| `ScopeGuard` | `folly/ScopeGuard.h`（有 `SCOPE_EXIT` / `SCOPE_FAIL` 宏）|
| Overloaded idiom 的来源 | cppreference `std::visit` 示例页 |
| switch 展开式 visit | libc++ `include/variant`，搜 `__visit_alt` / `_LIBCPP_VARIANT_CASE` |
| 为什么 variant 的转换构造有坑 | P0608R3 "A sane variant converting constructor" |

## 练习

1. 实现 `Optional<T>` 的两个存储特化版本，用
   `static_assert(IsTriviallyDestructible<Optional<int>>::value)` 验证
   平凡类型走了平凡路径。
2. 故意去掉 `__builtin_launder`，写一个 `Optional<const int>`，
   在 `-O3` 下 `emplace` 两次不同的值然后读取。看能不能复现读到旧值。
   （不一定能复现 —— 这正是这类 UB 可怕的地方。）
3. 写一个"模拟 try/catch"的对比实验：同一个 5 层调用链，
   一份用异常、一份用 `ErrorOr+TRY`，对比
   ① 成功路径的指令数（`perf stat -e instructions`）
   ② 失败路径的耗时
   ③ 代码体积（`size` 命令）。
   结论通常是：成功路径异常更快（零成本），失败路径 `ErrorOr` 快 100 倍以上，
   代码体积 `ErrorOr` 小。理解这个权衡。
4. 给 `Variant` 写一个"状态机"用例（`Variant<Idle, Connecting, Connected, Closed>`），
   用 `Overloaded` 做状态迁移。体会它比 enum+switch 好在哪（数据和状态绑定）。
5. 把 `Error` 压缩成单个 `uintptr_t`（tagged pointer），
   验证 `sizeof(ErrorOr<void>) == 8`，并在 `objdump` 里确认
   返回 `ErrorOr<void>` 的函数走寄存器返回而不是栈返回（看有没有
   "hidden pointer" 参数）。这个优化在内核里非常值钱。
