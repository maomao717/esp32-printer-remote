# ESP32-Printer-Remote

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![Platform](https://img.shields.io/badge/platform-ESP32--S3-blue)](https://www.espressif.com/)
[![Arduino](https://img.shields.io/badge/Arduino-IDE-green)](https://www.arduino.cc/)

**让旧打印机变身网络打印机 + 让手机/电脑变身无线键盘 —— 一个ESP32-S3全搞定**


## 📌 简介

ESP32-Printer-Remote 是一个基于 **ESP32-S3** 的双模式 USB 桥接器固件。它充分利用了 S3 芯片的原生 USB-OTG 功能，实现两种实用模式：

| 模式 | 功能 | 应用场景 |
|------|------|----------|
| 🖨️ **打印模式** | USB打印机 → 网络打印机 | 办公室/家庭共享老旧USB打印机 |
| 🎮 **远控模式** | 模拟键盘（USB 有线 + 蓝牙双通道） | PPT遥控、电脑远程控制、智能家居中控 |

### 特性一览

- ✅ **双模式切换**：网页后台一键切换（设备自动重启，无需重新烧录）
- ✅ **多WiFi支持**：可保存最多5个WiFi，自动连接最强信号
- ✅ **网络自适应**：支持客户端模式（连路由器）和热点模式（AP）
- ✅ **完整Web后台**：状态监控、WiFi管理、虚拟键盘、系统设置
- ✅ **WebSocket实时通信**：按键响应迅速，延迟低
- ✅ **有线 + 蓝牙双远控**：原生 USB 口直连即插即用，也可蓝牙配对 `ESP32 Remote`；有线优先，自动回落蓝牙


## 🛠️ 硬件要求

| 项目 | 要求 |
|------|------|
| 开发板 | **ESP32-S3**（必需，其他型号无原生USB-OTG） |
| USB接口 | 需要原生USB口（USB-C或Micro-USB均可） |
| 打印机 | 支持标准USB打印协议（HP、Epson、Canon、Brother等） |
| 供电 | USB供电即可，无需额外电源 |

⚠️ **注意**：ESP32（经典版）、ESP32-C3、ESP32-S2 均不适用本固件，必须使用 **ESP32-S3**。

⚠️ **打印模式需外接供电**：ESP32-S3-DevKitC-1 原生 USB 口默认不对外输出 5V VBUS，打印机无法枚举（现象：打印机灯不亮、网页状态长期 `Not Ready`）。必须使用**无 Hub 芯片的直通型带供电 OTG 转接头/线**为打印机供电。

**选购与接线（实测结论）**：

- ✅ **推荐**：三口 OTG 转接头（Type-C 公头 + USB-A 母口 + Type-C 母口供电，约 ¥10，商品标题类似「type-c 手机 otg 转接头 支持 PD 充电」，印有 HDD/SSD/U 盘字样）。内部数据脚直通、无 Hub 芯片，充电口 5V 同时回供开发板和 A 口外设，**一个充电器即可**：
  - Type-C 公头 → ESP32-S3 丝印 **`USB`** 的原生口（不是 `COM` 口）
  - USB-A 母口 → 打印机 A-B 打印线
  - Type-C 母口（闪电标识）→ 5V/2A 以上充电器
- ✅ 也可用 Y 型 OTG 供电线（C公 + A母 + 额外 USB-A 公头取电），但此类线材多数「供电不回灌」，开发板需另从 `COM` 口或 5V 引脚独立供电
- ❌ **不要使用带网口/HDMI/多 A 口的 USB 扩展坞或带供电 Hub**：这类设备内置 Hub 芯片，打印机挂在 Hub 下游。当前固件基于 Arduino-ESP32 2.0.x（ESP-IDF 4.4），其 USB Host 协议栈**不支持枚举外部 Hub 下游设备**（官方支持在 ESP-IDF 5.3 才作为实验特性加入），打印机对固件不可见，状态永远 `Not Ready`


## 🚀 快速开始

### 1. 环境准备（PlatformIO，推荐）

- 安装 [VS Code](https://code.visualstudio.com/) + [PlatformIO IDE 扩展](https://platformio.org/install/ide?install=vscode)
- 克隆项目后 PlatformIO 会自动安装依赖（ArduinoJson、WebSockets、ESP32 BLE Keyboard）

> 仍可用 Arduino IDE 打开 `src/main.cpp` 编译，但需手动安装上述库，且需自行处理编译错误（如函数前置声明）。

### 2. 开发板设置（PlatformIO 已内置）

`platformio.ini` 已配置：
- `board = esp32-s3-devkitc-1`
- `framework = arduino`
- `-DARDUINO_USB_MODE=1`（USB-OTG TinyUSB）
- `-DARDUINO_USB_CDC_ON_BOOT=0`

### 3. 烧录固件

```bash
pio run -t upload --upload-port COMx   # COMx 替换为实际串口
```

### 4. 首次配置

1. 烧录完成后，ESP32-S3 会创建热点：**ESP32-Bridge**，密码：`12345678`
2. 手机/电脑连接该热点
3. 浏览器访问 **`http://192.168.4.1`**
4. 在「WiFi 管理」中点击扫描，下拉选择你家的 WiFi 并输入密码（也可查看/修改/删除所有已保存的网络）
5. 设备自动重启切换至内网模式，页面等待上线后自动刷新，记下新的 IP 地址


## 📱 使用指南

### 打印模式

1. 按上文「选购与接线」通过**带供电的直通型 OTG 转接头**将 USB 打印机连接到 ESP32-S3 的**原生 USB 口**（丝印 `USB`），并接好供电
2. 确保ESP32已连接到网络
3. 在网页后台切换到打印模式，设备状态变为 **Ready** 即表示打印机枚举成功（若长期 `Not Ready`：先检查打印机是否上电，再确认使用的不是带 Hub 芯片的扩展坞）
4. 在Windows中添加打印机：
   - 控制面板 → 设备和打印机 → 添加打印机
   - 选择"通过手动设置添加本地打印机或网络打印机"
   - 创建新端口 → Standard TCP/IP Port
   - 输入ESP32的IP地址，端口号 `9100`
   - 选择你的打印机驱动完成安装

### 远控模式

> **原生 USB 口（丝印 `USB`）的用途随模式变化**：打印模式下它是 USB Host 接打印机；远控模式下它变成 USB Device，用数据线直连电脑就是即插即用的有线键盘。切换模式时设备会自动重启（网页会提示，约 3 秒完成）。

远控支持**有线**与**蓝牙**两个通道，可只用其一，也可同时在线——按键优先走有线，拔掉数据线自动回落蓝牙。

**方式一：有线（推荐，免配对、低延迟）**

1. 网页后台切换到「远控模式」，等待设备重启完成
2. 用 USB 数据线把 ESP32-S3 的**原生口（丝印 `USB`）**直连电脑（`COM` 口可继续接充电器/电脑供电）
3. 电脑自动枚举出键盘 `ESP32 Remote`，无需任何配对，网页状态显示「🔌 有线已连接」即可使用

**方式二：蓝牙**

1. 切换至远控模式后，电脑蓝牙搜索 `ESP32 Remote` 并配对
2. 网页状态显示「🔵 蓝牙已连接」即可使用
3. 配对信息在设备端永久保留，重启或重新烧录固件都不会丢失
4. 若删除配对后出现「其他设备」或每 0.4 秒反复连接/断开：在远控模式网页点「🧹 清除设备端蓝牙绑定并重启」，同时电脑端在蓝牙设置和设备管理器中彻底删除 ESP32 条目，然后重新配对

**网页虚拟键盘用法**：

- 点击按键 → 电脑收到对应按键
- 输入文本 → 电脑自动打字（仅支持英文/数字/符号；中文请先用网页 Shift 切换电脑输入法后敲拼音）
- 组合键：先点亮 Ctrl/Alt/Shift/Win，再点击目标键（修饰键为真实按住语义，用完记得点灭）
- 媒体控制：音量、播放/暂停、上一首/下一首等


## 🌐 网页后台功能

| 页面 | 功能 |
|------|------|
| 状态仪表盘 | 当前模式、IP地址、WiFi信号、内存使用 |
| 打印模式 | RAW端口信息、Windows添加教程 |
| 远控模式 | 虚拟键盘、文本发送、修饰键、媒体控制 |
| WiFi管理 | 扫描周边热点并下拉选择连接、查看全部已保存网络、修改密码、删除单个/清空 |
| 系统设置 | 重启设备 |


## 📡 API接口

适用于二次开发，可通过HTTP请求控制设备：

```bash
# 获取状态
GET /api/status

# 切换模式
GET /api/mode?mode=printer   # 打印模式
GET /api/mode?mode=remote    # 远控模式

# 扫描周边 WiFi（同步阻塞，约 3~10 秒返回）
GET /api/networks

# 查看所有已保存的 WiFi（含密码与当前连接标记）
GET /api/wifi/saved

# 添加/更新 WiFi（SSID 已存在时更新密码）
POST /api/wifi/add
Content-Type: application/json
{"ssid":"你的WiFi", "password":"密码"}

# 删除单个已保存的 WiFi
POST /api/wifi/remove
Content-Type: application/json
{"ssid":"你的WiFi"}

# 清空全部已保存的 WiFi
GET /api/wifi/clear

# 重启设备
GET /api/reboot
```


## 📁 项目结构

```
ESP32-Printer-Remote/
├── ESP32_Printer_Remote.ino   # 主程序
├── README.md                   # 项目说明
├── LICENSE                     # MIT许可证
└── docs/
    ├── wiring.md               # 硬件接线说明
    └── api.md                  # API详细文档
```


## 📄 许可证

MIT License


## 🤝 贡献

欢迎提交Issue和Pull Request！


## 📧 联系方式

- 作者：[你的名字]
- GitHub：[你的GitHub用户名]
- 项目地址：https://github.com/你的用户名/ESP32-Printer-Remote
```

---

## 建议的 Git 忽略文件 (.gitignore)

```gitignore
# Arduino
*.ino.precompiled
*.ino.tmp
*.ino.with_bootloader.bin
*.ino.bin
*.ino.dSYM/
*.ino.elf
*.ino.eep
*.ino.hex
*.ino.map

# PlatformIO
.pio/
.pioenvs/
.piolibdeps/

# IDE
.vscode/
.idea/
*.swp
*.swo

# Build outputs
/build/
/output/

# Personal config
/secrets.h
/preferences.dat
```

---

