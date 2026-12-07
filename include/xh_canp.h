/**
 * @file    xh_canp.h
 * @brief   X-HiBer-CANP 的 C ABI 接口。
 *
 * 在 X-HiBer-CAN 的信道之上提供"包"语义：
 *   - 按类型注册（type_id 6 bit），每种类型有独立的重组与完成队列；
 *   - 大包自动分片为 8 字节 CAN 帧，接收端按位图乱序重组；
 *   - 丢分片时通过控制帧请求补发（续传），超时后整包请求重发；
 *   - 可选整包 CRC16。
 *
 * 依赖 X-HiBer-CAN；本库在初始化时自动注册自己的信道，信道号可在配置里改。
 */
#ifndef XH_CANP_C_H
#define XH_CANP_C_H

#include "xh_def.h"
#include "xh_os.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 本库在 CAN 总线上的通道配置。 */
typedef struct XH_CANP_Config {
  uint8_t bus_index;      /**< 使用哪条 CAN 总线 */
  uint16_t device_id;     /**< 本端设备 ID（用于接收） */
  uint16_t peer_device_id;/**< 对端设备 ID（用于发送），0 表示与 device_id 相同 */
  int32_t channel_id;     /**< 信道号；< 0 表示自动分配 */
  uint8_t retrans_depth;  /**< 重传缓存深度（包数，0 = 默认 8） */
  uint8_t rx_burst;       /**< 本端可接受的连续帧数（协商用，0 = 默认 32） */
  uint16_t rx_ring_size;  /**< 帧接收环字节数（0 = 默认 4096，须为 2 的幂） */
  bool use_ccm;           /**< 重组缓冲/缓存放入 CCM */
  const char *ns;         /**< 命名，默认 "canp:main" */
  XH_OS_ThreadCfg thread; /**< 可选处理线程 */
} XH_CANP_Config;

/** @brief 包类型配置。 */
typedef struct XH_CANP_TypeCfg {
  uint16_t max_size;   /**< 该类型最大包长（字节），决定分片数与重组槽大小 */
  uint8_t rx_slots;    /**< 并发重组槽数量（0 = 默认 2） */
  bool with_crc;       /**< 是否带整包 CRC16 */
  bool use_ccm;        /**< 该类型缓冲放入 CCM */
} XH_CANP_TypeCfg;

typedef struct XH_CANP_Stats {
  uint32_t tx_packets;
  uint32_t tx_frames;
  uint32_t rx_packets;
  uint32_t rx_frames;
  uint32_t crc_errors;
  uint32_t retrans_requests;
  uint32_t reassembly_timeouts;
  uint32_t dropped;
} XH_CANP_Stats;

XH_Status XH_CANP_v1_Init(const XH_CANP_Config *cfg);
XH_Status XH_CANP_v1_Start(void);

/**
 * @brief 注册一种包类型。
 * @param ns      命名（如 "imu"），仅初始化期使用
 * @param type_id 线上类型号（0..63，其中 63 保留给控制帧）
 */
XH_Status XH_CANP_v1_RegisterType(const char *ns,
                               uint8_t type_id,
                               const XH_CANP_TypeCfg *cfg,
                               void **out);

/** @brief 按类型号取句柄。 */
void *XH_CANP_v1_TypeFind(uint8_t type_id);

/** @brief 发送一个包（自动分片）。 */
XH_Status XH_CANP_v1_Send(void *type, const void *data, uint16_t len, uint32_t timeout_ms);

/** @brief 取出一个已完整重组的包；返回实际长度，无包返回 0。 */
uint16_t XH_CANP_v1_Receive(void *type, void *buf, uint16_t cap);

/** @brief 无 RTOS 时的泵。 */
void XH_CANP_v1_Poll(void);

XH_Status XH_CANP_v1_GetStats(XH_CANP_Stats *out);

const char *XH_CANP_v1_Version(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* XH_CANP_C_H */