// SSD2683 四色电子纸驱动
//
// 面板特性：
//   - 400×300，每像素 2 bit，颜色编码 0=黑 1=白 2=黄 3=红
//   - 一帧 100 字节/行 × 300 行 = 30000 字节
//   - 初始化极简：硬件复位后只需 0xE9 0x01，波形走 OTP LUT
//   - 刷新后必须 0x07 进面板深睡，否则静态电流浪费；退出深睡得靠硬件复位
//
// 因此每次 Flush() 都是"复位 → 初始化 → 灌数据 → 刷新 → 深睡"的完整循环，
// 没有增量刷新的余地（四色面板强制全刷，约 10~15 秒）。

#pragma once

#include <cstdint>
#include <driver/spi_master.h>
#include <esp_err.h>

#include "board_config.h"

namespace yan {

class Epd {
public:
    static Epd& Instance();

    esp_err_t Init();

    // 直接暴露帧缓冲，UI 层在上面画。调用方负责不越界。
    uint8_t* Frame() { return frame_; }
    const uint8_t* Frame() const { return frame_; }

    void Fill(uint8_t color2bit);

    // 把帧缓冲推到屏幕。阻塞直到刷新完成（10~15 秒），期间避免其他 SPI 操作。
    esp_err_t Flush();

    bool Busy() const;

private:
    Epd() = default;

    void Reset();
    void PanelInit();
    void SendCmd(uint8_t cmd);
    void SendData(uint8_t data);
    void Write(const uint8_t* data, size_t len);
    // 返回 false 表示面板超时无响应；调用方必须放弃这次刷新，
    // 不能继续灌数据最后还报成功。
    bool WaitBusy(uint32_t timeout_ms);

    spi_device_handle_t spi_ = nullptr;
    uint8_t frame_[kFrameBytes] = {};
    // 本轮 Flush 中是否出现过 SPI 传输失败。丢数据必须让 Flush 报错，
    // 否则上层会把半幅画面当成成功帧。
    bool tx_failed_ = false;
};

}  // namespace yan
