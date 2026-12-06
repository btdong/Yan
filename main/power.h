// 电源与运行策略
//
// 本固件的设计前提：**永不进入深度睡眠**。
//
// ESP32 的深睡模型要关射频、hold GPIO、靠 RTC/按键唤醒。这台桌面日程机不采用它：
// 烧了本固件之后，Wi-Fi、HTTP 服务和主循环一直活着，屏幕靠电子纸的断电保像
// 自然保持静止。刷屏只在内容真变时发生，这是唯一需要付费的动作。
//
// 因此这里没有"唤醒原因""定时醒来""在线窗口"这些概念——设备始终在线。
// 低电量只能降频、拉长同步间隔、关掉 LED；不能靠睡觉省电。
// 这台设备按桌面终端设计，长期插电是正常使用方式。

#pragma once

#include <cstdint>
#include <esp_err.h>

namespace yan {

// 电池档位对应的运行参数。所有档位都保持联网。
struct PowerPolicy {
    int sync_seconds = 1800;      // 后台拉取远端日程的间隔（30 分钟，与 Kindle 上报对齐）
    int cpu_freq_mhz = 240;       // DFS 频率上限
    bool wifi_modem_sleep = true; // Wi-Fi 调制解调器省电（不断连）
    bool led_enabled = true;      // 低电量时关掉按键指示 LED
};

class Power {
public:
    static Power& Instance();

    esp_err_t Init();

    // 读一次电池并缓存。主循环每分钟调用一次。
    void SampleBattery();
    int BatteryPercent() const { return percent_; }
    uint16_t BatteryMillivolts() const { return millivolts_; }
    bool Charging() const;

    // 依据当前电量与充电状态给出运行参数
    PowerPolicy CurrentPolicy() const;

    // 把策略落到 PM 与 Wi-Fi 上。不会关闭任何外设。
    esp_err_t ApplyPolicy(const PowerPolicy& policy);

    // 距离下一次未完成日程还有多少分钟；没有未来日程返回 -1。
    // 主循环用它做"到点提醒"，无需 RTC 闹钟中断。
    int MinutesUntilNextEvent() const;

private:
    Power() = default;

    int percent_ = 100;
    uint16_t millivolts_ = 4200;
};

}  // namespace yan
