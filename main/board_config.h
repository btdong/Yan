// 砚（Yan）板级常量 — Zectrix NOTE4C
//
// 全部数值来自上游固件 main/boards/zectrix-s3-epaper-4.2/config.h 与实测核对，
// 不要凭猜测改动引脚。

#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_adc/adc_oneshot.h>

namespace yan {

// ---------------- 屏幕 ----------------
// 4.2 英寸 400×300，SSD2683，四色（黑白红黄），每像素 2 bit
inline constexpr int kScreenWidth  = 400;
inline constexpr int kScreenHeight = 300;
inline constexpr int kBytesPerRow  = kScreenWidth * 2 / 8;      // 100
inline constexpr int kFrameBytes   = kBytesPerRow * kScreenHeight;  // 30000

inline constexpr spi_host_device_t kEpdSpiHost = SPI3_HOST;
inline constexpr gpio_num_t kPinEpdSck  = GPIO_NUM_12;
inline constexpr gpio_num_t kPinEpdMosi = GPIO_NUM_13;
inline constexpr gpio_num_t kPinEpdCs   = GPIO_NUM_11;
inline constexpr gpio_num_t kPinEpdDc   = GPIO_NUM_10;
inline constexpr gpio_num_t kPinEpdRst  = GPIO_NUM_9;
inline constexpr gpio_num_t kPinEpdBusy = GPIO_NUM_8;
inline constexpr gpio_num_t kPinEpdPwr  = GPIO_NUM_6;   // 高电平供电，gpio_hold 保持

// ---------------- 按键 ----------------
// BOOT 与「确认」是同一个键（GPIO0），上/下是独立键
inline constexpr gpio_num_t kPinKeyConfirm = GPIO_NUM_0;
inline constexpr gpio_num_t kPinKeyUp      = GPIO_NUM_39;
inline constexpr gpio_num_t kPinKeyDown    = GPIO_NUM_18;

// ---------------- 电源与电池 ----------------
inline constexpr gpio_num_t kPinVbatPwr   = GPIO_NUM_17;  // 电池分压采样使能
inline constexpr adc_channel_t kBatteryAdcChannel = ADC_CHANNEL_3;  // GPIO4
inline constexpr gpio_num_t kPinChargeDetect = GPIO_NUM_2;  // 低电平=正在充电
inline constexpr gpio_num_t kPinChargeFull   = GPIO_NUM_1;
inline constexpr gpio_num_t kPinLed          = GPIO_NUM_3;

// ---------------- I2C（RTC 与 NFC 共用） ----------------
inline constexpr gpio_num_t kPinI2cSda = GPIO_NUM_47;
inline constexpr gpio_num_t kPinI2cScl = GPIO_NUM_48;
inline constexpr uint8_t kRtcAddr = 0x51;   // PCF8563
inline constexpr gpio_num_t kPinRtcInt = GPIO_NUM_5;   // 闹钟中断，低有效

// ---------------- 电源轨 ----------------
// 注意 Audio_PWR(GPIO42) 不能关：RTC(PCF8563) 与 NFC 共用这条 I2C 供电轨，
// 拉低会让 I2C 全部超时、时间永远读不出来。板级初始化里它是常高的。
// 功放(GPIO46) 与 NFC(GPIO21) 是纯外设供电，拉低并 hold，各约省 70 µA。
inline constexpr gpio_num_t kPinAudioPwr = GPIO_NUM_42;
inline constexpr gpio_num_t kPinAudioAmp = GPIO_NUM_46;
inline constexpr gpio_num_t kPinNfcPwr   = GPIO_NUM_21;

// ---------------- Wi-Fi ----------------
// β 脱敏版：不内置任何真实 SSID/密码。首次启动自动进配网热点 Yan-Setup，
// 现场填写后写入 NVS；之后可 POST /api/wifi?ssid=...&pass=... 换网。
inline constexpr const char* kBuiltinWifiSsid = "";
inline constexpr const char* kBuiltinWifiPass = "";

// ---------------- 日程平台（CalDAV / Radicale） ----------------
// β 脱敏版：不含任何服务器地址或账号。部署时填入本方 CalDAV 的 URL 与凭据，
// 留空则跳过远端拉取，日程可通过 HTTP POST /api/events 本地推送。
inline constexpr const char* kCalDavUrl = "";
inline constexpr const char* kCalDavUser = "";
inline constexpr const char* kCalDavPass = "";

// ---------------- 时间 ----------------
inline constexpr int kTimezoneOffsetHours = 8;   // 中国标准时间，无夏令时
inline constexpr const char* kNtpServer = "ntp.aliyun.com";

// ---------------- 诊断开关 ----------------
// 启动时先刷四色横条自检图案。定位 EPD 显示问题时设为 true；
// 正常使用设为 false，否则每次开机都先花 16 秒刷测试图。
inline constexpr bool kEpdColorSelfTest = false;

// 把 UI 渲染后的帧缓冲逐行导出到串口（300 行 x 100 字节 hex）。
// 仅用于诊断，设为 true 时串口输出约 61 KB。
inline constexpr bool kEpdFrameDump = true;

// 诊断：启动后直接进入某个视图并导出该视图的帧，用来验证版面。
// 0=不干预  1=月历
inline constexpr int kEpdStartupView = 1;

}  // namespace yan
