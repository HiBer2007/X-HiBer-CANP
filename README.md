# X-HiBer-CANP

CAN 之上的包协议：大包自动分片、乱序重组、丢帧续传、CRC 校验，让 CAN 也能传"消息"而不只是"帧"。

## 特性

- **按类型注册**：每种包类型独立的重组槽与完成队列
- **自动分片**：大包拆成 8 字节经典 CAN 帧，接收端自动拼回
- **乱序重组**：分片位图标记，到达顺序无关
- **续传**：发现分片缺失时用一帧控制帧请求补发；缓存淘汰后整包重发
- **CRC16**：可选整包校验，跨分片完整性双保险
- **缓冲可入 CCM**：重组位图与完成队列可放 CCM
- 依赖 `X-HiBer-CAN`；可选 `X-HiBer-CCM`

## 快速开始

```cmake
add_subdirectory(submodules/X-HiBer-Base)
add_subdirectory(submodules/X-HiBer-CAN)
add_subdirectory(submodules/X-HiBer-CANP)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE xhiber_canp)
```

## 文档

| 文档 | 内容 |
| --- | --- |
| [docs/quickstart.md](docs/quickstart.md) | 类型注册、发送、接收、故障语义 |

## 状态

`0.1.0`：接口已定稿（M0 骨架），实现在 M3 里程碑落地并通过双板联调。

## 许可

LGPL-3.0，见 [LICENSE](LICENSE)。