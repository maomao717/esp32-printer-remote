---
name: esp32-fw-verify
description: ESP32-S3 桥接器固件的编译、COM3 烧录、联网后 API 回归、串口抓日志与网页 JS 校验标准流程。用户要求编译、烧录、真机/网页验证、抓串口、改完 main.cpp 后回归时使用；不用于纯静态代码编辑或与本硬件无关的任务。
---

# ESP32 固件编译-烧录-真机验证流程

本工程唯一源码为 `src/main.cpp`（PlatformIO，Arduino-ESP32 2.0.17）。每次改动后按本流程回归，不要只编译不烧录就宣称完成。

## 环境事实（实测值，勿臆测）

- pio 完整路径：`& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe"`
- 固件内 penv python：`& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"`（已装 pyserial）
- 烧录口 **COM3**，设备 STA IP **192.168.8.101**（网页 80）；AP 模式 `ESP32-Bridge` / `12345678`，AP 下 IP 192.168.4.1
- 烧录后必须等 **12~14 秒**再测 API（WiFi 联网耗时）
- Shell 工具跑 pio/git 必须加 `dangerouslyDisableSandbox=true`（cwd 用工程根目录）
- 用户习惯：**真机实测通过后才提交推送**；CHANGELOG 用中文「现象/根因/修复/验证」格式
- **COM3 与 OTG 打印机物理互斥**：OTG 口无供电，接打印机时 COM 线必须拔掉换带供电 OTG 线，打印机连着时没有 COM3，**不能抓串口/烧录**。打印机真机测试一律走网络 API 诊断（`/api/status` 的 `info_diag` 等），不要提示用户"插着打印机抓串口"。详见 esp32-otg-printer-debug 技能。

## 标准流程

### 1. 编译（只看错误和结果行，输出很长要过滤）

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run 2>&1 | Select-String -Pattern "error:|SUCCESS|FAILED" | Select-Object -First 5
```

编译通过再烧录；可串在一条命令里（PowerShell 用 `;` 顺序执行，**不要用 `&&`**）：

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run 2>&1 | Select-String -Pattern "error:|SUCCESS|FAILED" | Select-Object -First 3
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run -t upload --upload-port COM3 2>&1 | Select-Object -Last 1
Start-Sleep -Seconds 14
```

### 2. API 回归（urllib 直连，超时给 25~30s）

扫描接口 `/api/networks` 是同步阻塞，约 3~10 秒返回属正常；常用回归：`/api/status`、`/api/wifi/saved`、`/api/networks`。用 `python -c` 内联脚本即可，不要用 heredoc（PowerShell 不支持）。POST 用 `urllib.request.Request(..., method='POST')` + JSON body。

### 3. 串口抓日志

`pio device monitor` 不支持重定向且占用交互，一律用 penv python + pyserial 直连 COM3（115200）。需要复位设备时：`setDTR(False)` 后对 RTS 发一个 True→False 脉冲，再读行。抓 10~15 秒即可。

### 4. 改了内嵌网页（setupWebServer 里的 html 字符串）必做 JS 语法校验

网页 JS 是 C++ 双引号字符串拼接，极易因引号转义出错：

1. 设备已烧录时，用 urllib 下载 `http://192.168.8.101/`，正则 `<script>(.*?)</script>`（re.S）提取，写到 `%TEMP%\page_check.js`
2. `node --check <文件>`，退出码 0 才算通过
3. 转义规则：JS 内单引号写 `\\'`；模板字符串反引号可直接用；HTML 属性也尽量用单引号避免与 C++ 双引号冲突

### 5. 提交（仅在用户确认实测通过后）

`git add` 指定具体文件，不用 `-A`；PowerShell 不支持 heredoc，多段提交信息用多个 `-m`。远程为 Gitee main。

## 排错要点

- WiFi 扫描相关：扫描已改为强制 `esp_wifi_scan_stop()` + `scanDelete()` 复位后同步扫描；BLE 活动会让异步扫描 DONE 事件丢失，不要再改回异步轮询
- StaticJsonDocument 有 deprecated 警告但可用，无需处理
- 版本号在 main.cpp 中有 4 处（文件头注释、title、h1、启动 Serial），升版要全改
