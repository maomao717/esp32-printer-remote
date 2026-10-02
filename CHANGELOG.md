# 更新日志

## v5.2.2（2026-10-02）

### 改进：修饰键改为真实键盘语义，支持输入法切换

**现象**：点亮 `Shift` 无法实现中文输入法的中英文切换（单击 Shift）；`Ctrl+Shift` / `Alt+Shift` 组合切换输入法也不可用——原逻辑下修饰键只有搭配普通按键时才生效。

**修复**：修饰键改为**实时上报**的真实键盘语义——

- 修饰键点亮/熄灭时立即发送当前修饰键状态报告（按住/松开即时生效）
- 普通按键触发后只释放按键本身，修饰键保持按住（`sendRemoteKeyTapHoldingModifiers`）
- 替代了 v5.2.1 的 `guiComboUsed` 特判方案（已移除），Win 单击开开始菜单由真实语义自然支持

由此自然支持的行为：

| 操作 | 效果 |
|------|------|
| 单击 `Shift` | 输入法中英文切换 |
| `Ctrl+Shift` / `Alt+Shift` | 切换输入法 |
| 单击 `Win` | 打开开始菜单 |
| `Win`+字母、`Ctrl`+字母 | 组合键（修饰键保持按住，可连续按多个键） |

⚠️ **使用注意**：网页上点亮的修饰键 = 真实按住状态，用完需手动点灭，否则电脑端一直处于按住该键的状态。

## v5.2.1（2026-10-02）

### 改进：Win 键支持单击打开开始菜单

**现象**：点亮 `Win` 键后只能用于组合键，单独点击无法打开 Windows 开始菜单。

**修复**：新增 `guiComboUsed` 标记跟踪 Win 点亮期间是否搭配过其他按键——

| 操作 | 行为 |
|------|------|
| 点亮 `Win` → 直接熄灭（未按其他键） | 发送单独 Win 键（纯 GUI 修饰键报告），打开开始菜单 |
| 点亮 `Win` → 按其他键 → 熄灭 | 正常执行组合键（如 Win+D / Win+E），不触发开始菜单 |

**验证通过**：单击 Win 打开开始菜单、Win+D 显示桌面且不误弹开始菜单，其余按键功能无回归。

## v5.2-fix4（2026-10-02）

### 修复：刷机后 Windows 蓝牙需反复删除重配对，且易被误识别为「其它设备」

**现象**：每次烧录固件后，必须在电脑蓝牙设置里删除 `ESP32 Remote` 再重新配对才能工作；有时配对后被分类为「其它设备」而非「输入」，完全无法用作键盘。

**根因**：BleKeyboard 库的 PnP ID 版本号写死为 `0x0210`。Windows 按「MAC + PnP ID」缓存 HID 报告描述符与服务表，固件变更后版本号不变，Windows 复用旧缓存导致枚举异常。

**修复**：[main.cpp](src/main.cpp) `initRemoteMode()` 中，用固件 MD5（`ESP.getSketchMD5()`）低 16 位动态设置 PnP 版本（`bleKeyboard.set_version()`），每次固件变更后 Windows 将其视为新硬件版本并重新读取描述符，无需手动删配对。

**验证**：已实测——修改固件重新烧录后，**无需删除配对**，设备自动重连且仍被正确识别为「输入」，全部按键（字符/功能键/媒体键/组合键）直接可用。

## v5.2-fix3（2026-10-02）

### 修复：组合键（Ctrl+C 等）不生效

**现象**：点亮 Ctrl 修饰键后点击字母键，电脑只收到字母本身，未执行组合操作。

**根因**：`handleRemoteCommand` 的 `char`/`key` 分支始终调用不带修饰键的 `sendRemoteKeyPress`，忽略了修饰键状态。

**修复**：在 `char`/`key` 分支中检测 `ctrlPressed`/`altPressed`/`shiftPressed`/`guiPressed`，激活时自动走 `sendRemoteKeyPressWithModifiers`。

**验证通过**：普通字符、功能键（space/enter/backspace/esc）、媒体键（volup/voldown/mute/playpause/next/prev）、组合键（Ctrl+C/V、Shift+字母、Ctrl+Shift+T）全部正常。

## v5.2-fix2（2026-10-02）

### 修复：蓝牙远控按键全部错乱

**现象**：蓝牙配对成功且有动作，但电脑收到的指令与网页端发出的完全对不上（如点击 `volup`，电脑却收到 Shift 按下）。

**根因**：误用 BleKeyboard 库 API。

| 原代码 | 问题 |
|--------|------|
| `bleKeyboard.write(keycode)` | `write(uint8_t)` 接收的是 **ASCII 字符**（Arduino Keyboard 约定：128~135 为修饰键、>=136 为非打印键），固件却传入原始 HID 键码，全部被错误转换 |
| 媒体键用键盘页码 `0xCD/0xB5/0xB6` | 这些是 **Consumer Page** 键值，键盘报告描述符根本不识别 |

**修复**：

- 普通按键改走 `sendReport(KeyReport*)` 发送原始 HID 报告（按下 + 50ms 后释放）
- 媒体键（volup/voldown/mute/playpause/next/prev）改走库的媒体通道 `KEY_MEDIA_*`（独立 Consumer Control 报告），发送后补发空报告复位

> 提示：修复后首次使用，建议先在电脑蓝牙设置中删除旧的 `ESP32 Remote` 配对再重新配对，避免缓存的旧 HID 描述符干扰。

### 已知限制（硬件/设计）

- **远控有线模式不可用**：固件中 USB HID 被强制禁用（ESP32-S3 只有一个原生 USB 外设，与打印模式的 USB Host 冲突），远控只能走蓝牙
- **打印模式需外接供电 OTG**：ESP32-S3-DevKitC-1 原生 USB 口不输出 5V VBUS，打印机无法枚举。需使用「带独立供电的 Type-C OTG 转接器」或「带供电的 USB Hub」
