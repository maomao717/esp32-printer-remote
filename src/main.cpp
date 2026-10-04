/**
 * ESP32-S3 双模式 USB 桥接器 v5.2.9 - 完整修正版
 * 
 * 模式1 - 打印模式：USB打印机 → 网络打印（RAW端口9100）
 * 模式2 - 远控模式：模拟键盘（USB有线 + 蓝牙无线）远程控制电脑
 */
#include <WiFi.h>
#include <esp_wifi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
// 打印模式：ESP-IDF 原生 USB Host 栈
#include "usb/usb_host.h"
// 远控模式（有线）：Arduino 核心自带的 TinyUSB Device HID 栈
#include "USB.h"
#include "USBHID.h"
#include "USBHIDConsumerControl.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <BleKeyboard.h>
#include "BLEDevice.h"
// ====================== 宏定义补充 ======================
#ifndef USB_B_DESCRIPTOR_TYPE_ENDPOINT
#define USB_B_DESCRIPTOR_TYPE_ENDPOINT 0x05
#endif

#ifndef USB_B_DESCRIPTOR_TYPE_INTERFACE
#define USB_B_DESCRIPTOR_TYPE_INTERFACE 0x04
#endif

// ====================== HID 键码补充定义 ======================
#ifndef HID_KEY_0
#define HID_KEY_0 0x27
#endif
#ifndef HID_KEY_VOLUME_UP
#define HID_KEY_VOLUME_UP       0x80
#endif
#ifndef HID_KEY_VOLUME_DOWN
#define HID_KEY_VOLUME_DOWN     0x81
#endif
#ifndef HID_KEY_MUTE
#define HID_KEY_MUTE            0x7F
#endif
#ifndef HID_KEY_MEDIA_PLAY_PAUSE
#define HID_KEY_MEDIA_PLAY_PAUSE 0xCD
#endif
#ifndef HID_KEY_MEDIA_NEXT_TRACK
#define HID_KEY_MEDIA_NEXT_TRACK 0xB5
#endif
#ifndef HID_KEY_MEDIA_PREVIOUS_TRACK
#define HID_KEY_MEDIA_PREVIOUS_TRACK 0xB6
#endif

// ====================== USB HID 报告描述符 ======================
static const uint8_t keyboard_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(1))
};

// ====================== 配置常量 ======================
const char* AP_SSID           = "ESP32-Bridge";
const char* AP_PASSWORD       = "12345678";
const int   PRINT_PORT        = 9100;
const int   WEB_PORT          = 80;
const int   WS_PORT           = 81;
const int   MAX_WIFI_NETWORKS = 5;

enum WorkMode { MODE_PRINTER, MODE_REMOTE };
enum NetMode { MODE_WIFI_CLIENT, MODE_AP };

volatile WorkMode currentWorkMode = MODE_REMOTE;
NetMode currentNetMode = MODE_WIFI_CLIENT;

volatile bool printerReady = false;
volatile bool deviceConnected = false;
volatile bool remoteReady = false;
volatile bool usbHidReady = false;
volatile bool bleReady = false;

Preferences prefs;
WebServer server(WEB_PORT);
WebSocketsServer webSocket = WebSocketsServer(WS_PORT);
DNSServer dnsServer;

struct WiFiConfig { String ssid; String password; };
WiFiConfig savedNetworks[MAX_WIFI_NETWORKS];
int savedNetworkCount = 0;

WiFiServer printServer(PRINT_PORT);
static usb_host_client_handle_t clientHandle = NULL;
static usb_device_handle_t      deviceHandle = NULL;
static uint8_t                  bulkOutEpAddr = 0;
static uint16_t                 bulkOutEpMps  = 64;
static uint8_t                  printerInterfaceNum = 0;

#define TRANSFER_MAX_SIZE 1024
#define TRANSFER_POOL_SIZE 6
static QueueHandle_t transferQueue = NULL;
static SemaphoreHandle_t usbMutex = NULL;
static SemaphoreHandle_t hidMutex = NULL;
#define USB_RECV_BUF_SIZE 4096
static uint8_t recvBuf[USB_RECV_BUF_SIZE];

// 有线 USB 键盘 HID 设备（不使用核心的 USBHIDKeyboard.h，避免其 KeyReport
// 与 BleKeyboard.h 的 KeyReport 类型重名；直接用底层 USBHID 注册描述符）
static const uint8_t wiredKeyboardReportDesc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(HID_REPORT_ID_KEYBOARD))
};

class WiredKeyboardHID : public USBHIDDevice {
public:
    USBHID hid;

    WiredKeyboardHID() {
        hid.addDevice(this, sizeof(wiredKeyboardReportDesc));
    }
    void begin() { hid.begin(); }
    bool ready() { return hid.ready(); }

    // 发送单个 8 字节标准键盘报告（modifier + 1 个键码，其余 5 键位为 0）
    void sendRaw(uint8_t modifiers, uint8_t keycode) {
        uint8_t report[8] = {modifiers, 0, keycode, 0, 0, 0, 0, 0};
        hid.SendReport(HID_REPORT_ID_KEYBOARD, report, sizeof(report));
    }

    uint16_t _onGetDescriptor(uint8_t* buffer) override {
        memcpy(buffer, wiredKeyboardReportDesc, sizeof(wiredKeyboardReportDesc));
        return sizeof(wiredKeyboardReportDesc);
    }
};

WiredKeyboardHID usbWiredKeyboard;
USBHIDConsumerControl usbWiredConsumer;
BleKeyboard bleKeyboard("ESP32 Remote", "Espressif", 100);

volatile bool ctrlPressed = false;
volatile bool altPressed = false;
volatile bool shiftPressed = false;
volatile bool guiPressed = false;

struct KeyMapping { const char* name; uint8_t key; };
KeyMapping keyMap[] = {
    {"enter", HID_KEY_ENTER}, {"space", HID_KEY_SPACE}, {"tab", HID_KEY_TAB},
    {"esc", HID_KEY_ESCAPE}, {"backspace", HID_KEY_BACKSPACE}, {"del", HID_KEY_DELETE},
    {"up", HID_KEY_ARROW_UP}, {"down", HID_KEY_ARROW_DOWN},
    {"left", HID_KEY_ARROW_LEFT}, {"right", HID_KEY_ARROW_RIGHT},
    {"home", HID_KEY_HOME}, {"end", HID_KEY_END},
    {"pgup", HID_KEY_PAGE_UP}, {"pgdn", HID_KEY_PAGE_DOWN},
    {"f1", HID_KEY_F1}, {"f2", HID_KEY_F2}, {"f3", HID_KEY_F3}, {"f4", HID_KEY_F4},
    {"f5", HID_KEY_F5}, {"f6", HID_KEY_F6}, {"f7", HID_KEY_F7}, {"f8", HID_KEY_F8},
    {"f9", HID_KEY_F9}, {"f10", HID_KEY_F10}, {"f11", HID_KEY_F11}, {"f12", HID_KEY_F12}
};
int keyMapSize = sizeof(keyMap) / sizeof(keyMap[0]);

// ====================== WiFi 配置 ======================
void loadWiFiConfigs() {
    savedNetworkCount = prefs.getInt("wifi_count", 0);
    if (savedNetworkCount > MAX_WIFI_NETWORKS) savedNetworkCount = MAX_WIFI_NETWORKS;
    for (int i = 0; i < savedNetworkCount; i++) {
        savedNetworks[i].ssid = prefs.getString(("wifi_" + String(i) + "_ssid").c_str(), "");
        savedNetworks[i].password = prefs.getString(("wifi_" + String(i) + "_pwd").c_str(), "");
    }
}

void saveWiFiConfigs() {
    prefs.putInt("wifi_count", savedNetworkCount);
    for (int i = 0; i < savedNetworkCount; i++) {
        prefs.putString(("wifi_" + String(i) + "_ssid").c_str(), savedNetworks[i].ssid);
        prefs.putString(("wifi_" + String(i) + "_pwd").c_str(), savedNetworks[i].password);
    }
}

void addWiFiNetwork(String ssid, String password) {
    for (int i = 0; i < savedNetworkCount; i++)
        if (savedNetworks[i].ssid == ssid) { 
            savedNetworks[i].password = password; 
            saveWiFiConfigs(); 
            return; 
        }
    if (savedNetworkCount < MAX_WIFI_NETWORKS) {
        savedNetworks[savedNetworkCount].ssid = ssid;
        savedNetworks[savedNetworkCount].password = password;
        savedNetworkCount++; 
        saveWiFiConfigs();
    }
}

void clearAllWiFi() { 
    savedNetworkCount = 0; 
    saveWiFiConfigs(); 
}

// 按 SSID 删除单个已保存网络，后续元素前移并清理 NVS 残留键
bool removeWiFiNetwork(const String& ssid) {
    int found = -1;
    for (int i = 0; i < savedNetworkCount; i++) {
        if (savedNetworks[i].ssid == ssid) { found = i; break; }
    }
    if (found < 0) return false;

    for (int i = found; i < savedNetworkCount - 1; i++) {
        savedNetworks[i] = savedNetworks[i + 1];
    }
    savedNetworkCount--;
    savedNetworks[savedNetworkCount].ssid = "";
    savedNetworks[savedNetworkCount].password = "";
    saveWiFiConfigs();
    // saveWiFiConfigs 只写到 count-1，显式清掉被移出位置的旧键
    prefs.remove(("wifi_" + String(savedNetworkCount) + "_ssid").c_str());
    prefs.remove(("wifi_" + String(savedNetworkCount) + "_pwd").c_str());
    return true;
}

// ====================== USB 传输回调 ======================
void printerTransferCallback(usb_transfer_t* transfer) {
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    if (transfer->status == USB_TRANSFER_STATUS_STALL) {
        if (clientHandle && bulkOutEpAddr) {
            usb_host_endpoint_halt(deviceHandle, bulkOutEpAddr);
            usb_host_endpoint_flush(deviceHandle, bulkOutEpAddr);
        }
    }
    xQueueSendFromISR(transferQueue, &transfer, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken == pdTRUE) portYIELD_FROM_ISR();
}

// ====================== 发送打印数据 ======================
bool sendToPrinter(const uint8_t* data, size_t len) {
    if (!printerReady || deviceHandle == NULL || bulkOutEpAddr == 0) return false;
    if (xSemaphoreTake(usbMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
    
    size_t sent = 0; 
    bool success = true;
    
    while (sent < len) {
        size_t chunk = min((size_t)bulkOutEpMps, len - sent);
        usb_transfer_t* transfer = NULL;
        
        if (xQueueReceive(transferQueue, &transfer, pdMS_TO_TICKS(500)) != pdTRUE) { 
            success = false; 
            break; 
        }
        
        transfer->num_bytes = chunk; 
        transfer->device_handle = deviceHandle;
        transfer->bEndpointAddress = bulkOutEpAddr; 
        transfer->callback = printerTransferCallback;
        memcpy(transfer->data_buffer, data + sent, chunk);
        
        if (usb_host_transfer_submit(transfer) != ESP_OK) { 
            xQueueSend(transferQueue, &transfer, portMAX_DELAY); 
            success = false; 
            break; 
        }
        
        sent += chunk; 
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    
    if (success && len > 0 && (len % bulkOutEpMps) == 0) {
        usb_transfer_t* zlpTransfer = NULL;
        if (xQueueReceive(transferQueue, &zlpTransfer, pdMS_TO_TICKS(500)) == pdTRUE) {
            zlpTransfer->num_bytes = 0; 
            zlpTransfer->device_handle = deviceHandle;
            zlpTransfer->bEndpointAddress = bulkOutEpAddr; 
            zlpTransfer->callback = printerTransferCallback;
            usb_host_transfer_submit(zlpTransfer);
        }
    }
    
    xSemaphoreGive(usbMutex); 
    return success;
}

// ====================== 初始化打印机 ======================
bool initPrinterDevice(uint8_t devAddr) {
    if (usb_host_device_open(clientHandle, devAddr, &deviceHandle) != ESP_OK) return false;
    
    const usb_device_desc_t* devDesc;
    usb_host_get_device_descriptor(deviceHandle, &devDesc);
    
    const usb_config_desc_t* cfgDesc;
    usb_host_get_active_config_descriptor(deviceHandle, &cfgDesc);
    
    uint8_t* descPtr = (uint8_t*)cfgDesc;
    uint16_t totalLen = cfgDesc->wTotalLength;
    uint16_t parsed = 0;
    
    bool printerFound = false;
    
    while (parsed < totalLen) {
        uint8_t* desc = descPtr + parsed;
        uint8_t len = desc[0];
        uint8_t type = desc[1];
        
        if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            usb_intf_desc_t* intf = (usb_intf_desc_t*)desc;
            if (intf->bInterfaceClass == 0x07) {  // 打印机类
                printerFound = true;
                printerInterfaceNum = intf->bInterfaceNumber;
            }
        }
        else if (type == USB_B_DESCRIPTOR_TYPE_ENDPOINT && printerFound) {
            usb_ep_desc_t* ep = (usb_ep_desc_t*)desc;
            if ((ep->bmAttributes & 0x03) == USB_TRANSFER_TYPE_BULK && 
                (ep->bEndpointAddress & 0x80) == 0) {
                bulkOutEpAddr = ep->bEndpointAddress;
                bulkOutEpMps = ep->wMaxPacketSize;
                break;
            }
        }
        parsed += len;
    }
    
    if (!printerFound || bulkOutEpAddr == 0) {
        usb_host_device_close(clientHandle, deviceHandle);
        deviceHandle = NULL;
        return false;
    }
    
    if (usb_host_interface_claim(clientHandle, deviceHandle, printerInterfaceNum, 0) != ESP_OK) {
        usb_host_device_close(clientHandle, deviceHandle);
        deviceHandle = NULL;
        return false;
    }
    
    return true;
}

// ====================== USB 事件回调 ======================
void usbEventCallback(const usb_host_client_event_msg_t* msg, void* arg) {
    switch (msg->event) {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
            if (currentWorkMode == MODE_PRINTER && !deviceConnected) {
                if (initPrinterDevice(msg->new_dev.address)) { 
                    deviceConnected = true; 
                    printerReady = true; 
                    Serial.println("[USB] Printer connected");
                }
            }
            break;
            
        case USB_HOST_CLIENT_EVENT_DEV_GONE:
            if (deviceHandle) { 
                usb_host_interface_release(clientHandle, deviceHandle, printerInterfaceNum); 
                usb_host_device_close(clientHandle, deviceHandle); 
                deviceHandle = NULL; 
            }
            deviceConnected = false; 
            printerReady = false; 
            bulkOutEpAddr = 0;
            Serial.println("[USB] Printer disconnected");
            break;
    }
}

// ====================== USB Host 任务 ======================
void usbHostTask(void* arg) {
    while (1) {
        if (clientHandle) {
            // 处理 USB 事件，使用超时避免永久阻塞
            usb_host_client_handle_events(clientHandle, pdMS_TO_TICKS(100));
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ====================== 初始化 USB Host ======================
void initUsbHost() {
    usb_host_config_t hostConfig = { 
        .skip_phy_setup = false, 
        .intr_flags = ESP_INTR_FLAG_LEVEL1 
    };
    ESP_ERROR_CHECK(usb_host_install(&hostConfig));
    
    usb_host_client_config_t clientConfig = { 
        .is_synchronous = false, 
        .max_num_event_msg = 10, 
        .async = { 
            .client_event_callback = usbEventCallback, 
            .callback_arg = NULL 
        } 
    };
    ESP_ERROR_CHECK(usb_host_client_register(&clientConfig, &clientHandle));
    
    transferQueue = xQueueCreate(TRANSFER_POOL_SIZE, sizeof(usb_transfer_t*));
    for (int i = 0; i < TRANSFER_POOL_SIZE; i++) {
        usb_transfer_t* transfer = NULL;
        if (usb_host_transfer_alloc(TRANSFER_MAX_SIZE, 0, &transfer) == ESP_OK) { 
            transfer->callback = printerTransferCallback; 
            xQueueSend(transferQueue, &transfer, portMAX_DELAY); 
        }
    }
    
    usbMutex = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(usbHostTask, "usb_events", 8192, NULL, 3, NULL, 0);
    
    // 注意：打印模式绝不能调用 USB.begin()，否则会初始化 TinyUSB Device，
    // 与上面的 ESP-IDF USB Host 栈抢占同一 USB-OTG 外设。
    Serial.println("[USB] Host initialized");
}
void deinitUsbHost() {
    if (clientHandle) { 
        usb_host_client_deregister(clientHandle); 
        clientHandle = NULL; 
    }
    usb_host_uninstall();
    if (transferQueue) { 
        vQueueDelete(transferQueue); 
        transferQueue = NULL; 
    }
    if (usbMutex) { 
        vSemaphoreDelete(usbMutex); 
        usbMutex = NULL; 
    }
    printerReady = false; 
    deviceConnected = false;
    Serial.println("[USB] Host deinitialized");
}

// ====================== 有线 USB HID ======================
uint8_t currentModifierBits();  // 前置声明

void sendUsbRawReport(uint8_t modifiers, uint8_t keycode) {
    if (!usbHidReady) return;
    usbWiredKeyboard.sendRaw(modifiers, keycode);
}

void sendUsbKeyPress(uint8_t keycode) {
    sendUsbRawReport(0, keycode);
    delay(10);
    sendUsbRawReport(0, 0);
}

// 真实键盘语义：按下字符键后松开，修饰键保持按住
void sendUsbKeyTapHoldingModifiers(uint8_t keycode) {
    uint8_t m = currentModifierBits();
    sendUsbRawReport(m, keycode);
    delay(10);
    sendUsbRawReport(m, 0);
}

void sendUsbString(const char* str) {
    while (*str) {
        char c = *str++;
        if (c >= 'a' && c <= 'z') sendUsbKeyPress(HID_KEY_A + (c - 'a'));
        else if (c >= 'A' && c <= 'Z') {
            sendUsbRawReport(0x02, HID_KEY_A + (c - 'A'));
            delay(10);
            sendUsbRawReport(0, 0);
        }
        else if (c >= '1' && c <= '9') sendUsbKeyPress(HID_KEY_1 + (c - '1'));
        else if (c == '0') sendUsbKeyPress(HID_KEY_0);
        else if (c == ' ') sendUsbKeyPress(HID_KEY_SPACE);
        else if (c == '\n') sendUsbKeyPress(HID_KEY_ENTER);
        delay(20);
    }
}

// 媒体键（Consumer Control），返回 true 表示已通过有线通道发送
bool sendUsbMedia(uint16_t consumerUsage) {
    if (!usbHidReady) return false;
    usbWiredConsumer.press(consumerUsage);
    delay(10);
    usbWiredConsumer.release();
    return true;
}

// ====================== 蓝牙 HID ======================
// 注意：BleKeyboard.write(uint8_t) 接收 ASCII，原始 HID 键码必须走 sendReport
void sendBleKeyPress(uint8_t keycode) { 
    if (bleReady && bleKeyboard.isConnected()) {
        uint8_t report[8] = {0, 0, keycode, 0, 0, 0, 0, 0};
        bleKeyboard.sendReport((KeyReport*)report);
        delay(50);
        uint8_t emptyReport[8] = {0};
        bleKeyboard.sendReport((KeyReport*)emptyReport);
    }
}

void sendBleKeyPressWithModifiers(uint8_t keycode, bool ctrl, bool alt, bool shift, bool gui) {
    if (!bleReady || !bleKeyboard.isConnected()) return;
    
    uint8_t modifiers = 0;
    if (ctrl) modifiers |= 0x01; 
    if (shift) modifiers |= 0x02;
    if (alt) modifiers |= 0x04; 
    if (gui) modifiers |= 0x08;
    
    uint8_t report[8] = {modifiers, 0, keycode, 0, 0, 0, 0, 0};
    bleKeyboard.sendReport((KeyReport*)report);
    delay(50);
    uint8_t emptyReport[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    bleKeyboard.sendReport((KeyReport*)emptyReport);
}

void sendBleString(const char* str) { 
    if (bleReady && bleKeyboard.isConnected()) {
        // HID 键盘只能发送 ASCII 键码，过滤掉中文等非 ASCII 字节避免乱码
        for (const char* p = str; *p; p++) {
            if ((uint8_t)*p < 128) bleKeyboard.write(*p);
        }
    }
}

// ====================== 统一发送接口 ======================
void sendRemoteKeyPress(uint8_t keycode) {
    if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (usbHidReady) {
            sendUsbKeyPress(keycode);
        } else if (bleReady && bleKeyboard.isConnected()) {
            sendBleKeyPress(keycode);
        }
        xSemaphoreGive(hidMutex);
    }
}

uint8_t currentModifierBits() {
    uint8_t m = 0;
    if (ctrlPressed)  m |= 0x01;
    if (shiftPressed) m |= 0x02;
    if (altPressed)   m |= 0x04;
    if (guiPressed)   m |= 0x08;
    return m;
}

void sendBleRawReport(uint8_t modifiers, uint8_t keycode) {
    if (!bleReady || !bleKeyboard.isConnected()) return;
    uint8_t report[8] = {modifiers, 0, keycode, 0, 0, 0, 0, 0};
    bleKeyboard.sendReport((KeyReport*)report);
}

// 真实键盘语义：按下按键后松开，但修饰键保持按住状态
void sendRemoteKeyTapHoldingModifiers(uint8_t keycode) {
    if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (usbHidReady) {
            sendUsbKeyTapHoldingModifiers(keycode);
        } else {
            uint8_t m = currentModifierBits();
            sendBleRawReport(m, keycode);
            delay(50);
            sendBleRawReport(m, 0);  // 只松开按键，修饰键继续保持
        }
        xSemaphoreGive(hidMutex);
    }
}

// 修饰键状态变化：实时上报到当前活动通道
void sendRemoteModifierState() {
    uint8_t m = currentModifierBits();
    if (usbHidReady) {
        sendUsbRawReport(m, 0);
    } else {
        sendBleRawReport(m, 0);
    }
}

void sendRemoteString(const char* str) {
    if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (usbHidReady) {
            sendUsbString(str);
        } else if (bleReady && bleKeyboard.isConnected()) {
            sendBleString(str);
        }
        xSemaphoreGive(hidMutex);
    }
}

// ====================== WebSocket 命令处理 ======================
void handleRemoteCommand(JsonObject& cmd) {
    String type = cmd["type"];
    
    if (type == "key") {
        String keyName = cmd["key"];
        for (int i = 0; i < keyMapSize; i++) {
            if (keyName == keyMap[i].name) { 
                if (ctrlPressed || altPressed || shiftPressed || guiPressed) {
                    sendRemoteKeyTapHoldingModifiers(keyMap[i].key);
                } else {
                    sendRemoteKeyPress(keyMap[i].key);
                }
                break; 
            }
        }
    } 
    else if (type == "char") {
        String ch = cmd["char"]; 
        if (ch.length() == 1) {
            char c = ch[0];
            uint8_t keycode = 0;
            if (c >= 'a' && c <= 'z') keycode = HID_KEY_A + (c - 'a');
            else if (c >= 'A' && c <= 'Z') keycode = HID_KEY_A + (c - 'A');
            else if (c >= '1' && c <= '9') keycode = HID_KEY_1 + (c - '1');
            else if (c == '0') keycode = HID_KEY_0;
            else if (c == ' ') keycode = HID_KEY_SPACE;
            else if (c == '\n') keycode = HID_KEY_ENTER;
            
            if (keycode) {
                if (ctrlPressed || altPressed || shiftPressed || guiPressed) {
                    sendRemoteKeyTapHoldingModifiers(keycode);
                } else {
                    sendRemoteKeyPress(keycode);
                }
            }
        }
    } 
    else if (type == "text") { 
        sendRemoteString(cmd["text"].as<String>().c_str()); 
    }
    else if (type == "modifier") {
        String mod = cmd["modifier"]; 
        bool pressed = cmd["pressed"];
        if (mod == "ctrl") ctrlPressed = pressed;
        else if (mod == "alt") altPressed = pressed;
        else if (mod == "shift") shiftPressed = pressed;
        else if (mod == "gui") guiPressed = pressed;
        // 真实键盘语义：修饰键按下/松开立即上报，支持 Shift 单击切换中英文、
        // Ctrl+Shift / Alt+Shift 切换输入法、Win 单击打开开始菜单
        if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            sendRemoteModifierState();
            xSemaphoreGive(hidMutex);
        }
    } 
    else if (type == "combined") {
        String keyName = cmd["key"]; 
        uint8_t keyCode = 0;
        if (keyName == "c") keyCode = HID_KEY_C; 
        else if (keyName == "v") keyCode = HID_KEY_V;
        else if (keyName == "x") keyCode = HID_KEY_X; 
        else if (keyName == "a") keyCode = HID_KEY_A;
        else if (keyName == "z") keyCode = HID_KEY_Z; 
        else if (keyName == "r") keyCode = HID_KEY_R;
        if (keyCode) sendRemoteKeyTapHoldingModifiers(keyCode);
    } 
    else if (type == "media") {
        String mediaKey = cmd["media"];
        // Consumer Control 标准 usage code（有线/蓝牙共用同一数值）
        uint16_t usbUsage = 0;
        if (mediaKey == "volup") usbUsage = CONSUMER_CONTROL_VOLUME_INCREMENT;
        else if (mediaKey == "voldown") usbUsage = CONSUMER_CONTROL_VOLUME_DECREMENT;
        else if (mediaKey == "mute") usbUsage = CONSUMER_CONTROL_MUTE;
        else if (mediaKey == "playpause") usbUsage = CONSUMER_CONTROL_PLAY_PAUSE;
        else if (mediaKey == "next") usbUsage = CONSUMER_CONTROL_SCAN_NEXT;
        else if (mediaKey == "prev") usbUsage = CONSUMER_CONTROL_SCAN_PREVIOUS;
        if (!usbUsage) return;

        // 有线优先（Consumer Control 通道），蓝牙未连接时也由有线兜底
        if (usbHidReady) {
            if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                sendUsbMedia(usbUsage);
                xSemaphoreGive(hidMutex);
            }
            return;
        }

        if (!bleReady || !bleKeyboard.isConnected()) return;
        if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (mediaKey == "volup") bleKeyboard.write(KEY_MEDIA_VOLUME_UP);
            else if (mediaKey == "voldown") bleKeyboard.write(KEY_MEDIA_VOLUME_DOWN);
            else if (mediaKey == "mute") bleKeyboard.write(KEY_MEDIA_MUTE);
            else if (mediaKey == "playpause") bleKeyboard.write(KEY_MEDIA_PLAY_PAUSE);
            else if (mediaKey == "next") bleKeyboard.write(KEY_MEDIA_NEXT_TRACK);
            else if (mediaKey == "prev") bleKeyboard.write(KEY_MEDIA_PREVIOUS_TRACK);
            delay(50);
            MediaKeyReport empty = {0, 0};
            bleKeyboard.write(empty);
            xSemaphoreGive(hidMutex);
        }
    }
}

void onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
    if (type == WStype_TEXT && currentWorkMode == MODE_REMOTE) {
        StaticJsonDocument<512> doc;
        if (!deserializeJson(doc, String((char*)payload))) {
            JsonObject obj = doc.as<JsonObject>(); 
            handleRemoteCommand(obj);
        }
    }
}

// ====================== WiFi 网络管理 ======================
void startAPMode() { 
    currentNetMode = MODE_AP; 
    WiFi.mode(WIFI_AP); 
    WiFi.softAP(AP_SSID, AP_PASSWORD); 
    dnsServer.start(53, "*", WiFi.softAPIP()); 
    Serial.println("[WiFi] AP mode started");
}

bool tryConnectWiFi(int index) {
    if (index >= savedNetworkCount) return false;
    
    WiFi.begin(savedNetworks[index].ssid.c_str(), savedNetworks[index].password.c_str());
    unsigned long start = millis();
    
    while (millis() - start < 10000) { 
        if (WiFi.status() == WL_CONNECTED) { 
            currentNetMode = MODE_WIFI_CLIENT; 
            return true; 
        } 
        delay(200); 
    }
    return false;
}

void connectToBestWiFi() {
    if (savedNetworkCount == 0) { 
        startAPMode(); 
        return; 
    }
    
    for (int i = 0; i < savedNetworkCount; i++) {
        if (tryConnectWiFi(i)) {
            Serial.printf("[WiFi] Connected to %s, IP: %s\n", 
                        savedNetworks[i].ssid.c_str(), 
                        WiFi.localIP().toString().c_str());
            return;
        }
    }
    startAPMode();
}

// ====================== 模式切换 ======================
void initRemoteMode();  // 前置声明

void switchWorkMode(WorkMode newMode) {
    if (currentWorkMode == newMode) return;

    Serial.printf("[Mode] Switching from %d to %d (reboot)\n", currentWorkMode, newMode);

    // USB-OTG 外设被 Host 栈和 TinyUSB Device 栈互斥占用，无法运行时共存，
    // 且 TinyUSBDevice 没有可用的 deinit。改为保存模式后重启，开机二选一初始化。
    currentWorkMode = newMode;
    prefs.putInt("work_mode", newMode);
    prefs.end();
    delay(300);   // 等 HTTP 响应发出
    ESP.restart();
}

// ====================== 初始化远控模式 ======================
// BLE GAP 诊断回调：抓配对完成状态、密钥交换、更新连接参数等关键事件
void bleGapDiagHandler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t* param) {
    switch (event) {
        case ESP_GAP_BLE_SEC_REQ_EVT:
            Serial.println("[BLE] SEC_REQ（电脑发起配对）");
            break;
        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            Serial.printf("[BLE] AUTH_CMPL success=%d%s\n",
                param->ble_security.auth_cmpl.success,
                param->ble_security.auth_cmpl.success ? "" : "（配对失败）");
            break;
        case ESP_GAP_BLE_KEY_EVT:
            Serial.printf("[BLE] KEY_EVT type=%d\n", param->ble_security.ble_key.key_type);
            break;
        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            Serial.printf("[BLE] CONN_PARAMS status=%d interval=%d latency=%d timeout=%d\n",
                param->update_conn_params.status,
                param->update_conn_params.conn_int,
                param->update_conn_params.latency,
                param->update_conn_params.timeout);
            break;
        case ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT:
            Serial.println("[BLE] REMOVE_BOND_DEV_COMPLETE");
            break;
        case ESP_GAP_BLE_CLEAR_BOND_DEV_COMPLETE_EVT:
            Serial.println("[BLE] CLEAR_BOND_DEV_COMPLETE");
            break;
        default:
            break;
    }
}

void initRemoteMode() {
    hidMutex = xSemaphoreCreateMutex();

    // ---- 有线 USB HID Device（键盘 + Consumer Control 媒体键）----
    // VID/PID/字符串必须在 USB.begin() 之前设置
    USB.VID(0x303A);
    USB.PID(0x19E3);
    USB.manufacturerName("Espressif");
    USB.productName("ESP32 Remote");
    usbWiredKeyboard.begin();
    usbWiredConsumer.begin();
    USB.begin();   // 初始化 TinyUSB（全局只能调用一次）

    // ---- 蓝牙 HID 键盘（与有线并行，电脑连上哪个用哪个）----
    // PnP 版本跟随固件内容变化，防止 Windows 缓存旧 HID 描述符导致刷机后需手动删配对
    uint32_t sketchHash = ESP.getSketchMD5().length() > 0 ? 
        (uint32_t)strtoul(ESP.getSketchMD5().substring(0, 6).c_str(), NULL, 16) : 0x0210;
    bleKeyboard.set_version((uint16_t)(sketchHash & 0xFFFF));

    // v5.2.5 曾在此一次性清空 NVS bt_config 旧绑定（已完成）。
    // 不能保留为每次启动执行：设备端绑定被清空后，电脑端旧绑定仍会反复发起
    // 加密连接失败重试（表现为蓝牙每 1-2 秒连接/断开，并干扰 WiFi 扫描）。

    BLEDevice::setCustomGapHandler(bleGapDiagHandler);
    bleKeyboard.begin();
    bleReady = true;
    remoteReady = true;

    Serial.printf("[Remote] Wired USB HID + BLE keyboard ready, PnP v=0x%04X\n", (uint16_t)(sketchHash & 0xFFFF));
}

// ====================== 网页服务器 ======================
void setupWebServer() {
    server.on("/", HTTP_GET, []() {
        String html = "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width, initial-scale=1'>";
        html += "<title>ESP32 双模式桥接器 v5.2.9</title><style>";
        html += "*{margin:0;padding:0;box-sizing:border-box;}";
        html += "body{font-family:'Segoe UI',Arial,sans-serif;background:linear-gradient(135deg,#1a1a2e,#16213e);min-height:100vh;color:#eee;}";
        html += ".container{max-width:1200px;margin:0 auto;padding:20px;}h1{text-align:center;margin-bottom:30px;color:#00d4ff;}";
        html += ".mode-switch{display:flex;justify-content:center;gap:20px;margin-bottom:30px;}";
        html += ".mode-btn{padding:12px 30px;font-size:18px;border:none;border-radius:30px;cursor:pointer;transition:all 0.3s;background:#2c3e50;color:#ecf0f1;}";
        html += ".mode-btn.printer.active{background:#27ae60;box-shadow:0 0 15px #27ae60;}";
        html += ".mode-btn.remote.active{background:#e67e22;box-shadow:0 0 15px #e67e22;}";
        html += ".card{background:rgba(255,255,255,0.1);backdrop-filter:blur(10px);border-radius:15px;padding:20px;margin-bottom:20px;}";
        html += ".card h3{margin-bottom:15px;color:#00d4ff;}";
        html += ".status-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:15px;}";
        html += ".status-item{background:rgba(0,0,0,0.3);padding:12px;border-radius:8px;}";
        html += ".status-label{font-size:12px;color:#aaa;}.status-value{font-size:18px;font-weight:bold;}";
        html += ".online{color:#2ecc71;}.offline{color:#e74c3c;}";
        html += "button{padding:6px 12px;border:none;border-radius:5px;cursor:pointer;transition:0.2s;}";
        html += "button.primary{background:#3498db;color:white;}button.danger{background:#e74c3c;color:white;}button.warning{background:#f39c12;color:white;}";
        html += "input,select{padding:8px;border-radius:5px;border:1px solid #555;background:#2c3e50;color:white;}";
        html += ".remote-panel{display:" + String(currentWorkMode == MODE_REMOTE ? "block" : "none") + ";}";
        html += ".printer-panel{display:" + String(currentWorkMode == MODE_PRINTER ? "block" : "none") + ";}";
        html += ".keyboard{display:grid;grid-template-columns:repeat(10,1fr);gap:8px;margin-top:15px;}";
        html += ".media-row{display:grid;grid-template-columns:repeat(auto-fit,minmax(92px,1fr));gap:8px;margin-top:15px;}";
        html += ".key{background:#2c3e50;padding:12px;text-align:center;border-radius:8px;cursor:pointer;transition:0.1s;min-width:0;word-break:break-all;}";
        html += ".key:active{background:#e67e22;transform:scale(0.95);}.key.wide{grid-column:span 2;}";
        html += ".modifier-row{display:flex;gap:10px;margin-bottom:15px;}";
        html += ".modifier{background:#34495e;padding:10px 15px;border-radius:8px;cursor:pointer;}.modifier.active{background:#e67e22;}";
        html += ".text-input{display:flex;gap:10px;margin-bottom:15px;}.text-input input{flex:1;}";
        html += ".wifi-table{width:100%;border-collapse:collapse;margin-bottom:12px;}";
        html += ".wifi-table th,.wifi-table td{padding:8px 10px;border-bottom:1px solid rgba(255,255,255,.15);text-align:left;vertical-align:middle;}";
        html += ".wifi-table th{color:#00d4ff;font-size:13px;}.wifi-table button{margin-right:6px;padding:4px 10px;font-size:12px;}";
        html += ".wifi-table td input{padding:5px 8px;width:140px;margin-right:6px;}";
        html += ".wifi-add{display:flex;flex-wrap:wrap;gap:10px;align-items:center;margin-top:10px;}.wifi-add select{min-width:270px;}";
        html += ".reboot-tip{display:none;margin-top:12px;padding:10px 12px;background:rgba(243,156,18,.18);border:1px solid #f39c12;border-radius:8px;line-height:1.6;}";
        html += "@media(max-width:768px){.keyboard{grid-template-columns:repeat(5,1fr);}.key{padding:10px 4px;font-size:13px;}.media-row{grid-template-columns:repeat(auto-fit,minmax(80px,1fr));}}";
        html += "</style><script>";
        html += "let ws=null;";
        html += "function connectWS(){ws=new WebSocket('ws://'+window.location.hostname+':81');ws.onopen=()=>console.log('WS ok');ws.onclose=()=>setTimeout(connectWS,3000);}";
        html += "function sendCmd(c){if(ws&&ws.readyState===WebSocket.OPEN)ws.send(JSON.stringify(c));}";
        html += "function sendKey(k){sendCmd({type:'key',key:k});}function sendChar(c){sendCmd({type:'char',char:c});}";
        html += "function sendText(){let t=document.getElementById('textInput').value;if(t){sendCmd({type:'text',text:t});document.getElementById('textInput').value='';}}";
        html += "function toggleModifier(m){let b=document.getElementById('mod_'+m);let a=b.classList.toggle('active');sendCmd({type:'modifier',modifier:m,pressed:a});}";
        html += "function sendCombined(k){sendCmd({type:'combined',key:k});}function sendMedia(k){sendCmd({type:'media',media:k});}function clearBleBonds(){if(!confirm('确定清除设备端蓝牙绑定？设备将重启，之后需在电脑端删除 ESP32 Remote 并重新配对。'))return;fetch('/api/ble/clearbonds').then(()=>alert('设备正在重启，请稍后重新配对')).catch(()=>alert('请求失败'));}";
        html += "function switchMode(m){if(confirm('切换模式需要重启设备，确定？'))fetch('/api/mode?mode='+m).then(()=>{alert('设备正在重启，约 3 秒后自动刷新');setTimeout(()=>location.reload(),3000);});}";
        html += "function reboot(){if(confirm('Reboot?'))fetch('/api/reboot');}";
        // ---- WiFi 管理 ----
        html += "let savedWifi=[];let scannedWifi=[];";
        html += "function esc(s){return String(s==null?'':s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}";
        html += "function escAttr(s){return esc(s).replace(/\"/g,'&quot;').replace(/'/g,'&#39;');}";
        // 已保存网络列表
        html += "function loadSavedWifi(){fetch('/api/wifi/saved').then(r=>r.json()).then(list=>{savedWifi=list||[];let h='<table class=\\'wifi-table\\'><tr><th>SSID</th><th>密码</th><th style=\\'width:90px\\'>状态</th><th style=\\'width:180px\\'>操作</th></tr>';if(!savedWifi.length)h+='<tr><td colspan=\\'4\\' style=\\'text-align:center;color:#aaa\\'>暂无已保存的网络</td></tr>';savedWifi.forEach((n,i)=>{let mask=n.password?'&#8226;&#8226;&#8226;&#8226;&#8226;&#8226;':'（开放网络）';h+=`<tr><td>${esc(n.ssid)}</td><td id='pwdcell_${i}'>${mask}</td><td>${n.current?'<span class=\\'online\\'>&#9679; 已连接</span>':''}</td><td><button class=\\'warning\\' onclick='editPwd(${i})'>修改密码</button><button class=\\'danger\\' onclick='delWifi(${i})'>删除</button></td></tr>`;});h+='</table>';document.getElementById('savedWifi').innerHTML=h;});}";
        html += "function editPwd(i){let n=savedWifi[i];let cell=document.getElementById('pwdcell_'+i);cell.innerHTML=`<input type='password' id='newPwd_${i}' value='${escAttr(n.password)}' autofocus><button class=\\'primary\\' onclick='savePwd(${i})'>保存</button><button onclick='loadSavedWifi()'>取消</button>`;document.getElementById('newPwd_'+i).focus();}";
        html += "function savePwd(i){let n=savedWifi[i];let p=document.getElementById('newPwd_'+i).value;fetch('/api/wifi/add',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:n.ssid,password:p})}).then(r=>{if(r.ok)loadSavedWifi();else alert('保存失败');}).catch(()=>alert('保存失败'));}";
        html += "function delWifi(i){let n=savedWifi[i];if(!confirm('确定删除已保存的网络「'+n.ssid+'」？'))return;fetch('/api/wifi/remove',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:n.ssid})}).then(r=>{if(r.ok)loadSavedWifi();else alert('删除失败');}).catch(()=>alert('删除失败'));}";
        html += "function clearWifi(){if(confirm('确定清空全部已保存的 WiFi？'))fetch('/api/wifi/clear').then(()=>loadSavedWifi());}";
        // 扫描周边热点（后端同步扫描，单个请求约 3~10 秒）
        html += "function scanWifi(){let sel=document.getElementById('scanSelect');sel.innerHTML='<option value=\\'\\'>正在扫描，约需 3~10 秒...</option>';let ctrl=new AbortController();setTimeout(()=>ctrl.abort(),25000);fetch('/api/networks',{signal:ctrl.signal}).then(r=>r.json()).then(d=>{let raw=(d||[]).filter(x=>x.ssid);let m={};raw.forEach(n=>{if(!m[n.ssid]||n.rssi>m[n.ssid].rssi)m[n.ssid]=n;});scannedWifi=Object.keys(m).map(k=>m[k]).sort((a,b)=>b.rssi-a.rssi);if(!scannedWifi.length){sel.innerHTML='<option value=\\'\\'>未发现热点，点击重新扫描</option>';return;}sel.innerHTML='<option value=\\'\\'>— 选择要连接的热点 —</option>'+scannedWifi.map((n,k)=>`<option value='${k}'>${n.encrypted?'&#128274;':'&#128275;'} ${esc(n.ssid)}（${n.rssi}dBm）</option>`).join('');onScanPick();}).catch(()=>{sel.innerHTML='<option value=\\'\\'>扫描失败/超时，点击重新扫描</option>';});}";
        html += "function onScanPick(){let sel=document.getElementById('scanSelect');let pwd=document.getElementById('scanPwd');let n=(sel.value==='')?null:scannedWifi[sel.value];if(!n){pwd.disabled=false;pwd.value='';return;}let hit=savedWifi.find(x=>x.ssid===n.ssid);pwd.value=hit?hit.password:'';if(!n.encrypted){pwd.value='';pwd.disabled=true;}else pwd.disabled=false;}";
        html += "function showManualSsid(){document.getElementById('scanPickWrap').style.display='none';document.getElementById('manualWrap').style.display='flex';document.getElementById('scanPwd').disabled=false;}";
        html += "function hideManualSsid(){document.getElementById('manualWrap').style.display='none';document.getElementById('scanPickWrap').style.display='flex';onScanPick();}";
        // 保存选中/手动输入的网络并重启连接
        html += "function connectPicked(){let manual=document.getElementById('manualWrap').style.display!=='none';let ssid='';if(manual){ssid=document.getElementById('manualSsid').value.trim();}else{let sel=document.getElementById('scanSelect');if(sel.value===''){alert('请先下拉选择热点，或点“手动输入”添加隐藏网络');return;}ssid=scannedWifi[sel.value].ssid;}if(!ssid){alert('SSID 不能为空');return;}let p=document.getElementById('scanPwd').value;fetch('/api/wifi/add',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid,password:p})}).then(r=>{if(!r.ok){alert('保存失败');return;}fetch('/api/reboot').catch(()=>{});waitReboot();}).catch(()=>alert('保存失败'));}";
        // 重启后轮询等待设备重新上线
        html += "function waitReboot(){let tip=document.getElementById('rebootTip');tip.style.display='block';tip.innerHTML='&#9203; 已保存，设备正在重启并尝试连接该网络，请不要关闭页面，恢复后将自动刷新……';let sec=0;let timer=setInterval(()=>{sec+=2;let ctrl=new AbortController();setTimeout(()=>ctrl.abort(),3000);fetch('/api/status',{cache:'no-store',signal:ctrl.signal}).then(r=>r.json()).then(d=>{clearInterval(timer);tip.innerHTML='&#9989; 设备已上线，IP：'+d.ip+'，正在刷新页面……';setTimeout(()=>location.reload(),1000);}).catch(()=>{if(sec>=70){clearInterval(timer);tip.innerHTML+='<br>&#9888;&#65039; 70 秒内未发现设备：若新网络与当前不同，请把手机/电脑切换到该网络后访问设备新 IP（也可在串口日志或路由器中查看）。';}});},2000);}";
        html += "setInterval(()=>{fetch('/api/status').then(r=>r.json()).then(d=>{document.getElementById('mode_display').innerText=d.mode==='printer'?'🖨️ Printer':'🎮 Remote';document.getElementById('device_status').innerHTML=d.printer_ready?'🖨️ 打印机已连接':(d.mode==='remote'?(d.usb_hid_ready?'🔌 有线已连接 ':'')+(d.ble_connected?'🔵 蓝牙已连接':(d.usb_hid_ready?'':'⏳ 等待连接')):'❌ Not Ready');document.getElementById('ip_display').innerText=d.ip;document.getElementById('wifi_display').innerText=d.ssid;document.getElementById('heap_display').innerText=d.heap;});},3000);";
        html += "window.onload=()=>{connectWS();loadSavedWifi();scanWifi();};</script></head><body><div class='container'>";
        html += "<h1>🔌 ESP32-S3 双模式桥接器 v5.2.9</h1>";
        html += "<div class='mode-switch'><button class='mode-btn printer" + String(currentWorkMode == MODE_PRINTER ? " active" : "") + "' onclick='switchMode(\"printer\")'>🖨️ 打印模式</button>";
        html += "<button class='mode-btn remote" + String(currentWorkMode == MODE_REMOTE ? " active" : "") + "' onclick='switchMode(\"remote\")'>🎮 远控模式</button></div>";
        html += "<div class='card'><h3>📊 系统状态</h3><div class='status-grid'>";
        html += "<div class='status-item'><div class='status-label'>工作模式</div><div class='status-value' id='mode_display'>-</div></div>";
        html += "<div class='status-item'><div class='status-label'>设备状态</div><div class='status-value' id='device_status'>-</div></div>";
        html += "<div class='status-item'><div class='status-label'>IP地址</div><div class='status-value' id='ip_display'>-</div></div>";
        html += "<div class='status-item'><div class='status-label'>WiFi</div><div class='status-value' id='wifi_display'>-</div></div>";
        html += "<div class='status-item'><div class='status-label'>空闲内存</div><div class='status-value' id='heap_display'>-</div></div>";
        html += "</div></div>";
        html += "<div class='printer-panel'><div class='card'><h3>🖨️ 打印模式</h3><p>RAW 端口：<strong>" + String(PRINT_PORT) + "</strong></p><p>Windows 添加打印机：Standard TCP/IP Port → ESP32 IP → 端口 " + String(PRINT_PORT) + "</p></div></div>";
        html += "<div class='remote-panel'><div class='card'><h3>🎮 远控模式</h3>";
        html += "<div class='modifier-row'><div class='modifier' id='mod_ctrl' onclick='toggleModifier(\"ctrl\")'>Ctrl</div><div class='modifier' id='mod_alt' onclick='toggleModifier(\"alt\")'>Alt</div><div class='modifier' id='mod_shift' onclick='toggleModifier(\"shift\")'>Shift</div><div class='modifier' id='mod_gui' onclick='toggleModifier(\"gui\")'>Win</div></div>";
        html += "<div class='text-input'><input type='text' id='textInput' placeholder='仅支持英文/数字/符号，中文请切换电脑输入法后敲拼音'><button class='primary' onclick='sendText()'>📤 发送</button></div><div class='keyboard'>";
        for(int i=1;i<=10;i++) html += "<div class='key' onclick='sendChar(\"" + String(i%10) + "\")'>" + String(i%10) + "</div>";
        const char* keys[] = {"q","w","e","r","t","y","u","i","o","p","a","s","d","f","g","h","j","k","l","z","x","c","v","b","n","m"};
        for(auto& k : keys) html += "<div class='key' onclick='sendChar(\"" + String(k) + "\")'>" + String(k) + "</div>";
        const char* funcs[] = {"space","enter","tab","esc","backspace","del","up","down","left","right"};
        for(auto& f : funcs) html += "<div class='key wide' onclick='sendKey(\"" + String(f) + "\")'>" + String(f) + "</div>";
        html += "</div><div style='margin-top:15px;'><h4>🎵 媒体控制</h4><div class='media-row'>";
        const char* media[] = {"volup","voldown","mute","playpause","next","prev"};
        for(auto& m : media) html += "<div class='key' onclick='sendMedia(\"" + String(m) + "\")'>" + String(m) + "</div>";
        html += "</div></div><div style='margin-top:15px;'><h4>🔵 蓝牙配对</h4><button class='danger' onclick='clearBleBonds()'>🧹 清除设备端蓝牙绑定并重启</button><p style='margin-top:8px;font-size:13px;color:#aaa;'>用于电脑删除配对后出现「其他设备」/反复重连时：点此 → 电脑端删除 ESP32 Remote → 重新搜索配对</p></div></div></div>";
        html += "<div class='card'><h3>📶 WiFi 管理</h3>";
        html += "<h4 style='margin:4px 0 10px;color:#8be9fd;'>已保存的网络</h4><div id='savedWifi'>加载中...</div>";
        html += "<button class='danger' onclick='clearWifi()'>🗑️ 清空全部</button>";
        html += "<hr style='margin:16px 0;border:0;border-top:1px solid rgba(255,255,255,.15)'>";
        html += "<h4 style='margin:4px 0 10px;color:#8be9fd;'>扫描并连接新网络</h4>";
        html += "<div class='wifi-add'><div id='scanPickWrap'><select id='scanSelect' onchange='onScanPick()'><option value=''>点击右侧“扫描热点”开始</option></select> <button class='primary' onclick='scanWifi()'>🔄 扫描热点</button> <button onclick='showManualSsid()'>✏️ 手动输入</button></div>";
        html += "<div class='wifi-add' id='manualWrap' style='display:none'><input type='text' id='manualSsid' placeholder='输入 SSID（隐藏网络）'> <button onclick='hideManualSsid()'>↩️ 返回选择</button></div>";
        html += "<input type='password' id='scanPwd' placeholder='密码（开放网络留空）' autocomplete='off'>";
        html += "<button class='primary' onclick='connectPicked()'>💾 保存并连接</button></div>";
        html += "<div id='rebootTip' class='reboot-tip'></div></div>";
        html += "<div class='card'><button class='danger' onclick='reboot()'>🔄 重启设备</button></div></div></body></html>";
        server.send(200, "text/html", html);
    });
    
    server.on("/api/status", HTTP_GET, []() {
        StaticJsonDocument<256> doc;
        doc["mode"] = currentWorkMode == MODE_PRINTER ? "printer" : "remote";
        doc["printer_ready"] = printerReady; 
        doc["usb_hid_ready"] = usbHidReady; 
        doc["ble_ready"] = bleReady;
        doc["ip"] = (currentNetMode == MODE_WIFI_CLIENT && WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
        doc["ssid"] = (currentNetMode == MODE_WIFI_CLIENT && WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : AP_SSID;
        doc["heap"] = ESP.getFreeHeap(); 
        doc["ble_connected"] = bleReady ? bleKeyboard.isConnected() : false;
        String response; 
        serializeJson(doc, response); 
        server.send(200, "application/json", response);
    });
    
    server.on("/api/mode", HTTP_GET, []() {
        if (server.hasArg("mode")) {
            String mode = server.arg("mode");
            if (mode == "printer") switchWorkMode(MODE_PRINTER);
            else if (mode == "remote") switchWorkMode(MODE_REMOTE);
            server.send(200, "application/json", "{\"status\":\"ok\"}");
        } else server.send(400, "application/json", "{\"status\":\"error\"}");
    });
    
    // WiFi 扫描：每次请求强制复位扫描状态机后做一次同步阻塞扫描。
    // 实测 BLE 共存时 WIFI_SCAN_DONE 事件可能丢失，scanComplete() 长期卡在
    // -2(RUNNING)，异步扫描永远拿不到结果，故先 esp_wifi_scan_stop + scanDelete
    // 清掉残留状态，再同步扫描（3~10 秒返回）。低频用户操作，阻塞可接受。
    server.on("/api/networks", HTTP_GET, []() {
        StaticJsonDocument<4096> doc; 
        JsonArray arr = doc.to<JsonArray>();

        esp_wifi_scan_stop();
        WiFi.scanDelete();
        delay(50);

        // false=同步阻塞；show_hidden=false；active 扫描；每信道最长 300ms
        int n = WiFi.scanNetworks(false, false, false, 300);
        if (n < 0) n = 0;

        for (int i = 0; i < n && i < 30; i++) {
            JsonObject obj = arr.createNestedObject();
            obj["ssid"] = WiFi.SSID(i); 
            obj["rssi"] = WiFi.RSSI(i);
            obj["encrypted"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
        }
        
        String response; 
        serializeJson(arr, response); 
        server.send(200, "application/json", response);
        WiFi.scanDelete();  // 结果已交付，释放扫描资源
    });
    
    server.on("/api/wifi/add", HTTP_POST, []() {
        if (server.hasArg("plain")) {
            StaticJsonDocument<256> doc;
            if (!deserializeJson(doc, server.arg("plain"))) {
                String ssid = doc["ssid"].as<String>(); 
                String pwd = doc["password"].as<String>();
                if (ssid.length() > 0) { 
                    addWiFiNetwork(ssid, pwd); 
                    server.send(200, "application/json", "{\"status\":\"ok\"}"); 
                    return; 
                }
            }
        }
        server.send(400, "application/json", "{\"status\":\"error\"}");
    });
    
    // 已保存的 WiFi 列表（密码一并返回，供网页"修改密码"回填；设备仅在局域网内提供页面）
    server.on("/api/wifi/saved", HTTP_GET, []() {
        StaticJsonDocument<1024> doc;
        JsonArray arr = doc.to<JsonArray>();
        String currentSsid = (currentNetMode == MODE_WIFI_CLIENT && WiFi.status() == WL_CONNECTED)
                                 ? WiFi.SSID() : String();
        for (int i = 0; i < savedNetworkCount; i++) {
            JsonObject obj = arr.createNestedObject();
            obj["ssid"] = savedNetworks[i].ssid;
            obj["password"] = savedNetworks[i].password;
            obj["current"] = (savedNetworks[i].ssid == currentSsid);
        }
        String response;
        serializeJson(arr, response);
        server.send(200, "application/json", response);
    });

    // 删除单个已保存 WiFi：body {"ssid":"xxx"}
    server.on("/api/wifi/remove", HTTP_POST, []() {
        if (server.hasArg("plain")) {
            StaticJsonDocument<256> doc;
            if (!deserializeJson(doc, server.arg("plain"))) {
                String ssid = doc["ssid"].as<String>();
                if (ssid.length() > 0 && removeWiFiNetwork(ssid)) {
                    server.send(200, "application/json", "{\"status\":\"ok\"}");
                    return;
                }
            }
        }
        server.send(400, "application/json", "{\"status\":\"error\"}");
    });

    server.on("/api/wifi/clear", HTTP_GET, []() { 
        clearAllWiFi(); 
        server.send(200, "application/json", "{\"status\":\"ok\"}"); 
    });
    
    server.on("/api/reboot", HTTP_GET, []() {
        server.send(200, "application/json", "{\"status\":\"rebooting\"}");
        delay(100);
        ESP.restart();
    });

    // 清除设备端蓝牙绑定并重启。
    // 电脑端"删除设备"只清 Windows 侧，NVS bt_config 里旧 LTK 仍在，
    // 之后电脑会持旧 LTK 发起加密连接→失败→断开→重连（每 0.4s 一次）。
    // 该操作需与电脑端删除设备 + 重新配对配合使用。
    server.on("/api/ble/clearbonds", HTTP_GET, []() {
        Preferences btPrefs;
        bool cleared = false;
        if (btPrefs.begin("bt_config", false)) {
            btPrefs.clear();
            btPrefs.end();
            cleared = true;
        }
        Serial.println("[BLE] 已清除设备端绑定（用户通过网页触发），即将重启");
        server.send(200, "application/json", cleared ? "{\"status\":\"ok\"}" : "{\"status\":\"error\"}");
        delay(300);
        ESP.restart();
    });

    server.begin();
    Serial.println("[Web] Web server started");
}

// ====================== 主程序 ======================
void setup() {
    Serial.begin(115200); 
    delay(1000);
    Serial.println("\n=== ESP32-S3 Dual Mode USB Bridge v5.2.9 ===\n");
    
    prefs.begin("usb_bridge", false); 
    loadWiFiConfigs();
    
    currentWorkMode = (prefs.getInt("work_mode", 1) == 0) ? MODE_PRINTER : MODE_REMOTE;
    
    // 只初始化当前模式需要的 USB
    if (currentWorkMode == MODE_REMOTE) {
        initRemoteMode();
    } else {
        initUsbHost();
    }
    
    connectToBestWiFi();
    setupWebServer();
    webSocket.begin(); 
    webSocket.onEvent(onWebSocketEvent);
    printServer.begin();
    
    Serial.printf("[INIT] Ready! IP: %s\n", WiFi.localIP().toString().c_str());
}

void loop() {
    if (currentNetMode == MODE_AP) {
        dnsServer.processNextRequest();
    }
    
    server.handleClient(); 
    webSocket.loop();

    // 远控模式：动态检测有线 USB HID 是否已被主机枚举
    if (currentWorkMode == MODE_REMOTE) {
        usbHidReady = usbWiredKeyboard.ready();
        // 蓝牙连接状态边沿日志：排查反复连接/断开
        static bool lastBleConnected = false;
        static uint32_t lastDisconnectTime = 0;
        static uint8_t rapidDisconnectCount = 0;
        bool bleConnected = bleReady && bleKeyboard.isConnected();
        if (bleConnected != lastBleConnected) {
            Serial.printf("[BLE] 连接状态变化: %s（空闲堆 %u）\n",
                bleConnected ? "已连接" : "已断开", ESP.getFreeHeap());
            // 打印当前配对设备列表（用于定位是哪台主机在反复重连）
            int bondCount = esp_ble_get_bond_device_num();
            Serial.printf("[BLE] 已配对设备数: %d\n", bondCount);
            if (bondCount > 0) {
                esp_ble_bond_dev_t* list = (esp_ble_bond_dev_t*)malloc(sizeof(esp_ble_bond_dev_t) * bondCount);
                if (list && esp_ble_get_bond_device_list(&bondCount, list) == ESP_OK) {
                    for (int i = 0; i < bondCount; i++) {
                        uint8_t* m = list[i].bd_addr;
                        Serial.printf("[BLE]   配对[%d] MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
                            i, m[0], m[1], m[2], m[3], m[4], m[5]);
                    }
                }
                if (list) free(list);
            }

            // 断开风暴诊断（只打印，不自动清绑定——避免把正常配对也清掉）
            uint32_t now = millis();
            if (!bleConnected) {  // 断开事件
                if (now - lastDisconnectTime < 1000) {
                    rapidDisconnectCount++;
                } else {
                    rapidDisconnectCount = 1;
                }
                lastDisconnectTime = now;
                if (rapidDisconnectCount >= 5) {
                    Serial.println("[BLE] 警告：1 秒内断开超过 5 次，建议手动清绑定并重新配对");
                }
            }
            lastBleConnected = bleConnected;
        }
    }
    
    if (currentWorkMode == MODE_PRINTER && printerReady) {
        WiFiClient client = printServer.available();
        if (client && client.connected()) {
            while (client.connected()) {
                int len = client.available();
                if (len > 0) {
                    len = min(len, USB_RECV_BUF_SIZE);
                    int bytesRead = client.read(recvBuf, len);
                    if (bytesRead > 0 && !sendToPrinter(recvBuf, bytesRead)) {
                        break;
                    }
                }
                delay(1);
            }
            client.stop();
        }
    }
    
    delay(10);
}
