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
static uint8_t s_req_first;
static uint8_t s_req_count_frags;
static uint8_t s_req_total_m1;
static bool s_drop_enabled = true;
static const uint32_t s_drop_list[3] = {2u, 7u, 20u};

static XH_CANP_Core s_core;

/* 发送端：把整包切成帧 */
static void BuildFrames(void)
{
  s_frag_count = (uint8_t)XH_CANP_FragCount(PAYLOAD_LEN);
  for (uint8_t i = 0u; i < s_frag_count; ++i) {
    XH_CANP_BuildFrame(s_frames[i], TYPE_ID, 0x11u, i, (uint8_t)(PAYLOAD_LEN - 1u), i == 0u,
                       i + 1u == s_frag_count, 0u);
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
  s_req_total_m1 = frame[3];
  s_req_first = frame[4];
  s_req_count_frags = frame[5];
}

/* 发送端按位图补发 */
static void ReplayMissing(uint32_t now_ms)
{
  /* 区间语义：[first, first+count)，count==0 表示到末尾 */
  const uint32_t last = (s_req_count_frags == 0u)
                            ? (uint32_t)s_frag_count
                            : ((uint32_t)s_req_first + s_req_count_frags);
  for (uint32_t i = s_req_first; (i < last) && (i < s_frag_count); ++i) {
    if (!s_frag_sent[i]) {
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

  /* 回归 1：任意分片都能建立重组槽（首片丢失也要能收齐），且不会因为
     total_m1 未知而产出 3 字节假整包。 */
  {
    uint8_t stray[XH_CANP_FRAME_BYTES] = {0};
    uint8_t tmp[XH_CANP_MAX_PACKET];
    /* 只给一片中间片：能接受，但不能立刻交付整包 */
    XH_CANP_BuildFrame(stray, TYPE_ID, 0x22u, 5u, (uint8_t)(PAYLOAD_LEN - 1u), false, false, 0u);
    (void)XH_CANP_CoreRx(&s_core, stray, 10u, OnEmit, nullptr);
    if (XH_CANP_CoreRead(&s_core, TYPE_ID, tmp, sizeof(tmp)) != 0u) {
      printf("FAIL: single middle fragment produced a packet\n");
      return 1;
    }
    /* 超时后应当请求补片，且请求里的 total_m1 必须是真实的 33，不能是 0 */
    s_req_count = 0u;
    XH_CANP_CoreTick(&s_core, 130u, 400u, OnEmit, nullptr);
    if ((s_req_count == 0u) || (s_req_total_m1 != (uint8_t)(PAYLOAD_LEN - 1u))) {
      printf("FAIL: REQ total_m1=%u (expect %u)\n", s_req_total_m1, (unsigned)(PAYLOAD_LEN - 1u));
      return 1;
    }
    /* 该槽不能污染后续正常包：把它耗到超时释放 */
    XH_CANP_CoreTick(&s_core, 800u, 400u, OnEmit, nullptr);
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

  /* 超时 → 发 REQ → 补发。区间请求一次只覆盖一段连续缺片，
     因此要多轮「请求 + 补发」才能收敛（这正是硬件上的真实节奏）。 */
  bool any_req = false;
  for (uint32_t round = 0u; round < 8u; ++round) {
    now += 150u;
    const uint32_t before = s_req_count;
    XH_CANP_CoreTick(&s_core, now, 200u, OnEmit, nullptr);
    if (s_req_count == before) {
      break;
    }
    any_req = true;
    ReplayMissing(now);
  }
  if (!any_req) {
    printf("FAIL: no retransmission request emitted\n");
    return 1;
  }

  const uint16_t got = XH_CANP_CoreRead(&s_core, TYPE_ID, out, sizeof(out));
  if (got == 0u) {
    printf("FAIL: packet not completed after replay\n");
    return 1;
  }
  /* 核心按类型 max_size 裁剪（分片按 3 字节对齐，末片可能带填充） */
  uint32_t expect = PAYLOAD_LEN;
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

  /* 协议 v3 的核心动机：同一类型、同一序号、不同发送方标签的两条流
     交错到达时必须各自独立重组、字节级不串。 */
  {
    XH_CANP_Core core2;
    XH_CANP_CoreInit(&core2);
    if (XH_CANP_CoreAddType(&core2, TYPE_ID, 10u, 4) < 0) {
      printf("FAIL: add type for multi-sender test\n");
      return 1;
    }
    uint8_t fa[XH_CANP_FRAME_BYTES] = {0};
    uint8_t fb[XH_CANP_FRAME_BYTES] = {0};
    uint8_t a[10];
    uint8_t b[10];
    for (uint32_t i = 0u; i < 10u; ++i) {
      a[i] = (uint8_t)(0xA0u + i);
      b[i] = (uint8_t)(0x5Fu - i);
    }
    for (uint8_t frag = 0u; frag < 4u; ++frag) {
      XH_CANP_BuildFrame(fa, TYPE_ID, 0x77u, frag, 9u, frag == 0u, frag + 1u == 4u, 0u);
      XH_CANP_BuildFrame(fb, TYPE_ID, 0x77u, frag, 9u, frag == 0u, frag + 1u == 4u, 1u);
      for (uint32_t k = 0u; k < XH_CANP_DATA_BYTES; ++k) {
        const uint32_t off = frag * XH_CANP_DATA_BYTES + k;
        fa[XH_CANP_HEADER_BYTES + k] = (off < 10u) ? a[off] : 0u;
        fb[XH_CANP_HEADER_BYTES + k] = (off < 10u) ? b[off] : 0u;
      }
      /* 同序号同分片号交错喂给重组器：没有标签时这必然互相污染 */
      (void)XH_CANP_CoreRx(&core2, fa, 2000u, nullptr, nullptr);
      (void)XH_CANP_CoreRx(&core2, fb, 2000u, nullptr, nullptr);
    }
    uint8_t out_a[10];
    uint16_t got_a = XH_CANP_CoreRead(&core2, TYPE_ID, out_a, sizeof(out_a));
    uint8_t out_b[10];
    uint16_t got_b = XH_CANP_CoreRead(&core2, TYPE_ID, out_b, sizeof(out_b));
    if ((got_a != 10u) || (got_b != 10u)) {
      printf("FAIL: multi-sender streams incomplete (%u, %u)\n", got_a, got_b);
      return 1;
    }
    if ((memcmp(out_a, a, 10u) != 0) || (memcmp(out_b, b, 10u) != 0)) {
      printf("FAIL: multi-sender streams corrupted\n");
      return 1;
    }
    printf("OK: multi-sender demux (same seq, tags 0/1) both byte-exact\n");
  }
  return 0;
}
