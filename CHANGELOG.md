# 更新日志

## v5.4.3（2026-10-12）

### 新增：网页端安卓控制键（返回/主页/菜单/切换任务）

**背景**：远控模式下连接安卓设备时，缺少安卓系统级导航键，用户无法通过网页端完成返回、回主页等操作。

**实现**：
- 网页端远控模式区域新增"📱 安卓控制"分区，含 4 个按键，始终显示（无论对端是电脑还是手机）：
  - **⬅️ 返回**：Consumer Control `AC Back` (0x0224)
  - **🏠 主页**：Consumer Control `AC Home` (0x0223)
  - **☰ 菜单**：Keyboard `Application` 键 (0x65)
  - **☰ 切换任务**：模拟 Alt+Tab 两次按键，第一次显示任务列表，第二次切换并关闭
- 有线 USB / 蓝牙双通道支持，有线优先。
- 安卓控制区域始终显示，不依赖对端设备类型判断。

### 已知问题（切换任务键，待修复）

1. **跳过相邻任务**：第二次按时切换到的不是直接相邻任务而是再下一个，疑似 Tab 键按下事件被发送了两次。
2. **5 秒超时未生效**：超过 5 秒未按第二次时 Alt 修饰键未自动松开，疑似 `altTabActive` 状态被循环重置。

## v5.4.2（2026-10-11）

### 修复：打印模式数据丢失导致页面错位 + Windows 报"无法发送打印任务"

**现象**：电脑点击打印测试页时 Windows 提示"打印出错 / 无法发送打印任务"（EPSON Status Monitor 报错），但打印机实际进纸打印，输出的测试页文字整体旋转/光栅行错位。

**根因**（三处叠加）：
1. **ZLP 时机错误（页面截断主因）**：`sendToPrinter()` 每次调用（对应一次网络 `client.read`，最多 8192 字节）结束时，若 `len % bulkOutEpMps == 0` 就发 ZLP。而 `8192 % 64 == 0`，几乎每次满缓冲读取都会误发 ZLP，打印机误以为打印数据结束，导致页面截断/错位。
2. **transfer 队列超时丢数据**：`xQueueReceive(transferQueue, ..., 500ms)` 在打印机处理稍慢、8 个 transfer 全部在途时会超时返回，外层 `break` 直接丢弃剩余未发数据，造成光栅行不连续。
3. **缺 bulk IN 回传通道**：枚举时只找了 bulk OUT 端点，完全忽略 bulk IN。EPSON Status Monitor 通过 USB bulk IN 查询打印机状态，收不到响应即报错；Windows 打印驱动也依赖同一 TCP 连接回读打印机应答。

**修复**：
- ZLP 逻辑从 `sendToPrinter()` 中移除，新增独立 `sendPrinterZLP()`；仅在整个打印任务结束（client 断开）、且总字节数为 MPS 整数倍时才发 ZLP。
- transfer 队列等待从 `pdMS_TO_TICKS(500)` 改为 `portMAX_DELAY`，避免超时节流丢数据。
- transfer 回调对 `ERROR` / `TIMED_OUT` 状态也执行 `endpoint_halt` + `endpoint_flush` 复位（原仅处理 `STALL`）。
- 枚举同时检测 bulk IN 端点，连接后提交持续 bulk IN 读取 transfer；回调中收到的 IN 数据存入 `bulkInBuf`，由 `loop()` 打印循环通过同一 TCP `client` 回传 Windows，闭合双向数据流。

**验证**：烧录后切打印模式，Windows 打印测试页不再报错，输出内容方向与排版正常。

## v5.4.1（2026-10-11）

### 修复：远控模式 RGB 灯不反映连接状态

**现象**：远控模式下无论有线 USB HID、蓝牙 BLE 是否连接，RGB 灯始终绿色常亮，无法指示连接状态。

**根因**：loop 远控分支无条件把 LED 置为 `LED_STATE_IDLE_READY`（绿色常亮），未根据连接状态切换。

**修复**：新增 `LED_STATE_REMOTE_OFFLINE`（红色常亮，[LedTypes.h](src/LedTypes.h)）与 `updateLed()` 对应分支。远控模式：有线或蓝牙任一通道连接 → 绿色常亮；两者均未连接 → 红色常亮。打印模式语义不变（红=打印机未连接，绿=已连接，绿闪=打印中）。

**验证**：烧录后重启自动重连正常（`AUTH_CMPL success=1`，中途一次 0x22 无线共存抖动后设备自行秒级重连）；蓝牙连接时绿色常亮，两通道均断开时转红色常亮。

## v5.4.0（2026-10-11）

### 恢复远控模式蓝牙（v5.2.11 起禁用），修复重启后无法自动重连

**现象**：远控模式蓝牙禁用已久（v5.2.5~v5.2.10 排查结论为"底层缺陷"）。本次按 T-vK/ESP32-BLE-Keyboard issues #152/#169 的方案恢复并修复，实测经历三次阶段：①配对即失败（Windows 报"请尝试重新连接设备"，串口无任何 SMP 事件）；②配对成功但设备重启后 Windows 以约 2 秒周期反复连接/断开（断开风暴，`DISCONNECT reason=0x3d`）；③修复后重启 16 秒内自动重连且长时间零断开。

**根因**（三处叠加，逐一定位）：
1. **GAP 诊断回调误用**：`esp_ble_gap_register_callback()` 会**替换**库内部注册在 `BLEDevice.cpp` 的 GAP 处理器（`gapEventHandler`），SMP 安全请求无人应答，配对必然失败。必须用 `BLEDevice::setCustomGapHandler()`（库处理完后追加调用）。
2. **清绑定接口无效**：原实现仅用 `Preferences` 清 NVS `bt_config` 命名空间，但绑定记录由 Bluedroid 缓存在 RAM 并按自有结构管理，NVS 清了 RAM 会还原——旧 LTK 残留导致设备端始终存着一份过期绑定。
3. **重连断开风暴（核心）**：设备重启后 Bluedroid btm 层对重连连接**不发起任何安全流程**（无 SEC_REQ、无 SMP 事件），Windows 侧主动加密得不到应答即断开（0x3d）。即使两端密钥全新且匹配、绑定地址一致、重启后绑定完好保留，也照样风暴——纯 Bluedroid 层缺陷，与密钥持久化无关。

**修复**：
- 补丁库固化到 `lib/ESP32-BLE-Keyboard/`（0.3.2 + S3 补丁）：认证模式 `ESP_LE_AUTH_REQ_SC_MITM_BOND` → `ESP_LE_AUTH_BOND` + `setCapability(ESP_IO_CAP_NONE)`（Legacy Just Works 配对+绑定，S3 纯 BLE 无 Classic BT 不支持 SC/MITM）；`platformio.ini` 移除远程依赖改用本地库
- GAP 诊断回调改用 `setCustomGapHandler`，打印 SEC_REQ/AUTH_CMPL/KEY_EVT/ADV_START/REMOVE_BOND 事件
- `clearbonds` 接口改用官方 API：`esp_ble_get_bond_device_list` + 逐个 `esp_ble_remove_bond_device`（实测 `REMOVE_BOND status=0`，重启后绑定数归 0）；网页远控卡片新增「🧹 清除蓝牙绑定并重启」按钮
- **重连风暴根治**：补丁库增加 `onConnect(pServer, param)` 重载，连接建立即由设备端调用 `esp_ble_set_encryption(对端地址, ESP_BLE_SEC_ENCRYPT_NO_MITM)` **强制发起加密协商**——绑定有效则直接完成加密（`AUTH_CMPL success=1`），否则触发重新配对
- 设备名 `"ESP32 Remote"` → `"ESP32 Remote v3"`（避开 Windows 旧 SC 模式 LTK 缓存）；PnP 版本号跟随固件 sketch MD5 前 6 位 hex 动态生成，防 HID 描述符缓存
- main.cpp 恢复蓝牙：`bleKeyboard.begin()` + 有线 USB HID 双通道并存（发送逻辑"有线优先、BLE 回落"）；网页状态恢复显示 🔌有线/🔵蓝牙/⏳等待连接；loop 增加 BLE 连接边沿日志与绑定数；`/api/status` 含 `ble_ready`/`ble_connected`
- 诊断增强：启动与连接边沿打印绑定设备 MAC 列表（`esp_ble_get_bond_device_list`），断开事件打印 reason 与对端地址（库内 `onDisconnect(pServer, param)` 重载）

**验证**：Windows 端删除旧设备（设置+设备管理器）+ 设备端清绑定后全新配对（SEC_REQ → KEY_EVT×3 → AUTH_CMPL success=1）；设备重启后自动重连 16 秒内完成，持续 132 秒 30/30 次轮询全部在线、零断开、零风暴；网页键盘/媒体键实测输入正常。绑定跨重启持久化（重启后绑定数=1、MAC 正确）。

**遗留说明**：PnP 版本号随固件变化，若 Windows 曾配对旧版本固件，重连可能因 HID 缓存异常需删除设备重新配对一次（设备端绑定可用网页按钮或 `/api/ble/clearbonds` 清除）。

## v5.3.3（2026-10-11）

### 新增：网页显示打印机信息（自 ESP32-S3-PrintServer 移植）

**功能**：
- 打印模式新增「📋 打印机信息」卡片：状态徽章（就绪/未连接）+ 制造商/型号/序列号，随 3 秒状态轮询自动更新
- 读取 USB 字符串描述符（`GET_DESCRIPTOR(STRING)`，先取设备 LANGID 表再按语言读取），实测 EPSON L310 返回 `EPSON` / `EPSON L310 Series` / `5648564B3332363952`
- 卡片提供「🔄 刷新信息」按钮（`POST /api/printer/refresh`），`/api/status` 新增 `manufacturer` / `model` / `serial` / `info_diag` 字段；`info_diag` 暴露每步读取细节（LANGID、submit 错误码、超时），接打印机时 COM 口不可用也能通过网络定位问题

**实现要点**：ESP-IDF 4.4 没有 5.x 的 `usb_host_device_info()`（PrintServer 所用 EspUsbHost 库即依赖该 API），故用原生控制传输自行实现，**无需升级 IDF**。读取在独立 `usb_info` 任务中 submit + 信号量等待，`usbHostTask` 保持自由运行分发完成回调；跨任务访问信息字符串用 mutex 保护。

### 修复：RGB 灯开关/亮度重启后丢失

**根因**：`setup()` 中 `loadLedSettings()` 在 `prefs.begin("usb_bridge")` **之前**执行——NVS 尚未打开，读取必然失败，每次开机都落回默认值（开灯/亮度 64）。保存逻辑本身正常。调换顺序后修复，实测关灯+亮度 1 重启后正确恢复。

### 修复：打印机信息控制传输死锁（排查过程）

**现象**：首版读取逻辑 submit 成功但完成回调 1500ms 内永不到，首个 URB 挂死后后续 submit 全部返回 `err=0x10c`（资源占用）。

**根因**：读取代码在 `usbHostTask` 内部嵌套调用 `usb_host_client_handle_events()` 等待自己任务的完成事件，完成事件永远不会被分发。改为独立任务 + 信号量模式（与 EspUsbHost 库的同步控制传输实现一致），超时用 `usb_host_endpoint_clear(EP0)` 清理在途 URB。

### 工程：新增项目技能 esp32-otg-printer-debug

记录硬件约束：OTG 原生口无 VBUS 供电，接打印机必须拔掉 COM3 数据线换带供电 OTG 线，打印机真机测试期间无法抓串口/烧录，诊断一律走网络 API。

## v5.3.0（2026-10-10）

### 新增：RGB 指示灯状态显示 + 网页亮度/开关控制（自 ESP32-S3-PrintServer 移植）

**功能**：
- 板载 RGB 灯（GPIO48, WS2812）显示工作状态：
  - 红色常亮 = 打印机未连接
  - 绿色常亮 = 打印机已连接空闲
  - 绿色闪烁 = 打印任务进行中
  - 蓝色闪烁 = AP 配置模式
- 网页新增「💡 RGB 指示灯」卡片：开关 + 亮度滑块（1-255），设置保存 NVS 重启保持
- 新增 API：`GET /api/led`（查询状态）、`POST /api/led/set`（设置开关/亮度）
- 新增 `src/LedTypes.h` 状态枚举，`Adafruit NeoPixel` 依赖

**修复**：打印机连接后 LED 停留红色不转绿——loop 中缺少空闲状态红→绿的转换判断，已补上。

**附注**：PJL 状态轮询代码已预留（`ENABLE_PJL_STATUS` 开关，默认关闭）——当前 USB 传输为单向（仅 bulk OUT），PJL 查询需 bulk IN 端点读取打印机响应，待后续实现。

## v5.2.13（2026-10-10）

### 优化：打印模式传输效率 + 修复 USB Host 设备枚举

**改动**：
- `TRANSFER_MAX_SIZE` 保持 1024 字节（4096 会导致 `usb_host_transfer_alloc` 失败，DMA 内存不足）
- `TRANSFER_POOL_SIZE` 6 → 8（更多并行传输槽位）
- `USB_RECV_BUF_SIZE` 4096 → 8192（减少网络读取次数）
- `sendToPrinter` 传输块从 `bulkOutEpMps`(64) 提升到 `TRANSFER_MAX_SIZE`(1024)，去掉固定 `delay(5)`，改为队列空时 `delay(1)`
- **修复**：`usbHostTask` 恢复 `usb_host_lib_handle_events` 调用（设备枚举 NEW_DEV/DEV_GONE 由它触发，之前缺失导致打印机插入无检测）

**注意**：ESP32-S3 开发板 OTG 口无供电能力，接打印机时需使用带供电的 Type-C 转 USB 线。

## v5.2.12（2026-10-10）

### 修复：模式切换后网页自动刷新

**改动**：`switchMode()` 改为轮询 `/api/status` 每 2 秒检测，直到返回的 `mode` 与目标模式一致后自动刷新页面；复用 `rebootTip` 元素显示进度，60 秒超时提示手动刷新。

**同时修复**：合并 v5.2.10 时引入的 `Adafruit TinyUSB Library` 依赖与 Arduino 核心自带 TinyUSB 冲突（已移除）。

## v5.2.11（2026-10-10）

### 禁用蓝牙连接，远控仅保留有线 USB HID

**背景**：v5.2.10 调查确认 Bluedroid 在 ESP32-S3 上重启后无法恢复加密会话（Windows 持旧 LTK 直接加密，两端密钥校验失败，每秒反复连接/断开）。该问题在 v5.2.5 之前的基线即存在，排除 USB 共存因素，属底层缺陷。

**改动**：
- `initRemoteMode()` 不再调用 `bleKeyboard.begin()`，蓝牙栈不启动
- 保留 `bleKeyboard` 对象与 `bleReady=false`，所有 BLE 发送路径因 `isConnected()` 为 false 自动跳过
- 移除 `/api/ble/clearbonds` 接口与网页「清除蓝牙绑定」按钮
- 移除主循环 BLE 连接状态边沿日志与断开风暴诊断
- 网页设备状态不再显示蓝牙连接状态
- 堆内存从 ~136KB 提升到 ~228KB（蓝牙栈未加载）

**影响**：远控模式仅支持有线 USB HID 键盘，需通过数据线连接电脑。

## v5.2.9（2026-10-04）

### 修复：调试过程中引入的蓝牙绑定不一致问题

**现象**：v5.2.8 调试期间，电脑蓝牙每 0.4 秒疯狂连接/断开（断开风暴），设备被识别为「其他设备」。

**根因**：调试过程中多次清空设备端绑定（`/api/ble/clearbonds` + 自动风暴检测），导致设备端绑定 = 0，但 Windows 端绑定还在，两边 LTK 不一致。

**与 v5.2-fix4 的区别**：
- v5.2-fix4 修复的是 Windows 按「MAC + PnP ID」缓存 HID 描述符的问题（动态 PnP 版本号），仍有效
- 本次问题是绑定（LTK）不一致，与 PnP 缓存无关

**修复**：
- 取消自动清绑定逻辑（避免正常配对被误清），只打印警告日志
- 保留 v5.2.8 的「🧹 清除设备端蓝牙绑定并重启」按钮供手动使用

**验证通过**：
- 删除配对 → 重新配对 → `AUTH_CMPL success=1` → 连接稳定
- 重新烧录同一固件 → 绑定保留（`已配对设备数: 1`）→ 自动重连，无需重新配对

## v5.2.8（2026-10-04）

### 新增：网页端一键清除蓝牙绑定

**背景**：此前设备端残留绑定需在代码中手动清 NVS，用户无法自助操作。v5.2.6 移除自动清绑定后，若 Windows 侧残留旧 LTK，仍会导致反复连接/断开。

**功能**：远控模式卡片新增「🧹 清除设备端蓝牙绑定并重启」按钮，调用 `GET /api/ble/clearbonds`，清空 NVS `bt_config` 后自动重启。

**配套流程**（解决 Windows 残留绑定导致的 0.4 秒疯狂重连）：
1. 电脑端：蓝牙设置删除 `ESP32 Remote` + 设备管理器卸载所有 ESP32/蓝牙 LE 条目
2. 网页端：点击清除绑定按钮
3. 等设备重启后重新配对（两端绑定均清空，生成全新 LTK）

**验证通过**：Windows 蓝牙设置删除 + 设备管理器卸载残留条目 + 网页清绑定 + 重新配对后，串口 15 秒无断开日志，连接稳定。

### 修复：连接状态日志显示配对设备数

**根因**：此前日志仅打印连接/断开状态，无法定位是哪台主机在反复重连。

**修复**：连接状态变化时打印 `esp_ble_get_bond_device_num()` 及配对设备 MAC 列表，确认风暴源是未正确解绑的旧电脑。

## v5.2.7（2026-10-04）

### 修复：手机端打开远控模式时，媒体控制按钮横向溢出屏幕

**现象**：手机浏览器访问网页后台，切换至远控模式后，「🎵 媒体控制」区的 6 个按钮（volup/voldown/mute/playpause/next/prev）全部挤在一行，部分超出屏幕右边缘，无法点击。

**根因**：媒体键复用了主键盘的 `.keyboard` 类，其网格为固定 `repeat(10, 1fr)`，仅在屏幕宽度 ≤768px 时才降为 5 列。手机横屏 CSS 宽度常仍大于 768px，且长英文单词（如 `playpause`、`voldown`）会把 1fr 的最小内容宽度撑爆，导致 6 个按钮挤成一行横向溢出。

**修复**：
- 媒体键区域改用独立的 `.media-row` 类：`grid-template-columns: repeat(auto-fit, minmax(92px, 1fr))`，列宽不足时自动换行，不再依赖 768px 断点
- `.key` 增加 `min-width: 0` 与 `word-break: break-all`，防止长单词撑宽网格；移动端断点同步减小内边距与字号

**验证通过**：浏览器在 390px 宽度下 6 个按钮自动排成 2 行（3+3），无横向溢出；844px 横屏下一行 6 个且不再被截断；真机（小米手机 Chrome）实测正常。

## v5.2.6（2026-10-04）

### 新增：网页 WiFi 管理重做——已保存网络列表、改密码、删除、扫描下拉连接

**背景**：旧版 WiFi 管理只能手动输入 SSID 添加、一键清空全部，看不到已保存了哪些网络，也无法删除单个网络或修改密码。

**功能**：
- 「已保存的网络」表格：列出全部已保存 WiFi（最多 5 个），显示 SSID、密码掩码、是否为当前连接网络，每行支持**修改密码**与**删除**（删除时同步清掉 NVS 尾部残留键，避免删后新增出现脏数据）
- 「扫描并连接新网络」：点击扫描后下拉选择周边热点（同名 SSID 去重取最强信号、按 RSSI 排序、🔒/🔓 标识加密），选中已保存过的热点自动回填密码，开放网络禁用密码框；另保留手动输入入口用于连接隐藏 SSID
- 连接新网络后设备自动重启，页面每 2 秒轮询等待设备在新网络上线后自动刷新（约 70 秒超时提示手动切换网络）

**新增接口**：`GET /api/wifi/saved`（返回 `[{ssid,password,current}]`）、`POST /api/wifi/remove`（body `{"ssid":"..."}`）。

### 修复：WiFi 扫描永远转圈，拿不到任何热点

**现象**：点击扫描后下拉框一直停在「正在扫描」，串口日志显示 `scanComplete()` 连续返回 `-2`（RUNNING），状态位长期停在 `SCANNING`，始终等不到 DONE。

**根因**：扫描用的是异步 `scanNetworks(true)` + 前端轮询，依赖事件回调 `_scanDone()` 置位 DONE。实测在 BLE 协议栈有活动（当时蓝牙正每 1~2 秒连接/断开）时，`WIFI_SCAN_DONE` 事件可能丢失，扫描状态机永久卡死，此后任何扫描请求都直接返回「扫描中」。

**修复**：扫描改为**每次请求先 `esp_wifi_scan_stop()` + `scanDelete()` 强制复位残留状态，再执行同步阻塞扫描**（每信道 300ms，实测约 3.5 秒返回全部热点）。扫描为低频用户操作，期间 loop 短暂阻塞可接受。

### 修复：v5.2.5 清绑定迁移每次启动重复执行，蓝牙反复重连

**现象**：v5.2.5 烧录后日志多次出现「已清除设备端旧蓝牙绑定（一次性迁移）」，设备端绑定反复被清空；电脑端持有旧 LTK，每 1~2 秒发起加密连接→失败→重连，形成蓝牙风暴，并干扰上文的 WiFi 扫描。

**根因**：一次性门闩 `ble_bond_cleared_525` 在实测流程中未可靠保留（多次烧录/NVS 状态变化），迁移块失去「只执行一次」的前提。

**修复**：迁移使命（从 v5.2.4 升级）已全部完成，**直接移除该启动清绑定代码块**，此后蓝牙配对信息永久保留，重启/重刷不再丢失。

> 升级注意：刷入 v5.2.6 后需在电脑端删除旧的 `ESP32 Remote` 设备并**重新配对一次**；这是最后一次，之后重启不会再清绑定。

**验证通过**：扫描 3.5 秒返回 19 个热点；已保存列表正确显示 2 个网络及当前连接标记；改密码、删除接口实测正常；蓝牙重配后连接稳定，串口无反复连接/断开日志。

## v5.2.5（2026-10-02）

### 修复：蓝牙被电脑识别为「其他设备」，网页状态在「蓝牙已连接 / 等待连接」间反复横跳

**现象**：v5.2.4 上线有线 HID 后，删除蓝牙配对重新配对时，Windows 设置中 `ESP32 Remote` 停留在「其他设备」分类（显示"已连接"但不是键盘），网页状态每几秒在「🔵 蓝牙已连接」与「⏳ 等待连接」间切换；有线通道一切正常。

**排查**：串口抓包显示 SMP 六类密钥（LEN C/PENC/LID/LCSRK/PID/PCSRK）均已分发、`AUTH_CMPL` 完成，随后连接立即断开；日志中的 `smp_derive_link_key_from_long_term_key failed` / `btm_proc_smp_cback received for unknown device` 在纯 BLE 设备上属于协议栈派生经典蓝牙 link key 的无害报错，不是掉线原因。

**根因**：**设备端残留旧绑定密钥**。在电脑端「删除设备」只会清除 Windows 侧的绑定，ESP32 NVS 的 `bt_config` 分区中仍保存着旧 LTK/IRK。重新配对后双方安全信息不一致，Windows 完成配对后立即断开并重试，且无法将其归类为 HID 键盘。

**修复**：
- `initRemoteMode()` 增加一次性迁移：首启 v5.2.5 时清空 NVS `bt_config` 分区中的旧蓝牙绑定（以 `usb_bridge` 命名空间中的 `ble_bond_cleared_525` 标记保证只执行一次，不影响 WiFi 等其他配置）
- 新增 BLE 诊断日志（GAP 配对事件、连接状态边沿、初始化前后空闲堆），便于后续排查蓝牙问题

**验证通过**：电脑删除旧设备后重新配对，`ESP32 Remote` 被正确识别为键盘，连接稳定不跳变；有线通道同步回归正常，字符/组合键/媒体键均可使用。

> 经验：以后凡是在电脑端删除过 `ESP32 Remote` 配对后出现异常重连，先在设备端清绑定（重新烧录带此迁移逻辑的固件，或擦除 flash）。

## v5.2.4（2026-10-02）

### 新增：远控模式支持有线 USB HID 键盘，与蓝牙双通道并行

**背景**：此前远控只能走蓝牙，电脑无蓝牙或适配器不稳定时无法使用；且 ESP32-S3 的原生 USB 口在远控模式下闲置。

**架构调整（关键约束）**：
- ESP32-S3 只有一个 USB-OTG 外设，ESP-IDF 4.4 的 USB Host 栈与 TinyUSB Device 栈**互斥占用、无法运行时共存**，TinyUSB Device 也没有可用的反初始化接口
- 模式切换由"运行时动态拆装 USB 栈"改为**保存模式到 NVS 后 `ESP.restart()`**，开机时按模式二选一初始化：打印模式只起 USB Host，远控模式只起 TinyUSB Device
- 网页切换模式增加确认弹窗，切换后约 3 秒自动刷新

**实现**：
- 远控模式使用 Arduino 核心自带 TinyUSB：VID `0x303A` / PID `0x19E3` / 设备名 `ESP32 Remote`，枚举为标准键盘 + Consumer Control（媒体键）
- 未直接使用核心的 `USBHIDKeyboard.h`（其 `KeyReport` 类型与 BleKeyboard 库的同名 typedef 冲突），改为自定义 `WiredKeyboardHID` 类（继承 `USBHIDDevice`）注册标准键盘报告描述符
- 移除 Adafruit TinyUSB 库依赖（其 ESP32 分支在 `ARDUINO_USB_MODE=1` 下不初始化硬件，且 HID 回调与核心库强符号冲突）
- 双通道发送策略：**有线优先，有线未枚举时自动回落蓝牙**；修饰键实时上报、点普通键保持修饰键、媒体键走 Consumer Control 等真实键盘语义在两个通道行为一致
- 网页状态分通道显示：🔌 有线已连接 / 🔵 蓝牙已连接 / ⏳ 等待连接

**原生 USB 口用途随模式变化**：

| 模式 | 丝印 `USB` 原生口 | 丝印 `COM` 口 |
|------|-------------------|---------------|
| 打印模式 | USB Host（接打印机/OTG 转接头） | UART 供电+日志 |
| 远控模式 | USB Device（数据线直连电脑，即插即用键盘） | UART 供电+日志 |

**验证通过**：原生口直连电脑自动枚举为键盘（无需配对），字符键、空格、Ctrl+C、Shift 切换中英文、Win 单击开菜单、音量等媒体键全部正常；蓝牙通道回归正常；网页双向切换模式均重启并正确初始化对应 USB 栈，打印模式 Host 枚举不受影响。

**解除历史限制**：v5.2-fix2 记录的「远控有线模式不可用」限制自本版本起解除。

## 2026-10-02 硬件兼容性勘误（文档更新，无固件变更）

### 打印模式供电方案：排除带 Hub 的扩展坞，明确直通型 OTG 转接头

**背景**：实测两款带供电的 USB 扩展坞（USB2.0/3.0 Hub + RTL8153 网卡型），接线正确、打印机已上电，但网页端设备状态始终为 `Not Ready`。

**根因（软件限制，非供电问题）**：扩展坞内部含 Hub 芯片，打印机挂在 Hub **下游端口**；当前固件基于 Arduino-ESP32 2.0.x（ESP-IDF 4.4），其 USB Host 协议栈的 hub 模块只处理根端口，**不会枚举外部 Hub 的下游设备**。官方对外部 Hub 的支持（`USB_HOST_EXT_HUB_SUPPORT`）在 ESP-IDF 5.3 才作为实验特性引入、5.4 转正，且预编译 SDK 默认关闭。因此升级 Arduino 3.x + 自编译 IDF 才能尝试，成本高且不稳定，打印模式硬件方案改为规避 Hub。

**结论与选型**：
- ✅ 推荐三口直通型 OTG 转接头（C公 + A母 + C母 PD 供电，约 ¥10）：数据线直通无 Hub 芯片，充电口 5V 同时回供开发板和外设，一个充电器即可
- ✅ Y 型 OTG 供电线（C公 + A母 + 取电A公）可用但多数供电不回灌，开发板需独立供电
- ❌ 禁用带网口/HDMI/多 A 口的智能扩展坞与带供电 Hub

文档已同步更新 README「硬件要求」与「打印模式」章节。打印端到端验证待转接头到货后进行。

## v5.2.3（2026-10-02）

### 修复：文本框发送中文产生乱码

**现象**：网页输入框输入「测试」发送后，电脑收到 `6-80j` 之类的乱码。

**根因**：HID 键盘协议只能发送键码（ASCII），无法直接输入中文。「测试」的 UTF-8 字节（`E6 B5 8B E8 AF 95`）被逐字节当作 ASCII 键码发送，被电脑解释为乱码字符。这是 HID 键盘的协议级限制，任何实体/虚拟键盘都一样。

**修复**：
- `sendBleString` 过滤非 ASCII 字节，中文输入不再产生乱码（直接丢弃）
- 网页输入框提示语改为「仅支持英文/数字/符号，中文请切换电脑输入法后敲拼音」

**中文远控输入正确姿势**：远控按 `Shift` 切换电脑输入法到中文 → 敲拼音字母 → 按数字/空格选字上屏。

**验证通过**：`hello123` 正常接收；`测试abc` 只收到 `abc`，无乱码。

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
