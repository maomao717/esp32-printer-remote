#pragma once

// LED 状态枚举 — 单独头文件避免 Arduino IDE 自动原型生成与自定义 enum 冲突

enum LedState {
  LED_STATE_OFF,
  LED_STATE_WIFI_CONNECTING,  // 绿/红交替闪烁
  LED_STATE_AP_CONFIG,        // 蓝色闪烁
  LED_STATE_WAITING_PRINTER,  // 红色常亮 — 打印机未连接
  LED_STATE_IDLE_READY,       // 绿色常亮 — 就绪
  LED_STATE_PRINTING,         // 绿色闪烁 — 打印中
  LED_STATE_RESET_HELD,       // 红色闪烁 — 重置按钮按住
  LED_STATE_PRINTER_ERROR,    // 黄色闪烁 — 打印机错误/状态未知
  LED_STATE_REMOTE_OFFLINE    // 红色常亮 — 远控模式有线与蓝牙均未连接
};
