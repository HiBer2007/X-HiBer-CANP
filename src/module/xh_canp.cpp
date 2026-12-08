/**
 * @file    xh_canp.cpp
 * @brief   X-HiBer-CANP 模块层：能力协商 + 异步分片发送 + 重组。
 *
 * 建链协商：双方在 Start 后周期性广播 CFG 控制帧，携带本端能力
 * （RX FIFO 深度、可接受的最大突发帧数、最大包长）。发送端按对端声明的
 * 窗口推进分片，避免把对端 RX FIFO 打溢出——而不是拍脑袋加节流。
 */
#include "xh_canp.hpp"

#include <cstdio>
#include <cstring>

#include "xh_can.h"
#include "xh_canp_core.h"

namespace {

constexpr uint32_t kMaxTypes = XH_CANP_CORE_MAX_TYPES;
constexpr uint32_t kRetransDepth = 8u;
constexpr uint32_t kPendingSlots = 2u;
constexpr uint32_t kCfgIntervalMs = 500u;
/* 线上协议版本：
 *   3 = 分片头带发送方标签（byte2 高 2 位），重组按 (type, seq, tag) demux；
 *   2 = total_m1 携带「包长-1」（无标签，等效 tag 0）；
 *   1 = 旧「分片数-1」语义。三者互不兼容，靠 CFG 版本协商冻结。 */
constexpr uint8_t kProtoVersion = 3u;
constexpr uint8_t kDefaultPeerBurst = 8u; /* 未协商前的保守窗口；协商到达后按对端声明 */
constexpr uint32_t kMaxReplayPerReq = 8u; /* 一次 REQ 最多补发的分片数 */
constexpr uint32_t kTags = 4u;             /* 发送方标签空间 0..3 */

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

struct PendingTx {
  bool active;
  TypeRuntime *type;
  uint8_t seq;
  uint16_t len;
  uint16_t next_frag;
  uint8_t data[XH_CANP_MAX_PACKET];
};

XH_CANP_Core s_core;
TypeRuntime s_types[kMaxTypes];
uint32_t s_type_count;
void *s_channel;
void *s_channel2; /* 副发送方接收信道（secondary_device_id；空 = 没有） */
void *s_tx_channel;
/* REQ 按发送方标签路由：多发送方场景下，为 C 类标签补发的请求必须发回
   那个节点而不是主对端（tag_peer_id 配置；空 = 用主发送信道）。 */
void *s_tag_tx[kTags];
/* 外部传输层（例如裸机 HAL 驱动的 CAN）。非空时完全绕过 X-HiBer-CAN。 */
const XH_CANP_Transport *s_transport;
bool s_initialized;

uint32_t s_tx_packets;
uint32_t s_tx_frames;
uint32_t s_rx_packets;
uint32_t s_rx_frames;
uint32_t s_replayed;
uint32_t s_now_ms;

/* 能力协商状态（按发送方标签分账：同一信道上可能有多个对端同时声明能力） */
uint8_t s_local_burst = 32u;   /**< 本端可接受的连续帧数（由 cfg 覆盖） */
uint8_t s_peer_burst[kTags];   /**< 各标签对端声明的突发窗口（未协商 = 默认） */
uint8_t s_sender_tag = 0u;     /**< 本端标签：写进每个出帧的 byte2 高 2 位 */
uint8_t s_peer_tag = 0u;      /**< 发送目标节点的标签：TX 节流/冻结按它的声明算 */
/* 各标签对端的协议版本（0 = 还没收到过声明）；不兼容时拒绝向其发送数据包 */
uint8_t s_peer_version[kTags];
bool s_peer_incompatible[kTags];
bool s_peer_cfg_known[kTags];
uint32_t s_proto_mismatch;
uint32_t s_cfg_sent;
uint32_t s_cfg_ok;
uint32_t s_cfg_recv;
uint32_t s_cfg_next_ms;
PendingTx s_pending[kPendingSlots];

TypeRuntime *FindRuntime(uint8_t type_id)
{
  for (uint32_t i = 0u; i < s_type_count; ++i) {
    if (s_types[i].used && (s_types[i].type_id == type_id)) {
      return &s_types[i];
    }
  }
  return nullptr;
}

/** @brief 把一帧发给指定发送信道（线程上下文）。 */
bool EmitTo(void *tx_channel, const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  if (s_transport != nullptr) {
    /* 外部传输层只有一个固定目标：数据帧与主对端 REQ 都走它。
        非 0 标签的 REQ 路由需要传输层支持多目标，当前裸 HAL 传输层
        属单对端场景（作为发送方），多对端接收请用 X-HiBer-CAN 信道路径。 */
    return (s_transport->send(s_transport->ctx, frame, XH_CANP_FRAME_BYTES) == XH_STATUS_OK);
  }
  if (tx_channel == nullptr) {
    return false;
  }
  if (XH_CAN_v1_Write(tx_channel, frame, XH_CANP_FRAME_BYTES, 0u) != XH_STATUS_OK) {
    return false;
  }
  ++s_tx_frames;
  return true;
}

/** @brief 发送一帧到主对端（数据帧路径）。 */
bool EmitNow(const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  return EmitTo(s_tx_channel, frame);
}

/** @brief 重组核心的发帧回调：REQ 控制帧按其携带的发送方标签路由，
 *         其余帧走主对端信道。 */
void EmitFrame(void *ctx, const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  (void)ctx;
  void *tx = s_tx_channel;
  if ((frame[0] & 0x3Fu) == XH_CANP_CONTROL_TYPE) {
    if (frame[1] == XH_CANP_CMD_REQ) {
      const uint8_t tag = frame[6] & 0x03u;
      if (s_tag_tx[tag] != nullptr) {
        tx = s_tag_tx[tag];
      }
    }
    if (frame[1] == XH_CANP_CMD_CFG) {
      /* CFG 只向主对端声明 */
    }
  }
  (void)EmitTo(tx, frame);
}

/** @brief 响应对端 REQ：从缓存把缺片一次性补发出去。
 *  v3：REQ 的 byte6 携带原始发送方标签，只有该标签的节点应答——
 *  防止别的节点用同序号缓存误补（多发送方场景序号会撞）。 */
void HandleRequest(const uint8_t *frame)
{
  const uint8_t want_tag = frame[6] & 0x03u;
  if (want_tag != s_sender_tag) {
    return;
  }
  const uint8_t seq = frame[2];
  const uint8_t total_m1 = frame[3];
  /* 区间语义：[4]=起始分片 [5]=连续缺片数（0 = 到末尾） */
  const uint32_t first = frame[4];
  const uint32_t count = frame[5];
  const uint32_t frags = XH_CANP_FragCount(static_cast<uint32_t>(total_m1) + 1u);
  if ((frags > XH_CANP_MAX_FRAGS) || (first >= frags)) {
    return;
  }
  uint32_t last = (count == 0u) ? frags : (first + count);
  if (last > frags) {
    last = frags;
  }
  for (uint32_t t = 0u; t < s_type_count; ++t) {
    TypeRuntime &type = s_types[t];
    if (!type.used) {
      continue;
    }
    for (uint32_t c = 0u; c < kRetransDepth; ++c) {
      const TxCacheEntry &entry = type.cache[c];
      if ((entry.len == 0u) || (entry.seq != seq)) {
        continue;
      }
      /* 包长必须与 REQ 声明一致：序号是各类型独立滚动的，跨类型同名序号
         很常见——只回放长度吻合的那个包，否则会把别的类型的缓存数据
         按 REQ 的 total_m1 拼成假包发给对端（实测拼出过 12 字节怪包）。 */
      if (static_cast<uint8_t>(entry.len - 1u) != total_m1) {
        continue;
      }
      uint32_t sent = 0u;
      for (uint32_t frag = first; frag < last; ++frag) {
        uint8_t out[XH_CANP_FRAME_BYTES] = {0};
        XH_CANP_BuildFrame(out, type.type_id, seq, static_cast<uint8_t>(frag), total_m1,
                           frag == 0u, frag + 1u == frags, s_sender_tag);
        const uint32_t offset = frag * XH_CANP_DATA_BYTES;
        for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
          out[XH_CANP_HEADER_BYTES + k] = (offset + k < entry.len) ? entry.data[offset + k] : 0u;
        }
        EmitFrame(nullptr, out);
        ++s_replayed;
        /* 分批补发：一次 REQ 最多补 kMaxReplayPerReq 片。整槽全缺时一次性灌 34 帧
           会撑爆对端接收侧，反而触发新一轮丢帧与 REQ 风暴。 */
        if (++sent >= kMaxReplayPerReq) {
          break;
        }
      }
      return;
    }
  }
}

/** @brief 处理对端能力声明（CFG 帧的 byte2 携带声明方标签）。 */
void HandleCfg(const uint8_t *frame)
{
  const uint8_t tag = frame[2] & 0x03u;
  /* 版本不一致就别硬跑：total_m1 的语义在 v2 变了、v3 又加了标签位，混跑会
     重组出错误数据。这里按标签记录并拒绝向该标签发送，避免把错误数据交给上层。 */
  s_peer_version[tag] = frame[6];
  if (s_peer_version[tag] != kProtoVersion) {
    if (!s_peer_incompatible[tag]) {
      ++s_proto_mismatch;
    }
    s_peer_incompatible[tag] = true;
    s_peer_cfg_known[tag] = true; /* 已知，不必再反复广播 */
    return;
  }
  s_peer_incompatible[tag] = false;
  const uint8_t burst = frame[4];
  s_peer_burst[tag] = (burst == 0u) ? 1u : ((burst > 32u) ? 32u : burst);
  s_peer_cfg_known[tag] = true;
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
      /* 本库接收走环形缓冲，OnCanRx 在线程上下文执行：补发帧直接发出去，
         不要再经过「中断里只暂存一帧」的 s_pending_frame，否则一次 REQ
         只能补回 1 片，缺片多的包永远凑不齐。 */
      HandleRequest(data);
    } else if (data[1] == XH_CANP_CMD_CFG) {
      HandleCfg(data);
    }
    return;
  }
  if (XH_CANP_CoreRx(&s_core, data, s_now_ms, EmitFrame, nullptr)) {
    ++s_rx_packets;
  }
}

}  // namespace

const char *XH_CANP_v1_Version(void)
{
  return "0.1.0";
}

XH_Status CanpInit(const XH_CANP_Config *cfg)
{
  if (cfg == nullptr) {
    return XH_STATUS_ARG_ERR;
  }
  if ((cfg->sender_tag > 3u) || (cfg->peer_tag > 3u)) {
    return XH_STATUS_ARG_ERR; /* 标签空间 0..3 */
  }
  XH_CANP_CoreInit(&s_core);
  std::memset(s_types, 0, sizeof(s_types));
  std::memset(s_pending, 0, sizeof(s_pending));
  s_type_count = 0u;
  s_channel = nullptr;
  s_channel2 = nullptr;
  s_tx_channel = nullptr;
  for (uint32_t t = 0u; t < kTags; ++t) {
    s_tag_tx[t] = nullptr;
  }
  s_tx_packets = 0u;
  s_tx_frames = 0u;
  s_rx_packets = 0u;
  s_rx_frames = 0u;
  s_replayed = 0u;
  s_sender_tag = cfg->sender_tag;
  s_peer_tag = cfg->peer_tag;
  for (uint32_t t = 0u; t < kTags; ++t) {
    s_peer_cfg_known[t] = false;
    s_peer_version[t] = 0u;
    s_peer_incompatible[t] = false;
    s_peer_burst[t] = kDefaultPeerBurst;
  }
  s_cfg_sent = 0u;
  s_cfg_ok = 0u;
  s_cfg_recv = 0u;
  s_proto_mismatch = 0u;
  s_local_burst = (cfg->rx_burst != 0u) ? cfg->rx_burst : 32u;
  s_cfg_next_ms = 0u;
  s_transport = cfg->transport;

  if (cfg->transport == nullptr) {
    XH_CAN_ChannelCfg ch_cfg = {
        .priority = 6u,
        /* 接收走环形缓冲：中断里只做一次定长拷贝，重组/补发全部在 Poll（线程）里做，
           避免中断里做重组导致 CAN RX FIFO 溢出（实测会丢 60% 帧）。 */
        .rx_ring_size = (cfg->rx_ring_size != 0u) ? cfg->rx_ring_size : 4096u,
        .use_ccm = cfg->use_ccm,
        .format = XH_CAN_FRAME_STD,
        .rx_mode = XH_CAN_RX_MODE_RING,
        .on_rx = nullptr,
        .on_rx_ctx = nullptr,
    };
    void *channel = nullptr;
    if (XH_CAN_v1_ChannelRegister(cfg->bus_index, (cfg->ns != nullptr) ? cfg->ns : "canp:main",
                               cfg->device_id, cfg->channel_id, &ch_cfg, &channel) !=
        XH_STATUS_OK) {
      return XH_STATUS_INIT_ERR;
    }
    s_channel = channel;

    /* 额外接收 ID：副发送方的帧打到独立标识符上，避免与主发送方共用
       一个 ID 在数据相位互撞（撞一次双方 TEC 攀升，反复撞必掉 bus-off） */
    s_channel2 = nullptr;
    if ((cfg->secondary_device_id != 0u) && (cfg->secondary_device_id != cfg->device_id)) {
      void *channel2 = nullptr;
      if (XH_CAN_v1_ChannelRegister(cfg->bus_index, "canp:rx2", cfg->secondary_device_id,
                                     cfg->channel_id, &ch_cfg, &channel2) != XH_STATUS_OK) {
        return XH_STATUS_INIT_ERR;
      }
      s_channel2 = channel2;
    }

    const uint16_t peer = (cfg->peer_device_id != 0u) ? cfg->peer_device_id : cfg->device_id;
    void *tx_channel = nullptr;
    XH_CAN_ChannelCfg tx_cfg = ch_cfg;
    tx_cfg.rx_ring_size = 256u; /* 只用于发送，接收环给最小值即可 */
    /* 发送信道沿用配置里的信道号：固定信道号才能和"不用本库"的对端（例如裸机 HAL
       驱动）互通——对端必须知道往 data[0] 里填哪个号。 */
    const int32_t tx_ch = (cfg->channel_id >= 0) ? cfg->channel_id : -1;
    if (XH_CAN_v1_ChannelRegister(cfg->bus_index, "canp:tx", peer, tx_ch, &tx_cfg, &tx_channel) !=
        XH_STATUS_OK) {
      return XH_STATUS_INIT_ERR;
    }
    s_tx_channel = tx_channel;

    /* REQ 按标签路由：为配置了 tag_peer_id 的每个标签单独建发送信道 */
    for (uint32_t t = 0u; t < kTags; ++t) {
      s_tag_tx[t] = nullptr;
      const uint16_t tag_peer = cfg->tag_peer_id[t];
      if ((tag_peer == 0u) || (tag_peer == peer)) {
        continue;
      }
      char ns_tx[16] = {0};
      (void)std::snprintf(ns_tx, sizeof(ns_tx), "canp:tx%u", t);
      void *tag_channel = nullptr;
      if (XH_CAN_v1_ChannelRegister(cfg->bus_index, ns_tx, tag_peer, tx_ch, &tx_cfg,
                                    &tag_channel) == XH_STATUS_OK) {
        s_tag_tx[t] = tag_channel;
      }
    }
  }
  s_initialized = true;
  return XH_STATUS_OK;
}

XH_Status CanpStart(void)
{
  return s_initialized ? XH_STATUS_OK : XH_STATUS_STATE_ERR;
}

XH_Status CanpRegisterType(const char *ns,
                               uint8_t type_id,
                               const XH_CANP_TypeCfg *cfg,
                               void **out)
{
  if (!s_initialized || (cfg == nullptr) || (s_type_count >= kMaxTypes)) {
    return XH_STATUS_NO_MEM;
  }
  if (XH_CANP_CoreAddType(&s_core, type_id, cfg->max_size, cfg->rx_slots) < 0) {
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

void *XH_CANP_v1_TypeFind(uint8_t type_id)
{
  return FindRuntime(type_id);
}

XH_Status CanpSend(void *type_handle, const void *data, uint16_t len, uint32_t timeout_ms)
{
  (void)timeout_ms;
  auto *type = static_cast<TypeRuntime *>(type_handle);
  if ((type == nullptr) || !s_initialized || (data == nullptr)) {
    return XH_STATUS_ARG_ERR;
  }
  if ((len == 0u) || (len > type->max_size) || (len > XH_CANP_MAX_PACKET)) {
    return XH_STATUS_SIZE_ERR;
  }
  if (XH_CANP_FragCount(len) > XH_CANP_MAX_FRAGS) {
    return XH_STATUS_SIZE_ERR;
  }
  if (s_peer_incompatible[s_peer_tag]) {
    /* 目标节点协议版本不兼容：宁可报错，也不要发出去让对方重组出错 */
    return XH_STATUS_NOT_SUPPORT;
  }

  PendingTx *slot = nullptr;
  for (uint32_t i = 0u; i < kPendingSlots; ++i) {
    if (!s_pending[i].active) {
      slot = &s_pending[i];
      break;
    }
  }
  if (slot == nullptr) {
    return XH_STATUS_FULL;
  }

  const uint8_t seq = type->next_seq++;
  TxCacheEntry &cache = type->cache[type->head];
  cache.seq = seq;
  cache.len = len;
  std::memcpy(cache.data, data, len);
  type->head = static_cast<uint8_t>((type->head + 1u) % kRetransDepth);

  slot->active = true;
  slot->type = type;
  slot->seq = seq;
  slot->len = len;
  slot->next_frag = 0u;
  std::memcpy(slot->data, data, len);
  return XH_STATUS_OK;
}

uint16_t CanpReceive(void *type_handle, void *buf, uint16_t cap)
{
  auto *type = static_cast<TypeRuntime *>(type_handle);
  if ((type == nullptr) || (buf == nullptr)) {
    return 0u;
  }
  return XH_CANP_CoreRead(&s_core, type->type_id, static_cast<uint8_t *>(buf), cap);
}

void CanpPoll(void)
{
  if (!s_initialized) {
    return;
  }
  s_now_ms = XH_OS_v1_TickGet();

  /* 0) 先把中断攒下的帧从接收环取出来做重组（线程上下文）；外部传输层直接轮询取帧 */
  if (s_transport != nullptr) {
    uint8_t frame[XH_CANP_FRAME_BYTES];
    uint8_t len = 0u;
    uint32_t budget = 256u;
    while ((budget > 0u) && (s_transport->recv(s_transport->ctx, frame, &len) > 0u)) {
      --budget;
      OnCanRx(nullptr, frame, len);
    }
  } else if (s_channel != nullptr) {
    uint8_t frame[XH_CANP_FRAME_BYTES];
    uint8_t len = 0u;
    uint32_t budget = 256u; /* 单次 Poll 最多处理 256 帧，避免长时间占用线程 */
    while ((budget > 0u) && (XH_CAN_v1_Read(s_channel, frame, &len) > 0u)) {
      --budget;
      OnCanRx(nullptr, frame, len);
    }
    /* 副发送方信道一起泵进同一个重组器（按标签 demux） */
    if (s_channel2 != nullptr) {
      while ((budget > 0u) && (XH_CAN_v1_Read(s_channel2, frame, &len) > 0u)) {
        --budget;
        OnCanRx(nullptr, frame, len);
      }
    }
  }

  /* CFG 只在"目标节点"未声明时周期广播；收到目标（peer_tag）的声明后停。
     多对端场景下，只要目标节点已声明就不再广播（其它标签的声明不叫停本端）。 */
  if ((s_cfg_next_ms == 0u) || ((s_now_ms - s_cfg_next_ms) >= kCfgIntervalMs)) {
    if (!s_peer_cfg_known[s_peer_tag] ||
        ((s_now_ms - s_cfg_next_ms) >= (kCfgIntervalMs * 10u))) {
      uint8_t cfg[XH_CANP_FRAME_BYTES] = {0};
      cfg[0] = static_cast<uint8_t>(XH_CANP_CONTROL_TYPE);
      cfg[1] = static_cast<uint8_t>(XH_CANP_CMD_CFG);
      cfg[2] = s_sender_tag; /* v3：声明方标签 */
      cfg[4] = s_local_burst;
      cfg[5] = static_cast<uint8_t>(XH_CANP_MAX_PACKET);
      cfg[6] = kProtoVersion;
      ++s_cfg_sent;
      if (EmitNow(cfg)) {
        ++s_cfg_ok;
      }
      s_cfg_next_ms = s_now_ms;
    }
  }

  /* 2) 按对端协商窗口推进分片：每次 Poll 每包最多发目标节点声明的 burst 帧 */
  for (uint32_t i = 0u; i < kPendingSlots; ++i) {
    PendingTx &p = s_pending[i];
    if (!p.active || (p.type == nullptr)) {
      continue;
    }
    const uint32_t frags = XH_CANP_FragCount(p.len);
    uint32_t budget = s_peer_burst[s_peer_tag];
    while ((p.next_frag < frags) && (budget > 0u)) {
      uint8_t out[XH_CANP_FRAME_BYTES] = {0};
      XH_CANP_BuildFrame(out, p.type->type_id, p.seq, static_cast<uint8_t>(p.next_frag),
                         static_cast<uint8_t>(p.len - 1u), p.next_frag == 0u,
                         (p.next_frag + 1u) == frags, s_sender_tag);
      const uint32_t offset = p.next_frag * XH_CANP_DATA_BYTES;
      for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
        out[XH_CANP_HEADER_BYTES + k] = (offset + k < p.len) ? p.data[offset + k] : 0u;
      }
      if (!EmitNow(out)) {
        break; /* 帧层忙：下次再推 */
      }
      ++p.next_frag;
      --budget;
    }
    if (p.next_frag >= frags) {
      p.active = false;
      ++s_tx_packets;
    }
  }

  XH_CANP_CoreTick(&s_core, s_now_ms, 200u, EmitFrame, nullptr);
}

XH_Status CanpGetStats(XH_CANP_Stats *out)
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
  out->peer_version = s_peer_version[s_peer_tag];
  out->proto_mismatch = s_proto_mismatch;
  out->cfg_sent = s_cfg_sent;
  out->cfg_ok = s_cfg_ok;
  out->cfg_recv = s_cfg_recv;
  return XH_STATUS_OK;
}

// ===========================================================================
// 权威接口（C++）：XH::CANP
// ===========================================================================
namespace XH {
namespace CANP {

XH_Status Core::Init(const XH_CANP_Config *cfg) { return CanpInit(cfg); }
XH_Status Core::Start() { return CanpStart(); }
void Core::Poll() { CanpPoll(); }
XH_Status Core::Stats(XH_CANP_Stats *out) { return CanpGetStats(out); }

XH_Status Type::Register(const char *ns, uint8_t type_id, const XH_CANP_TypeCfg *cfg, Type *out)
{
  void *handle = nullptr;
  const XH_Status st = CanpRegisterType(ns, type_id, cfg, &handle);
  if (out != nullptr) {
    out->handle_ = (st == XH_STATUS_OK) ? handle : nullptr;
  }
  return st;
}

XH_Status Type::Send(const void *data, uint16_t len, uint32_t timeout_ms)
{
  return CanpSend(handle_, data, len, timeout_ms);
}

uint16_t Type::Receive(void *buf, uint16_t cap)
{
  return CanpReceive(handle_, buf, cap);
}

}  // namespace CANP
}  // namespace XH

// ===========================================================================
// C 兼容层：只做转调
// ===========================================================================
extern "C" {

XH_Status XH_CANP_v1_Init(const XH_CANP_Config *cfg) { return XH::CANP::Core::Init(cfg); }
XH_Status XH_CANP_v1_Start(void) { return XH::CANP::Core::Start(); }
void XH_CANP_v1_Poll(void) { XH::CANP::Core::Poll(); }
XH_Status XH_CANP_v1_GetStats(XH_CANP_Stats *out) { return XH::CANP::Core::Stats(out); }

XH_Status XH_CANP_v1_RegisterType(const char *ns, uint8_t type_id, const XH_CANP_TypeCfg *cfg, void **out)
{
  XH::CANP::Type type;
  const XH_Status st = XH::CANP::Type::Register(ns, type_id, cfg, &type);
  if (out != nullptr) {
    *out = type.Handle();
  }
  return st;
}

XH_Status XH_CANP_v1_Send(void *type_handle, const void *data, uint16_t len, uint32_t timeout_ms) {
  return XH::CANP::Type(type_handle).Send(data, len, timeout_ms);
}

uint16_t XH_CANP_v1_Receive(void *type_handle, void *buf, uint16_t cap) {
  return XH::CANP::Type(type_handle).Receive(buf, cap);
}

}  // extern "C"
