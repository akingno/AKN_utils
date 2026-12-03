# 阶段 1 · TypeTraits + Utility：整套库的地基

> 难度 ★★★☆☆ · 预估 1 周 · 依赖：阶段 0

## 目标

* 手写一套 `akn::TypeTraits`，覆盖后续所有阶段的需要，**不包含** `<type_traits>`。
* 手写 `move` / `forward` / `swap` / `exchange` / `declval` / `addressof` /
  `Pair` / `Tuple` / `IntegerSequence`。
* 彻底搞懂：引用折叠、完美转发、`decltype(auto)`、SFINAE、`void_t` 检测惯用法、
  标签分发（tag dispatch）、EBO（空基类优化）。

## 为什么现在做

后面每一个容器的核心优化都是 trait 驱动的：

* `Vector::grow` 要问 `IsTriviallyRelocatable<T>` 来决定 `memcpy` 还是逐个 move。
* `Optional` 要问 `IsTriviallyDestructible<T>` 来决定析构函数能否为 `= default`
  （这直接决定它能否在 `constexpr` 上下文里用）。
* `unique_ptr` 要问 `IsEmpty<D> && !IsFinal<D>` 来决定能否 EBO 掉删除器
  （决定 `sizeof(unique_ptr)` 是 8 还是 16）。
* `HashTable` 要问 `IsTriviallyCopyable<T>` 来决定扩容时能否整块搬。

**trait 写错 = 整个库的优化全部失效或全部 UB。** 这一阶段不能糊。

---

## 1. 基础设施：`IntegralConstant` 与 `void_t`

一切 trait 的基础只有两个东西。

```cpp
namespace akn {

template <typename T, T v>
struct IntegralConstant {
    static constexpr T value = v;
    using ValueType = T;
    using Type = IntegralConstant;
    constexpr operator T() const noexcept { return v; }
    constexpr T operator()() const noexcept { return v; }
};
using TrueType  = IntegralConstant<bool, true>;
using FalseType = IntegralConstant<bool, false>;

// C++17 变量模板，让 Trait<T>::value 可以写成 TraitV<T>
template <typename...> using VoidT = void;
```

> **坑 1**: `VoidT` 在 C++14 下有一个著名的 CWG 1558 问题
> （"未使用的模板参数的别名不参与 SFINAE"），GCC 在 C++17 下已修正，
> 但如果你想保险，写成
> `template <typename...> struct MakeVoid { using Type = void; };`
> `template <typename... Ts> using VoidT = typename MakeVoid<Ts...>::Type;`

### 1.1 `void_t` 检测惯用法（Detection Idiom）

这是 C++17 时代最重要的元编程工具，相当于穷人版 concepts。
**务必自己推一遍，不要背。**

```cpp
// 通用的"主模板 + 偏特化"结构：
template <typename T, typename = void>
struct HasMemberFoo : FalseType {};                     // 主模板：默认否

template <typename T>
struct HasMemberFoo<T, VoidT<decltype(declval<T&>().foo())>> : TrueType {};
//                      ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
//      如果 T 没有 foo()，这个 decltype 非法 → 偏特化被 SFINAE 掉
//      → 退回主模板 → FalseType
```

更进一步，做一个**通用检测器**，你后面会用它几十次：

```cpp
namespace detail {
template <typename Default, typename AlwaysVoid,
          template <typename...> class Op, typename... Args>
struct Detector { using ValueT = FalseType; using Type = Default; };

template <typename Default, template <typename...> class Op, typename... Args>
struct Detector<Default, VoidT<Op<Args...>>, Op, Args...> {
    using ValueT = TrueType; using Type = Op<Args...>;
};
}

struct NoneSuch { NoneSuch() = delete; ~NoneSuch() = delete;
                  NoneSuch(NoneSuch const&) = delete;
                  void operator=(NoneSuch const&) = delete; };

template <template <typename...> class Op, typename... Args>
using IsDetected = typename detail::Detector<NoneSuch, void, Op, Args...>::ValueT;

template <template <typename...> class Op, typename... Args>
using DetectedT = typename detail::Detector<NoneSuch, void, Op, Args...>::Type;

// 用法
template <typename T> using IteratorCategoryOf = typename T::iterator_category;
static_assert(IsDetected<IteratorCategoryOf, int*>::value == false);
```

这正是 `std::experimental::is_detected`（LFTS v2）的实现。
`AK` 里没有这个抽象，每处都手写偏特化，代码量大很多；
`folly/Traits.h` 里有 `folly::is_detected`。**建议你做这一层抽象**。

---

## 2. 可以手写的 trait：分组实现

按依赖顺序实现，每组都有明确的技法。

### 第 1 组：纯模式匹配（最简单）

```cpp
template <typename T, typename U> struct IsSame       : FalseType {};
template <typename T>             struct IsSame<T, T> : TrueType  {};

template <typename T> struct RemoveConst          { using Type = T; };
template <typename T> struct RemoveConst<const T> { using Type = T; };
template <typename T> struct RemoveVolatile             { using Type = T; };
template <typename T> struct RemoveVolatile<volatile T> { using Type = T; };
template <typename T> using  RemoveCv = typename RemoveVolatile<
                                 typename RemoveConst<T>::Type>::Type;

template <typename T> struct RemoveReference      { using Type = T; };
template <typename T> struct RemoveReference<T&>  { using Type = T; };
template <typename T> struct RemoveReference<T&&> { using Type = T; };

template <typename T> struct RemovePointer                    { using Type = T; };
template <typename T> struct RemovePointer<T*>                { using Type = T; };
template <typename T> struct RemovePointer<T* const>          { using Type = T; };
// ... volatile / const volatile 版本，共 4 个

template <typename T> struct RemoveExtent        { using Type = T; };
template <typename T> struct RemoveExtent<T[]>   { using Type = T; };
template <typename T, size_t N> struct RemoveExtent<T[N]> { using Type = T; };
```

> **坑 2**: `RemovePointer` 必须写 4 个偏特化。只写 `T*` 会让
> `RemovePointer<int* const>` 返回 `int* const` 而不是 `int`。
> 这类"忘了 cv 组合"的 bug 在 trait 库里极其常见，写**穷举的 static_assert** 来兜。

### 第 2 组：类型分类

```cpp
template <typename T> struct IsVoidHelper : FalseType {};
template <>           struct IsVoidHelper<void> : TrueType {};
template <typename T> using IsVoid = IsVoidHelper<RemoveCv<T>>;

// 整数：必须穷举。注意 char / signed char / unsigned char 是三个不同类型，
// char8_t 是 C++20 的（不要写），wchar_t / char16_t / char32_t 都要列。
// 还有 __int128（GCC 扩展，但你的内核可能用得到）。
template <typename T> struct IsIntegralHelper : FalseType {};
#define AKN_MARK_INTEGRAL(T) template <> struct IsIntegralHelper<T> : TrueType {};
AKN_MARK_INTEGRAL(bool) AKN_MARK_INTEGRAL(char)
AKN_MARK_INTEGRAL(signed char) AKN_MARK_INTEGRAL(unsigned char)
AKN_MARK_INTEGRAL(short) AKN_MARK_INTEGRAL(unsigned short)
AKN_MARK_INTEGRAL(int) AKN_MARK_INTEGRAL(unsigned int)
AKN_MARK_INTEGRAL(long) AKN_MARK_INTEGRAL(unsigned long)
AKN_MARK_INTEGRAL(long long) AKN_MARK_INTEGRAL(unsigned long long)
AKN_MARK_INTEGRAL(wchar_t) AKN_MARK_INTEGRAL(char16_t) AKN_MARK_INTEGRAL(char32_t)
#if defined(__SIZEOF_INT128__)
AKN_MARK_INTEGRAL(__int128) AKN_MARK_INTEGRAL(unsigned __int128)
#endif
#undef AKN_MARK_INTEGRAL
template <typename T> using IsIntegral = IsIntegralHelper<RemoveCv<T>>;
```

函数类型的检测是个经典技巧：

```cpp
// 思路：函数类型和数组类型是唯一两种"不能是 const 的"类型。
//      (const int() 在模板替换中 const 被忽略)
template <typename T> struct IsFunction
    : IntegralConstant<bool, !IsConst<const T>::value && !IsReference<T>::value> {};
```
> 比穷举 `R(Args...)` / `R(Args...) const` / `R(Args..., ...) &&` 等
> **48 个**偏特化优雅得多。理解它为什么成立值得花 20 分钟。

### 第 3 组：表达式合法性（SFINAE）

```cpp
// declval：产生一个 T 类型的"假值"，只能出现在未求值上下文。
// 返回 T&& 而不是 T，这样 void 和不可移动类型也能用。
template <typename T> T&& declval() noexcept;   // 故意不定义

// IsConvertible：标准定义是"这个返回语句是否合法"
namespace detail {
template <typename From, typename To,
          typename = decltype(declval<void(&)(To)>()(declval<From>()))>
TrueType  test_convertible(int);
template <typename, typename>
FalseType test_convertible(...);
}
template <typename From, typename To>
using IsConvertible = decltype(detail::test_convertible<From, To>(0));
```
> **坑 3**: 必须用 `void(&)(To)` 这种"函数引用参数"的形式，
> 而不是 `static_cast<To>(declval<From>())`。后者会接受 `explicit` 转换
> 和向下转型（`Base* → Derived*`），给出错误答案。

```cpp
// IsNothrowMoveConstructible 之类：直接用 noexcept 运算符
template <typename T>
using IsNothrowMoveConstructible =
    IntegralConstant<bool, noexcept(T(declval<T&&>()))>;
```
注意：`noexcept(expr)` 在 `expr` 不合法时是**硬错误**而不是 SFINAE。
所以标准库的实现是 `IsConstructible<T,T&&> && noexcept(...)`，
两者用 `Conditional` 串起来（短路求值），不能写在一个表达式里。

### 第 4 组：组合与变换

```cpp
template <bool B, typename T, typename F> struct ConditionalHelper { using Type = T; };
template <typename T, typename F> struct ConditionalHelper<false, T, F> { using Type = F; };
template <bool B, typename T, typename F>
using Conditional = typename ConditionalHelper<B, T, F>::Type;

template <bool B, typename T = void> struct EnableIfHelper {};
template <typename T> struct EnableIfHelper<true, T> { using Type = T; };
template <bool B, typename T = void>
using EnableIf = typename EnableIfHelper<B, T>::Type;

// C++17 折叠表达式让 Conjunction/Disjunction 变得简单，
// 但要注意**短路**：Conjunction 必须在第一个 false 之后停止实例化。
template <typename...> struct Conjunction : TrueType {};
template <typename B1> struct Conjunction<B1> : B1 {};
template <typename B1, typename... Bn>
struct Conjunction<B1, Bn...>
    : Conditional<bool(B1::value), Conjunction<Bn...>, B1> {};
```
> **坑 4**: 不要写 `IntegralConstant<bool, (Bs::value && ...)>`，
> 那会实例化**所有** `Bs`。在 `IsConstructible<T,Args> && noexcept(...)` 这种
> 场景下，第二项在第一项为 false 时是硬错误，必须短路。

`Decay` 是最常用的变换，模拟按值传参的类型衰减：

```cpp
template <typename T>
struct DecayHelper {
    using U = RemoveReference<T>;
    using Type = Conditional<IsArray<U>::value,
                     RemoveExtent<U>*,
                 Conditional<IsFunction<U>::value,
                     AddPointer<U>,
                     RemoveCv<U>>>;
};
```

### 第 5 组：转发给内建（阶段 0 已经封好）

```cpp
template <typename T> using IsTriviallyCopyable =
    IntegralConstant<bool, AKN_IS_TRIVIALLY_COPYABLE(T)>;
// ... 其余照抄阶段 0 的表
```

---

## 3. `move` / `forward`：必须理解引用折叠

这是整套库里最短也最容易写错的两个函数。

```cpp
template <typename T>
constexpr RemoveReference<T>&& move(T&& t) noexcept {
    return static_cast<RemoveReference<T>&&>(t);
}

template <typename T>
constexpr T&& forward(RemoveReference<T>& t) noexcept {
    return static_cast<T&&>(t);
}
template <typename T>
constexpr T&& forward(RemoveReference<T>&& t) noexcept {
    static_assert(!IsLvalueReference<T>::value,
                  "forward<T&> 不能接右值 —— 这会产生悬垂引用");
    return static_cast<T&&>(t);
}
```

### 为什么 `forward` 的参数是 `RemoveReference<T>&` 而不是 `T&&`

因为 `forward` **必须禁止模板实参推导**。如果写 `template<typename T> T&& forward(T&& t)`，
那么 `forward(x)` 会推导出 `T = X&`，退化成 `move` 的反面 —— 永远返回左值引用。
`RemoveReference<T>&` 把 `T` 放在**非推导上下文**（`::Type` 后面），
强迫调用者显式写 `forward<T>(x)`。

### 引用折叠规则表（背下来）

| `T` 推导为 | `T&&` 折叠为 | 实参是 |
|---|---|---|
| `X&`  | `X&`  | 左值 |
| `X&&` | `X&&` | 右值（很少见，只在显式指定时）|
| `X`   | `X&&` | 右值 |

规则：`& + 任何 = &`，只有 `&& + && = &&`。

### 一个必做的自测

```cpp
template <typename T> const char* category(T&&)  { return "??"; }
template <typename T> void probe(T&& x) {
    // 对比这四行的输出，直到你能预测它们
    //   x          : 永远是左值（具名变量）
    //   move(x)    : 永远是右值
    //   forward<T>(x): 跟着实参的值类别
    //   static_cast<T&&>(x) : 同上（forward 就是它）
}
```

---

## 4. `swap` / `exchange` / `addressof`

```cpp
template <typename T>
constexpr void swap(T& a, T& b) noexcept(/* ... */) {
    T tmp = move(a);  a = move(b);  b = move(tmp);
}
// 数组版本不能忘
template <typename T, size_t N>
constexpr void swap(T (&a)[N], T (&b)[N]) { for (size_t i = 0; i < N; ++i) swap(a[i], b[i]); }
```

**关于 ADL 与 `swap` 的两步惯用法**：容器内部交换元素时必须写

```cpp
using akn::swap;   // 引入我们的默认实现
swap(a, b);        // 非限定调用 → ADL 能找到用户为自己类型写的 swap
```
而**不是** `akn::swap(a, b)`（限定调用会屏蔽 ADL）。
这是 C++ 最著名的惯用法之一。你的 `Sort`、`Vector::swap` 都要遵守。

```cpp
template <typename T>
constexpr T* addressof(T& arg) noexcept { return __builtin_addressof(arg); }
```
> 为什么不能写 `&arg`：用户可能重载了 `operator&`（`EvilAddressOf` 探测类型）。
> 容器内部构造/析构元素时必须用 `addressof`，否则对这类类型直接崩。
> 这是 `std::allocator_traits` 里到处用 `addressof` 的原因。

---

## 5. `Pair` / `Tuple` / `IntegerSequence`

### 5.1 `IntegerSequence`：必须用内建

```cpp
template <typename T, T... Is> struct IntegerSequence {
    using ValueType = T;
    static constexpr size_t size() noexcept { return sizeof...(Is); }
};
template <size_t... Is> using IndexSequence = IntegerSequence<size_t, Is...>;

// 手写展开是 O(N) 模板深度，N=1000 时编译器直接爆栈。
// GCC/Clang 都提供 O(1) 的内建，务必用：
template <typename T, T N>
using MakeIntegerSequence = __make_integer_seq<IntegerSequence, T, N>;  // Clang
// GCC 用：
template <size_t N> using MakeIndexSequence = IndexSequence<__integer_pack(N)...>;
```
GCC 的 `__integer_pack` 从 GCC 8 起可用。
**如果你坚持手写**，用对数深度的分治实现（`Concat<Make<N/2>, Offset<N/2, Make<N-N/2>>>`），
深度 O(log N)，实例化 O(N)。这是个很好的元编程练习，但生产代码用内建。

### 5.2 `Tuple`：两种实现路线

**路线 A：递归继承（libstdc++ 风格）**
```cpp
template <typename... Ts> struct Tuple;
template <> struct Tuple<> {};
template <typename T, typename... Rest>
struct Tuple<T, Rest...> : Tuple<Rest...> { T value; };
```
优点：简单。
缺点：① `get<N>` 是 O(N) 递归；② **布局不可控**，继承链导致成员顺序颠倒、
EBO 在重复空类型时失效（`Tuple<Empty, Empty>` 的两个基类同类型，不能都 EBO）；
③ 编译慢。

**路线 B：扁平化 + `IndexSequence`（libc++ / folly 风格）★ 推荐**
```cpp
template <size_t I, typename T, bool Ebo = IsEmpty<T>::value && !IsFinal<T>::value>
struct TupleLeaf {                     // 普通情况：持有成员
    T value;
};
template <size_t I, typename T>
struct TupleLeaf<I, T, true> : T {};   // 空类：继承以触发 EBO

template <typename Seq, typename... Ts> struct TupleImpl;
template <size_t... Is, typename... Ts>
struct TupleImpl<IndexSequence<Is...>, Ts...> : TupleLeaf<Is, Ts>... {};
//                                              ^^^^^^^^^^^^^^^^^^^^
//  用 index 给每个 leaf 不同的类型 → 即使 Ts 重复，基类也互不相同 → EBO 全部生效

template <typename... Ts>
struct Tuple : TupleImpl<MakeIndexSequence<sizeof...(Ts)>, Ts...> {};

// get<N> 是 O(1)：靠重载决议直接选中对应基类
template <size_t I, typename T>
constexpr T& get_impl(TupleLeaf<I, T, false>& leaf) { return leaf.value; }
```
这个 `TupleLeaf<I, T>` 技巧（用下标参与类型标识来解决重复空类型的 EBO）
值得单独记一笔，`CompressedPair` 和 `unique_ptr` 的删除器存储都会复用它。

> **`Pair` 不要用 `Tuple<A,B>` 实现。** 单独写一个带 `first`/`second` 的
> 简单结构，它是 HashMap 的 value_type，要求布局可预测、调试友好、编译快。
> EASTL 和 AK 都是分开写的。

---

## 6. EBO（空基类优化）与 `CompressedPair`

这是让 `sizeof(unique_ptr<T>) == 8`、`sizeof(Vector<T>) == 24`（而不是 32）的关键。

规则：空基类可以和派生类的第一个成员共享地址，**除非**
① 基类是 `final`；② 同一类型出现两次作为基类；③ 基类类型和第一个成员类型相同。

```cpp
template <typename T1, typename T2,
          bool Ebo1 = IsEmpty<T1>::value && !IsFinal<T1>::value,
          bool Ebo2 = IsEmpty<T2>::value && !IsFinal<T2>::value>
struct CompressedPair;                                  // 四个特化

template <typename T1, typename T2>
struct CompressedPair<T1, T2, false, false> { T1 a; T2 b; };

template <typename T1, typename T2>
struct CompressedPair<T1, T2, true, false> : private T1 {
    T2 b;
    T1&       first()       { return *this; }
    T1 const& first() const { return *this; }
};
// ... 另两个
```
> 实测：`sizeof(CompressedPair<EmptyDeleter, int*>) == 8`，
> 而 `sizeof(Pair<EmptyDeleter, int*>) == 16`。
> 在 `Vector<unique_ptr<T>>` 里这就是**内存减半**。
> 写一个 `static_assert` 把这件事钉死。

---

## 7. 关键自定义 trait：`IsTriviallyRelocatable`

这个不是标准 trait，但是整套库最赚钱的一个优化开关。提前定义好。

**什么是"可平凡重定位"**：把对象的字节 `memcpy` 到新地址、然后**不**调用
原地址的析构函数，语义上等价于"移动构造 + 销毁原对象"。

* `is_trivially_copyable` ⇒ 可重定位（充分，不必要）。
* `std::string`（libstdc++ 的 SSO 版本）**不是** trivially copyable
  （有自定义拷贝构造），但**是**可重定位的 —— 短字符串时数据在对象内，
  memcpy 之后指针指向新对象内部…… 等等，libstdc++ 的 `string` 的 `data()`
  指针在 SSO 时指向自己的缓冲区，memcpy 后指针仍指向**旧**地址 → **不可重定位**！
  （libc++ 的布局没有这个指针，所以 libc++ 的 string 是可重定位的。）
* `SelfRef`（探测类型 10）绝对不可重定位。

结论：**必须是显式 opt-in，不能自动推导。**

```cpp
template <typename T>
struct IsTriviallyRelocatableTrait
    : IntegralConstant<bool, AKN_IS_TRIVIALLY_COPYABLE(T)> {};  // 保守默认

#define AKN_DECLARE_RELOCATABLE(T) \
    template <> struct akn::IsTriviallyRelocatableTrait<T> : akn::TrueType {};

// 容器自己要声明（Vector 的 move 只是搬三个字段，显然可重定位）
template <typename T, typename A>
struct IsTriviallyRelocatableTrait<Vector<T, A>> : TrueType {};
```
folly 叫 `folly::IsRelocatable` + `FOLLY_ASSUME_FBVECTOR_COMPATIBLE`；
EASTL 叫 `eastl::has_trivial_relocate`；AK 没有这个概念（所以 `AK/Vector` 在
扩容非平凡类型时比 fbvector 慢）。**这是你超越 AK 的第一个机会。**

---

## API 清单

**必须**
`IntegralConstant` `TrueType/FalseType` `VoidT` `Conditional` `EnableIf`
`Conjunction/Disjunction/Negation`
`IsSame` `IsVoid` `IsIntegral` `IsFloatingPoint` `IsArithmetic` `IsSigned/IsUnsigned`
`IsPointer` `IsLvalue/IsRvalueReference` `IsReference` `IsArray` `IsEnum` `IsClass`
`IsFunction` `IsMemberPointer` `IsConst` `IsVolatile` `IsTrivial*` 全家
`IsConstructible/Assignable/Destructible` + `Nothrow` 版本
`IsConvertible` `IsBaseOf` `IsEmpty` `IsFinal`
`RemoveConst/Volatile/Cv/Reference/Pointer/Extent` `AddConst/Pointer/Lvalue/Rvalue`
`Decay` `UnderlyingType` `AlignedStorage`(自己写，别用废弃的 std 版)
`move` `forward` `swap` `exchange` `declval` `addressof`
`Pair` `IndexSequence` `MakeIndexSequence`
`IsTriviallyRelocatableTrait`

**建议**
`IsDetected` / `DetectedT` / `DetectedOr`（通用检测器）
`Tuple` + `get` + `TupleSize` + `TupleElement` + `apply`
`CompressedPair`
`CommonType` `InvokeResult` `IsInvocable`（实现 `invoke` 时需要）
`invoke`（处理成员指针的 7 种调用形式）

**可选**
`TypeList` 元编程工具（`Head/Tail/Concat/IndexOf/Unique`）—— 阶段 2 的
`Variant` 会用到，可以推迟到那时再写。

---

## 验收标准

- [ ] `TypeTraits.h` 不 `#include <type_traits>`，用
      `-nostdinc++` 加你自己的 `cstddef` 替代品也能编过。
- [ ] 写一个 `TypeTraitsConformance.cpp`：对**每一个** trait，用
      `static_assert(akn::Trait<T>::value == std::Trait<T>::value)` 对比
      `<type_traits>` 的答案。覆盖类型集合至少包括：
      `void, const void, int, const int, int&, int&&, int*, const int*,
       int* const, int[3], int[], int(), int(*)(), int(&)(), Empty, FinalEmpty,
       Tracked, MoveOnly, SelfRef, OverAligned, Enum, EnumClass, Union,
       Abstract, Polymorphic, std::string` —— **这是本阶段最重要的交付物**，
      它会抓出你 80% 的 trait bug。
- [ ] `static_assert(sizeof(CompressedPair<Empty, void*>) == sizeof(void*))`
- [ ] `static_assert(sizeof(Tuple<Empty, Empty, int>) == sizeof(int))`
      （两个重复空类都被 EBO 掉 —— 这是 `TupleLeaf<I,T>` 技巧的试金石）
- [ ] `MakeIndexSequence<10000>` 能编过且编译时间 < 1 秒（证明没用递归实现）。

## 参考源码

| 内容 | 位置 |
|---|---|
| 最易读的手写 traits | `AK/StdLibExtras.h`、`AK/TypeList.h`、`AK/Concepts.h` |
| 工业级完整实现 | `EASTL/include/EASTL/type_traits.h` + `internal/type_*.h`（4 个文件，注释极详细，解释了每个 trait 为什么这么写）|
| 检测惯用法 / IsRelocatable | `folly/Traits.h`（必读，前 200 行把 detection idiom 讲得最清楚）|
| Tuple 的扁平化实现 | libc++ `include/tuple`（看 `__tuple_leaf`）；更短的是 `folly/Utility.h` |
| CompressedPair | libc++ `include/__memory/compressed_pair.h` |
| invoke 的 7 种形式 | libstdc++ `include/bits/invoke.h`（很短，照着抄一遍）|

## 练习

1. **一致性表**（上面的验收项）。做完它你对 trait 的理解会上一个台阶。
2. 不用内建，用分治写出 `MakeIndexSequence`，测 N=100000 时的编译时间，
   和 `__integer_pack` 对比。体会元编程的编译期成本。
3. 构造一个"EBO 失效"的例子：`struct D : Empty { Empty e; };`
   验证 `sizeof(D) == 2`（基类和成员同类型，不能共址）。
   想清楚这对 `CompressedPair<Empty, Empty>` 意味着什么。
4. 给 `std::string`（libstdc++ 版）写一个测试，证明它**不可**平凡重定位：
   构造一个 SSO 字符串，`memcpy` 到新位置，检查 `new_str.data()` 是否指向
   旧对象的地址。这个实验会让你永远记住为什么 relocatable 必须 opt-in。
5. 写出 `IsNothrowSwappable`。它需要 ADL 两步调用 + `noexcept` + 短路，
   是对本阶段所有技巧的综合考察。
