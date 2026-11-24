# 阶段 6 · 智能指针：OwnPtr / RefPtr(侵入式) / SharedPtr + WeakPtr

> 难度 ★★★★☆ · 预估 1.5 周 · 依赖：阶段 1、2、5

## 目标

* `OwnPtr<T>` / `NonnullOwnPtr<T>`：独占所有权，`sizeof == 8`（EBO 掉删除器）。
* `RefCounted<T>` + `RefPtr<T>` / `NonnullRefPtr<T>`：**侵入式**引用计数。
  这是你内核里 90% 场合该用的东西。
* `SharedPtr<T>` / `WeakPtr<T>`：非侵入式，带控制块。
* **彻底搞懂原子引用计数的内存序**。这是整个库里唯一"写错了不报错、
  只在 8 核机器上每周崩一次"的地方。

## 为什么现在做

分配器（阶段 5）有了，所以能真正管理生命周期了。
容器（阶段 8+）需要 `Vector<OwnPtr<T>>` 这类组合，而且
`Vector` 的"可平凡重定位"优化需要智能指针正确声明自己是 relocatable。

---

## 1. `OwnPtr<T>`：看起来简单，三个坑

```cpp
template <typename T, typename D = DefaultDelete<T>>
class OwnPtr {
    CompressedPair<D, T*> m_pair;     // ★ EBO：空删除器不占空间
public:
    explicit OwnPtr(T* p) : m_pair(D{}, p) {}
    ~OwnPtr() { if (ptr()) deleter()(ptr()); }

    OwnPtr(OwnPtr&& o) noexcept : m_pair(move(o.m_pair)) { o.ptr() = nullptr; }
    OwnPtr& operator=(OwnPtr&& o) noexcept {
        if (this != &o) { reset(o.release()); deleter() = move(o.deleter()); }
        return *this;
    }
    OwnPtr(OwnPtr const&) = delete;

    T* release() { T* p = ptr(); ptr() = nullptr; return p; }
    void reset(T* p = nullptr) { T* old = ptr(); ptr() = p; if (old) deleter()(old); }
    // ...
};
```

### 坑 1：`reset` 必须先换指针再删旧的

```cpp
// 错：如果 old 的析构函数间接访问了这个 OwnPtr（自引用/观察者），
//     它会看到一个已被 delete 的指针。
void reset(T* p) { if (ptr()) deleter()(ptr()); ptr() = p; }
// 对：
void reset(T* p) { T* old = ptr(); ptr() = p; if (old) deleter()(old); }
```
这是 `std::unique_ptr::reset` 的标准规定顺序，真实会炸。

### 坑 2：删除器必须支持 sized/aligned deallocate

因为阶段 5 的接口要求传回 size 和 align：

```cpp
template <typename T>
struct DefaultDelete {
    void operator()(T* p) const {
        static_assert(sizeof(T) > 0, "不能 delete 不完整类型");
        p->~T();
        default_allocator().deallocate(p, sizeof(T), alignof(T));
    }
};
```
> **坑 2b：多态删除。** 如果 `T` 是基类而实际对象是派生类，
> `sizeof(T)` 就错了。两条路：
> ① 要求基类有虚析构 **且** 重载 `operator delete`（类内 operator delete
>    会被虚析构正确分发，拿到真实大小）；
> ② 在 `OwnPtr` 里存一个"真实大小"字段（变成 16 字节）；
> ③ **让 `allocate` 返回的块能自己报大小**（`usable_size`，
>    对 SizeClass 分配器是从页描述符查，免费）。
>
> **建议：走 ①。** 给每个多态基类加
> ```cpp
> virtual ~Base() = default;
> void operator delete(void* p, size_t size) { allocator.deallocate(p, size, align); }
> ```
> C++ 的 "sized class-specific deallocation" 会把派生类的真实大小传进来。
> 这是一个少见但正确的用法，值得学。

### 坑 3：数组特化不能忘

`OwnPtr<T[]>` 的删除器要调 `delete[]`，而且 `operator[]` 要有，
`operator*`/`operator->` 要**没有**。写成偏特化。
> 但说实话：**`OwnPtr<T[]>` 在我们的库里应该直接禁掉**，
> 改用 `Vector<T>` 或 `FixedArray<T>`（知道大小、有边界检查）。
> 加一个 `static_assert` 给出清晰的引导信息。AK 就是这么做的。

### `NonnullOwnPtr<T>`：把非空编码进类型

```cpp
template <typename T>
class [[nodiscard]] NonnullOwnPtr {
    T* m_ptr;        // 保证非空（构造函数里 VERIFY）
public:
    NonnullOwnPtr(AdoptTag, T& object) : m_ptr(&object) {}
    // 没有默认构造！没有 nullptr 构造！
    // 移动后原对象处于"已移动"状态，只允许析构 —— 用 VERIFY 在 debug 下抓
    T* operator->() const { return m_ptr; }
};

template <typename T, typename... Args>
ErrorOr<NonnullOwnPtr<T>> make(Args&&... args);
```
收益：函数签名 `void foo(NonnullOwnPtr<Widget>)` 的**调用者**必须保证非空，
被调方零检查。整个代码库里的 `if (ptr)` 检查会减少一大半。

> 移动之后 `m_ptr` 变成 nullptr 破坏了不变式。AK 的做法是
> 移动后仍然"技术上非空但逻辑上已失效"，并在 debug 下用
> 一个 `m_ptr = reinterpret_cast<T*>(0xe0e0e0e0e0e0e0e0)` 式的毒值标记。
> 想清楚你要哪种，写进注释。

---

## 2. `RefCounted` + `RefPtr`：侵入式引用计数（首选）

### 2.1 为什么侵入式更适合你

| | 侵入式 `RefPtr` | 非侵入式 `SharedPtr` |
|---|---|---|
| `sizeof(ptr)` | **8** | 16（对象指针 + 控制块指针）|
| 分配次数 | 1（对象本身）| 1（`make_shared`）或 2 |
| 解引用计数 | 对象内，**同一 cacheline** | 控制块在别处，**额外 cache miss** |
| 从 `T*` 恢复智能指针 | **可以** | 需要 `enable_shared_from_this` |
| 侵入性 | 类型必须继承 `RefCounted<T>` | 无 |
| 支持 weak | 需要额外机制 | 内建 |

**在内核里，"从裸指针恢复引用"这件事太常见了**：
中断处理函数拿到一个 `Device*`，需要延长它的生命周期。
侵入式天然支持（计数就在对象里），非侵入式必须靠
`enable_shared_from_this`（而它在对象不是由 `shared_ptr` 创建时是 UB）。

> **AK 的选择就是侵入式**：`AK/RefCounted.h` + `AK/RefPtr.h` 是内核的主力，
> `AK/WeakPtr.h` 用一个单独的 `WeakLink` 对象实现弱引用。

### 2.2 实现

```cpp
template <typename T>
class RefCounted {
public:
    void ref() const {
        auto old = m_ref_count.fetch_add(1, MemoryOrder::relaxed);
        AKN_ASSERT(old > 0);              // 复活一个已死对象 = bug
    }
    void unref() const {
        auto old = m_ref_count.fetch_sub(1, MemoryOrder::acq_rel);
        AKN_ASSERT(old > 0);
        if (old == 1) {
            // 最后一个引用，销毁
            delete static_cast<T const*>(this);     // CRTP：知道真实类型
        }
    }
    u32 ref_count() const { return m_ref_count.load(MemoryOrder::relaxed); }

protected:
    RefCounted() = default;
    ~RefCounted() { AKN_ASSERT(m_ref_count.load(relaxed) == 0); }

private:
    mutable Atomic<u32> m_ref_count { 1 };   // ★ 初始为 1：构造即持有
};
```

> **为什么初始 1 而不是 0**：对象创建后立刻被 `NonnullRefPtr` 接管
> （`adopt_ref`），所以第一个引用不需要再 `ref()`。
> 如果初始 0，`adopt` 时要 `ref()`，多一次原子操作。
> **代价**：裸 `new` 出来再忘记 `adopt_ref` 会泄漏。
> 解决：构造函数 private + 只通过 `create()` 工厂暴露。

### 2.3 内存序：这一节必须完全理解

这是智能指针唯一的"真难"之处。

#### `ref()` 用 `relaxed` —— 为什么安全

调用 `ref()` 的前提是**你已经持有一个引用**。
"已经持有"意味着在你的线程和"把引用给你的那个线程"之间
已经建立了 happens-before（通过别的同步手段，比如一个锁或者一个原子指针）。
所以 `ref()` 本身不需要建立任何新的顺序 —— 它只是把计数从 n 加到 n+1。
`relaxed` 的 `fetch_add` 仍然是**原子的**（不会丢更新），只是不带内存屏障。

x86 上 `lock xadd` 本身就是全屏障，所以看不出差别；
**在 ARM/RISC-V 上，`relaxed` 省掉一条 `dmb`，是实打实的收益**。

#### `unref()` 必须是 `acq_rel`（或 release + acquire fence）

```cpp
// 写法 A：简单，略保守
if (m_ref_count.fetch_sub(1, MemoryOrder::acq_rel) == 1) { destroy(); }

// 写法 B：标准库的优化版本 —— 只在最后一次付 acquire 的代价
if (m_ref_count.fetch_sub(1, MemoryOrder::release) == 1) {
    atomic_thread_fence(MemoryOrder::acquire);
    destroy();
}
```

**为什么需要 release**：
线程 A 对对象做了修改，然后 `unref()`。
线程 B 最后 `unref()` 并销毁对象，析构函数要读对象的成员（比如关闭一个 fd）。
如果 A 的 `unref` 没有 release 语义，A 的修改可能对 B 不可见 →
析构函数读到旧值 → 比如漏掉关闭 fd。

**为什么需要 acquire（只在最后一次）**：
B 在决定销毁之前，必须"看到"所有其他线程在它们各自 `unref` 之前的所有写入。
release-store 和 acquire-load 配对才能建立这个 happens-before。
而只有最后一次 `unref`（返回 1 的那次）才需要读，
所以写法 B 把 acquire 推迟到那一次，**其余 N-1 次只付 release 的代价**。
在 ARM 上这省掉 N-1 条 `dmb ish`。

> 这个优化出现在 Boost、libstdc++（`_Sp_counted_base::_M_release`）、
> Rust 的 `Arc::drop` 里，带着同样的注释。**务必抄这个写法并写明理由。**

#### 常见错误写法

```cpp
// 错 1：用 relaxed 做 fetch_sub
if (count.fetch_sub(1, relaxed) == 1) destroy();   // 析构可能读到旧数据

// 错 2：先读再减（非原子）
if (count.load() == 1) { destroy(); } else { count.fetch_sub(1); }
//     两个线程同时看到 1 → double free

// 错 3：seq_cst 一把梭
count.fetch_sub(1, seq_cst);   // 能工作，但在 ARM 上多一条全屏障，
                               // 在高频引用计数场景下可测量地慢
```

### 2.4 `RefPtr` / `NonnullRefPtr`

```cpp
template <typename T>
class RefPtr {
    T* m_ptr = nullptr;
public:
    RefPtr(T* p) : m_ptr(p) { if (m_ptr) m_ptr->ref(); }
    RefPtr(RefPtr const& o) : m_ptr(o.m_ptr) { if (m_ptr) m_ptr->ref(); }
    RefPtr(RefPtr&& o) noexcept : m_ptr(o.m_ptr) { o.m_ptr = nullptr; }  // 不动计数！
    ~RefPtr() { if (m_ptr) m_ptr->unref(); }

    // 拷贝赋值必须用 copy-and-swap 或先 ref 后 unref，
    // 否则自赋值 / 别名赋值会 use-after-free
    RefPtr& operator=(RefPtr const& o) {
        RefPtr tmp(o);              // 先 ref
        swap(m_ptr, tmp.m_ptr);     // 再换
        return *this;               // tmp 析构时 unref 旧的
    }
};

template <typename T> NonnullRefPtr<T> adopt_ref(T& object);  // 不 ref，接管初始的 1
```

> **坑 4：移动构造不碰引用计数。** 这是移动语义相对拷贝的全部收益
> （省两次原子操作，在高频路径上很可观）。
>
> **坑 5：自赋值。** `p = p;` 如果写成"先 unref 旧的再 ref 新的"，
> 当 refcount 为 1 时对象已被销毁，再 ref 就是 UAF。
> **一律用 copy-and-swap**，或者显式 `if (this != &o)`。
> 更阴险的是 `a = b` 其中 `a` 和 `b` 指向同一对象且 `a` 是最后一个引用 ——
> `if (this != &o)` 挡不住这个。**必须 copy-and-swap。**

### 2.5 侵入式弱引用

AK 的做法（`AK/Weakable.h`）：

```cpp
class WeakLink : public RefCounted<WeakLink> {
    Atomic<void*> m_ptr;      // 对象还活着时指向对象，析构时置 null
};

template <typename T>
class Weakable {
    mutable RefPtr<WeakLink> m_link;     // 懒创建
protected:
    ~Weakable() { if (m_link) m_link->revoke(); }   // 置 null
};

template <typename T>
class WeakPtr {
    RefPtr<WeakLink> m_link;
public:
    RefPtr<T> strong_ref() const;   // 尝试升级
};
```
升级（`strong_ref`）的难点：读到非空指针和 `ref()` 之间对象可能被销毁。
解决方案：
* **方案 A（AK 用的）**：全局/分片的自旋锁保护"读指针 + ref"这一对操作。
  简单可靠，锁的粒度要足够细。
* **方案 B（SharedPtr 用的）**：引用计数在控制块里，用 CAS 循环
  （见第 3 节），控制块的生命周期由 weak count 保证。
* **方案 C**：双计数在对象内（strong + weak），对象内存由 weak 计数保证，
  对象的析构由 strong 计数触发。相当于把控制块放进对象 ——
  **这是最优方案**，`sizeof` 只多 4 字节，没有额外分配，支持 CAS 升级。
  **建议走方案 C。**

---

## 3. `SharedPtr` / `WeakPtr`：非侵入式

虽然侵入式是主力，但你仍然应该实现一遍，因为：
① 有些类型你不能改（第三方、POD）；
② 这里有 CAS 循环和控制块多态，是很好的练习。

### 3.1 控制块

```cpp
class ControlBlockBase {
public:
    Atomic<u32> strong { 1 };
    Atomic<u32> weak   { 1 };     // ★ 所有 strong 合起来算 1 个 weak

    virtual void destroy_object() = 0;    // strong -> 0 时调
    virtual void destroy_self()   = 0;    // weak   -> 0 时调
    virtual ~ControlBlockBase() = default;

    void release_strong() {
        if (strong.fetch_sub(1, release) == 1) {
            atomic_thread_fence(acquire);
            destroy_object();
            release_weak();          // 释放"strong 集合"持有的那个 weak
        }
    }
    void release_weak() {
        if (weak.fetch_sub(1, release) == 1) {
            atomic_thread_fence(acquire);
            destroy_self();
        }
    }
};
```

> **"所有 strong 合起来算 1 个 weak" 这个设计很巧妙**：
> 它让 `weak_count` 的更新频率大幅降低（strong 变化时不动 weak），
> 同时保证只要还有 strong，控制块就不会被释放。
> 这是 libstdc++/libc++/Boost 的共同设计，务必理解。

三种控制块（虚函数分发）：
* `ControlBlockSeparate<T, D>`：对象在别处（`shared_ptr<T>(new T)`），
  `destroy_object` 调删除器，`destroy_self` 释放控制块。
* `ControlBlockInline<T>`（`make_shared`）：控制块 + 对象在**同一块内存**里。
  `destroy_object` 调 `~T()`，`destroy_self` 释放整块。
  **一次分配而不是两次**，且对象和计数在同一/相邻 cacheline → 快很多。
* `ControlBlockAlias`：aliasing constructor 用。

### 3.2 `weak_ptr::lock()` 的 CAS 循环

```cpp
RefPtr<T> lock() const {
    if (!m_cb) return {};
    u32 cur = m_cb->strong.load(MemoryOrder::relaxed);
    for (;;) {
        if (cur == 0) return {};                        // 对象已死
        if (m_cb->strong.compare_exchange_weak(
                cur, cur + 1,
                MemoryOrder::acq_rel,       // 成功：需要 acquire 看到对象状态
                MemoryOrder::relaxed))      // 失败：cur 被更新，重试
            return SharedPtr<T>(m_ptr, m_cb, AdoptTag{});
    }
}
```
**为什么必须 CAS 而不能"检查后 fetch_add"**：
```cpp
if (strong.load() > 0) strong.fetch_add(1);   // ← 错！
//  ^ 这两步之间，别的线程可能把 strong 减到 0 并销毁对象。
//    你的 fetch_add 把它从 0 加到 1，"复活"了一个已死对象。
```
这是经典的 TOCTOU。`compare_exchange` 把"检查"和"递增"合成一个原子操作。

> **`compare_exchange_weak` vs `_strong`**：
> weak 允许"伪失败"（spurious failure，LL/SC 架构上 cacheline 被别人碰了
> 就会失败），但**在循环里用 weak 更快**（strong 内部自己加了重试循环，
> 在循环里用就是嵌套循环）。规则：**在循环里用 weak，不在循环里用 strong。**

### 3.3 `enable_shared_from_this`

```cpp
template <typename T>
class EnableSharedFromThis {
    mutable WeakPtr<T> m_weak_this;
    template <typename U> friend class SharedPtr;
public:
    SharedPtr<T> shared_from_this() { return m_weak_this.lock(); }
};
```
`SharedPtr` 的构造函数里检测 `IsBaseOf<EnableSharedFromThis<T>, T>` 并填入
`m_weak_this`。
> **已知陷阱**：在构造函数里调 `shared_from_this()` 是 UB
> （`m_weak_this` 还没填）。在析构函数里调也是 UB。
> `std::enable_shared_from_this` 的这两个坑你无法消除，
> 只能在注释里写清楚 —— 这也是侵入式 `RefPtr` 更优的一个理由
> （它的 `ref()` 从构造函数里调就是合法的）。

---

## 4. 必须声明的 trait

```cpp
// 所有智能指针都只含指针，可平凡重定位 —— 让 Vector<OwnPtr<T>> 扩容走 memcpy
template <typename T, typename D>
struct IsTriviallyRelocatableTrait<OwnPtr<T, D>> : TrueType {};
template <typename T> struct IsTriviallyRelocatableTrait<RefPtr<T>> : TrueType {};
template <typename T> struct IsTriviallyRelocatableTrait<SharedPtr<T>> : TrueType {};
```
`Vector<RefPtr<Device>>` 扩容时从"N 次原子操作对（ref+unref）"
变成"一次 memcpy" —— 对 10^4 个元素是 10^4 次原子操作的差别。
**这是本阶段和阶段 8 配合起来最大的性能收益。**

---

## API 清单

**必须**
`OwnPtr<T,D>` + `NonnullOwnPtr<T>` + `make<T>(args...)` / `try_make<T>`
`DefaultDelete<T>`
`RefCounted<T>` + `RefPtr<T>` + `NonnullRefPtr<T>` + `adopt_ref` / `adopt_own`
`Atomic<T>` 的最小封装（`load/store/fetch_add/fetch_sub/compare_exchange_weak`
+ `MemoryOrder` 枚举）—— 可以直接包 `__atomic_*` 内建，不需要 `<atomic>`
`IsTriviallyRelocatableTrait` 的特化

**建议**
`Weakable<T>` + `WeakPtr<T>`（方案 C：对象内双计数）
`SharedPtr<T>` + `WeakPtr<T>` + `make_shared`（单次分配版本）
`static_pointer_cast` / `dynamic_pointer_cast`（后者需要 RTTI，
在 `-fno-rtti` 下用自己的类型 id 机制 —— 见下）

**可选**
`EnableSharedFromThis`
aliasing constructor
`AtomicRefPtr`（指针本身也原子，用于无锁数据结构。真的需要时再做，
它要配合阶段 13 的内存回收方案）
**手动 RTTI**：`-fno-rtti` 下 `dynamic_cast` 不可用，但内核需要向下转型。
AK 的做法：
```cpp
class Device { public: virtual bool is_block_device() const { return false; } };
class BlockDevice : public Device { bool is_block_device() const override { return true; } };
// 配合宏 AKN_DECLARE_RTTI / verify_cast<T>(ptr)
```
或者在基类里放一个 `u32 m_type_id` + 类型树的区间编码
（每个类型分配 [lo, hi] 区间，`is_a<T>` 就是区间包含判断 —— O(1) 且无虚调用）。
**后者值得做，是个很漂亮的技巧。**

---

## 验收标准

- [ ] `static_assert(sizeof(OwnPtr<int>) == 8)`
      `static_assert(sizeof(RefPtr<Foo>) == 8)`
      `static_assert(sizeof(SharedPtr<int>) == 16)`
- [ ] `make_shared<int>()` 只产生**一次** `allocate` 调用（用 `StatsAllocator` 验证）。
- [ ] `Tracked` 探测类型验证：`RefPtr` 的拷贝/移动/赋值/自赋值
      产生的 ref/unref 次数精确等于期望表。
- [ ] **自赋值与别名赋值测试**：
      ```cpp
      RefPtr<T> a = make_ref<T>();
      a = a;                       // 不能 UAF
      RefPtr<T> b = a; a = b;      // 不能 UAF
      RefPtr<T> c = a; a = move(c); // 不能 UAF
      ```
      在 ASAN 下跑，这三行能抓出几乎所有赋值实现的 bug。
- [ ] TSAN 下，8 个线程对同一个 `RefCounted` 对象做 10^7 次
      `RefPtr` 拷贝/销毁，无报告、无泄漏（终态 refcount == 1）。
- [ ] TSAN 下，`WeakPtr::lock()` 和最后一个 `RefPtr` 销毁并发 10^7 次，
      验证要么拿到有效指针、要么拿到 null，**绝不会拿到已销毁对象**。
      这个测试是 CAS 循环正确性的唯一检验手段。
- [ ] `objdump` 确认：aarch64 目标下，`ref()` 编译出的代码**不含 `dmb`**
      （证明 relaxed 生效），`unref()` 的非最后一次路径只含一条
      `stlxr`/`dmb ish` 级别的 release 而非全屏障。
      （没有 aarch64 工具链就用 `-fsanitize=thread` + 代码审查代替。）
- [ ] `Vector<RefPtr<T>>` 从容量 4 扩到 8 时，ref/unref 调用次数为 **0**
      （证明走了 relocate）。

## 参考源码

| 内容 | 位置 |
|---|---|
| 侵入式引用计数 ★ 首选参考 | `AK/RefCounted.h`（90 行）、`AK/RefPtr.h`、`AK/NonnullRefPtr.h`、`AK/OwnPtr.h`、`AK/NonnullOwnPtr.h`。读完这 5 个文件你就能写出自己的版本 |
| 侵入式弱引用 | `AK/Weakable.h` + `AK/WeakPtr.h`（看它怎么用 `WeakLink` 和自旋锁）|
| 控制块 + 内存序注释 | libstdc++ `include/bits/shared_ptr_base.h` 的 `_Sp_counted_base::_M_release`，**那段注释是全网解释引用计数内存序最好的文字** |
| 单次分配 make_shared | libc++ `include/__memory/shared_ptr.h` 的 `__shared_ptr_emplace` |
| weak->strong 的 CAS | libstdc++ 同文件的 `_M_add_ref_lock_nothrow` |
| 侵入式 + 可配置原子性 | `folly/IntrusivePtr.h`、`boost/intrusive_ptr.hpp`、`boost/smart_ptr/intrusive_ref_counter.hpp`（后者有 `thread_safe_counter` / `thread_unsafe_counter` 两种策略，设计值得学）|
| Rust 的 Arc（内存序注释极清晰）| `rust/library/alloc/src/sync.rs`，搜 "// This fence is needed" |
| 手动 RTTI | `AK/TypeCasts.h` + SerenityOS 里各处的 `is_` 虚函数模式；LLVM 的 `LLVM_RTTI` / `classof` 机制 |

## 练习

1. 先写 `Atomic<T>` 的最小封装（包 `__atomic_*`），
   并写一个"内存序 litmus test"：
   ```
   线程 A: data = 42;  flag.store(1, release);
   线程 B: if (flag.load(acquire) == 1) assert(data == 42);
   ```
   然后把 release/acquire 换成 relaxed，在 **aarch64**（qemu 也行）上跑 10^8 次，
   看能不能复现 `data != 42`。x86 上复现不了（TSO 太强）——
   这个实验会让你永远记住"x86 上测不出内存序 bug"。
2. 实现 `RefPtr`，然后故意把拷贝赋值写成"先 unref 后 ref"，
   用上面验收项的三行自赋值测试 + ASAN，确认能抓到 UAF。
   再改成 copy-and-swap，确认通过。
3. 实现 `WeakPtr::lock()` 的**错误版本**（load 后 fetch_add），
   写一个两线程压力测试试图复现"复活已死对象"。
   你可能需要加 `std::this_thread::yield()` 或者跑 10^8 次才能复现 ——
   体会这类 bug 为什么能在生产环境潜伏数月。
4. 对比基准：`Vector<RefPtr<T>>` vs `Vector<SharedPtr<T>>`
   在 ① 构造 10^6 个；② 遍历求和（测 cache miss）；③ 整体拷贝；
   ④ 扩容。用 `perf stat -e cache-misses`。
   预期：② 上侵入式快 1.5–2 倍（没有控制块的额外 cache miss），
   ④ 上两者都应该因为 relocate 而接近 memcpy 速度。
5. 实现"类型树区间编码"的手动 RTTI：
   给每个类在编译期（或启动期）分配一个 `[lo, hi]` 区间（DFS 序），
   `is_a<Derived>(base_ptr)` 变成 `lo <= p->type_id <= hi`。
   和虚函数版本（`is_block_device()`）对比性能，
   和 `dynamic_cast` 对比（需要临时开 RTTI）。
   预期：区间编码 ~2 周期，虚函数 ~5–20 周期，`dynamic_cast` ~100+ 周期。
6. （硬核）给 `RefCounted` 加一个编译期开关
   `RefCounted<T, ThreadSafe>` / `RefCounted<T, SingleThreaded>`，
   后者用普通 `u32` 而不是 `Atomic<u32>`。
   测量单线程场景下的差距（通常 2–3 倍，因为 `lock xadd` 要锁总线/cacheline）。
   内核里很多对象是"确定只被一个 CPU 访问"的，这个优化很实在 ——
   但要想清楚怎么在类型层面防止误用。
