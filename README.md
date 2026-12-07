# X-HiBer-CANP

CAN **数据包层**：把超过 8 字节的数据切成 CAN 帧发送，在对端按分片位图重组回整包。
支持乱序到达、缺片补发、能力协商（突发窗口）与重传缓存。

## 帧格式

每帧固定 7 字节载荷（TAG 模式下由 CAN 层去掉信道号后得到）：

```
[0] type_id(6b) | SOS(1b) | LAST(1b)
[1] seq        包序号
[2] frag_idx   分片下标 0..63
[3] total_m1   分片总数-1
[4..6]         3 字节数据
```

100 字节包 = 34 片。控制帧用 `type_id = 63`，`[1]` 为命令：

| 命令 | 用途 |
| --- | --- |
| `REQ(1)` | 请求补发：`[2]=seq [3]=total_m1 [4]=起始分片 [5]=连续缺片数(0=到末尾)` |
| `NAK(2)` | 整包不可用（缓存已淘汰） |
| `CFG(3)` | 能力声明：`[4]=本端可接受连续帧数 [5]=最大包长 [6]=版本` |

> **补发请求是区间语义，不是位图。** 早期用 3 字节位图只能覆盖前 24 片，34 片包的后半段永远请求不到，投递率卡在 ~90%；改为「起始片 + 连续片数」后可覆盖全部 64 片。

## 设计要点

- **接收走环形缓冲，重组在线程里做**：CAN 中断只把帧写进无锁环，`XH_CANP_v1_Poll()` 在线程里做重组/补发。中断里做重组会导致 bxCAN FIFO 溢出丢帧（实测丢 60%）。
- **任意分片都能建立重组槽**：每帧都带 `total_m1`，首片丢失时其余分片照样能收齐，缺片再靠 REQ 补齐。
- **分批补发**：一次 REQ 最多补 8 片，整槽一次性灌 34 帧会撑爆对端、引发丢帧风暴。
- **能力协商**：建链时用 CFG 帧声明本端突发窗口，发送侧按对端声明的窗口推进分片。窗口在 `XH_CANP_Config.rx_burst` 初始化时指定（0 = 默认 32）。
- 重组槽上限 4，完成队列 4，重传缓存 8 包。

## 快速开始

```cmake
add_subdirectory(submodules/X-HiBer-OS)
add_subdirectory(submodules/X-HiBer-CCM)
add_subdirectory(submodules/X-HiBer-CAN)
add_subdirectory(submodules/X-HiBer-CANP)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE xhiber_canp)
```

```c
/* Init 阶段（RTOS 启动前）：注册通道与类型 */
XH_CANP_Config cfg = {
    .bus_index = 0u,
    .device_id = 0x301u,        /* 本端，用于接收 */
    .peer_device_id = 0x302u,   /* 对端，用于发送 */
    .channel_id = -1,           /* 自动分配 */
    .retrans_depth = 8u,
    .rx_burst = 32u,            /* 本端可接受的连续帧数 */
    .rx_ring_size = 1024u,      /* 接收环字节数（0 = 4096） */
    .use_ccm = true,
    .ns = "canp",
};
(void)XH_CANP_v1_Init(&cfg);

XH_CANP_TypeCfg tcfg = {.max_size = 100u, .rx_slots = 4u, .with_crc = false, .use_ccm = true};
void *type = nullptr;
(void)XH_CANP_v1_RegisterType("pkt", 1u, &tcfg, &type);
```

```c
/* 线程里：发送与接收 */
(void)XH_CANP_v1_Send(type, pkt, sizeof(pkt), 0u);

uint8_t out[100];
const uint16_t n = XH_CANP_v1_Receive(type, out, sizeof(out));
if (n != 0u) { /* 整包到手，n 为长度 */ }

XH_CANP_v1_Poll();   /* 必须周期调用：推进分片、重组、补发 */
```

## 前提

- 两端的 `device_id` 必须不同，且各自把对方的 ID 填进 `peer_device_id`；
- 同一总线上 CAN 层需要把本端/对端两个 ID 的过滤器都注册上；
- 收发都要在 CAN 层启动之前完成信道注册。

## 状态

`0.1.0`。已验证：100 字节包（34 片）字节级正确重组；逐个丢片注入 34 个位置**全部 100% 恢复**；
板上稳态每发必收（`pkt=200/155`，缺口恒为启动期一次性），`gaps=14`、`pbad=0`、`plen=100`。

## 许可

LGPL-3.0，见 [LICENSE](LICENSE)。
