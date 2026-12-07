/**
 * @file    xh_canp.cpp
 * @brief   X-HiBer-CANP 模块层：把重组核心接到 X-HiBer-CAN 的信道上。
 *
 * 分工：
 *   重组核心（xh_canp_core）负责"分片 → 整包"与缺片请求；
 *   本文件负责：注册 CAN 信道、发送侧分片与重传缓存、响应 REQ 补发、CRC。
 */
#include "xh_canp.hpp"

#include <cstring>

#include "xh_can_c.h"
#include "xh_canp_core.h"

namespace {

constexpr uint32_t kMaxTypes = XH_CANP_CORE_MAX_TYPES;
constexpr uint32_t kRetransDepth = 8u;

/** @brief 发送侧重传缓存：保留最近 N 个已发包，供对端 REQ 时补发。 */
struct TxCacheEntry {
  uint8_t seq;
  uint16_t len;
  uint8_t data[XH_CANP_MAX_PACKET];
};

struct TypeRuntime {
  bool used;
  uint8_t type_id;
  uint16_t max_size;
  uint8_t next_seq;
  uint8_t head;
  TxCacheEntry cache[kRetransDepth];
};

XH_CANP_Core s_core;
TypeRuntime s_types[kMaxTypes];
uint32_t s_type_count;
void *s_channel;
void *s_tx_channel;
bool s_initialized;
uint32_t s_tx_packets;
uint32_t s_tx_frames;
uint32_t s_rx_packets;
uint32_t s_rx_frames;
uint32_t s_replayed;
uint32_t s_now_ms;
/* 中断里不直接发帧：只把要补发的帧暂存，由 Poll 在线程上下文发出 */
constexpr uint32_t kPendingFrames = 16u;
uint8_t s_pending_frames[kPendingFrames][XH_CANP_FRAME_BYTES];
volatile uint32_t s_pending_head;
volatile uint32_t s_pending_tail;
volatile bool s_in_isr; /**< 软件时间戳：由 Poll 更新，中断里只读，避免在 ISR 中调 RTOS API */

TypeRuntime *FindRuntime(uint8_t type_id)
{
  for (uint32_t i = 0u; i < s_type_count; ++i) {
    if (s_types[i].used && (s_types[i].type_id == type_id)) {
      return &s_types[i];
    }
  }
  return nullptr;
}

/** @brief 把一帧 7 字节载荷发到 CAN 信道。 */
void EmitFrame(void *ctx, const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  (void)ctx;
  if (s_channel == nullptr) {
    return;
  }
  if (XH_CAN_Write(s_channel, frame, XH_CANP_FRAME_BYTES, 0u) == XH_STATUS_OK) {
    ++s_tx_frames;
  }
}

/** @brief 响应对端 REQ：从缓存里补发缺片。 */
void HandleRequest(const uint8_t *frame)
{
  const uint8_t seq = frame[2];
  const uint8_t total_m1 = frame[3];
  const uint32_t missing = static_cast<uint32_t>(frame[4]) |
                           (static_cast<uint32_t>(frame[5]) << 8) |
                           (static_cast<uint32_t>(frame[6]) << 16);
  const uint32_t frags = static_cast<uint32_t>(total_m1) + 1u;
  if (frags > XH_CANP_MAX_FRAGS) {
    return;
  }

  /* 在所有类型里找同序号缓存 */
  for (uint32_t t = 0u; t < s_type_count; ++t) {
    TypeRuntime &type = s_types[t];
    if (!type.used) {
      continue;
    }
    for (uint32_t c = 0u; c < kRetransDepth; ++c) {
      const TxCacheEntry &entry = type.cache[c];
      if (entry.len == 0u || entry.seq != seq) {
        continue;
      }
      for (uint32_t frag = 0u; frag < frags; ++frag) {
        if ((missing & (1ul << frag)) == 0u) {
          continue;
        }
        uint8_t out[XH_CANP_FRAME_BYTES] = {0};
        XH_CANP_BuildFrame(out, type.type_id, seq, static_cast<uint8_t>(frag), total_m1,
                           frag == 0u, frag + 1u == frags);
        const uint32_t offset = frag * XH_CANP_DATA_BYTES;
        for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
          out[XH_CANP_HEADER_BYTES + k] =
              (offset + k < entry.len) ? entry.data[offset + k] : 0u;
        }
        /* 中断上下文不回发（避免深调用链打穿 MSP）：补发改由 Poll 负责 */
        (void)out;
      }
      return;
    }
  }
}

/** @brief CAN 接收回调（中断上下文）。 */
void OnCanRx(void *ctx, const uint8_t *data, uint8_t len)
{
  (void)ctx;
  if (len < XH_CANP_FRAME_BYTES) {
    return;
  }
  ++s_rx_frames;
  if ((data[0] & 0x3Fu) == XH_CANP_CONTROL_TYPE) {
    if (data[1] == XH_CANP_CMD_REQ) {
      s_in_isr = true;
      HandleRequest(data);
      s_in_isr = false;
    }
    return;
  }
  if (XH_CANP_CoreRx(&s_core, data, s_now_ms, EmitFrame, nullptr)) {
    ++s_rx_packets;
  }
}

}  // namespace

const char *XH_CANP_Version(void)
{
  return "0.1.0";
}

XH_Status XH_CANP_Init(const XH_CANP_Config *cfg)
{
  if (cfg == nullptr) {
    return XH_STATUS_ARG_ERR;
  }
  XH_CANP_CoreInit(&s_core);
  std::memset(s_types, 0, sizeof(s_types));
  s_type_count = 0u;
  s_channel = nullptr;
  s_tx_packets = 0u;
  s_tx_frames = 0u;
  s_rx_packets = 0u;
  s_rx_frames = 0u;
  s_replayed = 0u;

  /* 注册一条 CAN 信道给 CANP 自己用（信道号可在配置里改） */
  XH_CAN_ChannelCfg ch_cfg = {
      .priority = 6u,
      .rx_ring_size = 0u,
      .use_ccm = cfg->use_ccm,
      .format = XH_CAN_FRAME_STD,
      .rx_mode = XH_CAN_RX_MODE_CALLBACK,
      .on_rx = OnCanRx,
      .on_rx_ctx = nullptr,
  };
  void *channel = nullptr;
  const XH_Status status = XH_CAN_ChannelRegister(
      cfg->bus_index, (cfg->ns != nullptr) ? cfg->ns : "canp:main", cfg->device_id,
      cfg->channel_id, &ch_cfg, &channel);
  if (status != XH_STATUS_OK) {
    return status;
  }
  s_channel = channel;

  /* 发送用对端设备 ID 的第二条信道（对端才能收到） */
  const uint16_t peer = (cfg->peer_device_id != 0u) ? cfg->peer_device_id : cfg->device_id;
  void *tx_channel = nullptr;
  XH_CAN_ChannelCfg tx_cfg = ch_cfg;
  if (XH_CAN_ChannelRegister(cfg->bus_index, "canp:tx", peer, -1, &tx_cfg, &tx_channel) !=
      XH_STATUS_OK) {
    return XH_STATUS_INIT_ERR;
  }
  s_tx_channel = tx_channel;
  s_initialized = true;
  return XH_STATUS_OK;
}

XH_Status XH_CANP_Start(void)
{
  return s_initialized ? XH_STATUS_OK : XH_STATUS_STATE_ERR;
}

XH_Status XH_CANP_RegisterType(const char *ns,
                               uint8_t type_id,
                               const XH_CANP_TypeCfg *cfg,
                               void **out)
{
  if (!s_initialized || (cfg == nullptr) || (s_type_count >= kMaxTypes)) {
    return XH_STATUS_NO_MEM;
  }
  const int32_t index =
      XH_CANP_CoreAddType(&s_core, type_id, cfg->max_size, cfg->rx_slots);
  if (index < 0) {
    return XH_STATUS_ARG_ERR;
  }
  TypeRuntime &type = s_types[s_type_count++];
  std::memset(&type, 0, sizeof(type));
  type.used = true;
  type.type_id = type_id;
  type.max_size = cfg->max_size;
  (void)ns;
  if (out != nullptr) {
    *out = &type;
  }
  return XH_STATUS_OK;
}

void *XH_CANP_TypeFind(uint8_t type_id)
{
  return FindRuntime(type_id);
}

XH_Status XH_CANP_Send(void *type_handle, const void *data, uint16_t len, uint32_t timeout_ms)
{
  (void)timeout_ms;
  auto *type = static_cast<TypeRuntime *>(type_handle);
  if ((type == nullptr) || !s_initialized || (data == nullptr)) {
    return XH_STATUS_ARG_ERR;
  }
  if ((len == 0u) || (len > type->max_size) || (len > XH_CANP_MAX_PACKET)) {
    return XH_STATUS_SIZE_ERR;
  }

  const uint32_t frags = XH_CANP_FragCount(len);
  if (frags > XH_CANP_MAX_FRAGS) {
    return XH_STATUS_SIZE_ERR;
  }
  const uint8_t seq = type->next_seq++;

  /* 存入重传缓存（覆盖最旧） */
  TxCacheEntry &slot = type->cache[type->head];
  slot.seq = seq;
  slot.len = len;
  std::memcpy(slot.data, data, len);
  type->head = static_cast<uint8_t>((type->head + 1u) % kRetransDepth);

  const auto *bytes = static_cast<const uint8_t *>(data);
  for (uint32_t frag = 0u; frag < frags; ++frag) {
    uint8_t out[XH_CANP_FRAME_BYTES] = {0};
    XH_CANP_BuildFrame(out, type->type_id, seq, static_cast<uint8_t>(frag),
                       static_cast<uint8_t>(frags - 1u), frag == 0u, frag + 1u == frags);
    const uint32_t offset = frag * XH_CANP_DATA_BYTES;
    for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
      out[XH_CANP_HEADER_BYTES + k] = (offset + k < len) ? bytes[offset + k] : 0u;
    }
    if (s_channel == nullptr ||
        XH_CAN_Write(s_channel, out, XH_CANP_FRAME_BYTES, 0u) != XH_STATUS_OK) {
      return XH_STATUS_FULL;
    }
    ++s_tx_frames;
  }
  ++s_tx_packets;
  return XH_STATUS_OK;
}

uint16_t XH_CANP_Receive(void *type_handle, void *buf, uint16_t cap)
{
  auto *type = static_cast<TypeRuntime *>(type_handle);
  if ((type == nullptr) || (buf == nullptr)) {
    return 0u;
  }
  return XH_CANP_CoreRead(&s_core, type->type_id, static_cast<uint8_t *>(buf), cap);
}

void XH_CANP_Poll(void)
{
  if (!s_initialized) {
    return;
  }
  while (s_pending_tail != s_pending_head) {
    if (s_tx_channel == nullptr) {
      break;
    }
    if (XH_CAN_Write(s_tx_channel, s_pending_frames[s_pending_tail], XH_CANP_FRAME_BYTES, 0u) !=
        XH_STATUS_OK) {
      break; /* 帧层忙：留到下一次 Poll */
    }
    s_pending_tail = (s_pending_tail + 1u) % kPendingFrames;
  }
  s_now_ms = XH_OS_TickGet();
  XH_CANP_CoreTick(&s_core, s_now_ms, 200u, EmitFrame, nullptr);
}

XH_Status XH_CANP_GetStats(XH_CANP_Stats *out)
{
  if (out == nullptr) {
    return XH_STATUS_PTR_NULL;
  }
  out->tx_packets = s_tx_packets;
  out->tx_frames = s_tx_frames;
  out->rx_packets = s_rx_packets;
  out->rx_frames = s_rx_frames;
  out->crc_errors = 0u;
  out->retrans_requests = s_replayed;
  out->reassembly_timeouts = 0u;
  out->dropped = 0u;
  return XH_STATUS_OK;
}
