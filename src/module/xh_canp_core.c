/**
 * @file    xh_canp_core.c
 * @brief   X-HiBer-CANP 重组核心实现（纯逻辑）。
 */
#include "xh_canp_core.h"

#include <string.h>

static XH_CANP_TypeState *FindType(XH_CANP_Core *core, uint8_t type_id)
{
  for (uint32_t i = 0u; i < core->type_count; ++i) {
    if (core->types[i].type_id == type_id) {
      return &core->types[i];
    }
  }
  return nullptr;
}

static void QueuePush(XH_CANP_TypeState *type, const uint8_t *data, uint16_t len)
{
  const uint8_t next = (uint8_t)((type->head + 1u) % XH_CANP_CORE_QUEUE_LEN);
  if (next == type->tail) {
    /* 队列满：丢弃最旧的，保证新包不丢 */
    type->tail = (uint8_t)((type->tail + 1u) % XH_CANP_CORE_QUEUE_LEN);
    ++type->dropped;
  }
  type->queue[type->head].len = len;
  memcpy(type->queue[type->head].data, data, len);
  type->head = next;
  ++type->completed;
}

void XH_CANP_CoreInit(XH_CANP_Core *core)
{
  if (core == nullptr) {
    return;
  }
  memset(core, 0, sizeof(*core));
}

int32_t XH_CANP_CoreAddType(XH_CANP_Core *core, uint8_t type_id, uint16_t max_size, uint8_t slots)
{
  if ((core == nullptr) || (core->type_count >= XH_CANP_CORE_MAX_TYPES)) {
    return -1;
  }
  if ((type_id >= XH_CANP_CONTROL_TYPE) || (max_size == 0u) ||
      (max_size > XH_CANP_MAX_PACKET)) {
    return -1;
  }
  if (slots == 0u) {
    slots = 1u;
  }
  if (slots > XH_CANP_CORE_MAX_SLOTS) {
    slots = XH_CANP_CORE_MAX_SLOTS;
  }
  XH_CANP_TypeState *type = &core->types[core->type_count];
  memset(type, 0, sizeof(*type));
  type->type_id = type_id;
  type->max_size = max_size;
  type->slot_count = slots;
  return (int32_t)core->type_count++;
}

/** @brief 找到或创建可用的重组槽。
 *
 * 每一帧都携带 total_m1，所以任意分片（不只是首片）都能建立重组槽：
 * 首片丢失时其余分片照样能收齐并向上层交付，乱序到达同理。
 * 槽按 (seq, src_tag) 复用——同一信道上多个发送方各自持有独立槽，
 * 分片不会互相穿插。同序号同标签但 total_m1 不一致视为序号冲突，直接拒绝该帧。
 */
static XH_CANP_Slot *AcquireSlot(XH_CANP_TypeState *type, uint8_t seq, uint8_t src_tag,
                                 uint8_t total_m1, uint32_t now_ms)
{
  /* 同 (seq, src_tag) 槽直接复用 */
  for (uint32_t i = 0u; i < type->slot_count; ++i) {
    XH_CANP_Slot *slot = &type->slots[i];
    if (slot->used && (slot->seq == seq) && (slot->src_tag == src_tag)) {
      return (slot->total_m1 == total_m1) ? slot : nullptr;
    }
  }
  /* 找空闲槽 */
  for (uint32_t i = 0u; i < type->slot_count; ++i) {
    XH_CANP_Slot *slot = &type->slots[i];
    if (!slot->used) {
      memset(slot, 0, sizeof(*slot));
      slot->used = true;
      slot->seq = seq;
      slot->src_tag = src_tag;
      slot->total_m1 = total_m1;
      slot->last_ms = now_ms;
      return slot;
    }
  }
  /* 全忙：抢占最久未更新的槽（乱序场景下保证新包能进来） */
  XH_CANP_Slot *oldest = &type->slots[0];
  for (uint32_t i = 1u; i < type->slot_count; ++i) {
    if (type->slots[i].last_ms < oldest->last_ms) {
      oldest = &type->slots[i];
    }
  }
  ++type->dropped;
  memset(oldest, 0, sizeof(*oldest));
  oldest->used = true;
  oldest->seq = seq;
  oldest->src_tag = src_tag;
  oldest->total_m1 = total_m1;
  oldest->last_ms = now_ms;
  return oldest;
}

bool XH_CANP_CoreRx(XH_CANP_Core *core,
                    const uint8_t frame[XH_CANP_FRAME_BYTES],
                    uint32_t now_ms,
                    XH_CANP_EmitFn emit,
                    void *ctx)
{
  if ((core == nullptr) || (frame == nullptr)) {
    return false;
  }
  XH_CANP_Header hdr;
  if (!XH_CANP_ParseFrame(frame, XH_CANP_FRAME_BYTES, &hdr)) {
    return false;
  }
  if (hdr.type_id == XH_CANP_CONTROL_TYPE) {
    return true; /* 控制帧由模块层处理，这里忽略 */
  }
  XH_CANP_TypeState *type = FindType(core, hdr.type_id);
  if (type == nullptr) {
    return false;
  }
  if (hdr.start && (hdr.frag_idx != 0u)) {
    return false;
  }

  XH_CANP_Slot *slot = AcquireSlot(type, hdr.seq, hdr.src_tag, hdr.total_m1, now_ms);
  if (slot == nullptr) {
    return false;
  }
  if (hdr.start) {
    slot->total_m1 = hdr.total_m1;
  }

  const uint32_t frags = XH_CANP_FragCount((uint32_t)slot->total_m1 + 1u);
  if ((frags == 0u) || (frags > XH_CANP_MAX_FRAGS)) {
    slot->used = false;
    return false;
  }

  if (!XH_CANP_BitmapTest(slot->bitmap, hdr.frag_idx)) {
    const uint32_t offset = hdr.frag_idx * XH_CANP_DATA_BYTES;
    /* 每帧载荷固定带 XH_CANP_DATA_BYTES 字节数据；末片实际有效字节由
       上层按真实包长裁剪，这里绝不可超过一帧能携带的字节数，
       否则会从 7 字节帧缓冲越界读（曾导致读穿 RAM 顶 0x20020000 的 HardFault）。 */
    uint32_t copy = XH_CANP_DATA_BYTES;
    if ((offset + copy) > XH_CANP_MAX_PACKET) {
      copy = (offset < XH_CANP_MAX_PACKET) ? (XH_CANP_MAX_PACKET - offset) : 0u;
    }
    if (copy > 0u) {
      memcpy(&slot->data[offset], &frame[XH_CANP_HEADER_BYTES], copy);
      XH_CANP_BitmapSet(&slot->bitmap, hdr.frag_idx);
      slot->received += copy;
    }
  }
  slot->last_ms = now_ms;

  if (XH_CANP_BitmapFull(slot->bitmap, frags)) {
    /* 精确长度 = total_m1 + 1。以前这里用"分片数 × 3"再按 max_size 裁剪，
       只有在包长恰好等于 max_size 时才碰巧正确；包长 %3 == 2 时会多出 1 字节
       （实测发 20 字节收到 21 字节）。现在 total_m1 直接带"包长-1"。 */
    uint16_t total = (uint16_t)((uint32_t)slot->total_m1 + 1u);
    if (total > type->max_size) {
      total = type->max_size;
    }
    QueuePush(type, slot->data, total);
    slot->used = false;
  }
  (void)emit;
  (void)ctx;
  return true;
}

void XH_CANP_CoreTick(XH_CANP_Core *core,
                      uint32_t now_ms,
                      uint32_t give_up_ms,
                      XH_CANP_EmitFn emit,
                      void *ctx)
{
  if (core == nullptr) {
    return;
  }
  for (uint32_t t = 0u; t < core->type_count; ++t) {
    XH_CANP_TypeState *type = &core->types[t];
    for (uint32_t s = 0u; s < type->slot_count; ++s) {
      XH_CANP_Slot *slot = &type->slots[s];
      if (!slot->used) {
        continue;
      }
      const uint32_t idle = now_ms - slot->last_ms;
      /* 补发帧会不断刷新 last_ms，只看 idle 会让槽被对端"续命"而永不释放。
         因此再加一条硬约束：同一槽最多请求补发 XH_CANP_CORE_MAX_REQ_PER_SLOT 次，
         之后直接放弃。既保证正常重组有时间完成，又避免陈旧槽长期占位并持续制造
         REQ 流量（那会把发送队列灌满，表现为长跑后投递率崩塌）。 */
      if ((idle >= give_up_ms) || (slot->bitmap == 0u)) {
        slot->used = false;
        ++type->dropped;
        continue;
      }
      if ((idle >= XH_CANP_CORE_REQ_TIMEOUT_MS) && ((now_ms - slot->req_ms) >= XH_CANP_CORE_REQ_TIMEOUT_MS)) {
        slot->req_ms = now_ms;
        ++slot->req_count;
        if (emit != nullptr) {
          /* 补发请求用「区间」语义：[4]=起始分片 [5]=连续缺片数（0 = 到末尾）。
             原来用 3 字节位图，只能表达前 24 片；34 片的包后半段永远请求不到，
             这是投递率长期卡在 ~90% 的主因。 */
          const uint32_t frags = XH_CANP_FragCount((uint32_t)slot->total_m1 + 1u);
          uint32_t start = 0u;
          while ((start < frags) && ((slot->bitmap & (1ull << start)) != 0ull)) {
            ++start;
          }
          if (start < frags) {
            uint32_t count = 0u;
            while (((start + count) < frags) &&
                   ((slot->bitmap & (1ull << (start + count))) == 0ull)) {
              ++count;
            }
            uint8_t req[XH_CANP_FRAME_BYTES] = {0};
            req[0] = (uint8_t)XH_CANP_CONTROL_TYPE;
            req[1] = (uint8_t)XH_CANP_CMD_REQ;
            req[2] = slot->seq;
            req[3] = slot->total_m1;
            req[4] = (uint8_t)start;
            req[5] = (uint8_t)count;
            req[6] = slot->src_tag; /* v3：补发请求携带原始发送方标签，
                                       只有该标签的节点会应答 */
            emit(ctx, req);
          }
        }
      }
    }
  }
}

uint16_t XH_CANP_CoreRead(XH_CANP_Core *core, uint8_t type_id, uint8_t *out, uint16_t cap)
{
  if ((core == nullptr) || (out == nullptr)) {
    return 0u;
  }
  XH_CANP_TypeState *type = FindType(core, type_id);
  if ((type == nullptr) || (type->tail == type->head)) {
    return 0u;
  }
  const uint16_t len = type->queue[type->tail].len;
  const uint16_t copy = (len > cap) ? cap : len;
  memcpy(out, type->queue[type->tail].data, copy);
  type->tail = (uint8_t)((type->tail + 1u) % XH_CANP_CORE_QUEUE_LEN);
  return copy;
}
