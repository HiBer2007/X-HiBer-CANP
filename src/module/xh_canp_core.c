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
 * allow_create 为 false 时只允许复用同序号的已有槽：非首片在没有对应槽时
 * 直接丢弃，绝不能新建槽——否则会留下 total_m1 仍为 0 的「僵尸槽」，
 * 进而触发 REQ(total_m1=0)，对端据此补发出 3 字节的假整包。
 */
static XH_CANP_Slot *AcquireSlot(XH_CANP_TypeState *type, uint8_t seq, uint32_t now_ms,
                                 bool allow_create)
{
  /* 同序号槽直接复用 */
  for (uint32_t i = 0u; i < type->slot_count; ++i) {
    XH_CANP_Slot *slot = &type->slots[i];
    if (slot->used && (slot->seq == seq)) {
      return slot;
    }
  }
  if (!allow_create) {
    return nullptr;
  }
  /* 找空闲槽 */
  for (uint32_t i = 0u; i < type->slot_count; ++i) {
    XH_CANP_Slot *slot = &type->slots[i];
    if (!slot->used) {
      memset(slot, 0, sizeof(*slot));
      slot->used = true;
      slot->seq = seq;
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

  XH_CANP_Slot *slot = AcquireSlot(type, hdr.seq, now_ms, hdr.start);
  if (slot == nullptr) {
    return false;
  }
  if (hdr.start) {
    slot->total_m1 = hdr.total_m1;
  } else if (slot->total_m1 != hdr.total_m1) {
    /* 与首片不一致：丢弃该片 */
    return false;
  }

  const uint32_t frags = (uint32_t)(slot->total_m1) + 1u;
  if (frags > XH_CANP_MAX_FRAGS) {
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
    /* 整包长度 = 分片数 × 3，最后一片实际长度未知时按整片算；
       真实长度由模块层在首片头部携带（本核心按 max 长度上交，由上层裁剪） */
    uint16_t total = (uint16_t)(frags * XH_CANP_DATA_BYTES);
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
      if ((idle >= give_up_ms) || (slot->bitmap == 0u)) {
        /* 超时或从未收到任何分片：释放，避免占用槽位 */
        slot->used = false;
        ++type->dropped;
        continue;
      }
      if ((idle >= XH_CANP_CORE_REQ_TIMEOUT_MS) && ((now_ms - slot->req_ms) >= XH_CANP_CORE_REQ_TIMEOUT_MS)) {
        slot->req_ms = now_ms;
        if (emit != nullptr) {
          /* 控制帧布局：[0]=63|[flags] [1]=cmd [2]=seq [3]=total_m1 [4..6]=缺片位图 */
          uint8_t req[XH_CANP_FRAME_BYTES] = {0};
          req[0] = (uint8_t)XH_CANP_CONTROL_TYPE;
          req[1] = (uint8_t)XH_CANP_CMD_REQ;
          req[2] = slot->seq;
          req[3] = slot->total_m1;
          /* 缺片位图：取前 32 位的补集 */
          const uint32_t missing_lo = (uint32_t)(~slot->bitmap);
          req[4] = (uint8_t)(missing_lo & 0xFFu);
          req[5] = (uint8_t)((missing_lo >> 8) & 0xFFu);
          req[6] = (uint8_t)((missing_lo >> 16) & 0xFFu);
          emit(ctx, req);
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
