//
// Created by jacob on 2025/9/12.
//

#ifndef AKN_AMATHUTILS_H_
#define AKN_AMATHUTILS_H_

#include <type_traits>

namespace akn{

/*
 * ---- 线程安全 ----
 * 本文件里的函数全部是**纯函数**: 只依赖参数、不读写任何全局/静态状态、
 * 不分配内存。因此它们天生可重入(reentrant)、可从任意多个线程并发调用，
 * 也可以在信号处理函数里调用。无需任何同步。
 *
 * 之所以值得写下来: 很多"数学工具"在实现里偷偷放了 static 的查表缓存
 * （比如惰性初始化的 sin 表），那样就不再是纯函数了。本文件刻意不这么做。
 *
 * ---- 前置条件（调用者负责）----
 *   * b != 0。整数除零是未定义行为，不是"返回 0"。
 *   * 不要用 (a = 类型最小值, b = -1) 调用: a / b 会溢出，
 *     带符号整数溢出同样是未定义行为（x86 上实际会触发 #DE 硬件异常）。
 * 这两条都刻意不加运行期检查: 本文件要能用在无异常、无 assert 的
 * freestanding 环境里，且这类检查会出现在最内层循环中。
 */

/**
 *
 * 向下取整除法：向下取整
 *
 * C/C++ 的 `/` 对负数是**向零截断**的: -7 / 3 == -2。
 * 这里要的是数学上的向下取整(floor): -7 / 3 == -3。
 * 做法是先截断除，再看余数和除数是否异号 —— 异号说明真实商是负的
 * 小数，截断把它抬高了 1，补回去即可。
 *
 * 为什么不写成 `std::floor(double(a)/b)`:
 *   1. 64 位整数超过 double 的 53 位尾数后会丢精度，给出错误答案。
 *   2. 浮点除法 + 取整比两条整数指令慢一个数量级。
 *   3. freestanding 下没有 libm。
 */
template <typename Int>
constexpr Int floor_div(Int a, Int b) noexcept {
  static_assert(std::is_integral<Int>::value,
                "floor_div 只对整数类型有意义");
  const Int q = a / b;
  const Int r = a % b;
  // 对无符号类型，r 和 b 永远同号，下面的分支会被编译器整段消掉。
  if ((r != 0) && ((r > Int(0)) != (b > Int(0)))) {
    return q - Int(1);
  }
  return q;
}

/**
 * 向下取模:模一定非负, 如 -7%3 = 2
 *
 * 严格来说是"结果与除数同号"（b 为负时结果为非正），这正是数学上的
 * 模运算，也是 Python 的 % 语义。常用于环形缓冲区下标、瓦片地图坐标、
 * 角度归一化这些"下标可能为负"的场景。
 */
template <typename Int>
constexpr Int floor_mod(Int a, Int b) noexcept {
  static_assert(std::is_integral<Int>::value,
                "floor_mod 只对整数类型有意义");
  return static_cast<Int>(a - b * floor_div(a, b));
}

}
#endif // AKN_LIBS__AMATHUTILS_H_
