# BLE 蓝牙故障排查与修复参考

> 本文记录 v5.4.0 恢复远控蓝牙并修复"重启后无法自动重连"的完整排查过程，作为后续同类问题（ESP32-S3 纯 BLE、Arduino-ESP32 2.0.17 / IDF 4.4、BleKeyboard 库）的参考手册。

## 一、故障树（按症状定位）

| 症状 | 串口特征 | 根因 | 修复方法 |
|---|---|---|---|
| **配对直接失败**（Windows 报"请尝试重新连接设备"） | 无任何 `SEC_REQ` / `AUTH_CMPL` 事件 | GAP 诊断回调误用 `esp_ble_gap_register_callback()`，**替换**了库内部 `BLEDevice.cpp::gapEventHandler()`，SMP 安全请求无人应答 | 改用 `BLEDevice::setCustomGapHandler()`（库处理完后追加调用） |
| **配对成功，但重启后断开风暴**（每 ~2s 一次 `DISCONNECT reason=0x3d`） | 无 `SEC_REQ`；`AUTH_CMPL` 不触发；绑定数重启后仍为 1 且 MAC 正确 | 设备重启后 Bluedroid btm 层对重连连接**不发起任何安全流程**，Windows 主动加密得不到应答即断开（0x3d）。与密钥持久化无关——即使两端密钥全新匹配也照样失败 | 库内 `onConnect(pServer, param)` 中调用 `esp_ble_set_encryption(remote_bda, ESP_BLE_SEC_ENCRYPT_NO_MITM)` 强制发起加密协商 |
| **配对成功，重启后断 `reason=0x13`** | 绑定数=0 | 设备端无绑定记录，Windows 有密钥，无法匹配 | 设备端清绑定后重新配对 |
| **清绑定接口无效**（`bt_config` NVS 已清，但重启后绑定数仍为 1） | — | 仅用 `Preferences::clear("bt_config")` 清 NVS 命名空间无效，绑定记录由 Bluedroid 缓存在 RAM 并按自有结构管理，会被还原 | 改用 `esp_ble_get_bond_device_list()` + 逐个 `esp_ble_remove_bond_device()` |

### 断开 reason 速查

| reason | 含义 |
|---|---|
| `0x13` | Remote User Terminated — 对端（Windows）主动断开 |
| `0x22` | LL Response Timeout — 2.4GHz 共存抖动，设备应能秒级自行重连 |
| `0x3d` | 加密协商失败 / 无应答 — Bluedroid 未发起安全流程的典型表现 |

## 二、最终修复方案（三件套，缺一不可）

### 1. 认证模式补丁（库固化）

`lib/ESP32-BLE-Keyboard/BleKeyboard.cpp` `begin()` 中：

```cpp
// 原版 0.3.2：pSecurity->setAuthenticationMode(ESP_LE_AUTH_REQ_SC_MITM_BOND);
// S3 纯 BLE 不支持 SC/MITM，改用 Legacy Just Works 配对+绑定
pSecurity->setAuthenticationMode(ESP_LE_AUTH_BOND);
pSecurity->setCapability(ESP_IO_CAP_NONE);
```

- 设备名改为 `"ESP32 Remote v3"`（强制 Windows 视为新设备，避开旧 SC 模式 LTK 缓存）
- PnP 版本号跟随固件 sketch MD5 前 6 位 hex 动态生成，防 HID 描述符缓存

### 2. GAP 诊断回调（追加而非替换）

```cpp
// ❌ 错误：会替换库内部处理器，配对必败
esp_ble_gap_register_callback(bleGapDiagHandler);

// ✅ 正确：库处理完 SMP 后追加调用
BLEDevice::setCustomGapHandler(bleGapDiagHandler);
```

### 3. 重连强制加密协商（核心修复）

`lib/ESP32-BLE-Keyboard/BleKeyboard.cpp` 新增 `onConnect` 重载：

```cpp
void BleKeyboard::onConnect(BLEServer* pServer, esp_ble_gatts_cb_param_t* param) {
  // 设备重启后 Bluedroid btm 层对重连连接不发起安全流程，
  // Windows 主动加密会失败并陷入 0x3d 断开风暴。
  // 设备端主动请求加密：绑定有效则直接完成加密（AUTH_CMPL success=1），否则触发重新配对。
  esp_ble_set_encryption(param->connect.remote_bda, ESP_BLE_SEC_ENCRYPT_NO_MITM);
}
```

## 三、清绑定的正确做法

`src/main.cpp` `/api/ble/clearbonds` 接口：

```cpp
int num = esp_ble_get_bond_device_num();
if (num > 0) {
    esp_ble_bond_dev_t list[16];
    int cnt = num > 16 ? 16 : num;
    if (esp_ble_get_bond_device_list(&cnt, list) == ESP_OK) {
        for (int i = 0; i < cnt; i++)
            esp_ble_remove_bond_device(list[i].bd_addr);
    }
}
delay(800);  // 等 REMOVE_BOND 完成事件与存储落盘
ESP.restart();
```

不要只清 NVS 命名空间——`esp_ble_remove_bond_device()` 会同步更新 Bluedroid 的 RAM 缓存与 NVS。

## 四、调试日志判读

启动时打印绑定列表（确认绑定跨重启持久化且 MAC 正确）：

```
[Remote] Wired USB HID + BLE ready, PnP v=0x...
[BLE] 已绑定设备数=1
[BLE]   绑定[0]: f4:4e:fc:e3:b0:39
```

正常重连应出现：

```
[BLE] CONN_PARAMS status=0 ...
[BLE] AUTH_CMPL success=1
[BLE] 连接状态: 已连接 (已绑定设备数=1)
```

异常风暴特征（应触发第三条修复检查）：

```
[BLE] 连接状态: 已连接 (已绑定设备数=1)
DISCONNECT reason=0x3d remote=...
[BLE] 连接状态: 已断开
... 循环
```

## 五、Windows 端清理流程

设备端绑定与 Windows 端密钥不匹配会导致断开风暴，必须**两端同时清理**：

1. **设备端**：网页「🧹 清除蓝牙绑定并重启」按钮，或 `GET /api/ble/clearbonds`
2. **Windows 端**：设置 → 蓝牙设备 → 删除「ESP32 Remote v3」
3. **设备管理器**：查看 → 显示隐藏设备，卸载所有带「ESP32 Remote」字样的条目（蓝牙/键盘/人体学输入设备）
4. 关开蓝牙开关（刷新协议栈缓存），重新配对

> 注意：PnP 版本号随固件变化，若 Windows 曾配对旧版本固件，重连可能因 HID 缓存异常需重新配对一次。

## 六、关键代码位置速查

| 功能 | 文件 | 位置 |
|---|---|---|
| 认证模式补丁 | `lib/ESP32-BLE-Keyboard/BleKeyboard.cpp` | `begin()` 内 `setAuthenticationMode` |
| 强制加密协商 | `lib/ESP32-BLE-Keyboard/BleKeyboard.cpp` | `onConnect(BLEServer*, esp_ble_gatts_cb_param_t*)` |
| GAP 诊断回调 | `src/main.cpp` | `bleGapDiagHandler` + `BLEDevice::setCustomGapHandler` |
| 清绑定接口 | `src/main.cpp` | `/api/ble/clearbonds` handler |
| 绑定列表打印 | `src/main.cpp` | `logBondedDevices()` |
| 双通道发送 | `src/main.cpp` | 发送逻辑：有线优先、BLE 回落 |

## 七、踩过的坑

1. **`esp_ble_gap_register_callback()` 会替换库内部 GAP 处理器**——SMP 安全请求无人应答，配对必败。诊断回调必须用 `setCustomGapHandler`。
2. **只清 NVS 命名空间清不掉绑定**——Bluedroid RAM 缓存会还原，必须用官方 `esp_ble_remove_bond_device()`。
3. **重连风暴不是密钥持久化问题**——绑定跨重启正常持久化且 MAC 正确，根因是 Bluedroid 重启后不主动发起安全流程，需设备端 `esp_ble_set_encryption()` 强制协商。
4. **后台 pyserial 抓串口任务结束后进程可能残留占用 COM3**——烧录前用 `Get-CimInstance Win32_Process -Filter "Name='python.exe'"` 查杀，否则 `pio upload` 报"拒绝访问"。
5. **Windows 删除蓝牙设备后"添加设备"列表会短暂过滤同一 MAC**——需关开蓝牙开关或重启电脑。
