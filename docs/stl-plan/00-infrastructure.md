# 阶段 0 · 工程基建：freestanding 环境与"编译器内建的边界"

> 难度 ★★☆☆☆ · 预估 3–5 天 · 依赖：无

## 目标

* 得到一个**双模式**构建：宿主模式（hosted，能跑测试、能用 sanitizer）和
  内核模式（freestanding，无 libc/libstdc++）。两种模式编同一份源码。
* 想清楚并**明文记录**：哪些编译器内建是不可避免的，为什么。
* 有一个能用的极简测试框架 + 基准框架。

## 为什么现在做

你后面每一行代码都会碰到"这个 trait 能不能自己写出来"的问题。
如果不先把这条线划清楚，你会在阶段 1 卡死：
`is_trivially_copyable` 是**数学上不可能**用纯 C++ 实现的，
而 `is_same` 是十行就能写完的。不分清这两类，你会浪费一周去试图手写前者。

---

## 1. freestanding 到底少了什么

C++17 标准（[intro.compliance] / [compliance]）规定 freestanding 实现
**必须**提供这批头文件（只提供声明，不需要运行时）：

```
<cstddef> <cstdlib>(部分) <cfloat> <climits> <cstdint> <cstdalign>
<type_traits> <initializer_list> <limits> <exception> <new>
<typeinfo> <atomic> <utility>(部分) <version> <cstdarg>
```

实践中 GCC 的 libstdc++ 在 `-ffreestanding` 下，`<type_traits>`、`<cstdint>`、
`<atomic>`、`<new>`、`<initializer_list>` 是**可以用的**（纯头文件，无运行时依赖）。

### 1.1 但你仍然必须自己提供这些符号

即使不链接 libc，GCC 生成的代码会**隐式**引用下面这些。缺一个就链接失败：

| 符号 | 什么时候被引用 | 怎么办 |
|---|---|---|
| `memcpy` `memset` `memmove` `memcmp` | 结构体赋值、数组初始化、`__builtin_memcpy` 退化 | 自己写（见下） |
| `operator new/delete`（含 nothrow、array、sized、aligned 共 ~14 个重载） | 任何 `new` | 全部实现或全部 `= delete` |
| `__cxa_pure_virtual` | 纯虚函数被调 | 实现为 panic |
| `__cxa_atexit` / `__dso_handle` | 有析构函数的全局对象 | 加 `-fno-use-cxa-atexit`，或提供空实现 |
| `__cxa_guard_acquire/release/abort` | 函数内 `static` 局部变量 | 加 **`-fno-threadsafe-statics`**（内核里强烈建议），否则自己实现 |
| `__stack_chk_fail` / `__stack_chk_guard` | 栈保护 | 加 `-fno-stack-protector` |
| `_Unwind_Resume` / `__gxx_personality_v0` | 异常 | 加 `-fno-exceptions` |
| `__udivti3` / `__divti3` 等 | 128 位整数除法、某些 64 位除法 | 链接 `libgcc`（`-lgcc`），这个是允许的 |
| `abort` | `__builtin_trap` 的某些退化、`assert` | 实现为 panic |

> **关键教训**: `-ffreestanding` 不是"编译器不生成库调用"的意思，
> 它只是"不假设 hosted 运行时存在"。编译器照样会 emit `call memcpy`。
> 把这张表贴在你内核的 `Runtime.cpp` 开头。

### 1.2 推荐的编译选项

```makefile
# ---- 公共 ----
CXX_COMMON := -std=c++17 -Wall -Wextra -Wpedantic \
              -Wshadow -Wconversion -Wsign-conversion \
              -Wnon-virtual-dtor -Wold-style-cast -Wcast-align \
              -Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough \
              -Wmisleading-indentation -Wduplicated-cond -Wlogical-op \
              -Wuseless-cast -Wnull-dereference \
              -fno-exceptions -fno-rtti \
              -fvisibility=hidden

# ---- 内核模式 ----
CXX_KERNEL := $(CXX_COMMON) -ffreestanding -nostdlib -nostdinc++ \
              -fno-threadsafe-statics -fno-use-cxa-atexit \
              -fno-stack-protector -fno-asynchronous-unwind-tables \
              -mno-red-zone -mcmodel=kernel \
              -fno-pic -fno-pie \
              -O2

# ---- 宿主模式（测试用）----
CXX_HOST   := $(CXX_COMMON) -O1 -g -fno-omit-frame-pointer
SAN_ADDR   := -fsanitize=address,undefined -fsanitize-address-use-after-scope
SAN_THREAD := -fsanitize=thread
```

几条非显然的解释：

* `-mno-red-zone`：x86-64 ABI 允许叶子函数使用 `rsp` 以下 128 字节而不调整栈指针。
  中断处理会直接踩掉它 → 内核必须关。
* `-fno-asynchronous-unwind-tables`：省掉 `.eh_frame`，内核不需要。
* `-Wold-style-cast`：强迫你用 `static_cast`/`reinterpret_cast`。
  写底层代码时这个警告救命 —— 它会逼你每次都想清楚是哪种转换。
* `-Wuseless-cast` + `-Wconversion`：写 trait 和位运算时会抓到大量隐式窄化。
  一开始很烦，但它会教你很多关于整数提升的事。
* **不要**加 `-fno-strict-aliasing`。你应该学会在严格别名规则下写代码
  （用 `memcpy` 做类型双关，而不是 `reinterpret_cast`）。本仓库原来的
  `SpinLock` 就是栽在这上面。

---

## 2. 不可避免的编译器内建：划清边界

你的要求是"尽量不使用编译器特性和库"。这个目标在 **90% 的代码上可以达到**，
但有一批东西是**语言层面无法自举**的。把它们集中在一个头文件 `base/Builtins.h` 里，
外面的代码只用你的封装，这样将来换编译器（clang）只改一个文件。

### 2.1 第一类：数学上不可能手写的类型特性

这些需要编译器告诉你"这个类的某个特殊成员函数是否是 trivial / 是否存在"。
C++ 没有提供任何内省机制来问这个问题。**必须用内建。**

```cpp
// base/Builtins.h
#define AKN_IS_TRIVIALLY_COPYABLE(T)        __is_trivially_copyable(T)
#define AKN_IS_TRIVIALLY_DESTRUCTIBLE(T)    __has_trivial_destructor(T)   // GCC
#define AKN_IS_TRIVIALLY_CONSTRUCTIBLE(...) __is_trivially_constructible(__VA_ARGS__)
#define AKN_IS_TRIVIALLY_ASSIGNABLE(T, U)   __is_trivially_assignable(T, U)
#define AKN_IS_CONSTRUCTIBLE(...)           __is_constructible(__VA_ARGS__)
#define AKN_IS_ASSIGNABLE(T, U)             __is_assignable(T, U)
#define AKN_IS_BASE_OF(B, D)                __is_base_of(B, D)
#define AKN_IS_CLASS(T)                     __is_class(T)
#define AKN_IS_UNION(T)                     __is_union(T)
#define AKN_IS_ENUM(T)                      __is_enum(T)
#define AKN_IS_EMPTY(T)                     __is_empty(T)
#define AKN_IS_FINAL(T)                     __is_final(T)
#define AKN_IS_ABSTRACT(T)                  __is_abstract(T)
#define AKN_IS_POLYMORPHIC(T)               __is_polymorphic(T)
#define AKN_IS_AGGREGATE(T)                 __is_aggregate(T)
#define AKN_IS_STANDARD_LAYOUT(T)           __is_standard_layout(T)
#define AKN_HAS_VIRTUAL_DESTRUCTOR(T)       __has_virtual_destructor(T)
#define AKN_UNDERLYING_TYPE(T)              __underlying_type(T)
```

> **练习**: 试着证明 `is_trivially_copyable` 不可能手写。
> 提示：SFINAE 只能检测"表达式是否合法"，而 trivial 与否不影响任何表达式的合法性。

哪些**可以**手写（而且你应该手写，这是阶段 1 的主要内容）：
`is_same` `is_void` `is_integral` `is_floating_point` `is_pointer`
`is_reference` `is_const` `is_volatile` `is_array` `is_function`
`is_member_pointer` `remove_*` `add_*` `conditional` `enable_if`
`is_convertible`（用 SFINAE + `declval`）`is_nothrow_*`（用 `noexcept(...)`）
`decay` `common_type` `invoke_result`（C++17 可以用 SFINAE 写出来）。

### 2.2 第二类：功能性内建（有替代但劣化严重）

| 内建 | 作用 | 不用它的代价 |
|---|---|---|
| `__builtin_memcpy/memset/memmove/memcmp` | 让编译器在小尺寸、已知长度时内联成几条 mov | 永远是 `call`，小拷贝慢 5–10 倍 |
| `__builtin_offsetof` | `offsetof` 对非 POD 类型的合法实现 | 用 `(size_t)&((T*)0)->m` 是 UB，UBSan 会报 |
| `__builtin_launder` | `std::launder`，`Optional`/`Variant` 原地重建对象后告诉编译器别缓存旧值 | 在 `-O2` 下会读到旧值（真实踩坑点）|
| `__builtin_addressof` | `addressof`，绕过重载的 `operator&` | 用 `reinterpret_cast<char&>` 三段转换，但不是 constexpr |
| `__builtin_is_constant_evaluated` | GCC 9+，让同一函数在编译期走朴素实现、运行期走 memcpy 实现 | 整个库的 `constexpr` 覆盖率会大幅下降 |
| `__builtin_clz / ctz / popcount / ffs` | 位扫描 | 软件实现慢 5–20 倍；**分配器和哈希表的热路径依赖它** |
| `__builtin_add/sub/mul_overflow` | 带溢出检测的算术 | 手写检测代码又长又容易写错；**分配大小计算必须用它**（见下） |
| `__builtin_bswap16/32/64` | 字节序转换 | 手写移位，编译器通常也能认出来，影响小 |
| `__builtin_unreachable` | 告诉优化器不可达 | switch 默认分支会生成多余代码 |
| `__builtin_expect` | 分支预测提示 | 影响通常 <5%，可以不用；**但冷路径标注在分配器里值得** |
| `__builtin_prefetch` | 软件预取 | 遍历链式结构、哈希表 probe 时能有 10–30% 提升 |
| `__builtin_assume_aligned` | 对齐假设 | 向量化会退化到非对齐加载 |
| `__builtin_trap` | 产生 `ud2` | panic 的最后一道 |
| `__atomic_*` / `<atomic>` | 原子操作 | 没有替代品，语言层面必须 |

**关于溢出检测的重点**（这是 AK 的 `Checked<T>` 存在的理由，务必采纳）：

```cpp
// 错误写法：elements * sizeof(T) 可能溢出，之后 allocate 到一个很小的块，
// 然后往里写 elements 个元素 —— 这是一个经典的堆溢出漏洞模式。
void* p = allocate(count * sizeof(T));

// 正确写法
size_t bytes;
if (__builtin_mul_overflow(count, sizeof(T), &bytes))
    return Error::from_errno(EOVERFLOW);
void* p = TRY(allocate(bytes, alignof(T)));
```

把它封成 `Checked<size_t>`（见 `AK/Checked.h`），在每一个容器的
`reserve` / `grow` 路径上强制使用。**这一条能挡住你内核里最常见的一类安全漏洞。**

### 2.3 第三类：GCC 扩展（真的可以不用，但有一个例外）

* `({ ... })` 语句表达式 —— AK 的 `TRY()` 宏依赖它。
  这是**唯一一个值得破例**的扩展（GCC 和 Clang 都支持，MSVC 不支持但你不在乎）。
  替代方案见阶段 2，有一种不依赖语句表达式的 `TRY`，但会牺牲"TRY 可作为表达式使用"。
* `typeof` / `__typeof__` —— 用 `decltype` 替代，没有理由用它。
* `__attribute__((packed))` —— 处理硬件寄存器结构体时需要。
  注意它会让成员可能未对齐，取地址再解引用是 UB，必须 `memcpy` 出来。
* `[[gnu::always_inline]]` / `[[gnu::noinline]]` / `[[gnu::flatten]]` /
  `[[gnu::hot]]` / `[[gnu::cold]]` / `[[gnu::pure]]` / `[[gnu::const]]` ——
  用 C++11 属性语法 `[[gnu::x]]` 而不是 `__attribute__((x))`，
  这样语法上是标准的，不认识的编译器只会警告而不是报错。
* `[[gnu::no_sanitize("...")]]` —— 分配器内部的"故意"类型双关要用它。
* 内联汇编 —— 不可避免（CR 寄存器、IDT、`cpuid`、`rdtsc`、`pause`）。
  封装在 `arch/x86_64/` 下，不要散落在容器代码里。

### 2.4 SIMD：唯一一处值得用 intrinsic 的地方

阶段 10 的 Swiss Table 需要"一次比较 16 个字节"。
x86-64 的**基线 ABI 保证 SSE2 存在**（不需要运行期检测），所以：

```cpp
#if defined(__SSE2__)
#  include <emmintrin.h>     // _mm_loadu_si128 / _mm_cmpeq_epi8 / _mm_movemask_epi8
#  define AKN_HAS_SSE2_GROUP 1
#elif defined(__aarch64__)
#  include <arm_neon.h>      // vld1q_u8 / vceqq_u8，再用 shrn 压成 64 位 mask
#  define AKN_HAS_NEON_GROUP 1
#else
#  define AKN_HAS_SWAR_GROUP 1   // 纯 uint64 位技巧，见阶段 10
#endif
```

**必须同时实现 SWAR 回退版本**，理由有三：
① 你的内核可能跑在 RISC-V 上；② SWAR 版本能在编译期（constexpr）跑；
③ 两个实现互为差分测试的参照物 —— 这是你能保证位技巧写对的唯一办法。

---

## 3. 自己实现 memcpy 这一类函数

内核里必须有。而且写好它本身就是一堂关于缓存的课。

### 3.1 分级策略

```
长度 0           → 直接返回
长度 1–16        → 重叠加载/存储（两次可能重叠的 8 字节访问覆盖 1–16 字节）
长度 17–32       → 两次 16 字节
长度 33–128      → 4 次 32 字节，可能重叠
长度 129–L1/2    → 16/32 字节对齐循环 + 展开 4 次
长度 > L2        → 非临时存储（movntdq / __builtin_nontemporal_store）
                   避免把目标数据污染整个 L2/L3（"cache pollution"）
```

**"重叠加载/存储"技巧**（这是现代 memcpy 的核心，务必理解）：
拷贝 5 字节时，不要写 `1+4` 或循环 5 次，而是：

```cpp
// 拷贝 n 字节，4 <= n <= 8
uint32_t a, b;
__builtin_memcpy(&a, src, 4);
__builtin_memcpy(&b, src + n - 4, 4);
__builtin_memcpy(dst, &a, 4);
__builtin_memcpy(dst + n - 4, &b, 4);
```

两次固定宽度访问覆盖任意 4–8 的长度，中间部分被写两次（无害）。
好处：**完全无分支**。分支预测失败的代价（15–20 周期）远大于多写几个字节。
这个技巧在 `memcmp`、哈希函数读尾部、字符串比较里反复出现。

### 3.2 对齐与方向

* `memmove` 必须判断 `dst` 和 `src` 的相对位置；重叠时从后往前拷。
* 优先让**存储**对齐（store 比 load 更怕不对齐，因为 store buffer 合并）。
* x86 上的 `rep movsb` 在有 ERMSB（Ivy Bridge+）的 CPU 上，对 ≥ 128 字节
  反而是最快的，而且代码只有 3 条指令。内核里非常值得用：
  ```cpp
  [[gnu::always_inline]] inline void* fast_copy_erms(void* d, const void* s, size_t n) {
      void* ret = d;
      asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
      return ret;
  }
  ```
  但要测 CPUID 的 ERMS 位，老 CPU 上 `rep movsb` 很慢。

### 3.3 不要忘了 `-ffreestanding` 下的循环依赖

你的 `memcpy` 实现里如果写了 `for (size_t i = 0; i < n; ++i) d[i] = s[i];`，
GCC 的"循环识别"优化（`-ftree-loop-distribute-patterns`）可能把它**换成对
`memcpy` 的调用** → 无限递归。解决：给实现函数加
`[[gnu::optimize("no-tree-loop-distribute-patterns")]]`，
或者整个文件用 `-fno-builtin`。这是真实会炸的坑。

---

## 4. 极简测试框架

不需要 gtest。150 行足够，而且能在 freestanding 下跑（只要你有串口输出）。
参考 `AK/../Tests/` 和 `LibTest/TestCase.h` 的设计。

```cpp
// test/TestSuite.h  —— 骨架
namespace akn::test {

struct TestCase {
    const char* name;
    void (*fn)();
    TestCase* next;
};
inline TestCase* g_head = nullptr;       // 侵入式链表，零分配
inline int g_failures = 0;
inline const char* g_current = nullptr;

struct Registrar {
    Registrar(TestCase* tc) { tc->next = g_head; g_head = tc; }
};

#define AKN_TEST(name)                                                   \
    static void test_##name();                                           \
    static ::akn::test::TestCase tc_##name{#name, test_##name, nullptr}; \
    static ::akn::test::Registrar reg_##name{&tc_##name};                \
    static void test_##name()

#define EXPECT(expr) ::akn::test::check((expr), #expr, __FILE__, __LINE__)
#define EXPECT_EQ(a, b) ::akn::test::check_eq((a), (b), #a " == " #b, __FILE__, __LINE__)

int run_all();   // 遍历链表，统计，打印
} // namespace akn::test
```

要点：
* 用**侵入式链表 + 静态注册**，不需要 `std::vector`（阶段 0 还没有容器！）。
* 注册发生在动态初始化期。在内核里你会用 `-fno-use-cxa-atexit` 并手动调用
  `.init_array`；在宿主测试里它自动工作。
* `check()` 不抛异常，只记录失败并继续，这样一次运行能看到全部失败。
* 加一个 `EXPECT_DEATH`/`EXPECT_PANIC`：用 `fork()`（宿主）或
  设置 panic hook（内核）来测断言。

### 4.1 一开始就要准备的"探测类型"

写容器时最容易漏测的就是"对象语义"。准备一组专门的测试类型，
从阶段 1 就放进 `test/Probe.h`：

```cpp
struct Counters { int ctor, copy_ctor, move_ctor, copy_asn, move_asn, dtor; };

// 1. 统计所有特殊成员函数调用次数
struct Tracked { /* 持有 Counters*，每个操作 ++ */ };
// 2. 只能移动
struct MoveOnly { MoveOnly(MoveOnly&&); MoveOnly(const MoveOnly&) = delete; };
// 3. 移动会抛（宿主模式下测异常安全；内核模式用不到但留着）
struct ThrowingMove { ... };
// 4. 不可默认构造
struct NoDefault { NoDefault() = delete; explicit NoDefault(int); };
// 5. 重载了 operator& （测 addressof）
struct EvilAddressOf { void* operator&() { return nullptr; } };
// 6. 过对齐
struct alignas(64) OverAligned { char c; };
// 7. 空类（测 EBO）
struct Empty {};
// 8. final 的空类（EBO 不适用，测你的 CompressedPair 回退路径）
struct FinalEmpty final {};
// 9. 大对象（测可重定位优化是否真的省了拷贝）
struct Big { char pad[4096]; };
// 10. 自引用对象（成员指针指向自己 —— 这类对象 **不可** memcpy 重定位）
struct SelfRef { SelfRef* self = this; };
```

**第 10 种是关键**：它证明了为什么 `IsRelocatable` 必须是**显式 opt-in**
而不是等于 `is_trivially_copyable`。阶段 8 会用到。

---

## 5. 基准框架

```cpp
// 阻止优化掉被测值。这是基准测试的第一要务。
template <typename T>
[[gnu::always_inline]] inline void do_not_optimize(T const& value) {
    asm volatile("" : : "r,m"(value) : "memory");
}
template <typename T>
[[gnu::always_inline]] inline void clobber_memory() {
    asm volatile("" : : : "memory");
}
```

规范：
* 计时用 `__builtin_ia32_rdtscp` 或 `clock_gettime(CLOCK_MONOTONIC)`；
  **不要**用 `rdtsc` 不带序列化（乱序执行会让你量到负数）。
* 每个基准跑 ≥ 5 轮取**最小值**（不是平均值 —— 噪声只会让时间变长，不会变短）。
* 固定 CPU 频率（`cpupower frequency-set -g performance`）、绑核（`taskset -c 3`）。
* 冷/热缓存两套数据：测哈希表查找时，热缓存（表能进 L2）和
  冷缓存（表 >> L3）的结论完全相反。两个都要报。
* 用 `perf stat -e cycles,instructions,cache-misses,LLC-load-misses,branch-misses`
  而不是只看墙钟时间。**知道"为什么慢"比知道"慢多少"重要。**

---

## 验收标准

- [ ] `make kernel` 能在 `-ffreestanding -nostdlib -nostdinc++ -Werror` 下
      编过一个只含 `Builtins.h` + 自实现 `memcpy` 的目标文件。
- [ ] `nm -C` 确认该目标文件没有任何未定义符号（除了你明确允许的 libgcc 符号）。
- [ ] `make host && make test` 在 ASAN+UBSAN 和 TSAN 下都干净。
- [ ] `test/Probe.h` 的 10 种探测类型全部能编过（哪怕还没有容器用它们）。
- [ ] 写一篇 `docs/notes/00.md`，列出你的内核实际需要补的运行时符号清单。

## 参考源码

| 内容 | 位置 |
|---|---|
| freestanding 运行时符号 | SerenityOS `Kernel/Library/*`、`AK/kmalloc.h` |
| 编译器内建封装 | `AK/Platform.h`、`EASTL/include/EASTL/internal/config.h`（EASTL 的 config 是全网最详尽的编译器探测范例，值得通读）|
| 属性宏 | `folly/Portability.h`、`folly/CPortability.h` |
| memcpy 分级实现 | glibc `sysdeps/x86_64/multiarch/memmove-vec-unaligned-erms.S`（看注释就够）；更易读的是 musl 的 `src/string/memcpy.c` |
| 极简测试框架 | SerenityOS `Tests/LibTest/TestCase.h` + `TestSuite.cpp` |
| 基准框架 | `folly/Benchmark.h`、Google benchmark 的 `DoNotOptimize` 实现 |
| `Checked<T>` 溢出检测 | `AK/Checked.h`（150 行，读完就能自己写）|

## 练习

1. 写一个 `is_trivially_copyable` 的**失败尝试**，用 SFINAE 试探，
   然后用 `Tracked` 和 `SelfRef` 构造出让它给错答案的例子。目的是让你真正
   相信"必须用内建"。
2. 实现 `memcpy`，用 `perf stat` 对比你的版本和 glibc 在
   长度 = {1, 7, 15, 31, 63, 127, 1k, 1M} 时的周期数。画一张表。
   你会看到 glibc 在 >= 128 时领先、在 <= 16 时你可能更快（因为没有 PLT 调用）。
3. 用 `__builtin_mul_overflow` 写出 `Checked<size_t>`，并构造一个
   "没有溢出检测就会堆溢出"的 `Vector::reserve` 调用（`reserve(SIZE_MAX/2+1)`）。
4. 把 `-fno-threadsafe-statics` 去掉，看 `nm` 里多出来的 `__cxa_guard_acquire`，
   理解函数内 `static` 在多线程下的真实代价（一次 acquire load + 冷路径加锁）。
