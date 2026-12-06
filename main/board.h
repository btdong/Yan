// 板级：电源域、按键、LED、电池采样
//
// 这个类只负责"让硬件安静下来"和"读回几个物理量"，不含任何业务逻辑。

#pragma once

#include <cstdint>
#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali.h>

namespace yan {

class Board {
public:
    static Board& Instance();

    esp_err_t Init();

    // 屏幕电源（GPIO6）。面板刷新完就断电，靠 gpio_hold 锁住引脚状态。
    void EpdPowerOn();
    void EpdPowerOff();

    // 把这块板上用不到的音频功放、codec、NFC 全部断电并 hold
    void ShutDownUnusedRails();

    // 电池：10 次平均 + 曲线拟合换算百分比。返回 false 表示采样失败。
    bool ReadBattery(uint16_t& voltage_mv, uint8_t& percent);

    bool IsCharging() const;    // 检测脚为低 = 在充电
    bool IsChargeFull() const;

    void Led(bool on);
    void LedPulse(int on_ms = 60);

    enum class Key { kConfirm, kUp, kDown };
    bool KeyDown(Key key) const;

private:
    Board() = default;

    esp_err_t InitAdc();
    void ConfigOutput(gpio_num_t pin, int initial_level, bool hold);

    adc_oneshot_unit_handle_t adc_ = nullptr;
    adc_cali_handle_t cali_ = nullptr;
    bool adc_ready_ = false;
};

}  // namespace yan
