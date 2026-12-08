/**
 * @file    xh_canp_frame.h
 * @brief   X-HiBer-CANP 的线上帧格式与纯函数工具（不含 HAL / RTOS 依赖）。
 *
 * 每个 CAN 帧载荷 7 字节（TAG 编址模式下信道号占用 1 字节，故统一按 7 字节设计）：
 *
 *   byte0: type_id(6b) | SOS(1b) | LAST(1b)
 *   byte1: seq(8b)              整包序号（滚动）
 *   byte2: frag_idx(6b) | src_tag(2b)
 *          frag_idx 0..63；src_tag 为发送方标签 0..3（协议 v3 起）
 *   byte3: total_m1(8b)         包长 - 1（由此可精确还原长度与分片数）
 *   byte4..6: 数据（每帧 3 字节）
 *
 * 因此单包最大 64 分片 × 3 字节 = 192 字节。
 * 控制帧使用保留类型 63，byte1 为命令字（REQ/NACK），byte2..6 为参数。
 *
 * src_tag（发送方标签）：同一信道上多个节点向同一目标发包时，接收端按
 * (type_id, seq, src_tag) 区分重组流，避免不同发送方的分片互相穿插。
 * frag_idx 本来就只用 6 位（0..63），标签复用该字节的高 2 位，不占载荷。
 * 标签取值 0..3，由各节点配置指定，同一目标前必须互不相同。
 * 协议 v2 及更早的帧高 2 位恒 0（等效标签 0）；v3 接收端通过 CFG 版本协商
 * 拒绝与旧版本互通，不会出现混跑重组错误。
 */
#ifndef XH_CANP_FRAME_H
#define XH_CANP_FRAME_H

#include "xh_def.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum XH_CANP_FrameConst : uint32_t {
  XH_CANP_FRAME_BYTES = 7,      /**< 每帧载荷字节数 */
  XH_CANP_HEADER_BYTES = 4,     /**< 头长度 */
  XH_CANP_DATA_BYTES = 3,       /**< 每帧数据字节数 */
  XH_CANP_MAX_FRAGS = 64,       /**< 最大分片数 */
  XH_CANP_MAX_PACKET = 192,     /**< 最大包长 = 64 × 3 */
  XH_CANP_CONTROL_TYPE = 63,    /**< 保留给控制帧的类型号 */
  XH_CANP_DATA_TYPE_MAX = 62    /**< 可用数据类型号 0..62 */
} XH_CANP_FrameConst;

/** @brief 控制帧命令。 */
typedef enum XH_CANP_Cmd : uint8_t {
  XH_CANP_CMD_REQ = 1,  /**< 请求补发指定分片 */
  XH_CANP_CMD_NAK = 2,  /**< 整包不可用（缓存已淘汰） */
  XH_CANP_CMD_CFG = 3   /**< 能力声明：RX 突发窗口/最大包长/版本 */
} XH_CANP_Cmd;

/** @brief 解析后的帧头。 */
typedef struct XH_CANP_Header {
  uint8_t type_id;
  uint8_t seq;
  uint8_t frag_idx;  /**< 分片下标 0..63（byte2 低 6 位） */
  uint8_t src_tag;   /**< 发送方标签 0..3（byte2 高 2 位） */
  uint8_t total_m1;   /**< 包长 - 1 */
  uint16_t total_len; /**< = total_m1 + 1 */
  bool start; /**< 是否整包首片 */
  bool last;  /**< 是否整包末片 */
} XH_CANP_Header;

/** @brief 分片数量：包长 → 分片数（0 长度返回 0）。 */
static inline uint32_t XH_CANP_FragCount(uint32_t len)
{
  if (len == 0u) {
    return 0u;
  }
  return (len + XH_CANP_DATA_BYTES - 1u) / XH_CANP_DATA_BYTES;
}

/** @brief 第 index 片的数据长度（最后一片可能不足）。 */
static inline uint32_t XH_CANP_FragLen(uint32_t total_len, uint32_t index)
{
  const uint32_t frags = XH_CANP_FragCount(total_len);
  if (index >= frags) {
    return 0u;
  }
  if (index + 1u < frags) {
    return XH_CANP_DATA_BYTES;
  }
  return total_len - (index * XH_CANP_DATA_BYTES);
}

/** @brief 由序号与分片信息组帧头到 7 字节缓冲。src_tag 为发送方标签 0..3。 */
static inline void XH_CANP_BuildFrame(uint8_t *out7,
                                      uint8_t type_id,
                                      uint8_t seq,
                                      uint8_t frag_idx,
                                      uint8_t total_m1,
                                      bool start,
                                      bool last,
                                      uint8_t src_tag)
{
  out7[0] = (uint8_t)((type_id & 0x3Fu) | (start ? 0x40u : 0u) | (last ? 0x80u : 0u));
  out7[1] = seq;
  out7[2] = (uint8_t)((frag_idx & 0x3Fu) | ((src_tag & 0x03u) << 6));
  out7[3] = total_m1;
}

/** @brief 解析 7 字节帧。返回 false 表示长度或格式不合法。 */
static inline bool XH_CANP_ParseFrame(const uint8_t *in7, uint8_t len, XH_CANP_Header *out)
{
  if ((in7 == nullptr) || (out == nullptr) || (len < XH_CANP_FRAME_BYTES)) {
    return false;
  }
  out->type_id = (uint8_t)(in7[0] & 0x3Fu);
  out->start = (in7[0] & 0x40u) != 0u;
  out->last = (in7[0] & 0x80u) != 0u;
  out->seq = in7[1];
  out->frag_idx = (uint8_t)(in7[2] & 0x3Fu);
  out->src_tag = (uint8_t)((in7[2] >> 6) & 0x03u);
  out->total_m1 = in7[3];
  out->total_len = (uint16_t)(out->total_m1) + 1u;
  if (out->total_len > XH_CANP_MAX_PACKET) {
    return false;
  }
  if (out->frag_idx >= XH_CANP_FragCount(out->total_len)) {
    return false;
  }
  return true;
}

/** @brief 位图操作：置位/查询/是否全满。 */
static inline void XH_CANP_BitmapSet(uint64_t *bitmap, uint32_t index)
{
  if ((bitmap != nullptr) && (index < 64u)) {
    *bitmap |= (1ull << index);
  }
}

static inline bool XH_CANP_BitmapTest(uint64_t bitmap, uint32_t index)
{
  return (index < 64u) && ((bitmap & (1ull << index)) != 0u);
}

/** @brief 前 count 位是否全部置位。 */
static inline bool XH_CANP_BitmapFull(uint64_t bitmap, uint32_t count)
{
  if (count == 0u) {
    return false;
  }
  if (count >= 64u) {
    return bitmap == ~0ull;
  }
  return (bitmap & ((1ull << count) - 1ull)) == ((1ull << count) - 1ull);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* XH_CANP_FRAME_H */
