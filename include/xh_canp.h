/**
 * @file    xh_canp.h
 * @brief   X-HiBer-CANP 的 C ABI 接口。
 *
 * 在 X-HiBer-CAN 的信道之上提供"包"语义：
 *   - 按类型注册（type_id 6 bit），每种类型有独立的重组与完成队列；
 *   - 大包自动分片为 7 字节载荷的 CAN 帧，接收端按位图乱序重组；
 *   - 多发送方：每个节点带 0..3 的发送方标签，接收端按 (类型, 序号, 标签)
 *     独立重组各发送方的数据流，互不穿插；
 *   - 丢分片时通过控制帧请求补发（续传），补发请求带原始发送方标签；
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

/**
 * @brief 外部信道传输层：让 CANP 跑在**任意** CAN 驱动上（例如裸机 HAL）。
 *
 * 默认（不提供 transport）时 CANP 通过 X-HiBer-CAN 自己注册收发信道；
 * 提供 transport 时**完全绕过 X-HiBer-CAN**，帧的收发由调用方负责。
 * 这样 CANP/CANStream 不再绑定某一个 CAN 驱动实现。
 */
typedef struct XH_CANP_Transport {
  void *ctx; /**< 回调上下文，原样传回 */
  /**
   * @brief 发送一帧（7 字节载荷）。
   * @return XH_STATUS_OK 表示已交给硬件；其余值视为发送失败，CANP 会重发。
   */
  XH_Status (*send)(void *ctx, const uint8_t *data, uint8_t len);
  /**
   * @brief 取一帧。
   * @return >0 表示取到一帧（len 写入载荷长度）；0 表示当前没有数据。
   */
  uint32_t (*recv)(void *ctx, uint8_t *data, uint8_t *len);
} XH_CANP_Transport;

/** @brief 本库在 CAN 总线上的通道配置。 */
typedef struct XH_CANP_Config {
  uint8_t bus_index;      /**< 使用哪条 CAN 总线（transport 非空时忽略） */
  uint16_t device_id;     /**< 本端设备 ID（用于接收） */
  uint16_t peer_device_id;/**< 对端设备 ID（用于发送），0 表示与 device_id 相同 */
  int32_t channel_id;     /**< 信道号；< 0 表示自动分配（transport 非空时忽略） */
  uint8_t retrans_depth;  /**< 重传缓存深度（包数，0 = 默认 8） */
  uint8_t rx_burst;       /**< 本端可接受的连续帧数（协商用，0 = 默认 32） */
  uint16_t rx_ring_size;  /**< 帧接收环字节数（0 = 默认 4096，须为 2 的幂） */
  bool use_ccm;           /**< 重组缓冲/缓存放入 CCM */
  const char *ns;         /**< 命名，默认 "canp:main" */
  XH_OS_ThreadCfg thread; /**< 可选处理线程 */
  /**
   * @brief 外部传输层；非空则不经 X-HiBer-CAN，也不做信道注册。
   *        此时帧 ID / 通道号的编码由 transport 自己在收发时处理。
   */
  const XH_CANP_Transport *transport;
  /**
   * @brief 本端发送方标签（0..3，协议 v3）。写进每个出帧分片头的高 2 位
   *        与 CFG 声明帧。同一目标面前多个发送方的标签必须互不相同，
   *        接收端据此把不同发送方的分片重组为独立数据流。默认 0。
   */
  uint8_t sender_tag;
  /**
   * @brief 发送目标节点的标签（0..3）。本端的发送节流窗口与协议版本冻结
   *        检查按该标签对端的 CFG 声明计算。默认 0。
   */
  uint8_t peer_tag;
  /**
   * @brief REQ 补发请求的路由表：tag_peer_id[t] = 发送方标签 t 的节点设备 ID。
   *        接收端对标签 t 的包缺片时，补发请求会发往该节点而不是主对端。
   *        0 表示没有（请求仍走主对端 peer_device_id）。
   *        仅 X-HiBer-CAN 信道路径生效；外部 transport 是单对端场景。
   */
  uint16_t tag_peer_id[4];
  /**
   * @brief 额外接收设备 ID（多发送方场景，0 = 不用）。
   *        副发送方把帧打到这个 ID 上，而不是与主发送方共用 device_id ——
   *        两个节点向**同一个标识符**并发发送时，CAN 无法在仲裁段分胜负，
   *        数据相位互撞会让其中一方反复掉到 bus-off（实测复现）。
   *        副发送方配置 peer_device_id = 接收方的这个 ID 即可。
   */
  uint16_t secondary_device_id;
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
  /**
   * @brief 发送目标节点（peer_tag 标记的那个）上报的线上协议版本；
   *        0 表示还没收到过它的 CFG 声明。
   *        当前版本为 3（分片头带发送方标签），2 为「包长-1」无标签版，
   *        1 为旧「分片数-1」版；互不兼容。
   */
  uint8_t peer_version;
  /**
   * @brief 版本不兼容的检测次数；非 0 表示对端协议版本不同，
   *        本库已**拒绝发送数据包**（Send 返回 XH_STATUS_NOT_SUPPORT）。
   */
  uint32_t proto_mismatch;
  uint32_t cfg_sent;   /* 本端尝试发送 CFG 次数 */
  uint32_t cfg_ok;     /* 其中成功交给 CAN 的次数 */
  uint32_t cfg_recv;   /* 收到的对端 CFG 次数 */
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