/**
 * @file    canp_loss_test.c
 * @brief   CANP 丢片注入恢复测试：逐个丢一片，必须 100% 恢复。
 *
 * 用法：
 *   gcc -O2 -I../../include -I../../src/module -I../../../X-HiBer-Base/include \
 *       tests/host/canp_loss_test.c ../../src/module/xh_canp_core.c -o canp_loss_test
 *
 * 背景：补发请求原来是 3 字节位图，只能表达前 24 片；34 片的包后半段永远
 *       请求不到，投递率因此卡在 ~90%。改成区间语义后本测试必须全绿。
 */
#include <stdio.h>
#include <string.h>

#include "xh_canp_core.h"

#define TYPE_ID 1u
#define PAYLOAD_LEN 100u

static uint8_t s_packet[PAYLOAD_LEN];
static uint8_t s_frames[64][XH_CANP_FRAME_BYTES];
static uint32_t s_req_count;
static uint32_t s_req_first;
static uint32_t s_req_count_frags;
static XH_CANP_Core s_core;

static void OnEmit(void *ctx, const uint8_t frame[XH_CANP_FRAME_BYTES])
{
  (void)ctx;
  if ((frame[0] & 0x3Fu) != XH_CANP_CONTROL_TYPE) {
    return;
  }
  if (frame[1] != XH_CANP_CMD_REQ) {
    return;
  }
  ++s_req_count;
  s_req_first = frame[4];
  s_req_count_frags = frame[5];
}

int main(void)
{
  for (uint32_t i = 0u; i < PAYLOAD_LEN; ++i) {
    s_packet[i] = (uint8_t)(i * 7u + 3u);
  }
  const uint32_t frags = XH_CANP_FragCount(PAYLOAD_LEN);
  for (uint32_t i = 0u; i < frags; ++i) {
    XH_CANP_BuildFrame(s_frames[i], TYPE_ID, 0x33u, (uint8_t)i, (uint8_t)(PAYLOAD_LEN - 1u), i == 0u,
                       i + 1u == frags, 0u);
    const uint32_t offset = i * XH_CANP_DATA_BYTES;
    for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
      s_frames[i][XH_CANP_HEADER_BYTES + k] =
          (offset + k < PAYLOAD_LEN) ? s_packet[offset + k] : 0u;
    }
  }

  uint32_t expect = frags * XH_CANP_DATA_BYTES;
  if (expect > PAYLOAD_LEN) {
    expect = PAYLOAD_LEN;
  }

  for (uint32_t drop = 0u; drop < frags; ++drop) {
    XH_CANP_CoreInit(&s_core);
    if (XH_CANP_CoreAddType(&s_core, TYPE_ID, PAYLOAD_LEN, 4) < 0) {
      printf("FAIL: add type\n");
      return 1;
    }
    s_req_count = 0u;
    s_req_first = 0u;
    s_req_count_frags = 0u;

    uint32_t now = 1000u;
    for (uint32_t i = 0u; i < frags; ++i) {
      if (i == drop) {
        continue;
      }
      (void)XH_CANP_CoreRx(&s_core, s_frames[i], now, OnEmit, nullptr);
    }

    uint8_t out[XH_CANP_MAX_PACKET];
    if (XH_CANP_CoreRead(&s_core, TYPE_ID, out, sizeof(out)) != 0u) {
      printf("FAIL: drop=%u 有缺口却交付了整包\n", drop);
      return 1;
    }

    now += 150u;
    XH_CANP_CoreTick(&s_core, now, 400u, OnEmit, nullptr);
    if (s_req_count == 0u) {
      printf("FAIL: drop=%u 没有发出补发请求\n", drop);
      return 1;
    }
    if (s_req_first > drop || (drop >= (s_req_first + (s_req_count_frags == 0u ? frags : s_req_count_frags)))) {
      printf("FAIL: drop=%u 请求区间 [%u,+%u) 不包含缺片\n", drop, s_req_first, s_req_count_frags);
      return 1;
    }

    /* 按请求区间补发 */
    const uint32_t last = (s_req_count_frags == 0u) ? frags : (s_req_first + s_req_count_frags);
    for (uint32_t f = s_req_first; f < last; ++f) {
      (void)XH_CANP_CoreRx(&s_core, s_frames[f], now, OnEmit, nullptr);
    }

    const uint16_t got = XH_CANP_CoreRead(&s_core, TYPE_ID, out, sizeof(out));
    if (got != expect) {
      printf("FAIL: drop=%u 恢复后长度 %u != %u\n", drop, got, expect);
      return 1;
    }
    if (memcmp(out, s_packet, PAYLOAD_LEN) != 0) {
      printf("FAIL: drop=%u 恢复后内容不一致\n", drop);
      return 1;
    }
  }

  printf("OK: %u 个丢片位置全部 100%% 恢复（每包 %u 片）\n", frags, frags);
  return 0;
}
