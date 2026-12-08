/**
 * @file    canp_frame_test.c
 * @brief   X-HiBer-CANP 帧格式与位图工具的主机侧单元测试。
 *
 * 用法（主机）：
 *   gcc -O2 -I../../include -I../../../X-HiBer-Base/include \
 *       tests/host/canp_frame_test.c -o canp_frame_test && ./canp_frame_test
 */
#include <stdio.h>
#include <string.h>

#include "xh_canp_frame.h"

static int s_fail;

#define CHECK(cond, msg)                        \
  do {                                          \
    if (!(cond)) {                              \
      printf("FAIL: %s\n", (msg));              \
      ++s_fail;                                 \
    }                                           \
  } while (0)

int main(void)
{
  /* 1) 分片数量与最后一片长度 */
  CHECK(XH_CANP_FragCount(0u) == 0u, "frag count for 0");
  CHECK(XH_CANP_FragCount(1u) == 1u, "frag count for 1");
  CHECK(XH_CANP_FragCount(3u) == 1u, "frag count for 3");
  CHECK(XH_CANP_FragCount(4u) == 2u, "frag count for 4");
  CHECK(XH_CANP_FragCount(192u) == 64u, "frag count for max packet");
  CHECK(XH_CANP_FragLen(4u, 0u) == 3u, "frag len full");
  CHECK(XH_CANP_FragLen(4u, 1u) == 1u, "frag len tail");
  CHECK(XH_CANP_FragLen(4u, 2u) == 0u, "frag len beyond");

  /* 2) 组帧/解帧往返 */
  uint8_t frame[XH_CANP_FRAME_BYTES] = {0};
  XH_CANP_BuildFrame(frame, 5u, 0xABu, 2u, 9u, false, false, 0u);
  XH_CANP_Header hdr;
  CHECK(XH_CANP_ParseFrame(frame, XH_CANP_FRAME_BYTES, &hdr), "parse roundtrip");
  CHECK(hdr.type_id == 5u, "type id");
  CHECK(hdr.seq == 0xABu, "seq");
  CHECK(hdr.frag_idx == 2u, "frag idx");
  CHECK(hdr.src_tag == 0u, "src tag zero");
  CHECK(hdr.total_m1 == 9u, "total_m1");
  CHECK(hdr.total_len == 10u, "total_len");
  CHECK(!hdr.start && !hdr.last, "flags clear");

  XH_CANP_BuildFrame(frame, 62u, 0u, 0u, 0u, true, true, 3u);
  CHECK(XH_CANP_ParseFrame(frame, XH_CANP_FRAME_BYTES, &hdr), "parse flags");
  CHECK(hdr.type_id == 62u, "type id max");
  CHECK(hdr.start && hdr.last, "flags set");
  CHECK(hdr.src_tag == 3u, "src tag max");

  /* 发送方标签与分片下标共用 byte2：标签 3、分片 63 互不干扰 */
  XH_CANP_BuildFrame(frame, 1u, 0x7Fu, 63u, 191u, false, false, 3u);
  CHECK(XH_CANP_ParseFrame(frame, XH_CANP_FRAME_BYTES, &hdr), "parse tag+frag");
  CHECK(hdr.src_tag == 3u, "tag preserved with frag 63");
  CHECK(hdr.frag_idx == 63u, "frag preserved with tag 3");

  /* 3) 非法帧被拒绝 */
  uint8_t bad[XH_CANP_FRAME_BYTES] = {0};
  bad[2] = 5u; /* frag_idx > total_m1（掩码后仍是 5） */
  bad[3] = 3u;
  CHECK(!XH_CANP_ParseFrame(bad, XH_CANP_FRAME_BYTES, &hdr), "reject frag_idx overflow");
  CHECK(!XH_CANP_ParseFrame(frame, XH_CANP_FRAME_BYTES - 1u, &hdr), "reject short frame");

  /* 4) 位图：乱序到达后判定完整 */
  uint64_t bitmap = 0u;
  const uint32_t frags = XH_CANP_FragCount(10u); /* 4 片 */
  const uint32_t order[4] = {2u, 0u, 3u, 1u};
  for (uint32_t i = 0u; i < 4u; ++i) {
    XH_CANP_BitmapSet(&bitmap, order[i]);
    const bool full = XH_CANP_BitmapFull(bitmap, frags);
    if (i < 3u) {
      CHECK(!full, "not full before last fragment");
    } else {
      CHECK(full, "full after out-of-order arrival");
    }
  }
  CHECK(XH_CANP_BitmapTest(bitmap, 3u), "bit set");
  CHECK(!XH_CANP_BitmapTest(bitmap, 4u), "bit clear beyond");

  /* 5) 边界：64 片全满 */
  uint64_t all = 0u;
  for (uint32_t i = 0u; i < 64u; ++i) {
    XH_CANP_BitmapSet(&all, i);
  }
  CHECK(XH_CANP_BitmapFull(all, 64u), "64 fragments full");

  if (s_fail == 0) {
    printf("OK: canp frame format tests passed\n");
    return 0;
  }
  printf("FAILED: %d checks\n", s_fail);
  return 1;
}
