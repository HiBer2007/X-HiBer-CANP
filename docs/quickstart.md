# 快速开始

> 本页描述目标用法；完整行为在 M3 里程碑实现并验证。

## 1. 引入

```bash
git submodule add https://github.com/HiBer2007/X-HiBer-CANP.git submodules/X-HiBer-CANP
```

```cmake
add_subdirectory(submodules/X-HiBer-OS)
add_subdirectory(submodules/X-HiBer-CAN)
add_subdirectory(submodules/X-HiBer-CANP)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE xhiber_canp)
```

## 2. 初始化时序

所有 X-HiBer 库遵守同一规则：

1. **Init**：在 `main()` 里、外设初始化之后、`osKernelInitialize()` 之前完成。
   只做绑定与注册，不调用任何 RTOS API。
2. **Start**：在 RTOS 启动阶段（`MX_FREERTOS_Init` 的线程创建区）调用，
   按 Init 结构体里给定的优先级与栈创建内部线程。

无 RTOS 时不调用 Start，改在主循环里调用 `XH_CANP_v1_Poll()`。

## 3. 最小示例

```c
#include "xh_canp.hpp"

static void *g_imu = nullptr;

void App_Init(void)
{
  XH_CANP_Config cfg = {
      .bus_index = 0,
      .device_id = 0x301,
      .channel_id = -1,          /* 自动分配信道号 */
      .retrans_depth = 8,
      .use_ccm = true,
      .ns = "canp:main",
  };
  XH_CANP_v1_Init(&cfg);

  XH_CANP_TypeCfg tcfg = {
      .max_size = 256,
      .rx_slots = 2,
      .with_crc = true,
      .use_ccm = true,
  };
  XH_CANP_v1_RegisterType("imu", 1, &tcfg, &g_imu);
}

void App_Start(void) { XH_CANP_v1_Start(); }

void App_SendImu(const uint8_t *data, uint16_t len)
{
  XH_CANP_v1_Send(g_imu, data, len, 10);   /* 自动分片 */
}
```

## 4. 无 RTOS 用法

```c
XH_OS_Config os_cfg = { .tick_fn = HAL_GetTick };
XH_OS_Init(&os_cfg);

XH_CANP_v1_Init(&cfg);          /* 不调用 Start() */

for (;;) {
  XH_CANP_v1_Poll();            /* 时序由你的主循环决定 */
}
```

## 5. 常见问题

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| 收不到完整包 | 分片丢失且重传窗口已过 | 增大 `retrans_depth`，或缩短发送间隔 |
| 收到乱序包 | 未等待整包完成就读 | `XH_CANP_v1_Receive` 只在整包重组完成后返回 |
| 吞吐远低于预期 | 包长 > `max_size` 被拒，或 CAN 已饱和 | 检查统计里的 `dropped` / `tx_frames` |
| CRC 失败频繁 | 总线干扰或对端 CRC 开关不一致 | 两端 `with_crc` 必须一致 |