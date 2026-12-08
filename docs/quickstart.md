# 快速开始

面向把 X-HiBer-CANP 集成进自己固件工程的工程师。完整行为与配置逐字段说明见 [README](../README.md)。

## 1. 引入

```bash
git submodule add https://github.com/HiBer2007/X-HiBer-CANP.git submodules/X-HiBer-CANP
```

```cmake
add_subdirectory(submodules/X-HiBer-OS)
add_subdirectory(submodules/X-HiBer-CAN)
add_subdirectory(submodules/X-HiBer-CANP)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE xhiber_canp)   # 别名 XH::canp
```

CMake 缓存变量：`XH_CANP_LIB_TYPE`（`STATIC` / `OBJECT`，默认 `STATIC`）、`XH_CANP_USE_CCM`（BOOL，默认 `OFF`）。

## 2. 初始化时序

所有 X-HiBer 库遵守同一规则：

1. **Init**：在 `main()` 里、外设初始化之后、RTOS 启动之前完成，只做绑定与注册，不调用任何 RTOS API。
2. **Start**：在 RTOS 启动阶段调用。

对本库的补充规则：

- `XH::CANP::Core::Start()` 只校验初始化状态，**不创建线程**（`XH_CANP_Config.thread` 字段当前不被读取）。泵必须由应用线程驱动：RTOS 工程里起一个线程周期调用 `XH::CANP::Core::Poll()`；无 RTOS 时在主循环里调。
- 调用顺序：`XH_OS_v1_Init` → X-HiBer-CAN 总线初始化（按其文档）→ `XH::CANP::Core::Init(&cfg)` → `XH::CANP::Type::Register(...)`（按需注册多个类型）→ RTOS 启动 → `Core::Start()` → 泵线程开始周期 `Poll()`。
- 两端的 `device_id` 必须不同，且各自把对方的 ID 填进 `peer_device_id`；`RegisterType` 仅初始化期使用。

## 3. 最小示例（C++，`XH::CANP::v1`）

```cpp
#include "xh_canp.hpp"

static XH::CANP::Type g_imu;

void App_Init(void)
{
  XH_CANP_Config cfg = {};
  cfg.bus_index = 0u;
  cfg.device_id = 0x301u;          /* 本端接收 ID */
  cfg.peer_device_id = 0x302u;    /* 对端 ID（发送目标） */
  cfg.channel_id = -1;            /* <0 自动分配信道号 */
  cfg.rx_burst = 32u;             /* 本端可接受的连续帧数（随 CFG 声明） */
  cfg.use_ccm = true;
  cfg.ns = "canp:main";
  XH::CANP::Core::Init(&cfg);

  XH_CANP_TypeCfg tcfg = {};
  tcfg.max_size = 100u;           /* 该类型最大包长（1..192） */
  tcfg.rx_slots = 4u;             /* 并发重组槽数（0 按 1，上限 4） */
  XH::CANP::Type::Register("imu", 1u, &tcfg, &g_imu);
}

void App_Start(void) { XH::CANP::Core::Start(); }

/* 泵线程入口：驱动接收、重组、补发与分片发送 */
void CanpTask(void)
{
  for (;;) {
    XH::CANP::Core::Poll();
    XH_OS_v1_Delay(1u);
  }
}

void App_SendImu(const void *data, uint16_t len)
{
  /* 异步入队；并发发送槽 2 个，满时返回 XH_STATUS_FULL */
  (void)g_imu.Send(data, len);
}

void App_PumpImu(void)
{
  uint8_t buf[100];
  const uint16_t n = g_imu.Receive(buf, sizeof(buf));  /* 0 = 尚无完整包 */
  if (n != 0u) { /* 处理 n 字节整包 */ }
}
```

## 4. 最小示例（C，`xh_canp.h`）

```c
#include "xh_canp.h"

static void *g_imu = nullptr;

void App_Init(void)
{
  XH_CANP_Config cfg = {
      .bus_index = 0u,
      .device_id = 0x301u,
      .peer_device_id = 0x302u,
      .channel_id = -1,
      .rx_burst = 32u,
      .use_ccm = true,
      .ns = "canp:main",
  };
  (void)XH_CANP_v1_Init(&cfg);

  XH_CANP_TypeCfg tcfg = {.max_size = 100u, .rx_slots = 4u};
  (void)XH_CANP_v1_RegisterType("imu", 1u, &tcfg, &g_imu);
}

void CanpTask(void)
{
  for (;;) {
    uint8_t buf[100];
    const uint16_t n = XH_CANP_v1_Receive(g_imu, buf, sizeof(buf));
    if (n != 0u) { /* 处理整包 */ }
    XH_CANP_v1_Poll();
    XH_OS_v1_Delay(1u);
  }
}

void App_SendImu(const void *data, uint16_t len)
{
  (void)XH_CANP_v1_Send(g_imu, data, len, 0u);
}

/* 也可按类型号在别处取回句柄： */
void *type = nullptr;
void App_Lookup(void) { type = XH_CANP_v1_TypeFind(1u); }
```

## 5. 外部传输层（不经 X-HiBer-CAN）

用自己的 CAN 驱动（例如裸机 HAL）直接供帧时，绑定 `transport` 回调；此时 `bus_index` / `device_id` / `channel_id` 被忽略，也不做信道注册，帧 ID 与信道号的编码由你的驱动在收发时处理：

```cpp
#include "xh_canp.hpp"

static XH_Status TrSend(void *ctx, const uint8_t *data, uint8_t len)
{
  /* 把 7 字节载荷交给硬件；失败返回非 OK，本库下一轮重发 */
  return MyCan_WriteFrame(reinterpret_cast<MyCan *>(ctx), data, len);
}

static uint32_t TrRecv(void *ctx, uint8_t *data, uint8_t *len)
{
  /* 从驱动取一帧；>0 表示取到，0 表示当前没有 */
  return MyCan_ReadFrame(reinterpret_cast<MyCan *>(ctx), data, len);
}

void App_InitTransport(MyCan *can)
{
  XH::CANP::Transport tr;
  tr.Bind(can, TrSend, TrRecv);    /* 或 BindRaw(ctx, send, recv) */

  XH_CANP_Config cfg = {};
  cfg.transport = tr.Raw();       /* 非空即完全绕过 X-HiBer-CAN */
  cfg.sender_tag = 0u;
  XH::CANP::Core::Init(&cfg);
  /* 此后 Poll() 会轮询 transport->recv 取帧，发送也走 transport->send */
}
```

规则：外部 transport 是**单对端**场景，不支持 `tag_peer_id` 多目标 REQ 路由；需要多发送方接收时使用 X-HiBer-CAN 信道路径。

## 6. 多发送方配置

三个节点（主发送方 A、副发送方 B 都向 R 发包，R 回发 A）：

| 节点 | `device_id` | `peer_device_id` | `sender_tag` | `peer_tag` | `secondary_device_id` | `tag_peer_id` |
| --- | --- | --- | --- | --- | --- | --- |
| R（接收端） | 0x301 | 0x310 | 0 | 1 | 0x305 | `[1]=0x310`、`[2]=0x320` |
| A（主发送方） | 0x310 | 0x301 | 1 | 0 | — | — |
| B（副发送方） | 0x320 | **0x305** | 2 | 0 | — | — |

```c
/* 接收端 R */
XH_CANP_Config cfg = {
    .bus_index = 0u,
    .device_id = 0x301u,           /* 主接收 ID：A 的目标 */
    .peer_device_id = 0x310u,      /* 本端发送目标：A */
    .channel_id = -1,
    .sender_tag = 0u,
    .peer_tag = 1u,                /* 目标节点 A 的标签 */
    .tag_peer_id = {0u, 0x310u, 0x320u, 0u},
    .secondary_device_id = 0x305u, /* 副发送方 B 的目标 ID */
};

/* 主发送方 A */
XH_CANP_Config cfg_a = {
    .bus_index = 0u,
    .device_id = 0x310u,
    .peer_device_id = 0x301u,      /* 打到 R 的主 ID */
    .channel_id = -1,
    .sender_tag = 1u,
    .peer_tag = 0u,                /* R 的标签 */
};

/* 副发送方 B */
XH_CANP_Config cfg_b = {
    .bus_index = 0u,
    .device_id = 0x320u,
    .peer_device_id = 0x305u,      /* 打到 R 的独立接收 ID，禁止与 A 共用 0x301 */
    .channel_id = -1,
    .sender_tag = 2u,
    .peer_tag = 0u,
};
```

规则：

- 同一目标面前各发送方的 `sender_tag` 必须互不相同（0..3）。
- 禁止两个节点向**同一个标识符**并发发送：仲裁段分不出胜负、数据相位互撞，会把其中一方反复打进 bus-off。副发送方必须打到接收端的 `secondary_device_id` 上。
- 接收端对标签 t 的包缺片时，REQ 路由到 `tag_peer_id[t]`；REQ 帧本身携带原始发送方标签，只有标签匹配的节点应答。

## 7. 无 RTOS 用法

```c
XH_OS_Config os_cfg = {.tick_fn = HAL_GetTick};
(void)XH_OS_v1_Init(&os_cfg);

/* X-HiBer-CAN 总线初始化，然后： */
(void)XH_CANP_v1_Init(&cfg);
(void)XH_CANP_v1_RegisterType("imu", 1u, &tcfg, &g_imu);
/* 不调用 XH_CANP_v1_Start() */

for (;;) {
  uint8_t buf[100];
  const uint16_t n = XH_CANP_v1_Receive(g_imu, buf, sizeof(buf));
  if (n != 0u) { /* 处理整包 */ }
  XH_CANP_v1_Poll();              /* 时序由主循环决定 */
}
```

## 8. 常见问题

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| `Send` 返回 `XH_STATUS_FULL` | 两个并发发送槽都在忙 | 等 Poll 把当前分片推进完再发；持续出现说明总线速率跟不上发送频率 |
| `Send` 返回 `XH_STATUS_NOT_SUPPORT` | 目标节点协议版本与本端（v3）不兼容 | 检查 `Stats.proto_mismatch` 与 `peer_version`；两端必须使用同一协议版本 |
| `Send` 返回 `XH_STATUS_SIZE_ERR` | `len` 为 0、超过类型 `max_size` 或超过 192 | 调大 `max_size` 或拆包 |
| 收不到完整包 | 分片丢失且尚未补齐，或重传缓存已被新包淘汰（每类型 8 包环形） | 看 `Stats.rx_frames` 是否在涨（链路通）、`retrans_requests` 是否在涨（在补发）；必要时降低发送频率让补发先完成 |
| `Receive` 一直返回 0 | 类型未注册、`type_id` 与对端不一致 | 核对两端 `RegisterType` 的线上类型号 |
| 收到过包但内容错乱 | 同 (seq, tag) 下 `total_m1` 冲突或两端版本不一致 | 确认两端协议版本一致；检查是否有节点用了重复的 `sender_tag` |
| 单包大、后段经常缺 | 发送突发超过对端声明窗口，或对端接收环太小 | 确认 CFG 协商已生效（`cfg_recv` 非 0）；加大对端 `rx_ring_size`（须为 2 的幂） |
| 补发一直不完成 | REQ 只对「发送方重传缓存仍持有该包」有效 | 加快补发节奏（缩短 Poll 周期），或减少该类型在途包数量使缓存不被过早淘汰 |

## 相关文档

| 文档 | 内容 |
| --- | --- |
| [README](../README.md) | 帧格式、配置逐字段参考、多发送方模型、行为与约束 |
