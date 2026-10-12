/**
 * ESP32-S3 双模式 USB 桥接器 v5.4.6 - 打印模式：USB打印机→网络打印+打印机信息；远控：有线 USB HID + 蓝牙 BLE HID
 *
 * 模式1 - 打印模式：USB打印机 → 网络打印（RAW端口9100）
 * 模式2 - 远控模式：模拟 USB 有线键盘 + BLE 蓝牙键盘远程控制电脑
 *         BLE 使用 lib/ESP32-BLE-Keyboard 补丁版（ESP_LE_AUTH_BOND，见 issues #152 #169）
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
#include "LedTypes.h"
#include <Adafruit_NeoPixel.h>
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
// 符号键 HID 键码
#ifndef HID_KEY_MINUS
#define HID_KEY_MINUS           0x2D
#endif
#ifndef HID_KEY_EQUAL
#define HID_KEY_EQUAL           0x2E
#endif
#ifndef HID_KEY_BRACKET_LEFT
#define HID_KEY_BRACKET_LEFT    0x2F
#endif
#ifndef HID_KEY_BRACKET_RIGHT
#define HID_KEY_BRACKET_RIGHT   0x30
#endif
#ifndef HID_KEY_BACKSLASH
#define HID_KEY_BACKSLASH       0x31
#endif
#ifndef HID_KEY_SEMICOLON
#define HID_KEY_SEMICOLON       0x33
#endif
#ifndef HID_KEY_APOSTROPHE
#define HID_KEY_APOSTROPHE      0x34
#endif
#ifndef HID_KEY_GRAVE
#define HID_KEY_GRAVE           0x35
#endif
#ifndef HID_KEY_COMMA
#define HID_KEY_COMMA           0x36
#endif
#ifndef HID_KEY_PERIOD
#define HID_KEY_PERIOD          0x37
#endif
#ifndef HID_KEY_SLASH
#define HID_KEY_SLASH           0x38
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
volatile bool peerIsMobile = false;   // 蓝牙对端是否为手机/安卓
String peerDeviceName = "";            // 蓝牙对端设备名称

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
static uint8_t                  bulkInEpAddr  = 0;   // 打印机状态/数据回读端点（双向通信）
static usb_transfer_t*          bulkInTransfer = NULL;
// bulk IN 回传缓冲：USB 任务写入，loop 任务读取并转发给 TCP client
static uint8_t                  bulkInBuf[128];
static volatile size_t          bulkInBufLen = 0;
static SemaphoreHandle_t        bulkInMutex = NULL;
static WiFiClient*              currentPrintClient = NULL;  // 当前打印 TCP 连接
static uint8_t                  printerInterfaceNum = 0;
static String                   printerManufacturer = "";
static String                   printerProduct = "";
static String                   printerSerial = "";
static String                   printerInfoDiag = "";      // 最近一次信息读取诊断

#define TRANSFER_MAX_SIZE 1024
#define TRANSFER_POOL_SIZE 8
static QueueHandle_t transferQueue = NULL;
static SemaphoreHandle_t usbMutex = NULL;
static SemaphoreHandle_t hidMutex = NULL;
#define USB_RECV_BUF_SIZE 8192
static uint8_t recvBuf[USB_RECV_BUF_SIZE];

// ====================== RGB LED 状态指示 ======================
#define RGB_LED_PIN 48
#define RGB_LED_COUNT 1
Adafruit_NeoPixel pixel(RGB_LED_COUNT, RGB_LED_PIN, NEO_GRB + NEO_KHZ800);

volatile LedState currentLedState = LED_STATE_OFF;
bool ledEnabled = true;
uint8_t ledBrightness = 64; // 默认亮度

void setLedState(int s) { currentLedState = (LedState)s; }

void updateLed() {
    LedState effective = currentLedState;
    uint32_t color = 0;
    uint32_t altColor = 0;
    bool blink = false;
    uint32_t periodMs = 300;
    
    switch (effective) {
        case LED_STATE_WIFI_CONNECTING:
            color = pixel.Color(0, 255, 0);
            altColor = pixel.Color(255, 0, 0);
            blink = true; periodMs = 300;
            break;
        case LED_STATE_AP_CONFIG:
            color = pixel.Color(0, 80, 255);
            blink = true; periodMs = 400;
            break;
        case LED_STATE_WAITING_PRINTER:
        case LED_STATE_REMOTE_OFFLINE:
            color = pixel.Color(255, 0, 0);
            blink = false;
            break;
        case LED_STATE_IDLE_READY:
            color = pixel.Color(0, 255, 0);
            blink = false;
            break;
        case LED_STATE_PRINTING:
            color = pixel.Color(0, 255, 0);
            blink = true; periodMs = 150;
            break;
        case LED_STATE_PRINTER_ERROR:
            color = pixel.Color(255, 200, 0);
            blink = true; periodMs = 350;
            break;
        case LED_STATE_OFF:
        default:
            color = 0; blink = false;
            break;
    }
    
    bool on = true;
    if (blink) on = (millis() % (periodMs * 2)) < periodMs;
    
    uint32_t finalColor;
    if (blink && altColor != 0) {
        finalColor = on ? color : altColor;
    } else {
        finalColor = on ? color : 0;
    }
    
    if (!ledEnabled) finalColor = 0;
    
    // 应用亮度
    uint8_t r = (finalColor >> 16) & 0xFF;
    uint8_t g = (finalColor >> 8) & 0xFF;
    uint8_t b = finalColor & 0xFF;
    r = (r * ledBrightness) / 255;
    g = (g * ledBrightness) / 255;
    b = (b * ledBrightness) / 255;
    
    pixel.setPixelColor(0, pixel.Color(r, g, b));
    pixel.show();
}

void loadLedSettings() {
    ledEnabled = prefs.getBool("led_enabled", true);
    ledBrightness = prefs.getUChar("led_bright", 64);
    if (ledBrightness == 0) ledBrightness = 1;
    if (ledBrightness > 255) ledBrightness = 255;
}

void saveLedEnabled(bool enabled) {
    ledEnabled = enabled;
    prefs.putBool("led_enabled", enabled);
}

void saveLedBrightness(uint8_t brightness) {
    ledBrightness = brightness;
    if (ledBrightness == 0) ledBrightness = 1;
    if (ledBrightness > 255) ledBrightness = 255;
    prefs.putUChar("led_bright", ledBrightness);
}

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
BleKeyboard bleKeyboard("ESP32 Remote v3", "Espressif", 100);

volatile bool ctrlPressed = false;
volatile bool altPressed = false;
volatile bool shiftPressed = false;
volatile bool guiPressed = false;
// 切换任务（Alt+Tab）状态：第一次按保持 Alt 按住显示任务列表，第二次按松开 Alt 切换
volatile bool altTabActive = false;
volatile unsigned long altTabTime = 0;
volatile bool altTabViaBle = false;   // 记录激活时使用的通道，超时松开时用同一通道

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
    // bulk IN 读取：打印机状态/数据回传。收到后存入缓冲，由 loop 转发给 TCP client
    if (transfer == bulkInTransfer) {
        if (transfer->status == USB_TRANSFER_STATUS_COMPLETED && transfer->actual_num_bytes > 0) {
            if (bulkInMutex && xSemaphoreTakeFromISR(bulkInMutex, &xHigherPriorityTaskWoken) == pdTRUE) {
                size_t n = transfer->actual_num_bytes;
                if (n > sizeof(bulkInBuf)) n = sizeof(bulkInBuf);
                memcpy(bulkInBuf, transfer->data_buffer, n);
                bulkInBufLen = n;
                xSemaphoreGiveFromISR(bulkInMutex, &xHigherPriorityTaskWoken);
            }
        }
        if (bulkInEpAddr && deviceHandle) {
            transfer->num_bytes = bulkOutEpMps;
            usb_host_transfer_submit(transfer);
        }
        return;
    }
    // bulk OUT 传输完成
    if (transfer->status == USB_TRANSFER_STATUS_STALL || 
        transfer->status == USB_TRANSFER_STATUS_ERROR ||
        transfer->status == USB_TRANSFER_STATUS_TIMED_OUT) {
        if (clientHandle && bulkOutEpAddr) {
            usb_host_endpoint_halt(deviceHandle, bulkOutEpAddr);
            usb_host_endpoint_flush(deviceHandle, bulkOutEpAddr);
        }
    }
    xQueueSendFromISR(transferQueue, &transfer, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken == pdTRUE) portYIELD_FROM_ISR();
}

// ====================== 发送打印数据 ======================
// 注意：ZLP（零长度包）必须只在整个打印任务结束时发送，
// 绝不能在每次 sendToPrinter 调用末尾发——否则当某次读取长度
// 正好是 MPS 整数倍时（如 8192%64==0），错误的 ZLP 会让打印机
// 误以为数据结束，导致页面截断/错位。
bool sendToPrinter(const uint8_t* data, size_t len) {
    if (!printerReady || deviceHandle == NULL || bulkOutEpAddr == 0) return false;
    if (xSemaphoreTake(usbMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
    
    size_t sent = 0; 
    bool success = true;
    
    while (sent < len) {
        size_t chunk = min((size_t)TRANSFER_MAX_SIZE, len - sent);
        usb_transfer_t* transfer = NULL;
        
        if (xQueueReceive(transferQueue, &transfer, portMAX_DELAY) != pdTRUE) { 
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
        // 仅当队列可能满时短暂让出 CPU，避免死等
        if (uxQueueMessagesWaiting(transferQueue) == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    
    xSemaphoreGive(usbMutex); 
    return success;
}

// 发送 ZLP（零长度包）：仅在整个打印任务结束且总字节数为 MPS 整数倍时调用
bool sendPrinterZLP() {
    if (!printerReady || deviceHandle == NULL || bulkOutEpAddr == 0) return false;
    if (xSemaphoreTake(usbMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
    
    usb_transfer_t* zlpTransfer = NULL;
    bool ok = false;
    if (xQueueReceive(transferQueue, &zlpTransfer, pdMS_TO_TICKS(500)) == pdTRUE) {
        zlpTransfer->num_bytes = 0; 
        zlpTransfer->device_handle = deviceHandle;
        zlpTransfer->bEndpointAddress = bulkOutEpAddr; 
        zlpTransfer->callback = printerTransferCallback;
        ok = (usb_host_transfer_submit(zlpTransfer) == ESP_OK);
        if (!ok) {
            xQueueSend(transferQueue, &zlpTransfer, portMAX_DELAY);
        }
    }
    xSemaphoreGive(usbMutex);
    return ok;
}

// ====================== PJL 打印机状态轮询 ======================
#define ENABLE_PJL_STATUS 0  // 设为 1 启用 PJL 状态轮询（仅 HP PCL 打印机）
#if ENABLE_PJL_STATUS
#define PRINTER_STATUS_INTERVAL_MS 2000
uint32_t lastPrinterStatusCheckMs = 0;
bool printerHasIssue = false;
bool printerIsBusyPrinting = false;
String lastPrinterStatusRaw = "";
long lastLoggedPjlCode = -999;
#endif

// ====================== 打印机信息（USB 字符串描述符） ======================
// IDF 4.4 没有 5.x 的 usb_host_device_info()（自动返回 str_desc_* 字段），
// 用客户端控制传输 GET_DESCRIPTOR(STRING) 自行读取，效果等价。
// 关键：读取在独立的 usb_info 任务中同步等待信号量，完成回调由持续运行的
// usbHostTask 分发——绝不能在 usbHostTask 内部嵌套 client_handle_events
// 等自己的回调，否则完成事件永远不会被分发（实测表现：submit 成功但回调
// 永不来，URB 挂死后后续 submit 全部 err=0x10c 资源占用）。
static TaskHandle_t printerInfoTaskHandle = NULL;
static SemaphoreHandle_t printerInfoMutex = NULL;
static SemaphoreHandle_t xferGraveyardSem = NULL;   // 超时取消 URB 的回调归宿
static String usbStrDetail;                          // 最近一次控制传输细节（诊断）

static void ctrlXferDoneCb(usb_transfer_t* t) {
    if (t->context) xSemaphoreGive((SemaphoreHandle_t)t->context);
}

// 发起一次 STRING 描述符控制读取并同步等待（运行在 usb_info 任务）。
// index=0 且 langId=0 时读取 LANGID 列表。
static bool ctrlGetStringDesc(uint8_t index, uint16_t langId, uint8_t* raw, uint8_t wantLen, const char* tag) {
    if (!deviceHandle) { usbStrDetail = String(tag) + ": 设备句柄为空"; return false; }

    usb_transfer_t* xfer = NULL;
    size_t total = sizeof(usb_setup_packet_t) + wantLen;
    esp_err_t err = usb_host_transfer_alloc(total, 0, &xfer);
    if (err != ESP_OK || !xfer) {
        usbStrDetail = String(tag) + ": alloc失败 err=0x" + String(err, HEX);
        Serial.println("[USB-STR] " + usbStrDetail);
        return false;
    }

    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    usb_setup_packet_t* setup = (usb_setup_packet_t*)xfer->data_buffer;
    setup->bmRequestType = 0x80;   // Device-to-Host | Standard | Device
    setup->bRequest = USB_B_REQUEST_GET_DESCRIPTOR;
    setup->wValue = (uint16_t)((USB_B_DESCRIPTOR_TYPE_STRING << 8) | index);
    setup->wIndex = langId;
    setup->wLength = wantLen;
    xfer->device_handle = deviceHandle;
    xfer->bEndpointAddress = 0;   // EP0
    xfer->num_bytes = total;
    xfer->callback = ctrlXferDoneCb;
    xfer->context = done;

    err = usb_host_transfer_submit_control(clientHandle, xfer);
    if (err != ESP_OK) {
        char buf[48]; snprintf(buf, sizeof(buf), ": submit失败 err=0x%x", err);
        usbStrDetail = String(tag) + buf;
        Serial.println("[USB-STR] " + usbStrDetail);
        usb_host_transfer_free(xfer);
        vSemaphoreDelete(done);
        return false;
    }

    bool gotCb = (xSemaphoreTake(done, pdMS_TO_TICKS(2000)) == pdTRUE);
    if (!gotCb) {
        usbStrDetail = String(tag) + ": 超时(2000ms无回调)";
        Serial.println("[USB-STR] " + usbStrDetail);
        // URB 可能仍在途：回调改导永久 graveyard，清 EP0 取消后再 free
        xfer->context = xferGraveyardSem;
        usb_host_endpoint_clear(deviceHandle, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
        usb_host_transfer_free(xfer);
        vSemaphoreDelete(done);
        return false;
    }

    bool ok = (xfer->status == USB_TRANSFER_STATUS_COMPLETED);
    if (ok) {
        memcpy(raw, xfer->data_buffer + sizeof(usb_setup_packet_t), wantLen);
        char buf[80];
        snprintf(buf, sizeof(buf), ": ok actual=%d bLength=%u bType=0x%02x",
                 xfer->actual_num_bytes, raw[0], raw[1]);
        usbStrDetail = String(tag) + buf;
    } else {
        char buf[64];
        snprintf(buf, sizeof(buf), ": 传输失败 status=%d actual=%d",
                 (int)xfer->status, xfer->actual_num_bytes);
        usbStrDetail = String(tag) + buf;
    }
    Serial.println("[USB-STR] " + usbStrDetail);

    usb_host_transfer_free(xfer);
    vSemaphoreDelete(done);
    return ok;
}

// 读取单个字符串描述符并转 ASCII
static String readUsbString(uint8_t index, uint16_t langId, const char* tag) {
    if (index == 0) return "";
    uint8_t raw[255];
    if (!ctrlGetStringDesc(index, langId, raw, sizeof(raw), tag)) return "";
    if (raw[1] != USB_B_DESCRIPTOR_TYPE_STRING || raw[0] < 4) {
        usbStrDetail = String(tag) + ": 描述符类型/长度异常";
        Serial.println("[USB-STR] " + usbStrDetail);
        return "";
    }
    int charCount = (raw[0] - 2) / 2;   // wData 为 UTF-16LE
    String out;
    out.reserve(charCount);
    for (int i = 0; i < charCount; i++) {
        uint16_t ch = raw[2 + i * 2] | (raw[3 + i * 2] << 8);
        if (ch >= 0x20 && ch < 0x7F) out += (char)ch;
        else if (ch != 0) out += '?';
    }
    out.trim();
    return out;
}

// 读取打印机厂商/型号/序列号（在 usb_info 任务中运行）
void readPrinterInfo() {
    String diag = "";
    if (!deviceHandle) {
        if (printerInfoMutex && xSemaphoreTake(printerInfoMutex, pdMS_TO_TICKS(100))) {
            printerInfoDiag = "设备句柄为空"; xSemaphoreGive(printerInfoMutex);
        }
        return;
    }
    const usb_device_desc_t* devDesc;
    if (usb_host_get_device_descriptor(deviceHandle, &devDesc) != ESP_OK) {
        Serial.println("[USB-STR] 获取设备描述符失败");
        return;
    }
    Serial.printf("[USB-STR] 字符串索引: iManufacturer=%u iProduct=%u iSerial=%u\n",
                  devDesc->iManufacturer, devDesc->iProduct, devDesc->iSerialNumber);

    // 先读 LANGID 列表（STRING index 0），取设备支持的第一种语言；失败回退 0x0409
    uint16_t langId = 0x0409;
    uint8_t langRaw[255];
    if (deviceHandle && ctrlGetStringDesc(0, 0x0000, langRaw, sizeof(langRaw), "LANGID") &&
        langRaw[1] == USB_B_DESCRIPTOR_TYPE_STRING && langRaw[0] >= 4) {
        langId = langRaw[2] | (langRaw[3] << 8);
        diag += "LANGID=0x" + String(langId, HEX) + "; ";
        Serial.printf("[USB-STR] 设备 LANGID[0]=0x%04x\n", langId);
    } else {
        diag += "LANGID回退0x0409(" + usbStrDetail + "); ";
        Serial.println("[USB-STR] LANGID 表读取失败，回退 0x0409");
    }

    String mfr = deviceHandle ? readUsbString(devDesc->iManufacturer, langId, "Manufacturer") : String("");
    if (mfr.length() == 0 && devDesc->iManufacturer != 0) diag += "MFR失败(" + usbStrDetail + "); ";
    String prd = deviceHandle ? readUsbString(devDesc->iProduct, langId, "Product") : String("");
    if (prd.length() == 0 && devDesc->iProduct != 0) diag += "PRD失败(" + usbStrDetail + "); ";
    String sn  = deviceHandle ? readUsbString(devDesc->iSerialNumber, langId, "Serial") : String("");
    if (sn.length() == 0 && devDesc->iSerialNumber != 0) diag += "SN失败(" + usbStrDetail + "); ";

    if (printerInfoMutex && xSemaphoreTake(printerInfoMutex, pdMS_TO_TICKS(200))) {
        printerManufacturer = mfr;
        printerProduct = prd;
        printerSerial = sn;
        printerInfoDiag = diag.length() ? diag : "ok";
        xSemaphoreGive(printerInfoMutex);
    }
    Serial.printf("[USB-STR] 结果: MFR='%s' PRD='%s' SN='%s' diag=%s\n",
                  mfr.c_str(), prd.c_str(), sn.c_str(),
                  diag.length() ? diag.c_str() : "ok");
}

// 打印机信息读取任务：被 NEW_DEV 事件或网页"刷新信息"唤醒
void printerInfoTask(void* arg) {
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(300));   // 等设备枚举完全就绪
        if (deviceHandle) readPrinterInfo();
    }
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
            if ((ep->bmAttributes & 0x03) == USB_TRANSFER_TYPE_BULK) {
                if ((ep->bEndpointAddress & 0x80) == 0) {
                    bulkOutEpAddr = ep->bEndpointAddress;
                    bulkOutEpMps = ep->wMaxPacketSize;
                } else {
                    bulkInEpAddr = ep->bEndpointAddress;
                }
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

// ====================== PJL 状态查询 ======================
#if ENABLE_PJL_STATUS
bool queryPrinterStatus(String &statusOut) {
    if (!printerReady) return false;
    
    // 发送 PJL 查询命令
    const char pjlQuery[] = "\x1b%-12345X@PJL INFO STATUS\r\n\x1b%-12345X";
    if (!sendToPrinter((const uint8_t*)pjlQuery, strlen(pjlQuery))) {
        Serial.println("[PJL] 发送状态查询失败");
        return false;
    }
    
    // 读取响应（需要 bulk IN 端点支持）
    // 注意：当前实现仅支持单向打印，无 bulk IN 端点读取
    // 如需完整 PJL 支持，需添加 bulk IN 端点检测和读取逻辑
    return false;
}

long extractPjlStatusCode(const String &status) {
    int idx = status.indexOf("CODE=");
    if (idx < 0) return -1;
    idx += strlen("CODE=");
    int end = idx;
    while (end < (int)status.length() && isDigit(status[end])) end++;
    if (end == idx) return -1;
    return status.substring(idx, end).toInt();
}

bool statusTextIndicatesBusy(const String &status) {
    String s = status;
    s.toUpperCase();
    return s.indexOf("PRINTING") >= 0;
}

void checkPrinterStatusPeriodic() {
    if (!printerReady) return;
    if (millis() - lastPrinterStatusCheckMs < PRINTER_STATUS_INTERVAL_MS) return;
    lastPrinterStatusCheckMs = millis();
    
    String status;
    if (!queryPrinterStatus(status)) {
        if (lastLoggedPjlCode != -2) {
            Serial.println("[PJL] 无响应 — 状态未知");
            lastLoggedPjlCode = -2;
        }
        if (!printerHasIssue) {
            printerHasIssue = true;
            setLedState(LED_STATE_PRINTER_ERROR);
        }
        return;
    }
    
    lastPrinterStatusRaw = status;
    long code = extractPjlStatusCode(status);
    bool issue = (code != 0);
    bool busy = statusTextIndicatesBusy(status);
    
    if (code != lastLoggedPjlCode) {
        Serial.printf("[PJL] CODE=%ld -> %s%s\n", code, issue ? "有问题" : "正常", busy ? " (打印中)" : "");
        lastLoggedPjlCode = code;
    }
    
    printerIsBusyPrinting = busy;
    
    if (issue != printerHasIssue) {
        printerHasIssue = issue;
        setLedState(issue ? LED_STATE_PRINTER_ERROR : LED_STATE_IDLE_READY);
    }
}
#endif

// 启动 bulk IN 持续读取（打印机状态回传通道）
void startBulkInRead() {
    if (!bulkInEpAddr || !deviceHandle) return;
    if (bulkInTransfer == NULL) {
        if (usb_host_transfer_alloc(bulkOutEpMps, 0, &bulkInTransfer) != ESP_OK) {
            Serial.println("[USB] bulk IN transfer alloc failed");
            return;
        }
    }
    bulkInTransfer->num_bytes = bulkOutEpMps;
    bulkInTransfer->device_handle = deviceHandle;
    bulkInTransfer->bEndpointAddress = bulkInEpAddr;
    bulkInTransfer->callback = printerTransferCallback;
    if (usb_host_transfer_submit(bulkInTransfer) == ESP_OK) {
        Serial.printf("[USB] bulk IN read started (ep=0x%02x)\n", bulkInEpAddr);
    }
}

// ====================== USB 事件回调 ======================
void usbEventCallback(const usb_host_client_event_msg_t* msg, void* arg) {
    switch (msg->event) {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
            if (currentWorkMode == MODE_PRINTER && !deviceConnected) {
                if (initPrinterDevice(msg->new_dev.address)) {
                    deviceConnected = true;
                    printerReady = true;
                    startBulkInRead();
                    if (printerInfoTaskHandle) xTaskNotifyGive(printerInfoTaskHandle);
                    Serial.println("[USB] Printer connected");
                }
            }
            break;

        case USB_HOST_CLIENT_EVENT_DEV_GONE:
            if (bulkInTransfer) {
                usb_host_transfer_free(bulkInTransfer);
                bulkInTransfer = NULL;
            }
            if (deviceHandle) {
                usb_host_interface_release(clientHandle, deviceHandle, printerInterfaceNum);
                usb_host_device_close(clientHandle, deviceHandle);
                deviceHandle = NULL;
            }
            deviceConnected = false;
            printerReady = false;
            bulkOutEpAddr = 0;
            bulkInEpAddr = 0;
            printerManufacturer = "";
            printerProduct = "";
            printerSerial = "";
            printerInfoDiag = "";
            Serial.println("[USB] Printer disconnected");
            break;
    }
}

// ====================== USB Host 任务 ======================
void usbHostTask(void* arg) {
    while (1) {
        // usb_host_lib_handle_events 处理设备枚举（NEW_DEV / DEV_GONE）
        usb_host_lib_handle_events(pdMS_TO_TICKS(50), NULL);
        if (clientHandle) {
            // 处理客户端事件（传输完成等）
            usb_host_client_handle_events(clientHandle, pdMS_TO_TICKS(50));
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
        } else {
            Serial.printf("[USB] Transfer alloc failed: %d/%d\n", i, TRANSFER_POOL_SIZE);
        }
    }

    // 打印机信息读取所需的同步对象 + 独立任务
    printerInfoMutex = xSemaphoreCreateMutex();
    xferGraveyardSem = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(printerInfoTask, "usb_info", 6144, NULL, 2, &printerInfoTaskHandle, 0);

    usbMutex = xSemaphoreCreateMutex();
    bulkInMutex = xSemaphoreCreateMutex();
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

// 字符 → HID 键码 + 是否需要 Shift
uint8_t charToHidKey(char c, bool& needShift) {
    needShift = false;
    if (c >= 'a' && c <= 'z') return HID_KEY_A + (c - 'a');
    if (c >= 'A' && c <= 'Z') { needShift = true; return HID_KEY_A + (c - 'A'); }
    if (c >= '1' && c <= '9') return HID_KEY_1 + (c - '1');
    if (c == '0') return HID_KEY_0;
    if (c == ' ') return HID_KEY_SPACE;
    if (c == '\n') return HID_KEY_ENTER;
    // 符号键（US 键盘布局）
    switch (c) {
        case '!': needShift = true; return HID_KEY_1;
        case '@': needShift = true; return HID_KEY_2;
        case '#': needShift = true; return HID_KEY_3;
        case '$': needShift = true; return HID_KEY_4;
        case '%': needShift = true; return HID_KEY_5;
        case '^': needShift = true; return HID_KEY_6;
        case '&': needShift = true; return HID_KEY_7;
        case '*': needShift = true; return HID_KEY_8;
        case '(': needShift = true; return HID_KEY_9;
        case ')': needShift = true; return HID_KEY_0;
        case '-': return HID_KEY_MINUS;
        case '_': needShift = true; return HID_KEY_MINUS;
        case '=': return HID_KEY_EQUAL;
        case '+': needShift = true; return HID_KEY_EQUAL;
        case '[': return HID_KEY_BRACKET_LEFT;
        case '{': needShift = true; return HID_KEY_BRACKET_LEFT;
        case ']': return HID_KEY_BRACKET_RIGHT;
        case '}': needShift = true; return HID_KEY_BRACKET_RIGHT;
        case '\\': return HID_KEY_BACKSLASH;
        case '|': needShift = true; return HID_KEY_BACKSLASH;
        case ';': return HID_KEY_SEMICOLON;
        case ':': needShift = true; return HID_KEY_SEMICOLON;
        case '\'': return HID_KEY_APOSTROPHE;
        case '"': needShift = true; return HID_KEY_APOSTROPHE;
        case '`': return HID_KEY_GRAVE;
        case '~': needShift = true; return HID_KEY_GRAVE;
        case ',': return HID_KEY_COMMA;
        case '<': needShift = true; return HID_KEY_COMMA;
        case '.': return HID_KEY_PERIOD;
        case '>': needShift = true; return HID_KEY_PERIOD;
        case '/': return HID_KEY_SLASH;
        case '?': needShift = true; return HID_KEY_SLASH;
    }
    return 0;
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
        bool needShift = false;
        uint8_t keycode = charToHidKey(c, needShift);
        if (keycode) {
            uint8_t mods = needShift ? 0x02 : 0;
            sendUsbRawReport(mods, keycode);
            delay(10);
            sendUsbRawReport(0, 0);
        }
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
        for (const char* p = str; *p; p++) {
            if ((uint8_t)*p < 128) bleKeyboard.write(*p);
            delay(20);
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
            bool needShift = false;
            uint8_t keycode = charToHidKey(c, needShift);
            if (keycode) {
                // 用户按了修饰键 或 字符需要 Shift：走带修饰键路径
                if (ctrlPressed || altPressed || guiPressed) {
                    sendRemoteKeyTapHoldingModifiers(keycode);
                } else if (shiftPressed || needShift) {
                    // 强制 Shift 位
                    if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                        if (usbHidReady) {
                            sendUsbRawReport(0x02, keycode);
                            delay(10);
                            sendUsbRawReport(0, 0);
                        } else if (bleReady && bleKeyboard.isConnected()) {
                            sendBleRawReport(0x02, keycode);
                            delay(50);
                            sendBleRawReport(0, 0);
                        }
                        xSemaphoreGive(hidMutex);
                    }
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
        else if (keyName == "tab") {
            // 切换任务：模拟安卓最近应用键行为
            // 第一次按：按下 Alt，点一下 Tab（Alt 保持按住，显示任务列表并选中相邻任务）
            // 第二次按：只松开 Alt（切换到当前选中的相邻任务，不能再发 Tab 否则会跳过相邻任务）
            // 超过 5 秒未按第二次由 loop() 周期检查自动松开 Alt
            if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (usbHidReady) {
                    if (!altTabActive) {
                        sendUsbRawReport(0x04, HID_KEY_TAB);  // Alt+Tab 按下
                        delay(10);
                        sendUsbRawReport(0x04, 0);            // 松开 Tab，Alt 保持
                        altTabActive = true;
                        altTabTime = millis();
                        altTabViaBle = false;
                    } else {
                        sendUsbRawReport(0, 0);                // 只松开 Alt，确认切换
                        altTabActive = false;
                    }
                } else if (bleReady && bleKeyboard.isConnected()) {
                    if (!altTabActive) {
                        sendBleRawReport(0x04, HID_KEY_TAB);
                        delay(50);
                        sendBleRawReport(0x04, 0);
                        altTabActive = true;
                        altTabTime = millis();
                        altTabViaBle = true;
                    } else {
                        sendBleRawReport(0, 0);                // 只松开 Alt，确认切换
                        altTabActive = false;
                    }
                }
                xSemaphoreGive(hidMutex);
            }
            return;
        }
        if (keyCode) sendRemoteKeyTapHoldingModifiers(keyCode);
    } 
    else if (type == "media") {
        String mediaKey = cmd["media"];
        // 安卓菜单键：走键盘 Application 键(0x65)，安卓通常映射为菜单键，不走 Consumer 通道
        if (mediaKey == "menu") {
            sendRemoteKeyTapHoldingModifiers(0x65);
            return;
        }
        // Consumer Control 标准 usage code（有线/蓝牙共用同一数值）
        uint16_t usbUsage = 0;
        if (mediaKey == "volup") usbUsage = CONSUMER_CONTROL_VOLUME_INCREMENT;
        else if (mediaKey == "voldown") usbUsage = CONSUMER_CONTROL_VOLUME_DECREMENT;
        else if (mediaKey == "mute") usbUsage = CONSUMER_CONTROL_MUTE;
        else if (mediaKey == "playpause") usbUsage = CONSUMER_CONTROL_PLAY_PAUSE;
        else if (mediaKey == "next") usbUsage = CONSUMER_CONTROL_SCAN_NEXT;
        else if (mediaKey == "prev") usbUsage = CONSUMER_CONTROL_SCAN_PREVIOUS;
        else if (mediaKey == "back") usbUsage = CONSUMER_CONTROL_BACK;
        else if (mediaKey == "home") usbUsage = CONSUMER_CONTROL_HOME;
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
            else if (mediaKey == "back") bleKeyboard.write(KEY_MEDIA_WWW_BACK);
            else if (mediaKey == "home") bleKeyboard.write(KEY_MEDIA_WWW_HOME);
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
// 打印当前 Bluedroid 已保存的绑定设备列表（含 MAC，用于核对密钥归属）
void logBondedDevices() {
    int num = esp_ble_get_bond_device_num();
    Serial.printf("[BLE] 已绑定设备数=%d\n", num);
    if (num > 0) {
        esp_ble_bond_dev_t list[16];
        int cnt = num > 16 ? 16 : num;
        if (esp_ble_get_bond_device_list(&cnt, list) == ESP_OK) {
            for (int i = 0; i < cnt; i++) {
                uint8_t* b = list[i].bd_addr;
                Serial.printf("[BLE]   绑定[%d]: %02x:%02x:%02x:%02x:%02x:%02x\n",
                    i, b[0], b[1], b[2], b[3], b[4], b[5]);
            }
        }
    }
}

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
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            Serial.printf("[BLE] ADV_START status=%d\n", param->adv_start_cmpl.status);
            break;
        case ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT:
            Serial.printf("[BLE] REMOVE_BOND_DEV_COMPLETE status=%d\n", param->remove_bond_dev_cmpl.status);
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

    // ---- 蓝牙 BLE HID ----
    // v5.4.0：恢复蓝牙通道。库使用 lib/ESP32-BLE-Keyboard 本地补丁版，
    // 认证模式 ESP_LE_AUTH_BOND（Legacy Just Works 配对+绑定，无 MITM），
    // 适配 S3 纯 BLE 芯片（T-vK/ESP32-BLE-Keyboard issues #152 #169）。
    // PnP 版本跟随固件 MD5，防止 Windows 缓存旧 HID 描述符。
    uint32_t sketchHash = ESP.getSketchMD5().length() > 0 ?
        (uint32_t)strtoul(ESP.getSketchMD5().substring(0, 6).c_str(), NULL, 16) : 0x0540;
    bleKeyboard.set_version((uint16_t)(sketchHash & 0xFFFF));
    bleKeyboard.begin();
    bleReady = true;
    // 诊断钩子必须用 BLEDevice::setCustomGapHandler（库内部 gapEventHandler
    // 处理完后追加调用）。绝不能用 esp_ble_gap_register_callback——那会
    // 替换库内部处理器，导致 SEC_REQ 安全响应无人处理，配对必然失败。
    BLEDevice::setCustomGapHandler(bleGapDiagHandler);

    remoteReady = true;

    Serial.printf("[Remote] Wired USB HID + BLE ready, PnP v=0x%04X\n",
                  (uint16_t)(sketchHash & 0xFFFF));
    logBondedDevices();
}

// ====================== 网页服务器 ======================
void setupWebServer() {
    server.on("/", HTTP_GET, []() {
        String html = "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width, initial-scale=1'>";
        html += "<title>ESP32 双模式桥接器 v5.4.6</title><style>";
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
        html += ".keyboard{display:flex;flex-direction:column;gap:5px;margin-top:15px;}";
        html += ".kbd-row{display:grid;grid-template-columns:repeat(12,1fr);gap:5px;}";
        html += ".kbd-row:has(.key.wide){grid-template-columns:repeat(10,1fr);}";
        html += ".key .sub{display:block;font-size:10px;color:#888;margin-top:2px;}";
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
        html += "@media(max-width:768px){.kbd-row{grid-template-columns:repeat(6,1fr);}.kbd-row:has(.key.wide){grid-template-columns:repeat(5,1fr);}.key{padding:10px 4px;font-size:13px;}.media-row{grid-template-columns:repeat(auto-fit,minmax(80px,1fr));}}";
        // 手机端横屏布局：保持真实键盘完整排列（优先级高于上方768px媒体查询的6列重排），按键加大适合触按
        html += "html.mobile .kbd-row{grid-template-columns:repeat(12,1fr);}";
        html += "html.mobile .kbd-row:has(.key.wide){grid-template-columns:repeat(10,1fr);}";
        html += "html.mobile .key{padding:18px 4px;font-size:17px;min-height:56px;}";
        html += "html.mobile .key .sub{font-size:12px;}";
        html += ".rotate-tip{display:none;margin-top:10px;padding:10px;background:rgba(230,126,34,.2);border:1px solid #e67e22;border-radius:8px;text-align:center;font-size:14px;}";
        html += "</style><script>";
        html += "let ws=null;";
        html += "var isMobile=/Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent);if(isMobile)document.documentElement.classList.add('mobile');";
        html += "function checkOri(){var t=document.getElementById('rotateTip');if(t)t.style.display=(isMobile&&window.innerHeight>window.innerWidth)?'block':'none';}";
        html += "window.addEventListener('resize',checkOri);";
        html += "function connectWS(){ws=new WebSocket('ws://'+window.location.hostname+':81');ws.onopen=()=>console.log('WS ok');ws.onclose=()=>setTimeout(connectWS,3000);}";
        html += "function sendCmd(c){if(ws&&ws.readyState===WebSocket.OPEN)ws.send(JSON.stringify(c));}";
        html += "function sendKey(k){sendCmd({type:'key',key:k});}function sendChar(c){sendCmd({type:'char',char:c});}function sendHex(h){sendCmd({type:'char',char:String.fromCharCode(parseInt(h,16))});}";
        html += "function sendText(){let t=document.getElementById('textInput').value;if(t){sendCmd({type:'text',text:t});document.getElementById('textInput').value='';}}";
        html += "function toggleModifier(m){let b=document.getElementById('mod_'+m);let a=b.classList.toggle('active');sendCmd({type:'modifier',modifier:m,pressed:a});}";
        html += "function sendCombined(k){sendCmd({type:'combined',key:k});}function sendMedia(k){sendCmd({type:'media',media:k});}";
        html += "function switchMode(m){if(!confirm('切换模式需要重启设备，确定？'))return;fetch('/api/mode?mode='+m).catch(()=>{});let tip=document.getElementById('rebootTip');if(tip){tip.style.display='block';tip.innerHTML='&#9203; 正在切换到新模式，设备重启中，请不要关闭页面，恢复后将自动刷新……';}let sec=0;let timer=setInterval(()=>{sec+=2;let ctrl=new AbortController();setTimeout(()=>ctrl.abort(),3000);fetch('/api/status',{cache:'no-store',signal:ctrl.signal}).then(r=>r.json()).then(d=>{if(d.mode===m){clearInterval(timer);if(tip){tip.innerHTML='&#9989; 设备已上线，正在刷新页面……';}setTimeout(()=>location.reload(),1000);}}).catch(()=>{if(sec>=60){clearInterval(timer);if(tip){tip.innerHTML+='<br>&#9888;&#65039; 60 秒内未发现设备，请手动刷新页面。';}}});},2000);}";
        html += "function reboot(){if(confirm('Reboot?'))fetch('/api/reboot');}";
        // RGB LED 控制
        html += "function loadLedStatus(){fetch('/api/led').then(r=>r.json()).then(d=>{document.getElementById('ledToggle').checked=d.enabled;document.getElementById('ledBright').value=d.brightness;document.getElementById('ledBrightVal').textContent=d.brightness;let st=['关闭','WiFi连接中','AP配置','等待打印机','就绪','打印中','重置中','打印机错误'][d.state]||'未知';document.getElementById('ledState').textContent=st;});}";
        html += "function toggleLed(on){fetch('/api/led/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({enabled:on})});}";
        html += "function setLedBright(val){document.getElementById('ledBrightVal').textContent=val;fetch('/api/led/set',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({brightness:parseInt(val)})});}";
        html += "function refreshPrinterInfo(){let dg=document.getElementById('pinfo_diag');dg.textContent='读取中…';fetch('/api/printer/refresh',{method:'POST'}).then(r=>{if(r.status===409){dg.textContent='打印机未连接，无法读取';return;}setTimeout(()=>{fetch('/api/status').then(r=>r.json()).then(d=>{dg.textContent=d.info_diag?('诊断: '+d.info_diag):'';document.getElementById('pinfo_mfr').innerText=d.printer_ready&&d.manufacturer?d.manufacturer:'—';document.getElementById('pinfo_model').innerText=d.printer_ready&&d.model?d.model:'—';document.getElementById('pinfo_sn').innerText=d.printer_ready&&d.serial?d.serial:'—';});},2500);}).catch(()=>{dg.textContent='刷新请求失败';});}";
        html += "function clearBleBonds(){if(!confirm('确定清除设备端蓝牙绑定？设备将重启。请先在电脑端删除旧的 ESP32 Remote 设备，重启后重新配对 ESP32 Remote v3。'))return;fetch('/api/ble/clearbonds').then(()=>alert('设备正在重启，请重新配对')).catch(()=>alert('请求失败'));}";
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
        html += "setInterval(()=>{fetch('/api/status').then(r=>r.json()).then(d=>{document.getElementById('mode_display').innerText=d.mode==='printer'?'🖨️ Printer':'🎮 Remote';document.getElementById('device_status').innerHTML=d.printer_ready?'🖨️ 打印机已连接':(d.mode==='remote'?(d.usb_hid_ready?'🔌 有线已连接':(d.ble_connected?'🔵 蓝牙已连接':'⏳ 等待连接')):'❌ Not Ready');document.getElementById('ip_display').innerText=d.ip;document.getElementById('wifi_display').innerText=d.ssid;document.getElementById('heap_display').innerText=d.heap;let ps=document.getElementById('pinfo_status');if(ps){ps.innerHTML=d.printer_ready?\"<span class='online'>&#9679; 就绪</span>\":\"<span class='offline'>&#9679; 未连接</span>\";document.getElementById('pinfo_mfr').innerText=d.printer_ready&&d.manufacturer?d.manufacturer:'—';document.getElementById('pinfo_model').innerText=d.printer_ready&&d.model?d.model:'—';document.getElementById('pinfo_sn').innerText=d.printer_ready&&d.serial?d.serial:'—';let pd=document.getElementById('pinfo_diag');if(pd)pd.textContent=d.info_diag?('诊断: '+d.info_diag):'';}});},3000);";
        html += "window.onload=()=>{connectWS();loadSavedWifi();scanWifi();loadLedStatus();checkOri();};</script></head><body><div class='container'>";
        html += "<h1>🔌 ESP32-S3 双模式桥接器 v5.4.6</h1>";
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
        html += "<div class='printer-panel'><div class='card'><h3 style='display:flex;justify-content:space-between;align-items:center;'>📋 打印机信息 <button class='primary' style='font-size:12px;padding:5px 12px;' onclick='refreshPrinterInfo()'>🔄 刷新信息</button></h3><div style='line-height:2;font-size:14px;'>";
        html += "<div><span style='color:#8be9fd;display:inline-block;width:70px;'>状态</span><span id='pinfo_status'>-</span></div>";
        html += "<div><span style='color:#8be9fd;display:inline-block;width:70px;'>制造商</span><span id='pinfo_mfr'>-</span></div>";
        html += "<div><span style='color:#8be9fd;display:inline-block;width:70px;'>型号</span><span id='pinfo_model'>-</span></div>";
        html += "<div><span style='color:#8be9fd;display:inline-block;width:70px;'>序列号</span><span id='pinfo_sn'>-</span></div>";
        html += "<div id='pinfo_diag' style='font-size:11px;color:#c98a4b;margin-top:6px;line-height:1.5;word-break:break-all;'></div>";
        html += "</div></div></div>";
        html += "<div class='remote-panel'><div class='card'><h3>🎮 远控模式</h3>";
        html += "<div class='modifier-row'><div class='modifier' id='mod_ctrl' onclick='toggleModifier(\"ctrl\")'>Ctrl</div><div class='modifier' id='mod_alt' onclick='toggleModifier(\"alt\")'>Alt</div><div class='modifier' id='mod_shift' onclick='toggleModifier(\"shift\")'>Shift</div><div class='modifier' id='mod_gui' onclick='toggleModifier(\"gui\")'>Win</div></div>";
        html += "<div class='text-input'><input type='text' id='textInput' placeholder='仅支持英文/数字/符号，中文请切换电脑输入法后敲拼音'><button class='primary' onclick='sendText()'>📤 发送</button></div><div id='rotateTip' class='rotate-tip'>📱 检测到手机端，请将手机横屏使用键盘</div><div class='keyboard' id='kbd'></div>";
        html += "<script>(function(){var k=document.getElementById('kbd');if(!k)return;var h='';";
        html += "var row1=[['1','!'],['2','@'],['3','#'],['4','$'],['5','%'],['6','^'],['7','&'],['8','*'],['9','('],['0',')'],['-','_'],['=','+']];";
        html += "h+='<div class=\"kbd-row\">';row1.forEach(function(k){h+='<div class=\"key\" onclick=\"sendHex(\\''+k[0].charCodeAt(0).toString(16)+'\\')\"><span>'+k[0]+'</span><span class=\"sub\">'+k[1]+'</span></div>';});h+='</div>';";
        html += "var row2=[['q'],['w'],['e'],['r'],['t'],['y'],['u'],['i'],['o'],['p'],['[','{'],[']','}']];";
        html += "h+='<div class=\"kbd-row\">';row2.forEach(function(k){h+='<div class=\"key\" onclick=\"sendHex(\\''+k[0].charCodeAt(0).toString(16)+'\\')\">'+k[0]+(k[1]?'<span class=\"sub\">'+k[1]+'</span>':'')+'</div>';});h+='</div>';";
        html += "var row3=[['a'],['s'],['d'],['f'],['g'],['h'],['j'],['k'],['l'],[';',':'],['\\'','\"']];";
        html += "h+='<div class=\"kbd-row\">';row3.forEach(function(k){h+='<div class=\"key\" onclick=\"sendHex(\\''+k[0].charCodeAt(0).toString(16)+'\\')\">'+k[0]+(k[1]?'<span class=\"sub\">'+k[1]+'</span>':'')+'</div>';});h+='</div>';";
        html += "var row4=[['z'],['x'],['c'],['v'],['b'],['n'],['m'],[',','<'],['.','>'],['/','?'],['\\\\','|']];";
        html += "h+='<div class=\"kbd-row\">';row4.forEach(function(k){h+='<div class=\"key\" onclick=\"sendHex(\\''+k[0].charCodeAt(0).toString(16)+'\\')\">'+k[0]+(k[1]?'<span class=\"sub\">'+k[1]+'</span>':'')+'</div>';});h+='</div>';";
        html += "var row5=[['space','␣ space'],['enter','⏎ enter'],['tab','⇥ tab'],['esc','ESC'],['backspace','⌫ backspace'],['del','DEL'],['up','↑'],['down','↓'],['left','←'],['right','→']];";
        html += "h+='<div class=\"kbd-row\">';row5.forEach(function(k){h+='<div class=\"key wide\" onclick=\"sendKey(\\''+k[0]+'\\')\">'+k[1]+'</div>';});h+='</div>';";
        html += "k.innerHTML=h;})();</script>";
        html += "<div style='margin-top:15px;'><h4>🎵 媒体控制</h4><div class='media-row'>";
        const char* media[] = {"volup","voldown","mute","playpause","next","prev"};
        for(auto& m : media) html += "<div class='key' onclick='sendMedia(\"" + String(m) + "\")'>" + String(m) + "</div>";
        html += "</div></div>";
        html += "<div style='margin-top:15px;' id='androidKeys'><h4>📱 安卓控制</h4><div class='media-row'>";
        html += "<div class='key' onclick='sendMedia(\"back\")'>⬅️ 返回</div>";
        html += "<div class='key' onclick='sendMedia(\"home\")'>🏠 主页</div>";
        html += "<div class='key' onclick='sendMedia(\"menu\")'>☰ 菜单</div>";
        html += "<div class='key' onclick='sendCombined(\"tab\")'>☰ 切换任务</div>";
        html += "</div></div>";
        html += "<div style='margin-top:15px;'><h4>🔵 蓝牙</h4><p style='font-size:12px;color:#aaa;margin:6px 0;'>设备名：<strong>ESP32 Remote v3</strong>。配对异常/重连风暴时，先在电脑端删除设备，再点此按钮清除设备端绑定后重新配对。</p><button class='danger' onclick='clearBleBonds()'>🧹 清除蓝牙绑定并重启</button></div>";
        html += "</div></div>";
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
        html += "<div class='card'><h3>💡 RGB 指示灯</h3>";
        html += "<div style='display:flex;align-items:center;gap:15px;flex-wrap:wrap;'>";
        html += "<label style='display:flex;align-items:center;gap:8px;cursor:pointer;'>";
        html += "<input type='checkbox' id='ledToggle' onchange='toggleLed(this.checked)' style='width:18px;height:18px;accent-color:#3b82f6'>";
        html += "<span>启用指示灯</span></label>";
        html += "<div style='display:flex;align-items:center;gap:10px;flex:1;min-width:200px;'>";
        html += "<span style='white-space:nowrap;'>亮度:</span>";
        html += "<input type='range' id='ledBright' min='1' max='255' value='" + String(ledBrightness) + "' oninput='setLedBright(this.value)' style='flex:1;accent-color:#3b82f6'>";
        html += "<span id='ledBrightVal' style='min-width:40px;text-align:right;'>" + String(ledBrightness) + "</span>";
        html += "</div></div>";
        html += "<div style='margin-top:10px;font-size:12px;color:#888;'>状态: <span id='ledState'>-</span></div></div>";
        html += "<div class='card'><button class='danger' onclick='reboot()'>🔄 重启设备</button></div></div></body></html>";
        server.send(200, "text/html", html);
    });
    
    server.on("/api/status", HTTP_GET, []() {
        StaticJsonDocument<768> doc;
        doc["mode"] = currentWorkMode == MODE_PRINTER ? "printer" : "remote";
        doc["printer_ready"] = printerReady;
        // 拷贝打印机信息到局部变量再序列化，避免与 usb_info 任务的写入竞态
        String mfr, prd, sn, infoDiag;
        if (printerInfoMutex && xSemaphoreTake(printerInfoMutex, pdMS_TO_TICKS(100))) {
            mfr = printerManufacturer; prd = printerProduct;
            sn = printerSerial; infoDiag = printerInfoDiag;
            xSemaphoreGive(printerInfoMutex);
        }
        doc["manufacturer"] = mfr;
        doc["model"] = prd;
        doc["serial"] = sn;
        doc["info_diag"] = infoDiag;
        doc["usb_hid_ready"] = usbHidReady; 
        doc["ble_ready"] = bleReady;
        doc["ip"] = (currentNetMode == MODE_WIFI_CLIENT && WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
        doc["ssid"] = (currentNetMode == MODE_WIFI_CLIENT && WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : AP_SSID;
        doc["heap"] = ESP.getFreeHeap(); 
        doc["ble_connected"] = bleReady ? bleKeyboard.isConnected() : false;
        doc["peer_is_mobile"] = peerIsMobile;
        String response;
        serializeJson(doc, response);
        server.send(200, "application/json", response);
    });

    // 手动触发重新读取打印机字符串描述符（由 usb_info 任务异步执行）
    server.on("/api/printer/refresh", HTTP_POST, []() {
        if (printerReady && deviceHandle && printerInfoTaskHandle) {
            if (printerInfoMutex && xSemaphoreTake(printerInfoMutex, pdMS_TO_TICKS(100))) {
                printerInfoDiag = "读取中…";
                xSemaphoreGive(printerInfoMutex);
            }
            xTaskNotifyGive(printerInfoTaskHandle);
            server.send(200, "application/json", "{\"status\":\"ok\"}");
        } else {
            server.send(409, "application/json", "{\"status\":\"no_printer\"}");
        }
    });

    // 清除设备端蓝牙绑定并重启（配合电脑端删除设备后重新配对）
    server.on("/api/ble/clearbonds", HTTP_GET, []() {
        // 必须走 Bluedroid 官方删除接口：绑定记录由 Bluedroid 缓存在 RAM 并
        // 按自己的存储结构管理，仅用 Preferences 清 NVS 命名空间清不干净，
        // 旧 LTK 残留会导致重连加密失败（0x3d 断开风暴）。
        int num = esp_ble_get_bond_device_num();
        if (num > 0) {
            esp_ble_bond_dev_t list[16];
            int cnt = num > 16 ? 16 : num;
            if (esp_ble_get_bond_device_list(&cnt, list) == ESP_OK) {
                for (int i = 0; i < cnt; i++) {
                    esp_ble_remove_bond_device(list[i].bd_addr);
                }
            }
        }
        Serial.printf("[BLE] 已请求删除 %d 条绑定（网页触发），即将重启\n", num);
        server.send(200, "application/json", "{\"status\":\"ok\"}");
        delay(800);  // 等 REMOVE_BOND 完成事件与存储落盘
        ESP.restart();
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

    // RGB LED 控制接口
    server.on("/api/led", HTTP_GET, []() {
        StaticJsonDocument<128> doc;
        doc["enabled"] = ledEnabled;
        doc["brightness"] = ledBrightness;
        doc["state"] = (int)currentLedState;
        String response;
        serializeJson(doc, response);
        server.send(200, "application/json", response);
    });

    server.on("/api/led/set", HTTP_POST, []() {
        if (server.hasArg("plain")) {
            StaticJsonDocument<128> doc;
            if (!deserializeJson(doc, server.arg("plain"))) {
                if (doc.containsKey("enabled")) {
                    saveLedEnabled(doc["enabled"].as<bool>());
                }
                if (doc.containsKey("brightness")) {
                    saveLedBrightness(doc["brightness"].as<uint8_t>());
                }
                server.send(200, "application/json", "{\"status\":\"ok\"}");
                return;
            }
        }
        server.send(400, "application/json", "{\"status\":\"error\"}");
    });

    server.begin();
    Serial.println("[Web] Web server started");
}

// ====================== 主程序 ======================
void setup() {
    Serial.begin(115200); 
    delay(1000);
    Serial.println("\n=== ESP32-S3 Dual Mode USB Bridge v5.4.6 ===\n");
    
    // RGB LED 初始化
    pixel.begin();
    pixel.show(); // 默认关闭

    prefs.begin("usb_bridge", false);
    loadLedSettings();   // 必须在 prefs.begin 之后，否则读到的全是默认值
    loadWiFiConfigs();
    
    currentWorkMode = (prefs.getInt("work_mode", 1) == 0) ? MODE_PRINTER : MODE_REMOTE;
    
    // 只初始化当前模式需要的 USB
    if (currentWorkMode == MODE_REMOTE) {
        initRemoteMode();
    } else {
        initUsbHost();
        setLedState(LED_STATE_WAITING_PRINTER); // 打印模式：等待打印机
    }
    
    connectToBestWiFi();
    setupWebServer();
    webSocket.begin(); 
    webSocket.onEvent(onWebSocketEvent);
    printServer.begin();
    
    Serial.printf("[INIT] Ready! IP: %s\n", WiFi.localIP().toString().c_str());
}

void loop() {
    // RGB LED 更新
    updateLed();
    
    // PJL 状态轮询
#if ENABLE_PJL_STATUS
    if (currentWorkMode == MODE_PRINTER) {
        checkPrinterStatusPeriodic();
    }
#endif
    
    if (currentNetMode == MODE_AP) {
        dnsServer.processNextRequest();
    }
    
    server.handleClient(); 
    webSocket.loop();

    // 远控模式：动态检测有线 USB HID 是否已被主机枚举
    if (currentWorkMode == MODE_REMOTE) {
        usbHidReady = usbWiredKeyboard.ready();
        // 切换任务 Alt 保持超时：超过 5 秒未按第二次，自动松开 Alt（用激活时的通道）
        if (altTabActive && (millis() - altTabTime > 5000)) {
            if (xSemaphoreTake(hidMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (!altTabViaBle && usbHidReady) {
                    sendUsbRawReport(0, 0);
                } else if (altTabViaBle && bleReady && bleKeyboard.isConnected()) {
                    sendBleRawReport(0, 0);
                }
                altTabActive = false;
                xSemaphoreGive(hidMutex);
            }
        }
        // BLE 连接状态边沿日志（诊断重启重连/断开风暴）
        static bool lastBleConnected = false;
        bool bleConnectedNow = bleReady && bleKeyboard.isConnected();
        if (bleConnectedNow != lastBleConnected) {
            int bondNum = esp_ble_get_bond_device_num();
            Serial.printf("[BLE] 连接状态: %s (已绑定设备数=%d)\n", bleConnectedNow ? "已连接" : "已断开", bondNum);
            lastBleConnected = bleConnectedNow;
        }
        // 远控模式 LED：绿色常亮 = 已连接（有线或蓝牙任一），红色常亮 = 均未连接
        bool remoteConnected = usbHidReady || bleConnectedNow;
        // 判断对端类型：USB 有线默认是电脑，蓝牙默认是手机/安卓
        if (usbHidReady) {
            peerIsMobile = false;
        } else if (bleConnectedNow) {
            peerIsMobile = true;
        } else {
            peerIsMobile = false;
        }
        if (remoteConnected) {
            if (currentLedState != LED_STATE_IDLE_READY) setLedState(LED_STATE_IDLE_READY);
        } else {
            if (currentLedState != LED_STATE_REMOTE_OFFLINE) setLedState(LED_STATE_REMOTE_OFFLINE);
        }
    }

    if (currentWorkMode == MODE_PRINTER && printerReady) {
        // 打印机已连接且空闲：红灯 → 绿灯
        if (currentLedState == LED_STATE_WAITING_PRINTER) {
            setLedState(LED_STATE_IDLE_READY);
        }
        WiFiClient client = printServer.available();
        if (client && client.connected()) {
            setLedState(LED_STATE_PRINTING);
            currentPrintClient = &client;
            size_t totalBytesSent = 0;
            while (client.connected()) {
                // 转发打印机 bulk IN 回传给 Windows（状态/响应）
                if (bulkInBufLen > 0) {
                    if (bulkInMutex && xSemaphoreTake(bulkInMutex, 0) == pdTRUE) {
                        client.write(bulkInBuf, bulkInBufLen);
                        bulkInBufLen = 0;
                        xSemaphoreGive(bulkInMutex);
                    }
                }
                int len = client.available();
                if (len > 0) {
                    len = min(len, USB_RECV_BUF_SIZE);
                    int bytesRead = client.read(recvBuf, len);
                    if (bytesRead > 0) {
                        if (!sendToPrinter(recvBuf, bytesRead)) break;
                        totalBytesSent += bytesRead;
                    }
                }
                updateLed(); // 打印时保持 LED 更新
                delay(1);
            }
            currentPrintClient = NULL;
            client.stop();
            // 整个打印任务结束：若总字节数为 MPS 整数倍，发 ZLP 标识传输结束
            if (totalBytesSent > 0 && (totalBytesSent % bulkOutEpMps) == 0) {
                sendPrinterZLP();
            }
            setLedState(printerReady ? LED_STATE_IDLE_READY : LED_STATE_WAITING_PRINTER);
        }
    } else if (currentWorkMode == MODE_PRINTER && !printerReady) {
        setLedState(LED_STATE_WAITING_PRINTER);
    }
    
    delay(10);
}
