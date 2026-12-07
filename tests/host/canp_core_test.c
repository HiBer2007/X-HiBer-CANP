/**
 * @file    canp_core_test.c
 * @brief   CANP 重组核心的主机侧测试：模拟丢片 + 补发恢复。
 *
 * 用法：
 *   gcc -O2 -I../../include -I../../src/module -I../../../X-HiBer-Base/include \
 *       tests/host/canp_core_test.c ../../src/module/xh_canp_core.c -o canp_core_test
 *
 * 场景：发送 100 字节包（分 34 片），首轮故意丢 3 片；接收端超时后发 REQ，
 *       发送端据位图补发，最终必须字节级还原。
 */
#include <stdio.h>
#include <string.h>

#include "xh_canp_core.h"

#define TYPE_ID 1u
#define PAYLOAD_LEN 100u

static uint8_t s_packet[PAYLOAD_LEN];
static uint8_t s_frames[64][XH_CANP_FRAME_BYTES];
static bool s_frag_sent[64];
static uint8_t s_frag_count;
static uint32_t s_req_count;
static uint8_t s_req_bitmap[4];
static bool s_drop_enabled = true;
static const uint32_t s_drop_list[3] = {2u, 7u, 20u};

static XH_CANP_Core s_core;

/* 发送端：把整包切成帧 */
static void BuildFrames(void)
{
  s_frag_count = (uint8_t)XH_CANP_FragCount(PAYLOAD_LEN);
  for (uint8_t i = 0u; i < s_frag_count; ++i) {
    XH_CANP_BuildFrame(s_frames[i], TYPE_ID, 0x11u, i, (uint8_t)(s_frag_count - 1u), i == 0u,
                       i + 1u == s_frag_count);
    const uint32_t offset = i * XH_CANP_DATA_BYTES;
    for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
      s_frames[i][XH_CANP_HEADER_BYTES + k] = (offset + k < PAYLOAD_LEN) ? s_packet[offset + k] : 0u;
    }
  }
}

/* 接收端补发请求回调 */
static void OnEmit(void *ctx, const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  (void)ctx;
  if ((frame[0] & 0x3Fu) != XH_CANP_CONTROL_TYPE) {
    return; /* 只关心控制帧 */
  }
  if (frame[1] != XH_CANP_CMD_REQ) {
    return;
  }
  ++s_req_count;
  memcpy(s_req_bitmap, &frame[4], 3u);
}

/* 发送端按位图补发 */
static void ReplayMissing(uint32_t now_ms)
{
  for (uint8_t i = 0u; i < s_frag_count; ++i) {
    const bool missing = (i < 24u) && ((s_req_bitmap[i / 8u] & (1u << (i % 8u))) != 0u);
    if (missing && !s_frag_sent[i]) {
      s_frag_sent[i] = true;
      (void)XH_CANP_CoreRx(&s_core, s_frames[i], now_ms, OnEmit, nullptr);
    }
  }
}

int main(void)
{
  for (uint32_t i = 0u; i < PAYLOAD_LEN; ++i) {
    s_packet[i] = (uint8_t)(i * 7u + 3u);
  }
  XH_CANP_CoreInit(&s_core);
  if (XH_CANP_CoreAddType(&s_core, TYPE_ID, PAYLOAD_LEN, 2) < 0) {
    printf("FAIL: add type\n");
    return 1;
  }
  BuildFrames();

  /* 回归：非首片在没有对应重组槽时必须丢弃，不得新建 total_m1=0 的僵尸槽。
     历史上这里会留下僵尸槽 → CoreTick 发出 REQ(total_m1=0) → 对端补发一片
     → 接收端凑出 3 字节的假整包（硬件上表现为 pbad 持续增长）。 */
  {
    uint8_t stray[XH_CANP_FRAME_BYTES] = {0};
    uint8_t tmp[XH_CANP_MAX_PACKET];
    XH_CANP_BuildFrame(stray, TYPE_ID, 0x22u, 5u, 33u, false, false);
    if (XH_CANP_CoreRx(&s_core, stray, 10u, OnEmit, nullptr)) {
      printf("FAIL: stray non-start fragment accepted\n");
      return 1;
    }
    XH_CANP_CoreTick(&s_core, 100u, 200u, OnEmit, nullptr);
    if (s_req_count != 0u) {
      printf("FAIL: REQ emitted for stray fragment\n");
      return 1;
    }
    if (XH_CANP_CoreRead(&s_core, TYPE_ID, tmp, sizeof(tmp)) != 0u) {
      printf("FAIL: packet produced from stray fragment\n");
      return 1;
    }
  }

  /* 首轮：丢 3 片 */
  uint32_t now = 1000u;
  for (uint8_t i = 0u; i < s_frag_count; ++i) {
    bool drop = false;
    if (s_drop_enabled) {
      for (uint32_t d = 0u; d < 3u; ++d) {
        if (s_drop_list[d] == i) {
          drop = true;
        }
      }
    }
    if (drop) {
      continue;
    }
    s_frag_sent[i] = true;
    (void)XH_CANP_CoreRx(&s_core, s_frames[i], now, OnEmit, nullptr);
  }

  uint8_t out[XH_CANP_MAX_PACKET];
  if (XH_CANP_CoreRead(&s_core, TYPE_ID, out, sizeof(out)) != 0u) {
    printf("FAIL: packet completed despite dropped fragments\n");
    return 1;
  }

  /* 超时 → 发 REQ → 补发 → 完成 */
  now += 30u;
  XH_CANP_CoreTick(&s_core, now, 200u, OnEmit, nullptr);
  if (s_req_count == 0u) {
    printf("FAIL: no retransmission request emitted\n");
    return 1;
  }
  ReplayMissing(now);

  const uint16_t got = XH_CANP_CoreRead(&s_core, TYPE_ID, out, sizeof(out));
  if (got == 0u) {
    printf("FAIL: packet not completed after replay\n");
    return 1;
  }
  /* 核心按类型 max_size 裁剪（分片按 3 字节对齐，末片可能带填充） */
  uint32_t expect = XH_CANP_FragCount(PAYLOAD_LEN) * XH_CANP_DATA_BYTES;
  if (expect > PAYLOAD_LEN) {
    expect = PAYLOAD_LEN;
  }
  if (got != expect) {
    printf("FAIL: length %u != %u\n", got, expect);
    return 1;
  }
  for (uint32_t i = 0u; i < PAYLOAD_LEN; ++i) {
    if (out[i] != s_packet[i]) {
      printf("FAIL: byte %u mismatch\n", i);
      return 1;
    }
  }

  printf("OK: reassembled %u bytes after %u REQ, %u frames\n", PAYLOAD_LEN, s_req_count,
         s_frag_count);
  return 0;
}
