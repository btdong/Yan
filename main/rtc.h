// PCF8563 实时时钟
//
// 除了走时，它还承担两件事：
//   1. 闹钟中断（GPIO5）—— 预留；本固件常在线，到点由主循环轮询系统时间
//   2. 倒计时定时器 —— 用于浅睡轮询这类短周期唤醒
//
// 寄存器位定义照抄上游已跑通的实现（AF=bit3, TF=bit2, AIE=bit1, TIE=bit0）。

#pragma once

#include <ctime>
#include <driver/i2c_master.h>
#include <esp_err.h>

namespace yan {

class Rtc {
public:
    // 全局唯一实例。I2C 总线只建一条，RTC 设备句柄也只挂一次，
    // 各模块（UI 读时间、Net 校时写回）共用这一个。
    static Rtc& Instance();

    esp_err_t Init(i2c_master_bus_handle_t bus);
    bool Ready() const { return dev_ != nullptr; }

    bool ReadTime(struct tm& out);
    bool WriteTime(const struct tm& in);

    // 闹钟只匹配"时:分:日"，星期屏蔽。写之前会自动清 AF。
    bool SetAlarm(const struct tm& target);
    bool DisableAlarm();
    bool ClearAlarmFlag();
    bool AlarmFired();

    // 1 Hz 倒计时，最多 255 秒。用于浅睡轮询。
    bool StartTimer(uint8_t seconds);
    bool StopTimer();
    bool TimerFired();
    bool ClearTimerFlag();

    // 时钟是否掉电过（VL 位）。掉电说明时间需要重新对时。
    bool LostPower();

    // 诊断用：直接读/写寄存器（排障时看 PCF8563 到底返回了什么）
    bool DebugRead(uint8_t reg, uint8_t* buf, size_t len) { return Read(reg, buf, len); }
    bool DebugWrite(uint8_t reg, uint8_t value) { return Write(reg, value); }

private:
    Rtc() = default;

    bool Write(uint8_t reg, uint8_t value);
    bool Read(uint8_t reg, uint8_t* buf, size_t len);

    i2c_master_dev_handle_t dev_ = nullptr;
};

}  // namespace yan
