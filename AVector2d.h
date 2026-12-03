//
// Created by jacob on 2025/5/26.
//

#ifndef AKN_VECTOR2D_H_
#define AKN_VECTOR2D_H_

#include <cmath>
#include <iostream>
#include <string>
namespace akn{

/*
 * akn::Vector2d - 二维浮点向量。
 *
 * ---- 线程安全 ----
 * 这是一个纯值类型(value type)，没有任何共享状态、没有内部缓存。
 * 规则和内置类型 `float` 完全一样:
 *   * 多个线程同时**读**同一个 Vector2d: 安全。
 *   * 一个线程写、另一个线程读同一个 Vector2d: 数据竞争，未定义行为。
 *     注意 x 和 y 是两个独立的 float，哪怕用 operator= 整体赋值，
 *     也**不是**原子的 —— 读者可能看到"新的 x + 旧的 y"这种撕裂状态。
 *     需要共享可变的向量时，请用锁（见 SpinLock.h）或
 *     std::atomic<Vector2d>（本类型是 trivially copyable 且只有 8 字节，
 *     在 x86-64 上 atomic<Vector2d> 是 lock-free 的）保护它。
 *   * 所有成员函数都是可重入(reentrant)的，没有 static 局部变量。
 *   * print()/println() 写 std::cout: std::cout 本身是线程安全的（不会
 *     损坏流状态），但多个线程的输出会**交错**。要整行原子输出，
 *     请先用 to_Str() 拼好字符串再一次性输出。
 */
class Vector2d{

 public:
  constexpr Vector2d():x(0.0), y(0.0){};
  constexpr Vector2d(float x, float y):x(x), y(y){}
  constexpr Vector2d(int x, int y):x(static_cast<float>(x)), y(static_cast<float>(y)){}
  ~Vector2d() = default;
  Vector2d(const Vector2d&) = default;
  Vector2d(Vector2d&&) noexcept = default;
  Vector2d& operator=(const Vector2d&) = default;
  Vector2d& operator=(Vector2d&&) noexcept = default;

  // Add
  [[nodiscard]] constexpr Vector2d operator+(const Vector2d& _vec2) const noexcept{
    return {x+_vec2.x, y+_vec2.y};
  }

  constexpr Vector2d& operator+=(const Vector2d& _vec2) noexcept{
    x += _vec2.x; y += _vec2.y; return *this;
  }

  // Minus
  [[nodiscard]] constexpr Vector2d operator-(const Vector2d& rhs) const noexcept {
    return {x - rhs.x, y - rhs.y};
  }
  constexpr Vector2d& operator-=(const Vector2d& rhs) noexcept {
    x -= rhs.x;  y -= rhs.y;  return *this;
  }
  [[nodiscard]] constexpr Vector2d operator-() const noexcept { return {-x, -y}; }

  // Scalar Product
  [[nodiscard]] constexpr Vector2d operator*(float k) const noexcept {
    return {x * k, y * k};
  }
  constexpr Vector2d& operator*=(float k) noexcept {
    x *= k;  y *= k;  return *this;
  }

  friend constexpr Vector2d operator*(float k, const Vector2d& v) noexcept {
    return {v.x * k, v.y * k};
  }

  // Scalar Div
  [[nodiscard]] constexpr Vector2d operator/(float k) const noexcept {
    return {x / k, y / k};
  }
  constexpr Vector2d& operator/=(float k) noexcept {
    x /= k;  y /= k;  return *this;
  }

  // Length
  [[nodiscard]] constexpr float length2() const noexcept {
    return x * x + y * y;
  }

  [[nodiscard]] float length() const noexcept {
    return std::sqrt(length2());
  }

  // Distance
  [[nodiscard]] static constexpr float distance2(const Vector2d& a,
                                                 const Vector2d& b) noexcept {
    return (a - b).length2();
  }
  [[nodiscard]] static float distance(const Vector2d& a,
                                                const Vector2d& b) noexcept {
    using std::sqrt;
    return sqrt(distance2(a, b));
  }

  // !=, ==, equals
  [[nodiscard]] constexpr bool equals(const Vector2d& rhs,
                                      float eps = kEpsilon) const noexcept {
    return distance2(*this, rhs) <= eps * eps;
  }
  friend constexpr bool operator==(const Vector2d& lhs,
                                   const Vector2d& rhs) noexcept {
    return lhs.equals(rhs);
  }
  friend constexpr bool operator!=(const Vector2d& lhs,
                                   const Vector2d& rhs) noexcept {
    return !(lhs == rhs);
  }

  // Normalization
  [[nodiscard]] Vector2d normalized() const noexcept {
    float len = length();
    return len > kEpsilon ? (*this / len) : *this;
  }

  constexpr void set(float newX, float newY) noexcept {x = newX; y = newY;}

  void print() const { std::cout << "(" << x << ", " << y << ")";}
  void println() const { std::cout << "(" << x << ", " << y << ")\n";}



public:
  float x;
  float y;
private:
  static constexpr float kEpsilon = 1e-6f;
};

/*
 * 常量。
 *
 * 必须是 `inline constexpr` 而不是原来的 `static inline const`:
 *   * `static` 在命名空间作用域给的是**内部链接**，于是每个 .cpp 都会拿到
 *     一份自己的 Zero/UnitX/UnitY。地址互不相等（`&akn::Zero` 在不同 TU
 *     里是不同的值），而且违反 ODR 直觉；`inline` 在这里是被 `static`
 *     抵消掉的，等于没写。
 *   * `const` 而非 `constexpr` 时，编译器**允许**（虽然这里实际不会）走
 *     动态初始化。一旦走动态初始化，就会引入静态初始化顺序问题 ——
 *     在多线程程序里，如果有别的全局对象的构造函数在另一个线程里读它，
 *     可能读到尚未构造完成的值。
 *   * `inline constexpr` 同时解决两件事: 全程序唯一的一份实体(C++17
 *     起 constexpr 变量在命名空间作用域隐含 inline 亦可，这里显式写出)，
 *     且保证常量初始化(constant initialization)——值在编译期就躺在
 *     .rodata 里，没有任何运行期初始化动作，因此天然多线程安全。
 */
inline constexpr Vector2d Zero  {0.0f, 0.0f};
inline constexpr Vector2d UnitX {1.0f, 0.0f};
inline constexpr Vector2d UnitY {0.0f, 1.0f};

//todo: 改为使用format, 注意std::format是20的
[[nodiscard]] inline std::string to_Str(const Vector2d& vec) {
  return std::string("(") + std::to_string(vec.x) + ", " + std::to_string(vec.y) + ")";
}

}



#endif
