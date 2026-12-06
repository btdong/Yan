#include "board.h"

#include <driver/gpio.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board_config.h"

namespace yan {
namespace {

constexpr const char* kTag = "board";

// 电池百分比拟合。系数取自上游实测标定，不要换更"标准"的锂电曲线——
// 这块板子的分压电阻和 ADC 衰减决定了它自己的形状。
int VoltageToPercent(int mv) {
    int pct = (-1 * mv * mv + 9016 * mv - 19189000) / 10000;
    if (pct > 100) pct = 100;
    if (pct < 0) pct = 0;
    return pct;
}

}  // namespace

Board& Board::Instance() {
    static Board instance;
    return instance;
}

void Board::ConfigOutput(gpio_num_t pin, int initial_level, bool hold) {
    gpio_config_t cfg = {};
    cfg.intr_type = GPIO_INTR_DISABLE;
    cfg.mode = GPIO_MODE_OUTPUT;
    cfg.pin_bit_mask = 1ULL << pin;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    // 关键：不要开上拉。上游默认 PULLUP_ENABLE，每脚漏约 70 µA，
    // 对一块常在线的桌面设备来说，这是纯浪费。
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&cfg);

    gpio_hold_dis(pin);
    gpio_set_level(pin, initial_level);
    if (hold) gpio_hold_en(pin);
}

esp_err_t Board::Init() {
    // 先让用不到的电源轨断掉，再初始化其他东西
    ShutDownUnusedRails();

    // 屏幕电源默认关
    ConfigOutput(kPinEpdPwr, 0, true);

    // 三个按键：输入 + 上拉（按下为低）
    gpio_config_t key_cfg = {};
    key_cfg.intr_type = GPIO_INTR_DISABLE;
    key_cfg.mode = GPIO_MODE_INPUT;
    key_cfg.pin_bit_mask = (1ULL << kPinKeyConfirm) | (1ULL << kPinKeyUp) | (1ULL << kPinKeyDown);
    key_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    key_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&key_cfg);

    // 充电状态：输入
    gpio_config_t chg_cfg = {};
    chg_cfg.intr_type = GPIO_INTR_DISABLE;
    chg_cfg.mode = GPIO_MODE_INPUT;
    chg_cfg.pin_bit_mask = (1ULL << kPinChargeDetect) | (1ULL << kPinChargeFull);
    chg_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    chg_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&chg_cfg);

    // LED 熄灭（高电平灭）
    ConfigOutput(kPinLed, 1, false);

    // 电池采样使能脚：默认断开。分压电阻常通会持续耗电，
    // 每次采样时短暂导通即可，避免分压电阻常年吃电。
    ConfigOutput(kPinVbatPwr, 0, false);

    return InitAdc();
}

void Board::ShutDownUnusedRails() {
    // Audio_PWR (GPIO42) 不能关：RTC(PCF8563) 与 NFC 挂在这条 I2C 电源轨上。
    // 上游在每个 I2C 动作前都会调 BoardI2cForcePowerOn() 把它拉高（见
    // boards/zectrix-s3-epaper-4.2/i2c_power_hook.cc），说明 RTC 的供电来自这里。
    // 之前为了省电把它拉低，代价是 I2C 全部超时、时间永远读不出来。
    ConfigOutput(kPinAudioPwr, 1, true);
    // 功放是纯音频器件，关掉不影响 I2C。
    ConfigOutput(kPinAudioAmp, 0, true);
    ConfigOutput(kPinNfcPwr, 0, true);
}

void Board::EpdPowerOn() {
    gpio_hold_dis(kPinEpdPwr);
    gpio_set_level(kPinEpdPwr, 1);
    gpio_hold_en(kPinEpdPwr);
    // 面板上电到可接受命令需要稳定时间，上游给的是 10 ms
    vTaskDelay(pdMS_TO_TICKS(10));
}

void Board::EpdPowerOff() {
    gpio_hold_dis(kPinEpdPwr);
    gpio_set_level(kPinEpdPwr, 0);
    gpio_hold_en(kPinEpdPwr);
}

esp_err_t Board::InitAdc() {
    adc_oneshot_unit_init_cfg_t unit_cfg = {};
    unit_cfg.unit_id = ADC_UNIT_1;
    unit_cfg.ulp_mode = ADC_ULP_MODE_DISABLE;
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &adc_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ADC 单元初始化失败: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {};
    chan_cfg.atten = ADC_ATTEN_DB_12;
    chan_cfg.bitwidth = ADC_BITWIDTH_12;
    err = adc_oneshot_config_channel(adc_, kBatteryAdcChannel, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ADC 通道配置失败: %s", esp_err_to_name(err));
        return err;
    }

    adc_cali_curve_fitting_config_t cali_cfg = {};
    cali_cfg.unit_id = ADC_UNIT_1;
    cali_cfg.chan = kBatteryAdcChannel;
    cali_cfg.atten = ADC_ATTEN_DB_12;
    cali_cfg.bitwidth = ADC_BITWIDTH_12;
    err = adc_cali_create_scheme_curve_fitting(&cali_cfg, &cali_);
    if (err != ESP_OK) {
        // 没校准也能读数，只是精度差些，不当作致命错误
        ESP_LOGW(kTag, "ADC 校准不可用，改用原始值估算");
        cali_ = nullptr;
    }

    adc_ready_ = true;
    return ESP_OK;
}

bool Board::ReadBattery(uint16_t& voltage_mv, uint8_t& percent) {
    if (!adc_ready_) {
        voltage_mv = 0;
        percent = 0;
        return false;
    }

    // 接通分压电路，等它稳定再读；读完立刻断开。
    // 上游（zectrix-s3-epaper-4.2.cc InitializePower）在 VbatPowerOn 之后会
    // 一直 while(!gpio_get_level(VBAT_PWR_GPIO)) 轮询，说明这条电源轨被 PMU
    // 控制、置高后要过一会儿才真的涨到高电平。这里同样等它到位。
    gpio_hold_dis(kPinVbatPwr);
    gpio_set_level(kPinVbatPwr, 1);
    int vbat_pin_level = gpio_get_level(kPinVbatPwr);
    for (int wait = 0; wait < 20 && vbat_pin_level == 0; ++wait) {
        vTaskDelay(pdMS_TO_TICKS(10));
        vbat_pin_level = gpio_get_level(kPinVbatPwr);
    }
    vTaskDelay(pdMS_TO_TICKS(5));

    int sum = 0;
    int raw_first = -1;
    for (int i = 0; i < 10; ++i) {
        int raw = 0;
        const esp_err_t rerr = adc_oneshot_read(adc_, kBatteryAdcChannel, &raw);
        if (i == 0) raw_first = (rerr == ESP_OK) ? raw : -1;
        if (rerr != ESP_OK) {
            // 提前失败也要断开分压电路，否则会一直漏电
            gpio_set_level(kPinVbatPwr, 0);
            ESP_LOGW(kTag, "ADC 读取失败: %s", esp_err_to_name(rerr));
            voltage_mv = 0;
            percent = 0;
            return false;
        }
        int mv = 0;
        if (cali_ && adc_cali_raw_to_voltage(cali_, raw, &mv) == ESP_OK) {
            sum += mv;
        } else {
            // 12 dB 衰减下满量程约 3100 mV，按 12 bit 线性估
            sum += raw * 3100 / 4095;
        }
    }

    gpio_set_level(kPinVbatPwr, 0);

    // 硬件分压比 1:2
    const int avg = (sum / 10) * 2;
    voltage_mv = static_cast<uint16_t>(avg);
    percent = static_cast<uint8_t>(VoltageToPercent(avg));
    ESP_LOGW(kTag, "电量采样 raw_first=%d raw_sum=%d vbat_pin=%d -> %dmV -> %d%%",
             raw_first, sum, vbat_pin_level, (int)voltage_mv, (int)percent);
    return true;
}

bool Board::IsCharging() const {
    return gpio_get_level(kPinChargeDetect) == 0;
}

bool Board::IsChargeFull() const {
    return gpio_get_level(kPinChargeFull) == 0;
}

void Board::Led(bool on) {
    gpio_set_level(kPinLed, on ? 0 : 1);   // 低电平点亮
}

void Board::LedPulse(int on_ms) {
    Led(true);
    vTaskDelay(pdMS_TO_TICKS(on_ms));
    Led(false);
}

bool Board::KeyDown(Key key) const {
    gpio_num_t pin = kPinKeyConfirm;
    switch (key) {
        case Key::kConfirm: pin = kPinKeyConfirm; break;
        case Key::kUp:      pin = kPinKeyUp;      break;
        case Key::kDown:    pin = kPinKeyDown;    break;
    }
    return gpio_get_level(pin) == 0;
}

}  // namespace yan
