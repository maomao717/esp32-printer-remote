---
name: esp32-otg-printer-debug
description: ESP32-S3 桥接器接打印机真机测试时 COM3 与 OTG 口互斥、无法抓串口的硬件约束，以及改用网络 API 诊断打印机的标准流程。用户要求插打印机实测、抓串口日志、OTG 接线、COM 口消失、打印机信息调试时使用；不要在打印机连接期间提示用户从 COM 获取信息。
---

# OTG 接打印机时 COM 口不可用——诊断必须走网络

## 硬件约束（必须记住，勿重复踩坑）

ESP32-S3-DevKitC-1 本工程使用两个物理口：

| 丝印口 | 用途 | 供电能力 |
|--------|------|----------|
| `COM`（UART0） | 烧录 COM3、串口日志 115200、开发板供电 | 由电脑 USB 供电 |
| `USB`（原生 USB-OTG） | 打印模式下 USB Host 接打印机 | **无 VBUS 输出，不能给打印机供电** |

- OTG 口没有供电能力，接打印机时必须**拔掉 COM 数据线**，改用**带供电的 Type-C 转 USB 线/三口直通 OTG 转接头**给打印机和开发板供电。
- 因此「插着打印机」和「COM3 接电脑」两个状态**物理互斥**：打印机连着时设备管理器里没有 COM3，既不能烧录也不能 `pio device monitor` / pyserial 抓日志。
- 禁止使用带 Hub/网口/HDMI 的扩展坞（ESP-IDF 4.4 不枚举 Hub 下游设备）。

## 绝对不要做的事

- ❌ 不要在打印机已连接时要求用户抓串口、复位抓启动日志、或检查 COM3 输出
- ❌ 不要让用户同时插 COM 数据线和打印机线
- ❌ 不要因为拿不到串口日志就无法继续诊断

## 正确的真机测试节奏

1. 打印机线**拔掉**，COM3 数据线插电脑 → 编译、烧录、需要时抓启动串口日志（见 esp32-fw-verify 技能）
2. 烧录完成后**拔掉 COM 线**，换上带供电的 OTG 转接头接打印机
3. 等 12~14 秒设备联网（STA IP 固定 **192.168.8.101**）
4. 之后所有验证一律走 **WiFi 网络 API 或网页**，无需串口

## 打印机相关诊断 API（设备在线时用 urllib 直连）

设备 STA 模式：`http://192.168.8.101`；AP 模式：`http://192.168.4.1`。

- `GET /api/status` —— 关键字段：
  - `printer_ready`：打印机是否枚举成功（IDF 4.4 不枚举开机前已连接的设备，打印机 USB 线头必须**拔插一次**触发 NEW_DEV）
  - `manufacturer` / `model` / `serial`：USB 字符串描述符读出的打印机信息
  - `info_diag`：打印机信息读取每一步的诊断细节（LANGID、submit 错误码、超时、STALL 等），排查"信息显示为 —"时先看它
- `POST /api/printer/refresh` —— 就绪状态下手动重新读取字符串描述符，2~4 秒后再查 `/api/status`
- `GET /api/led` —— LED 开关/亮度/状态（验证 NVS 持久化）

PowerShell 一行查询（penv python）：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" -c "import urllib.request; print(urllib.request.urlopen('http://192.168.8.101/api/status', timeout=20).read().decode())"
```

触发刷新后轮询结果：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" -c "import urllib.request,time; urllib.request.urlopen(urllib.request.Request('http://192.168.8.101/api/printer/refresh', method='POST'), timeout=10); time.sleep(3); print(urllib.request.urlopen('http://192.168.8.101/api/status', timeout=20).read().decode())"
```

## 实施/调试打印机 USB 功能时的设计约束

- IDF 4.4 USB Host：**控制传输（如读字符串描述符）的完成回调由 `usb_host_client_handle_events` 分发**。禁止在 `usbHostTask` 内部嵌套调用该函数等待自己的回调——完成事件不会被分发，表现为 submit 成功但回调永不到，URB 挂死后后续 submit 返回 err=0x10c。正确做法：独立任务 submit + 信号量等待，让 usbHostTask 持续自由运行。
- 需要串口级别的 printf 日志时：把诊断文本同时暴露到 `/api/status` 等网络接口（参考 `info_diag` 模式），真机阶段靠网络读取。
