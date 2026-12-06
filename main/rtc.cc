#include "rtc.h"

#include <esp_log.h>

#include "board_config.h"

namespace yan {
namespace {

constexpr const char* kTag = "rtc";

constexpr uint8_t kRegCtrl1        = 0x00;
constexpr uint8_t kRegCtrl2        = 0x01;
constexpr uint8_t kRegSeconds      = 0x02;
constexpr uint8_t kRegAlarmMinute  = 0x09;
constexpr uint8_t kRegAlarmHour    = 0x0A;
constexpr uint8_t kRegAlarmDay     = 0x0B;
constexpr uint8_t kRegAlarmWeekday = 0x0C;
constexpr uint8_t kRegTimerControl = 0x0E;
constexpr uint8_t kRegTimerValue   = 0x0F;

constexpr uint8_t kCtrl2AlarmFlag      = 1 << 3;
constexpr uint8_t kCtrl2TimerFlag      = 1 << 2;
constexpr uint8_t kCtrl2AlarmIntEnable = 1 << 1;
constexpr uint8_t kCtrl2TimerIntEnable = 1 << 0;
constexpr uint8_t kCtrl2WritableMask   = 0x1F;

constexpr uint8_t kAlarmDisableBit = 1 << 7;
constexpr uint8_t kTimerEnable     = 1 << 7;
constexpr uint8_t kTimerFreq1Hz    = 0x02;

constexpr uint8_t kSecondsVoltageLow = 1 << 7;   // VL：时钟完整性标志

inline uint8_t ToBcd(int v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); }
inline int FromBcd(uint8_t v) { return ((v >> 4) * 10) + (v & 0x0F); }

}  // namespace

Rtc& Rtc::Instance() {
    static Rtc rtc;
    return rtc;
}

esp_err_t Rtc::Init(i2c_master_bus_handle_t bus) {
    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = kRtcAddr;
    cfg.scl_speed_hz = 100000;

    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &dev_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "挂载 PCF8563 失败: %s", esp_err_to_name(err));
        return err;
    }

    // 清掉上次遗留的闹钟标志，避免一上电就误判
    ClearAlarmFlag();
    return ESP_OK;
}

bool Rtc::Write(uint8_t reg, uint8_t value) {
    if (!dev_) return false;
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev_, buf, sizeof(buf), 100) == ESP_OK;
}

bool Rtc::Read(uint8_t reg, uint8_t* buf, size_t len) {
    if (!dev_ || !buf) return false;
    return i2c_master_transmit_receive(dev_, &reg, 1, buf, len, 100) == ESP_OK;
}

bool Rtc::ReadTime(struct tm& out) {
    uint8_t b[7] = {};
    if (!Read(kRegSeconds, b, sizeof(b))) return false;

    out.tm_sec  = FromBcd(b[0] & 0x7F);
    out.tm_min  = FromBcd(b[1] & 0x7F);
    out.tm_hour = FromBcd(b[2] & 0x3F);
    out.tm_mday = FromBcd(b[3] & 0x3F);
    out.tm_wday = FromBcd(b[4] & 0x07);
    out.tm_mon  = FromBcd(b[5] & 0x1F) - 1;
    out.tm_year = FromBcd(b[6]) + 100;   // tm_year 以 1900 为基，2000 年后加 100
    out.tm_isdst = 0;
    return true;
}

bool Rtc::WriteTime(const struct tm& t) {
    // 秒寄存器最高位是 VL，写入时必须清零，否则 RTC 认为时间不可信
    Write(kRegSeconds, ToBcd(t.tm_sec) & 0x7F);
    Write(kRegSeconds + 1, ToBcd(t.tm_min) & 0x7F);
    Write(kRegSeconds + 2, ToBcd(t.tm_hour) & 0x3F);
    Write(kRegSeconds + 3, ToBcd(t.tm_mday) & 0x3F);
    Write(kRegSeconds + 4, ToBcd(t.tm_wday) & 0x07);
    Write(kRegSeconds + 5, ToBcd(t.tm_mon + 1) & 0x1F);
    Write(kRegSeconds + 6, ToBcd(t.tm_year % 100));
    return true;
}

bool Rtc::SetAlarm(const struct tm& target) {
    Write(kRegAlarmMinute, ToBcd(target.tm_min) & 0x7F);
    Write(kRegAlarmHour, ToBcd(target.tm_hour) & 0x3F);
    Write(kRegAlarmDay, ToBcd(target.tm_mday) & 0x3F);
    Write(kRegAlarmWeekday, kAlarmDisableBit);

    ClearAlarmFlag();
    uint8_t ctrl2 = 0;
    Read(kRegCtrl2, &ctrl2, 1);
    ctrl2 = (ctrl2 & kCtrl2WritableMask) | kCtrl2AlarmIntEnable;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::DisableAlarm() {
    Write(kRegAlarmMinute, kAlarmDisableBit);
    Write(kRegAlarmHour, kAlarmDisableBit);
    Write(kRegAlarmDay, kAlarmDisableBit);
    Write(kRegAlarmWeekday, kAlarmDisableBit);

    uint8_t ctrl2 = 0;
    Read(kRegCtrl2, &ctrl2, 1);
    ctrl2 = (ctrl2 & kCtrl2WritableMask) & ~kCtrl2AlarmIntEnable;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::ClearAlarmFlag() {
    uint8_t ctrl2 = 0;
    if (!Read(kRegCtrl2, &ctrl2, 1)) return false;
    ctrl2 = (ctrl2 & kCtrl2WritableMask) & ~kCtrl2AlarmFlag;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::AlarmFired() {
    uint8_t ctrl2 = 0;
    if (!Read(kRegCtrl2, &ctrl2, 1)) return false;
    return (ctrl2 & kCtrl2AlarmFlag) != 0;
}

bool Rtc::StartTimer(uint8_t seconds) {
    StopTimer();
    ClearTimerFlag();
    Write(kRegTimerValue, seconds == 0 ? 1 : seconds);
    Write(kRegTimerControl, static_cast<uint8_t>(kTimerEnable | kTimerFreq1Hz));

    uint8_t ctrl2 = 0;
    Read(kRegCtrl2, &ctrl2, 1);
    ctrl2 = (ctrl2 & kCtrl2WritableMask) | kCtrl2TimerIntEnable;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::StopTimer() {
    Write(kRegTimerControl, 0x00);
    uint8_t ctrl2 = 0;
    Read(kRegCtrl2, &ctrl2, 1);
    ctrl2 = (ctrl2 & kCtrl2WritableMask) & ~kCtrl2TimerIntEnable;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::TimerFired() {
    uint8_t ctrl2 = 0;
    if (!Read(kRegCtrl2, &ctrl2, 1)) return false;
    return (ctrl2 & kCtrl2TimerFlag) != 0;
}

bool Rtc::ClearTimerFlag() {
    uint8_t ctrl2 = 0;
    if (!Read(kRegCtrl2, &ctrl2, 1)) return false;
    ctrl2 = (ctrl2 & kCtrl2WritableMask) & ~kCtrl2TimerFlag;
    return Write(kRegCtrl2, ctrl2);
}

bool Rtc::LostPower() {
    uint8_t sec = 0;
    if (!Read(kRegSeconds, &sec, 1)) return true;   // 读不到就当掉电
    return (sec & kSecondsVoltageLow) != 0;
}

}  // namespace yan
