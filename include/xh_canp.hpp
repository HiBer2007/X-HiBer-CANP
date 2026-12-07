/**
 * @file    xh_canp.hpp
 * @brief   X-HiBer-CANP 的权威接口（C++）。
 *
 * 这是**默认接口**：用户与其余 X-HiBer 库都直接用这里的类。
 * `xh_canp.h` 里的 C 函数是浅封装兼容层，转调这些类。
 *
 * 约定：无虚函数、无异常、无 RTTI、无动态分配；包类型句柄内嵌在对象里。
 */
#ifndef XH_CANP_HPP
#define XH_CANP_HPP

#include "xh_canp.h"

namespace XH {
namespace CANP {
/** @brief 当前默认 API 版本；将来加 v2 时把 inline 从 v1 换成 v2 即可切换默认版本。 */
inline namespace v1 {

/**
 * @brief 外部 C++ 传输层：用成员函数/捕获式回调给 CANP 供帧，无需经过 X-HiBer-CAN。
 *
 * 用法：
 * @code
 * XH::CANP::Transport tr;
 * tr.Bind(&my_driver, &MyDriver::SendFrame, &MyDriver::RecvFrame);
 * XH_CANP_Config cfg = { ... };
 * cfg.transport = tr.Raw();
 * XH::CANP::Core::Init(&cfg);
 * @endcode
 */
class Transport {
 public:
  template <typename TCtx>
  void Bind(TCtx *ctx, XH_Status (*send)(TCtx *, const uint8_t *, uint8_t),
            uint32_t (*recv)(TCtx *, uint8_t *, uint8_t *)) {
    raw_.ctx = static_cast<void *>(ctx);
    raw_.send = reinterpret_cast<XH_Status (*)(void *, const uint8_t *, uint8_t)>(send);
    raw_.recv = reinterpret_cast<uint32_t (*)(void *, uint8_t *, uint8_t *)>(recv);
  }

  /** @brief 直接填函数指针（C 风格）。 */
  void BindRaw(void *ctx, XH_Status (*send)(void *, const uint8_t *, uint8_t),
               uint32_t (*recv)(void *, uint8_t *, uint8_t *)) {
    raw_.ctx = ctx;
    raw_.send = send;
    raw_.recv = recv;
  }

  const XH_CANP_Transport *Raw() const { return &raw_; }

 private:
  XH_CANP_Transport raw_ = {nullptr, nullptr, nullptr};
};

/** @brief 包层全局（初始化、启动、泵、统计）。 */
class Core {
 public:
  static XH_Status Init(const XH_CANP_Config *cfg);
  static XH_Status Start();
  /** @brief 线程里周期调用：取帧、重组、补发、推进发送。 */
  static void Poll();
  static XH_Status Stats(XH_CANP_Stats *out);
};

/** @brief 一种包类型（独立序号空间与重组状态）。 */
class Type {
 public:
  Type() = default;
  explicit Type(void *handle) : handle_(handle) {}

  /** @brief 注册包类型；cfg 可为 nullptr 用默认，ns 用于调试与查找。 */
  static XH_Status Register(const char *ns, uint8_t type_id, const XH_CANP_TypeCfg *cfg, Type *out);

  /** @brief 发送一个包（自动分片、重传、序号管理）。 */
  XH_Status Send(const void *data, uint16_t len, uint32_t timeout_ms = 0u);

  /** @brief 取出一个已完整重组的包，返回长度；无包返回 0。 */
  uint16_t Receive(void *buf, uint16_t cap);

  void *Handle() const { return handle_; }
  explicit operator bool() const { return handle_ != nullptr; }

 private:
  void *handle_ = nullptr;
};

}  // namespace v1
}  // namespace CANP
}  // namespace XH

#endif /* XH_CANP_HPP */
