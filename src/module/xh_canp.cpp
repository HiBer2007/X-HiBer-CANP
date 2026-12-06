/**
 * @file    xh_canp.cpp
 * @brief   X-HiBer-CANP 模块层：分片、乱序重组、续传、CRC。
 *
 * M0 阶段：接口骨架。M3 阶段实现分片状态机与重组位图。
 */
#include "xh_canp.hpp"

const char *XH_CANP_Version(void)
{
  return "0.1.0";
}

XH_Status XH_CANP_Init(const XH_CANP_Config *cfg)
{
  (void)cfg;
  return XH_STATUS_NOT_SUPPORT;
}

XH_Status XH_CANP_Start(void)
{
  return XH_STATUS_NOT_SUPPORT;
}

XH_Status XH_CANP_RegisterType(const char *ns,
                               uint8_t type_id,
                               const XH_CANP_TypeCfg *cfg,
                               void **out)
{
  (void)ns;
  (void)type_id;
  (void)cfg;
  if (out != nullptr) {
    *out = nullptr;
  }
  return XH_STATUS_NOT_SUPPORT;
}

void *XH_CANP_TypeFind(uint8_t type_id)
{
  (void)type_id;
  return nullptr;
}

XH_Status XH_CANP_Send(void *type, const void *data, uint16_t len, uint32_t timeout_ms)
{
  (void)type;
  (void)data;
  (void)len;
  (void)timeout_ms;
  return XH_STATUS_NOT_SUPPORT;
}

uint16_t XH_CANP_Receive(void *type, void *buf, uint16_t cap)
{
  (void)type;
  (void)buf;
  (void)cap;
  return 0u;
}

void XH_CANP_Poll(void)
{
}

XH_Status XH_CANP_GetStats(XH_CANP_Stats *out)
{
  if (out == nullptr) {
    return XH_STATUS_PTR_NULL;
  }
  *out = XH_CANP_Stats{};
  return XH_STATUS_NOT_SUPPORT;
}