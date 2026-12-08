/**
 * @file    xh_canp_core.h
 * @brief   X-HiBer-CANP 的重组核心（纯逻辑，不依赖 CAN/RTOS，可主机测试）。
 *
 * 只负责"分片 → 整包"这一层：
 *   - 按 (类型, 序号, 发送方标签) 维护重组槽，分片位图允许乱序到达；
 *     同一信道上多个发送方的分片不会互相穿插；
 *   - 缺片超时后生成 REQ 控制帧（调用方负责发出去，REQ 携带原始发送方标签）；
 *   - 完整包进入每类型的完成队列，由上层取走。
 *
 * 发送侧分片与重传缓存由模块层实现，本文件不涉及。
 */
#ifndef XH_CANP_CORE_H
#define XH_CANP_CORE_H

#include "xh_canp_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum XH_CANP_CoreConst : uint32_t {
  XH_CANP_CORE_MAX_TYPES = 4,     /**< 类型数上限 */
  XH_CANP_CORE_MAX_SLOTS = 4,     /**< 每类型并发重组槽 */
  XH_CANP_CORE_QUEUE_LEN = 4,     /**< 每类型完成队列深度 */
  XH_CANP_CORE_REQ_TIMEOUT_MS = 20, /**< 缺片多久后请求补发 */
  XH_CANP_CORE_MAX_REQ_PER_SLOT = 6 /**< 同一槽最多请求补发几次，之后放弃 */
} XH_CANP_CoreConst;

/** @brief 一个重组槽（同 (seq, src_tag) 复用）。 */
typedef struct XH_CANP_Slot {
  bool used;
  uint8_t seq;
  uint8_t src_tag;       /**< 发送方标签 0..3（协议 v3） */
  uint8_t total_m1;
  uint32_t received;   /**< 已收到的数据字节数（用于算整包长度） */
  uint64_t bitmap;     /**< 分片位图 */
  uint32_t last_ms;    /**< 最近一次收到分片的时间 */
  uint32_t req_ms;     /**< 最近一次发出补发请求的时间 */
  uint8_t req_count;   /**< 已发出的补发请求次数（上限后放弃该槽） */
  uint8_t data[XH_CANP_MAX_PACKET];
} XH_CANP_Slot;

/** @brief 每类型的重组与完成队列。 */
typedef struct XH_CANP_TypeState {
  uint8_t type_id;
  uint16_t max_size;
  uint8_t slot_count;
  XH_CANP_Slot slots[XH_CANP_CORE_MAX_SLOTS];
  struct {
    uint16_t len;
    uint8_t data[XH_CANP_MAX_PACKET];
  } queue[XH_CANP_CORE_QUEUE_LEN];
  uint8_t head;
  uint8_t tail;
  uint32_t dropped;
  uint32_t completed;
} XH_CANP_TypeState;

/** @brief 重组器实例（调用方提供存储）。 */
typedef struct XH_CANP_Core {
  XH_CANP_TypeState types[XH_CANP_CORE_MAX_TYPES];
  uint32_t type_count;
} XH_CANP_Core;

/** @brief 需要发帧时的回调（用于发送 REQ 控制帧）。 */
typedef void (*XH_CANP_EmitFn)(void *ctx, const uint8_t frame[XH_CANP_FRAME_BYTES]);

/** @brief 初始化重组器。 */
void XH_CANP_CoreInit(XH_CANP_Core *core);

/** @brief 注册类型；返回类型下标，失败返回 -1。 */
int32_t XH_CANP_CoreAddType(XH_CANP_Core *core, uint8_t type_id, uint16_t max_size, uint8_t slots);

/**
 * @brief 处理一帧。
 * @param frame 7 字节载荷
 * @param emit  需要补发时用它发出 REQ（可为 nullptr）
 * @return 是否被接受（类型未注册/格式非法返回 false）
 */
bool XH_CANP_CoreRx(XH_CANP_Core *core,
                    const uint8_t frame[XH_CANP_FRAME_BYTES],
                    uint32_t now_ms,
                    XH_CANP_EmitFn emit,
                    void *ctx);

/**
 * @brief 超时检查：对缺片的槽发 REQ，长时间不齐则丢弃槽。
 */
void XH_CANP_CoreTick(XH_CANP_Core *core,
                      uint32_t now_ms,
                      uint32_t give_up_ms,
                      XH_CANP_EmitFn emit,
                      void *ctx);

/** @brief 取走一个完整包；返回长度，0 表示没有。 */
uint16_t XH_CANP_CoreRead(XH_CANP_Core *core, uint8_t type_id, uint8_t *out, uint16_t cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* XH_CANP_CORE_H */
