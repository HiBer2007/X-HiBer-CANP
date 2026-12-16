# X-HiBer-CANP

CAN 总线上的**数据包层**：把单包最长 192 字节的数据自动分片为 7 字节 CAN 帧载荷发送，接收端按分片位图乱序重组回整包；缺片通过 REQ 控制帧自动请求补发；建链时通过 CFG 控制帧协商接收能力；同一信道上的多个发送方用 2 位发送方标签多路复用。线上协议版本 3。

本文面向把本库集成进自己固件工程的嵌入式工程师，全部内容以仓库源码（`include/`、`src/module/`）为准。

## 定位

```
应用层（按类型收发整包）
  └─ X-HiBer-CANP   分片 / 重组 / 补发 / 能力协商 / 发送方标签多路复用
       ├─ X-HiBer-CAN    信道、标识符、环形接收缓冲（默认路径）
       └─ 外部 transport 任意 CAN 驱动（可选路径，完全绕过 X-HiBer-CAN）
            └─ X-HiBer-OS  tick / 线程抽象
```

- 语义是**包**：调用方一次提交一整包（1..192 字节），库负责分片、序号、重传缓存与接收端重组；上层按类型取回完整包。
- 本库不做字节流会话——那是 X-HiBer-CANStream 的职责，它构建在 CANP 之上。
- 本库不管理总线与过滤器——默认路径下由 X-HiBer-CAN 的信道承担；提供外部 `transport` 时甚至可以不经 X-HiBer-CAN，直接跑在裸机 HAL 驱动上。

## 特性

- **7 字节帧分片**：单包最长 192 字节 = 64 分片 × 每片 3 字节；`total_m1` 直接携带「包长 - 1」。
- **乱序重组**：每帧都带包长，任意分片都能建立重组槽（首片丢失不影响其余分片收齐）；分片位图允许乱序到达。
- **缺片补发**：缺片 20 ms 后发 REQ 控制帧；REQ 用「起始片 + 连续片数」区间语义，可覆盖全部 64 片；应答方按 (seq, total_m1, 发送方标签) 三重匹配缓存，防止误补。
- **能力协商**：建链后周期广播 CFG 声明本端突发窗口；发送端按对端声明的窗口节流推进分片，避免打爆对端接收侧。
- **多发送方标签多路复用**：每个节点带 0..3 发送方标签，接收端按 (类型, 序号, 标签) 独立重组各发送方的数据流，互不穿插。
- **版本协商冻结**：CFG 携带协议版本；对端版本不兼容时拒绝向其发送数据包，避免双方混跑重组出错误数据。
- **驱动无关**：默认经 X-HiBer-CAN 信道收发；也可注册外部 `transport` 回调，完全绕过 X-HiBer-CAN。
- 嵌入式约定：无虚函数、无异常、无 RTTI、无动态分配。

## 线上帧格式（协议版本 3）

每个 CAN 帧载荷固定 7 字节（X-HiBer-CAN TAG 编址模式下信道号占 1 字节，故统一按 7 字节设计）：

```text
byte0     type_id(6b) | SOS(1b) | LAST(1b)
byte1     seq                          整包序号（按类型独立滚动）
byte2     frag_idx(6b) | src_tag(2b)   分片下标 0..63 / 发送方标签 0..3
byte3     total_m1                     包长 - 1
byte4..6  数据                         每帧 3 字节
```

| 字段 | 含义 |
| --- | --- |
| `type_id` | 包类型号 0..62；63 保留给控制帧 |
| `SOS` / `LAST` | 整包首片 / 末片标记；SOS 片必须 `frag_idx == 0`，否则接收端拒帧 |
| `seq` | 整包序号，按类型独立滚动 |
| `frag_idx` | 分片下标 0..63（byte2 低 6 位） |
| `src_tag` | 发送方标签 0..3（byte2 高 2 位）；v3 起复用该字节高位，不占载荷 |
| `total_m1` | 包长 - 1；接收端由此精确还原包长与分片数，无需先收到首片 |

- 单包最大 **64 分片 × 3 字节 = 192 字节**（`XH_CANP_MAX_PACKET`）。
- 100 字节的包 = 34 分片。
- 协议 v2 及更早的帧 byte2 高 2 位恒 0（等效标签 0）；v1 的 `total_m1` 语义是「分片数 - 1」而非「包长 - 1」。三个版本互不兼容，靠 CFG 版本协商冻结（见下）。

### 控制帧

控制帧使用保留类型号 63，byte1 为命令字（`XH_CANP_Cmd`）：

| 命令 | byte1 | 载荷布局（byte2..6） | 用途 |
| --- | --- | --- | --- |
| `XH_CANP_CMD_REQ` | 1 | `[2]=seq [3]=total_m1 [4]=起始分片 [5]=连续缺片数(0=到末尾) [6]=原始发送方标签` | 请求补发指定分片区间；只有标签与 `[6]` 匹配的节点应答 |
| `XH_CANP_CMD_NAK` | 2 | — | 整包不可用（发送方重传缓存已淘汰） |
| `XH_CANP_CMD_CFG` | 3 | `[2]=声明方标签 [4]=本端可接受连续帧数 [5]=最大包长 [6]=协议版本` | 能力声明 |

### 补发（REQ）语义

- 接收槽缺片 20 ms 后发出 REQ，同一槽最短间隔 20 ms。
- REQ 是**区间请求**：`[4]=起始分片`，`[5]=连续缺片数`（0 表示请求到包末尾），可覆盖全部 64 片。
- 应答方三重匹配才回放缓存：REQ 的 `[6]` 标签 == 本端 `sender_tag`、缓存条目 `seq` 相符、缓存条目长度与 `[3]=total_m1` 相符。序号按类型独立滚动，跨类型同名序号很常见，长度不吻合的缓存绝不回放。
- 一次 REQ 最多补发 8 片（`kMaxReplayPerReq`），分批补回，避免一次性灌满对端接收侧。
- 重组槽在最近一次收到分片后 200 ms 仍未收齐即被放弃，不再请求。

### 协议版本与冻结规则

- 当前线上协议版本 **3**（分片头带发送方标签）。版本 2 为「包长-1」无标签版，版本 1 为旧「分片数-1」版；互不兼容。
- 双方建链后互相广播 CFG；收到声明即按**声明方标签**记录其版本与突发窗口（同一信道上多个对端各自分账）。
- 目标节点（`peer_tag` 标记的那个）声明的版本 ≠ 3 时：本端**拒绝向其发送数据包**（`Send` 返回 `XH_STATUS_NOT_SUPPORT`，`Stats.proto_mismatch` 计数），宁可报错也不把会让对端重组出错误数据的帧发出去。
- CFG 广播节奏：目标节点未声明时每 500 ms 广播一次；收到目标节点声明后停止周期广播，之后每 5 s 刷新一次。
- 对端声明的突发窗口按 1..32 生效（声明 0 按 1、大于 32 截断为 32）。

## 依赖与集成

| 依赖 | 用途 |
| --- | --- |
| X-HiBer-OS | `xh_def.h`（状态码）、tick / 线程抽象（`XH_OS_v1_TickGet` 等） |
| X-HiBer-CAN | 信道注册、帧收发、环形接收缓冲（默认路径；提供 `transport` 时不经它） |

```cmake
add_subdirectory(submodules/X-HiBer-OS)
add_subdirectory(submodules/X-HiBer-CAN)
add_subdirectory(submodules/X-HiBer-CANP)
target_link_libraries(app PRIVATE xhiber_canp)   # 目标别名 XH::canp
```

CMake 缓存变量：

| 变量 | 取值 | 默认 | 说明 |
| --- | --- | --- | --- |
| `XH_CANP_LIB_TYPE` | `STATIC` / `OBJECT` | `STATIC` | 库目标类型 |
| `XH_CANP_USE_CCM` | BOOL | `OFF` | X-HiBer-CCM 加速缓冲开关 |

其他：`cmake_minimum_required` 3.20，C 23 / C++ 17，关闭位置无关代码；头文件目录 `include/` 随目标 PUBLIC 传播；缓冲是否放入 CCM 由各配置结构体的 `use_ccm` 字段在运行时控制。

## 快速上手

C++（权威接口，`XH::CANP::v1` 为 inline namespace，可直接写 `XH::CANP::`）：

```cpp
#include "xh_canp.hpp"

static XH::CANP::Type g_imu;

void App_Init(void)
{
  XH_CANP_Config cfg = {};
  cfg.bus_index = 0u;             /* 使用哪条 CAN 总线 */
  cfg.device_id = 0x301u;          /* 本端接收 ID */
  cfg.peer_device_id = 0x302u;    /* 发送目标 ID */
  cfg.channel_id = -1;            /* <0 自动分配信道号 */
  cfg.use_ccm = true;
  cfg.ns = "canp:main";
  XH::CANP::Core::Init(&cfg);

  XH_CANP_TypeCfg tcfg = {};
  tcfg.max_size = 100u;           /* 该类型最大包长 */
  tcfg.rx_slots = 4u;             /* 并发重组槽数 */
  XH::CANP::Type::Register("imu", 1u, &tcfg, &g_imu);
}

void App_Start(void) { XH::CANP::Core::Start(); }

/* 泵线程：驱动接收、重组、补发与分片发送（应用自行创建） */
void CanpTask(void)
{
  for (;;) {
    XH::CANP::Core::Poll();
    XH_OS_v1_Delay(1u);
  }
}

void App_SendImu(const void *data, uint16_t len)
{
  (void)g_imu.Send(data, len);    /* 异步：入队后立即返回 */
}

void App_PumpImu(uint8_t *buf, uint16_t cap)
{
  const uint16_t n = g_imu.Receive(buf, cap);   /* 0 = 尚无完整包 */
  if (n != 0u) { /* 处理 n 字节整包 */ }
}
```

C 兼容层（`xh_canp.h`，与 C++ 一一对应的浅封装）：

```c
#include "xh_canp.h"

static void *g_imu;

void App_Init(void)
{
  XH_CANP_Config cfg = {
      .bus_index = 0u,
      .device_id = 0x301u,
      .peer_device_id = 0x302u,
      .channel_id = -1,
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
    XH_CANP_v1_Poll();            /* 必须周期调用 */
    XH_OS_v1_Delay(1u);
  }
}

void App_SendImu(const void *data, uint16_t len)
{
  (void)XH_CANP_v1_Send(g_imu, data, len, 0u);
}
```

## 配置参考

### XH_CANP_Config（`XH::CANP::Core::Init` / `XH_CANP_v1_Init`）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `bus_index` | `uint8_t` | 使用哪条 CAN 总线（`transport` 非空时忽略） |
| `device_id` | `uint16_t` | 本端设备 ID（接收标识符） |
| `peer_device_id` | `uint16_t` | 对端设备 ID（发送目标），0 表示与 `device_id` 相同 |
| `channel_id` | `int32_t` | X-HiBer-CAN 信道号；< 0 自动分配（`transport` 非空时忽略）。填固定信道号可与非本库对端互通——对端必须知道往帧里填哪个信道号 |
| `retrans_depth` | `uint8_t` | 重传缓存深度（包数），0 = 默认 8 |
| `rx_burst` | `uint8_t` | 本端可接受的连续帧数（随 CFG 声明出去，供对端节流），0 = 默认 32 |
| `rx_ring_size` | `uint16_t` | 帧接收环字节数，0 = 默认 4096，须为 2 的幂 |
| `use_ccm` | `bool` | 重组缓冲 / 缓存放入 CCM |
| `ns` | `const char *` | 信道命名，默认 `"canp:main"` |
| `thread` | `XH_OS_ThreadCfg` | 可选处理线程配置（见「行为与约束」） |
| `transport` | `const XH_CANP_Transport *` | 外部传输层；非空则完全绕过 X-HiBer-CAN，也不做信道注册，帧 ID / 信道号的编码由 transport 在收发时自行处理 |
| `sender_tag` | `uint8_t` | 本端发送方标签 0..3（协议 v3）：写进每个出帧分片头 byte2 高 2 位与 CFG 声明帧。同一目标面前多个发送方的标签必须互不相同。默认 0；大于 3 时 `Init` 返回 `XH_STATUS_ARG_ERR` |
| `peer_tag` | `uint8_t` | 发送目标节点的标签 0..3：本端发送节流窗口与协议版本冻结检查按该标签对端的 CFG 声明计算。默认 0 |
| `tag_peer_id[4]` | `uint16_t` | REQ 补发请求路由表：`tag_peer_id[t]` = 发送方标签 t 的节点设备 ID。接收端对标签 t 的包缺片时，补发请求发往该节点而不是主对端；0 表示没有（请求仍走主对端 `peer_device_id`）。仅 X-HiBer-CAN 信道路径生效 |
| `secondary_device_id` | `uint16_t` | 额外接收设备 ID（多发送方场景，0 = 不用）。副发送方把帧打到这个 ID 上，而不是与主发送方共用 `device_id`；须 ≠ 0 且 ≠ `device_id`，否则不注册 |

### XH_CANP_Transport（外部传输层）

| 字段 | 说明 |
| --- | --- |
| `ctx` | 回调上下文，原样传回 |
| `send` | 发送一帧（7 字节载荷）；返回 `XH_STATUS_OK` 表示已交给硬件，其余值视为发送失败，本库下一轮重发 |
| `recv` | 取一帧；>0 表示取到（`len` 写入载荷长度），0 表示当前没有数据 |

C++ 侧用 `XH::CANP::Transport` 的 `Bind`（成员函数式回调）或 `BindRaw`（C 函数指针）绑定，`Raw()` 取 C 结构体指针填进 `cfg.transport`。

### XH_CANP_TypeCfg（`XH::CANP::Type::Register` / `XH_CANP_v1_RegisterType`）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `max_size` | `uint16_t` | 该类型最大包长（字节），决定分片数与重组槽大小；须为 1..192，否则注册返回 `XH_STATUS_ARG_ERR` |
| `rx_slots` | `uint8_t` | 并发重组槽数；0 按 1 处理，上限 4 |
| `with_crc` | `bool` | 是否带整包 CRC16 |
| `use_ccm` | `bool` | 该类型缓冲放入 CCM |

### XH_CANP_Stats（`XH::CANP::Core::Stats` / `XH_CANP_v1_GetStats`）

| 字段 | 说明 |
| --- | --- |
| `tx_packets` / `tx_frames` | 已发整包数 / 已发帧数 |
| `rx_packets` / `rx_frames` | 已重组完成的整包数 / 已收帧数 |
| `crc_errors` | CRC 校验失败计数 |
| `retrans_requests` | 补发计数（当前按本端响应 REQ 回放出去的帧数计） |
| `reassembly_timeouts` | 重组超时计数 |
| `dropped` | 丢弃计数 |
| `peer_version` | 发送目标节点（`peer_tag` 标记的那个）上报的线上协议版本；0 表示还没收到过它的 CFG 声明 |
| `proto_mismatch` | 版本不兼容的检测次数；非 0 表示目标节点协议版本不同，本库已拒绝向其发送数据包 |
| `cfg_sent` / `cfg_ok` / `cfg_recv` | 本端 CFG 发送尝试次数 / 其中成功交给 CAN 的次数 / 收到的对端 CFG 次数 |

> 当前版本 `crc_errors`、`reassembly_timeouts`、`dropped` 恒为 0；诊断收发看 `rx_frames` / `rx_packets` / `retrans_requests` / `proto_mismatch`。

### 帧工具函数（`xh_canp_frame.h`）

`XH_CANP_FragCount` / `XH_CANP_FragLen` / `XH_CANP_BuildFrame` / `XH_CANP_ParseFrame` / `XH_CANP_BitmapSet` / `XH_CANP_BitmapTest` / `XH_CANP_BitmapFull`：纯函数、不依赖 HAL/RTOS，可在主机侧直接复用做协议工具或测试（`tests/host/` 下有对应单元测试）。

## 多发送方模型

同一信道上允许多个节点向同一接收端发包，互不穿插：

1. 每个发送节点配置一个 **`sender_tag`（0..3）**，写进每个出帧 byte2 高 2 位与 CFG 声明帧。
2. 接收端按 **(type_id, seq, src_tag)** 维护重组槽：不同发送方的分片各自独立成流。
3. 补发请求（REQ）byte6 携带**原始发送方标签**，只有该标签的节点应答——序号按类型独立滚动，多发送方场景下序号会撞，靠标签防止别的节点用同序号缓存误补。
4. 接收端用 **`tag_peer_id[t]`** 告诉本库标签 t 的节点在哪个设备 ID 上：对标签 t 的包缺片时，REQ 直接路由到那个节点，而不是主对端。

### 为什么禁止两个节点向同一标识符并发发送

CAN 只在标识符不同的帧之间仲裁分出先后。两个节点用**同一个标识符**并发发送时，仲裁段分不出胜负，数据相位互撞会使双方发送错误计数持续攀升，其中一方会被反复打进 bus-off。因此：

- 同一目标的多个发送方中，**只有主发送方**把帧打到接收端的主 ID（`device_id`）；
- **副发送方必须把帧打到接收端的独立接收 ID**：接收端配置 `secondary_device_id`（≠ 0 且 ≠ `device_id`），副发送方把自己的 `peer_device_id` 设为该值。接收端把该 ID 的帧泵进同一个重组器，按标签解复用。

### 配置示例（A、B 两个发送方 → 接收端 R，R 回发数据给 A）

| 节点 | `device_id` | `peer_device_id` | `sender_tag` | `peer_tag` | `secondary_device_id` | `tag_peer_id` |
| --- | --- | --- | --- | --- | --- | --- |
| R（接收端） | 0x301 | 0x310 | 0 | 1 | 0x305 | `[1]=0x310`、`[2]=0x320` |
| A（主发送方） | 0x310 | 0x301 | 1 | 0 | — | — |
| B（副发送方） | 0x320 | **0x305**（R 的独立接收 ID） | 2 | 0 | — | — |

要点：A 打到 R 的主 ID 0x301；B 打到 R 的 `secondary_device_id` 0x305，两条流不共用标识符；R 对标签 1 / 2 的包缺片时，REQ 分别路由到 0x310 / 0x320（即 A / B 各自的 `device_id`）。

R 端配置片段：

```c
XH_CANP_Config cfg = {
    .bus_index = 0u,
    .device_id = 0x301u,             /* 主接收 ID：A 的目标 */
    .peer_device_id = 0x310u,        /* 本端发送目标：A */
    .channel_id = -1,
    .sender_tag = 0u,
    .peer_tag = 1u,                  /* 目标节点 A 的标签 */
    .tag_peer_id = {0u, 0x310u, 0x320u, 0u},  /* 标签 1→A、2→B */
    .secondary_device_id = 0x305u,   /* 副发送方 B 的目标 ID */
};
```

### 外部传输层的限制

`transport` 非空时为**单对端**场景：数据帧与 REQ 都走同一个传输层，不支持 `tag_peer_id` 多目标路由。需要多发送方接收时使用 X-HiBer-CAN 信道路径。

## 行为与约束

**Poll 驱动**

- `XH::CANP::Core::Poll()` / `XH_CANP_v1_Poll()` 必须被周期调用（线程上下文，或无 RTOS 时的主循环），**不得在 ISR 里调用**：它从接收环取帧并重组、广播 CFG、推进分片发送、处理 REQ 超时。
- 单次 Poll 最多处理 256 帧（含 secondary 信道与 transport 轮询），避免长时间占用线程。
- `XH_CANP_Config.thread` 字段当前版本不被 `Init` / `Start` 读取：本库不创建泵线程，应用须自行起线程周期调用 Poll（`Start` 只校验初始化状态）。

**发送**

- `Send` 为**异步入队**：数据拷入发送槽与该类型的重传缓存（每类型 8 包环形）后立即返回，实际分片在 Poll 里按目标节点声明的突发窗口推进（未协商前按保守窗口 8）。
- 并发发送槽 2 个：都在忙时返回 `XH_STATUS_FULL`。
- `len == 0`、`len > max_size` 或 `len > 192` 返回 `XH_STATUS_SIZE_ERR`。
- `timeout_ms` 参数当前不使用。
- 目标节点协议版本不兼容时返回 `XH_STATUS_NOT_SUPPORT`（版本冻结规则见上）。

**接收**

- 每类型完成队列深度 4：满时丢最旧、保最新。
- `Receive` 返回实际长度；缓冲不足时按 `cap` 截断，且包仍被消费——缓冲区应不小于该类型 `max_size`。
- 同 (seq, src_tag) 但 `total_m1` 不一致视为序号冲突，该帧被拒绝。
- 重组槽全忙时抢占最久未更新的槽（被抢占的包计入内部丢弃）。

**容量上限**

| 项 | 上限 |
| --- | --- |
| 包类型数 | 4（`type_id` 0..62；63 保留控制帧） |
| 单包长度 | 192 字节（64 分片） |
| 每类型并发重组槽 | 4 |
| 每类型完成队列 | 4 |
| 每类型重传缓存 | 8 包（环形） |
| 并发发送槽 | 2 |
| 发送方标签 | 0..3 |

**初始化时序**

- `Init` 在外设初始化之后、RTOS 启动之前调用；`RegisterType` 仅初始化期使用（`ns` 仅用于调试与查找）。
- `Start` 在 RTOS 启动阶段调用（未 `Init` 时返回 `XH_STATUS_STATE_ERR`）；无 RTOS 时跳过 `Start`，主循环周期调 `Poll`。

## API 一览

- **C ABI（`xh_canp.h`，9 个函数）**：`XH_CANP_v1_Init`、`XH_CANP_v1_Start`、`XH_CANP_v1_RegisterType`、`XH_CANP_v1_TypeFind`、`XH_CANP_v1_Send`、`XH_CANP_v1_Receive`、`XH_CANP_v1_Poll`、`XH_CANP_v1_GetStats`、`XH_CANP_v1_Version`。
- **C++（`xh_canp.hpp`，权威接口）**：`XH::CANP::Transport`（`Bind` / `BindRaw` / `Raw`）、`XH::CANP::Core`（`Init` / `Start` / `Poll` / `Stats`）、`XH::CANP::Type`（`Register` / `Send` / `Receive` / `Handle` / `operator bool`）。
- **帧工具（`xh_canp_frame.h`，7 个纯函数）**：`FragCount` / `FragLen` / `BuildFrame` / `ParseFrame` / `BitmapSet` / `BitmapTest` / `BitmapFull`。

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/quickstart.md](docs/quickstart.md) | 引入、初始化时序、最小示例、外部传输层、多发送方配置、无 RTOS 用法、常见问题 |

## 性能与资源开销

链接期占用取自真实固件 Release 映像的逐库统计（`-Os`）：FLASH 3727 B / SRAM 13707 B，SRAM 以重组槽与重传缓存为主，`use_ccm` 可将其转入 CCM 池。分片帧的入队成本见 X-HiBer-CAN 的 `Write` 表项。

## 版本

- 库版本：`0.1.0`（`XH_CANP_v1_Version()`）。
- 线上协议版本：`3`（分片头带发送方标签；与 v1 / v2 互不兼容，靠 CFG 版本协商冻结）。
- API 版本：`v1`（C 层 `XH_CANP_v1_*`，C++ 层 `XH::CANP::v1`；将来加 v2 时切换 inline namespace 即可更换默认版本）。

## 许可

本项目采用 **OH IT'S HiBer'S SHIT 私有许可证（OIHS）版本 1.1**。OIHS 是私有、源码可用的许可证，不是开源许可证，不向公众授予使用许可。

除 OIHS 1.1 明确允许的情形外，任何使用均须取得单独的书面 OIHS-UAL；商业使用须取得明确允许商业使用的 UAL。官方发布的二进制发行文件可无需 UAL 用于非商业用途。贡献受 OIHS-CLA 管辖（参见 https://github.com/HiBer2007/OIHS）。

- 英文正式文本：[LICENSE](LICENSE)
- 中文译本：[LICENSE.CN](LICENSE.CN)

SPDX-License-Identifier: LicenseRef-OIHS-1.1
