# 阶段 13 · 并发原语与并发容器（可选）

> 难度 ★★★★★ · 预估 2–3 周 · 依赖：阶段 6、12
> **这一章是可选的。** 先确认你的内核真的需要无锁容器，
> 而不是"分片 + 自旋锁"就能解决。90% 的情况下后者更好。

## 目标

* `Atomic<T>`：不依赖 `<atomic>` 的最小封装（基于 `__atomic_*` 内建）。
* 锁：`SpinLock`（**本仓库已有**）、`Mutex`、`RwLock`、`Semaphore`、
  `SeqLock`、`RcuLock` 的设计与适用场景。
* 无锁容器：`MpscQueue`、`MpmcQueue`、无锁栈。
* **内存回收问题**（这是无锁编程真正的难点）：
  引用计数 / Hazard Pointer / Epoch-based / RCU。
* 知道**什么时候不该用无锁**。

---

## 0. 先读这一节：你真的需要无锁吗

无锁（lock-free）编程的真实代价：
* **正确性极难验证。** 你的测试跑绿 10^9 次，不代表没有 bug。
  需要形式化验证或者 model checker（CDSChecker、GenMC）才有信心。
* **内存回收是独立的大问题**（见第 4 节），往往比算法本身更复杂。
* **性能常常不如"好的加锁实现"**。无锁 ≠ 快。
  一个 CAS 失败重试循环在高争抢下可能比自旋锁还差
  （自旋锁至少保证一个线程在推进，CAS 循环可能所有线程都在重试）。

**先试这些**，按顺序：
1. **不共享**。thread_local + 定期汇总。永远最快。
2. **分片（sharding）**。N 个桶 + N 把锁。争抢降低 N 倍，代码还是加锁的。
   阶段 5 的分配器线程缓存就是这个思路。
3. **读写分离**。`SeqLock`（读者无锁、写者独占）或 RCU。
4. **粗粒度锁 + 短临界区**。把工作搬出临界区。
5. **真的需要时**，才上无锁，而且只用**已被验证的**算法。

> **判断标准**：如果你的 `perf` 显示锁争抢（`futex` 系统调用、
> 自旋周期）占总时间 > 15%，才值得考虑。否则不要动。

---

## 1. `Atomic<T>`：不用 `<atomic>` 的实现

`<atomic>` 在 freestanding 下通常可用，但如果你想完全自己控制
（或者想加断言、加统计），封 `__atomic_*` 内建：

```cpp
enum class MemoryOrder : int {
    relaxed = __ATOMIC_RELAXED,
    consume = __ATOMIC_CONSUME,
    acquire = __ATOMIC_ACQUIRE,
    release = __ATOMIC_RELEASE,
    acq_rel = __ATOMIC_ACQ_REL,
    seq_cst = __ATOMIC_SEQ_CST,
};

template <typename T>
class Atomic {
    static_assert(IsTriviallyCopyable<T>::value);
    alignas(sizeof(T) > alignof(T) ? sizeof(T) : alignof(T)) T m_value;
    //      ^ ★ 对齐到自身大小，否则可能不是 lock-free
public:
    constexpr Atomic() = default;
    constexpr Atomic(T v) : m_value(v) {}

    T load(MemoryOrder o = MemoryOrder::seq_cst) const volatile {
        T ret;
        __atomic_load(&m_value, &ret, static_cast<int>(o));
        return ret;
    }
    void store(T v, MemoryOrder o = MemoryOrder::seq_cst) volatile {
        __atomic_store(&m_value, &v, static_cast<int>(o));
    }
    T exchange(T v, MemoryOrder o = MemoryOrder::seq_cst) volatile {
        T ret;
        __atomic_exchange(&m_value, &v, &ret, static_cast<int>(o));
        return ret;
    }
    bool compare_exchange_strong(T& expected, T desired,
                                 MemoryOrder success, MemoryOrder failure) volatile {
        return __atomic_compare_exchange(&m_value, &expected, &desired,
                                         /*weak=*/false,
                                         static_cast<int>(success),
                                         static_cast<int>(failure));
    }
    bool compare_exchange_weak(...) volatile;   // weak = true

    // 只对整数/指针有效
    T fetch_add(T v, MemoryOrder o = MemoryOrder::seq_cst) volatile
        { return __atomic_fetch_add(&m_value, v, static_cast<int>(o)); }
    // fetch_sub / fetch_and / fetch_or / fetch_xor

    static constexpr bool is_always_lock_free =
        __atomic_always_lock_free(sizeof(T), nullptr);
};

inline void atomic_thread_fence(MemoryOrder o) { __atomic_thread_fence(int(o)); }
inline void atomic_signal_fence(MemoryOrder o) { __atomic_signal_fence(int(o)); }
```

> **坑 1**: `__atomic_load`/`store`/`exchange`/`compare_exchange`
> （不带 `_n` 后缀）接受**指针**参数，可用于任意大小的类型
> （大于指针宽度时会退化成加锁实现）。
> 带 `_n` 后缀的版本（`__atomic_load_n`）接受/返回值，只对内建类型可用。
> **用不带 `_n` 的版本写通用模板，用带 `_n` 的写整数特化**（生成的代码更好）。
>
> **坑 2**: `volatile` 限定符。标准 `std::atomic` 的操作有 volatile 重载，
> 因为内核里可能需要对 MMIO 地址做原子操作。
> 但注意：`volatile` **不提供任何原子性或内存序保证**，
> 它只阻止编译器优化掉访问。两者是正交的概念。
> 在内核里对设备寄存器要用 `volatile`，对线程间通信要用 `Atomic`。
> **把这两件事混淆是内核代码最常见的错误之一。**
>
> **坑 3**: `__atomic_always_lock_free(sizeof(T), nullptr)` 的第二个参数
> 传 `nullptr` 表示"假设最坏对齐"。如果你保证对齐，传 `&m_value` 能
> 得到更准确的答案（比如 `Atomic<u64>` 在 32 位 x86 上对齐时是 lock-free）。

### 必须提供的辅助

```cpp
// 双字 CAS（128 位），用于无锁算法的"指针 + 计数"打包（解决 ABA）
struct alignas(16) TaggedPtr { void* ptr; u64 tag; };
static_assert(Atomic<TaggedPtr>::is_always_lock_free);   // x86-64 需要 -mcx16
```
> x86-64 的 `cmpxchg16b` 需要编译时加 `-mcx16`（或 `-march=` 足够新）。
> aarch64 有 `casp`（需要 LSE 扩展）。**不要假设 128 位 CAS 存在**，
> 要有回退方案（见第 4 节的 Epoch GC）。

---

## 2. 锁的全家桶与选择表

| 锁 | 临界区长度 | 读写比 | 公平性 | 可在中断里用 | 适用 |
|---|---|---|---|---|---|
| `SpinLock`（本仓库）| **纳秒级** | — | 无 | 是（关中断后）| 极短临界区、低争抢 |
| `TicketSpinLock` | 纳秒级 | — | **FIFO 公平** | 是 | 需要公平性、避免饿死 |
| `MCSLock` | 纳秒级 | — | FIFO | 是 | **高核数**（每个等待者自旋在自己的 cacheline 上，无弹跳）|
| `Mutex`（会阻塞）| 微秒以上 | — | 取决于实现 | **否** | 长临界区、可能睡眠 |
| `RwLock` | 任意 | 读 >> 写 | 可配置 | 否 | 读多写少 |
| `SeqLock` | 短读/短写 | 读 >>> 写 | 写者优先 | 读者可以 | **读者完全无锁**，但读的数据必须可重试 |
| `RCU` | 读极短 | 读 >>>> 写 | — | 读者可以 | 内核的路由表、模块列表 |

### 2.1 `TicketSpinLock`：解决饥饿

本仓库的 `SpinLock` 是"谁抢到算谁的"，在高争抢下某个线程可能长期饿死。
Ticket lock 给每个等待者发号：

```cpp
class TicketSpinLock {
    Atomic<u32> m_next_ticket { 0 };
    Atomic<u32> m_now_serving { 0 };
public:
    void lock() {
        const u32 my = m_next_ticket.fetch_add(1, MemoryOrder::relaxed);
        while (m_now_serving.load(MemoryOrder::acquire) != my)
            cpu_relax();
    }
    void unlock() { m_now_serving.fetch_add(1, MemoryOrder::release); }
};
```
**公平（FIFO）**，但所有等待者都在自旋读同一个 `m_now_serving`
⇒ 每次 unlock 让 N 个核的 cacheline 失效 ⇒ O(N) 的一致性流量。
在 > 16 核上不好。

### 2.2 `MCSLock`：高核数的正解

每个等待者自旋在**自己的**节点上，unlock 时只通知下一个。
一致性流量 O(1)。

```cpp
struct McsNode { Atomic<McsNode*> next {nullptr}; Atomic<bool> locked {false}; };

class McsLock {
    Atomic<McsNode*> m_tail { nullptr };
public:
    void lock(McsNode& my) {                 // ★ 调用者提供节点（通常在栈上）
        my.next.store(nullptr, MemoryOrder::relaxed);
        McsNode* pred = m_tail.exchange(&my, MemoryOrder::acq_rel);
        if (pred) {
            my.locked.store(true, MemoryOrder::relaxed);
            pred->next.store(&my, MemoryOrder::release);
            while (my.locked.load(MemoryOrder::acquire)) cpu_relax();
            //     ^ 自旋在自己的 cacheline 上！
        }
    }
    void unlock(McsNode& my) {
        McsNode* succ = my.next.load(MemoryOrder::acquire);
        if (!succ) {
            McsNode* expected = &my;
            if (m_tail.compare_exchange_strong(expected, nullptr,
                    MemoryOrder::acq_rel, MemoryOrder::relaxed))
                return;                       // 我是最后一个
            while (!(succ = my.next.load(MemoryOrder::acquire))) cpu_relax();
        }
        succ->locked.store(false, MemoryOrder::release);
    }
};
```
> **Linux 内核的 `qspinlock`（queued spinlock）就是 MCS 的变体**
> （加了"前两个等待者用 pending 位，不排队"的优化，让低争抢时和
> 简单自旋锁一样快）。在 > 8 核的内核里这是标配。
> **代价**：锁的 API 需要调用者传节点，不能用 `std::lock_guard`。
> 要自己写 `McsGuard`（节点放在 guard 对象里，在栈上）。

### 2.3 `SeqLock`：读者完全无锁

```cpp
class SeqLock {
    Atomic<u32> m_seq { 0 };      // 偶数 = 稳定，奇数 = 正在写
public:
    void write_lock()   { m_seq.fetch_add(1, MemoryOrder::acq_rel); }  // 变奇
    void write_unlock() { m_seq.fetch_add(1, MemoryOrder::release); }  // 变偶

    u32 read_begin() const {
        u32 s;
        while ((s = m_seq.load(MemoryOrder::acquire)) & 1) cpu_relax();
        return s;
    }
    bool read_retry(u32 s) const {
        atomic_thread_fence(MemoryOrder::acquire);
        return m_seq.load(MemoryOrder::relaxed) != s;
    }
};
// 用法
u32 s; Data copy;
do { s = lock.read_begin(); copy = shared_data; } while (lock.read_retry(s));
```
**读者零写入、零原子 RMW** ⇒ 多个读者完全并行，无 cacheline 弹跳。
**限制**：
* 读取过程中数据可能不一致（读到一半被改），所以**读到的数据只能是
  "拷贝出来后再检查"**，不能在读的过程中根据它做决策
  （比如不能跟指针 —— 那个指针可能已经失效 → 崩）。
* 所以 `SeqLock` 只适合**保护值类型/POD**，不适合保护包含指针的结构。
* 写者多了会让读者反复重试 → 只适用于读 >>> 写。

> **Linux 用它保护 `jiffies`、`timekeeper`（系统时间）、
> 网络统计计数器。** 你的内核的时间子系统应该用它。

### 2.4 `RwLock` 的实现陷阱

朴素实现（一个计数 + 一个写标志）会让**写者饿死**（读者源源不断）。
正解：加一个"写者等待中"标志，新读者看到它就排队。
或者用 ticket 风格（读者和写者共用一个 ticket 序列）。
> 建议：**第一版用 `Mutex`（读写都独占）**，
> 测出读争抢是瓶颈后再上 `RwLock`。
> `RwLock` 的读锁本身要一次原子 RMW（~20–40 周期），
> 如果临界区只有 10 周期，**`RwLock` 比 `Mutex` 还慢**。
> 这是一个非常常见的误用。

---

## 3. 无锁队列

### 3.1 SPSC：阶段 12 已经做了（最快，强烈推荐优先用）

### 3.2 MPSC（多生产者单消费者）：比 MPMC 简单得多

**侵入式 Treiber 栈 + 反转**（这是最实用的 MPSC 方案）：
```cpp
class MpscQueue {
    Atomic<Node*> m_head { nullptr };     // 生产者 push（栈顶）
    Node* m_consumer_local = nullptr;     // 消费者私有的反转后链表
public:
    void push(Node* n) {                  // 多生产者，无锁，O(1)
        Node* old = m_head.load(MemoryOrder::relaxed);
        do { n->next = old; }
        while (!m_head.compare_exchange_weak(old, n,
                   MemoryOrder::release, MemoryOrder::relaxed));
    }
    Node* pop() {                         // 单消费者
        if (!m_consumer_local) {
            // 一次把整个栈摘下来（原子 exchange），然后反转成 FIFO 顺序
            Node* all = m_head.exchange(nullptr, MemoryOrder::acquire);
            while (all) { Node* nx = all->next; all->next = m_consumer_local;
                          m_consumer_local = all; all = nx; }
        }
        Node* r = m_consumer_local;
        if (r) m_consumer_local = r->next;
        return r;
    }
};
```
**优点**：
* `push` 只要一次 CAS，无 ABA 问题（只 push 不 pop，节点不会被重用到栈里）。
* `pop` 用一次 `exchange` 批量摘走全部节点，**摊销成本极低**。
* **侵入式 ⇒ 没有内存回收问题**（节点的所有权明确转移给消费者）。
> **这是内核里最该用的无锁队列**（工作队列、软中断队列、日志队列）。
> 而且实现只有 20 行，容易验证。

### 3.3 MPMC：Vyukov 的有界队列（推荐）

无界 MPMC 队列（Michael-Scott 队列）需要解决 ABA + 内存回收，很难。
**有界** MPMC 队列用"序号 + 数组"可以做得又简单又快：

```cpp
template <typename T, size_t Capacity>   // Capacity 必须是 2 的幂
class MpmcQueue {
    struct Cell {
        Atomic<size_t> sequence;
        T data;
    };
    alignas(AKN_CACHELINE_SIZE) Cell m_buffer[Capacity];
    alignas(AKN_CACHELINE_SIZE) Atomic<size_t> m_enqueue_pos { 0 };
    alignas(AKN_CACHELINE_SIZE) Atomic<size_t> m_dequeue_pos { 0 };
    // 初始化：m_buffer[i].sequence = i

public:
    bool try_push(T&& v) {
        size_t pos = m_enqueue_pos.load(MemoryOrder::relaxed);
        for (;;) {
            Cell& c = m_buffer[pos & (Capacity - 1)];
            const size_t seq = c.sequence.load(MemoryOrder::acquire);
            const intptr_t diff = intptr_t(seq) - intptr_t(pos);
            if (diff == 0) {               // 这个格子空着且轮到它
                if (m_enqueue_pos.compare_exchange_weak(pos, pos + 1,
                        MemoryOrder::relaxed, MemoryOrder::relaxed))
                    break;                 // 抢到了格子
            } else if (diff < 0) {
                return false;              // 队列满
            } else {
                pos = m_enqueue_pos.load(MemoryOrder::relaxed);   // 别人先抢了，重读
            }
        }
        Cell& c = m_buffer[pos & (Capacity - 1)];
        new (&c.data) T(move(v));
        c.sequence.store(pos + 1, MemoryOrder::release);   // ★ 发布给消费者
        return true;
    }
    bool try_pop(T& out);    // 对称实现，sequence 存 pos + Capacity
};
```
**为什么它好**：
* 每个格子有自己的序号 ⇒ **没有 ABA 问题**（序号单调递增）。
* **没有内存回收问题**（数组是静态的，节点不分配不释放）。
* 只有一次对 `m_enqueue_pos` 的 CAS（抢格子），数据写入在 CAS 之外
  ⇒ 临界路径极短。
* 实测吞吐接近 SPSC 的 1/3～1/2，远好于 Michael-Scott 队列。

> **这是 Dmitry Vyukov 的 "Bounded MPMC queue"**，被广泛使用
> （Rust 的 `crossbeam::ArrayQueue`、Boost.Lockfree 的 `spsc_queue` 的 MPMC 版）。
> **如果你需要 MPMC，就用这个，不要自己发明。**

---

## 4. 内存回收：无锁编程真正的难点

### 问题陈述

```cpp
// 无锁链表的 pop
Node* head = m_head.load();
// ← 另一个线程在这里 pop 了 head 并 delete 了它
Node* next = head->next;    // use-after-free！
```
无锁结构的读者**没有锁**，所以你不知道何时可以安全释放一个节点。
这是四个方案的来源：

### 方案 1：引用计数（最简单，最慢）
每个节点一个原子计数。读者先 `ref()` 再访问。
**问题**：从"读到指针"到"ref 成功"之间仍有窗口（和阶段 6 的
`WeakPtr::lock()` 同一个问题）。需要双字 CAS（指针 + 计数一起换）
或者 split reference counting。**复杂且慢**（每次读两次原子 RMW）。

### 方案 2：Hazard Pointer（精确，开销中等）
每个线程有几个"危险指针"槽，公开声明"我正在用这个地址"。
```
读者:  hp[0] = ptr;  smp_mb();  if (m_head.load() != ptr) retry;  用 ptr
回收者: 把节点放进自己的 retire list；
        定期扫描所有线程的 hazard pointer，不在里面的才真的 delete
```
* **优点**：内存上界确定（最多 N_threads × K 个节点被延迟）。
* **缺点**：每次读要一次 store + 一次全屏障（~30 周期）；
  回收要扫描 O(线程数 × K)。
* folly 有工业级实现 `folly/synchronization/Hazptr.h`。C++26 要标准化。

### 方案 3：Epoch-Based Reclamation（EBR）★ 推荐
全局一个 epoch 计数器。每个线程进入临界区时记录当前 epoch。
```
全局: Atomic<u64> g_epoch
每线程: Atomic<u64> local_epoch (0 = 不在临界区)

读者: local_epoch = g_epoch.load();  ... 访问 ...  local_epoch = 0;
回收者: 把节点挂到 retire_list[g_epoch % 3]；
        如果所有活跃线程的 local_epoch >= g_epoch，则 g_epoch++，
        并释放 retire_list[(g_epoch - 2) % 3]（两代之前的，一定安全）
```
* **优点**：读者端只有一次 store（甚至可以是 relaxed + fence）⇒ **极快**。
* **缺点**：一个线程在临界区里被抢占/阻塞，会让**所有**回收停滞
  ⇒ 内存无上界。内核里必须配合"临界区内禁止睡眠"的约束。
* Rust 的 `crossbeam-epoch` 是最好的参考实现。

### 方案 4：RCU（Read-Copy-Update）★ 内核的正解
EBR 的内核特化版。关键洞见：**在内核里，"所有 CPU 都经历过一次
上下文切换"就等价于"所有读者临界区都结束了"**（因为读者临界区内禁止睡眠）。
```
读者: rcu_read_lock();   // 在不可抢占内核里：这是一个空操作！
      p = rcu_dereference(ptr);  用 p
      rcu_read_unlock(); // 空操作
写者: 新建副本，修改，rcu_assign_pointer(ptr, new);
      synchronize_rcu();   // 等所有 CPU 过一次调度点
      free(old);
```
* **读者端成本literally 为零**（在不可抢占配置下）。这是无可匹敌的。
* 写者端很贵（`synchronize_rcu` 要等几毫秒），所以只适合读 >>>> 写。
* **你的内核如果是不可抢占的（或者有明确的抢占点），
  RCU 是最该实现的方案**：读者零成本，实现只需要
  "每 CPU 的调度计数 + 回调队列"。

> **建议路线**：
> ① 先用**分片 + 自旋锁**，不要无锁。
> ② 真的需要无锁时，优先选**不需要回收**的结构：
>    侵入式 MPSC 队列、Vyukov 有界 MPMC 队列、SPSC 队列。
> ③ 需要无锁**链表/树/哈希表**（这才真正需要回收）时，实现 **RCU**
>    （内核环境下最简单且最快）。
> ④ 用户态库里才考虑 Hazard Pointer / EBR。

---

## 5. 验收标准

- [ ] `Atomic<T>`：
      ① `static_assert(Atomic<u64>::is_always_lock_free)`；
      ② `static_assert(sizeof(Atomic<u64>) == 8 && alignof(Atomic<u64>) == 8)`；
      ③ **内存序 litmus test 套件**（见练习 1），在 aarch64（qemu 亦可）上
         验证 relaxed 版本能复现违例、acquire/release 版本不能。
- [ ] 锁的正确性：每种锁用"N 线程 × M 次递增非原子计数器"测，
      TSAN 干净且结果精确。
- [ ] 锁的公平性：`SpinLock` vs `TicketSpinLock`，
      8 线程各抢 10^5 次，统计**每个线程获得锁的次数分布**。
      Ticket 应该接近均匀，普通自旋锁应该严重倾斜。
- [ ] 锁的扩展性：在 1/2/4/8/16 线程下测吞吐，
      画 `SpinLock` / `TicketSpinLock` / `McsLock` 三条曲线。
      预期：低线程数下 `SpinLock` 最快，高线程数下 `McsLock` 最快，
      `TicketSpinLock` 在高线程数下因 cacheline 弹跳而下降。
      **这张图是本章最有价值的产出。**
- [ ] `SeqLock`：读者 7 线程 + 写者 1 线程，验证读者永远拿到
      **一致的快照**（用一个有 8 个字段、字段间有约束的结构体，
      比如 `sum == a+b+c`，读到不一致就失败）。TSAN 下需要
      标注 suppression（SeqLock 的乐观读在 TSAN 看来是 race，
      这是 TSAN 的已知限制 —— 要理解为什么，并在文档里写明）。
- [ ] `MpscQueue`：16 生产者 + 1 消费者传 10^8 个带序号的元素，
      验证 ① 无丢失；② 同一生产者的元素保持相对顺序；③ TSAN 干净。
- [ ] `MpmcQueue`：8 生产者 + 8 消费者传 10^8 个元素，
      验证无丢失无重复；吞吐 ≥ 20 M ops/s。
      和"`SpinLock` + `CircularQueue`"的加锁版本对比
      —— **如果加锁版本不慢，就不要用无锁版本**。
- [ ] 如果实现了 RCU/EBR：一个无锁链表，
      8 个读者持续遍历 + 2 个写者持续插入删除，
      运行 10 分钟，ASAN 下无 use-after-free，
      且延迟释放的节点数有上界（打印统计）。

## 参考源码

| 内容 | 位置 |
|---|---|
| 自旋锁 | 本仓库 `SpinLock.h`；`folly/MicroSpinLock.h`、`folly/SpinLock.h` |
| MCS / qspinlock ★ | Linux `kernel/locking/qspinlock.c` + `mcs_spinlock.h`；原论文 Mellor-Crummey & Scott (1991) |
| SeqLock | Linux `include/linux/seqlock.h`；`folly/synchronization/Rcu.h` 附近 |
| Vyukov MPMC ★ 必读 | https://www.1024cores.net/home/lock-free-algorithms/queues/bounded-mpmc-queue （原文 + 代码，100 行）；Rust `crossbeam-queue/src/array_queue.rs` |
| 侵入式 MPSC | Vyukov 的 "Intrusive MPSC node-based queue"（同一站点）；Linux 的 `llist`（`include/linux/llist.h`）|
| Hazard Pointer | `folly/synchronization/Hazptr.h`；论文 Michael (2004) |
| Epoch-based ★ | Rust `crossbeam-epoch`（代码和文档都极好）；论文 Fraser (2004) |
| RCU ★ | Paul McKenney, "Is Parallel Programming Hard, And, If So, What Can You Do About It?"（免费电子书，RCU 一章是权威讲解）；Linux `kernel/rcu/` |
| 内存模型 | Herb Sutter "atomic<> Weapons" (C++ and Beyond 2012，两个半小时，是内存序最好的讲解)；Preshing 的博客系列 |
| Model checker | CDSChecker、GenMC、`herd7`（在线的 litmus test 工具）|
| 1024cores.net | Dmitry Vyukov 的站点，无锁算法的宝库 |

## 练习

1. **内存序 litmus test 套件**（本章最重要的练习）。
   实现下面这些测试，每个跑 10^8 次，在 x86-64 和 aarch64 上各跑一遍：
   | 名字 | 测什么 |
   |---|---|
   | Message Passing | `data=1; flag.store(1,rel)` / `flag.load(acq); assert(data==1)` |
   | Store Buffering (SB) | 两线程交叉 store/load，relaxed 下两边都读到 0 |
   | Load Buffering (LB) | relaxed 下 ARM 可以重排 |
   | IRIW | 四线程独立读写，seq_cst 才能保证全局一致顺序 |
   | Dekker | 互斥算法，需要 seq_cst |
   把结果做成一张表：
   "哪种内存序在哪个架构上能复现违例"。
   **这张表会让你对内存模型的理解从"背规则"变成"知道为什么"。**
   x86 的 TSO 让 SB 之外的大部分都测不出来 —— 这正是
   "在 x86 上测不出内存序 bug"的证据。

2. 实现三种自旋锁（简单 / ticket / MCS），做扩展性曲线实验。
   用 `perf c2c record` 在 ticket lock 上看到 `m_now_serving` 的 cacheline 弹跳。

3. 实现 `SeqLock`，保护一个 `struct { u64 a, b, c, sum; }`（约束 `sum==a+b+c`）。
   然后**故意去掉 `read_retry` 里的 fence**，看能否复现读到不一致快照。
   （x86 上可能复现不了 —— 再用 aarch64 试。）

4. 实现侵入式 MPSC 队列，用它写一个"内核日志"：16 个线程并发打日志，
   1 个线程消费并输出。验证无丢失、每个线程的日志顺序正确。
   和"`SpinLock` + `Vector`"的版本对比吞吐。

5. 实现 Vyukov MPMC 队列。然后实现"`SpinLock` + `CircularQueue`"的版本。
   在 1/2/4/8/16 线程下对比。
   **你很可能会发现：在 ≤ 4 线程时加锁版本更快**（因为无锁版本的
   CAS 重试和 cacheline 竞争）。**这个发现本身就是本章最重要的教训。**

6. （硬核）实现最简单的 RCU：
   * `rcu_read_lock/unlock` 在不可抢占内核里是空操作（或只是一个
     `local_epoch` 的 store）。
   * `synchronize_rcu()` = 在每个 CPU 上排一个"过一次调度点"的请求，
     等全部完成。
   * `call_rcu(node, free_fn)` = 挂到当前 grace period 的回调队列。
   用它保护一个"路由表"（`HashMap` 的指针），
   8 个读者持续查询 + 1 个写者每秒替换整张表。
   测量读者的吞吐 —— 和 `RwLock` 版本对比，预期快 5–20 倍。

7. （设计题）你的内核需要一个"每 CPU 计数器"（统计系统调用次数）。
   在 ① 一个 `Atomic<u64>`；② 每 CPU 一个 `u64` + 读时求和；
   ③ 每 CPU 一个 `Atomic<u64>` + 分片
   之间选择。分析在"写极多、读极少"的负载下各自的成本
   （提示：① 在 16 核下会因为 cacheline 争抢慢 100 倍以上）。
   然后实现 ②，并处理"读的时候别人在写"的问题
   （提示：计数器的求和不需要精确一致 —— 想清楚为什么这是可以接受的）。
