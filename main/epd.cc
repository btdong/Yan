#include "epd.h"

#include <cstring>
#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"

namespace yan {
namespace {

constexpr const char* kTag = "epd";

// 40 MHz 与上游一致（10 MHz 实测无改善，说明不是时钟裕量问题）
constexpr int kSpiWriteHz = 40 * 1000 * 1000;
// SPI 总线允许的单次 DMA 传输上限。必须 >= 一整帧（30000 字节），
// 否则驱动会拒绝超长传输（ESP_ERR_INVALID_ARG），表现为画面断半幅。
// 上游把 max_transfer_sz 设为整帧 buffer_len，正是为了这个原因。
constexpr int kMaxTransferBytes = kFrameBytes;
// 一帧的传输分块。仅用于让出 CPU，不再是总线约束。
constexpr int kChunkBytes = 4096;
// 四色面板一次全刷的上限，留足余量；超时说明面板没响应，不该死等
constexpr uint32_t kRefreshTimeoutMs = 120000;

inline void SetDc(int level) {
    gpio_set_level(kPinEpdDc, level);
}

inline void SetCs(int level) {
    gpio_set_level(kPinEpdCs, level);
}

}  // namespace

Epd& Epd::Instance() {
    static Epd instance;
    return instance;
}

esp_err_t Epd::Init() {
    // 控制脚
    gpio_config_t out_cfg = {};
    out_cfg.intr_type = GPIO_INTR_DISABLE;
    out_cfg.mode = GPIO_MODE_OUTPUT;
    out_cfg.pin_bit_mask = (1ULL << kPinEpdDc) | (1ULL << kPinEpdCs) |
                           (1ULL << kPinEpdRst);
    out_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    out_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&out_cfg);

    // BUSY 是面板推给我们的，必须上拉：空闲时为高，忙时为低
    gpio_config_t in_cfg = {};
    in_cfg.intr_type = GPIO_INTR_DISABLE;
    in_cfg.mode = GPIO_MODE_INPUT;
    in_cfg.pin_bit_mask = 1ULL << kPinEpdBusy;
    in_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    in_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&in_cfg);

    SetCs(1);
    SetDc(1);
    // 厂商参考实现每发一个字节前都会 SCLK_L 把时钟拉到空闲低电平。
    // 若 SPI 外设接管前 SCLK 悬空为高，首字节可能错位，整帧随之错位成花屏。
    gpio_set_level(kPinEpdSck, 0);

    spi_bus_config_t bus = {};
    bus.mosi_io_num = kPinEpdMosi;
    bus.miso_io_num = -1;          // 只写不读，省一个引脚
    bus.sclk_io_num = kPinEpdSck;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = kMaxTransferBytes;

    esp_err_t err = spi_bus_initialize(kEpdSpiHost, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "SPI 总线初始化失败: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t dev = {};
    dev.spics_io_num = -1;         // CS 由软件控制，因为要和 DC 严格交替
    dev.clock_speed_hz = kSpiWriteHz;
    // Mode 0 实测有效：发 0x12 后面板会拉忙约 16 秒并完成刷新。
    // Mode 1 实测无效：刷新 0 毫秒返回，面板完全不响应。不要改成 1。
    dev.mode = 0;
    dev.queue_size = 7;

    err = spi_bus_add_device(kEpdSpiHost, &dev, &spi_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "SPI 设备挂载失败: %s", esp_err_to_name(err));
        return err;
    }

    // 先把帧缓冲准备好，避免上层拿到未初始化的内存。
    // 真正刷到屏上由调用方触发第一次 Flush()——上电流程里会统一处理。
    Fill(1);
    return ESP_OK;
}

void Epd::Fill(uint8_t color2bit) {
    // 2 bit 复制成 4 份填满一个字节：0x00/0x55/0xAA/0xFF
    const uint8_t c = color2bit & 0x03;
    const uint8_t pattern = static_cast<uint8_t>((c << 6) | (c << 4) | (c << 2) | c);
    memset(frame_, pattern, sizeof(frame_));
}

void Epd::SendCmd(uint8_t cmd) {
    SetDc(0);
    SetCs(0);
    spi_transaction_t t = {};
    t.length = 8;
    t.tx_buffer = &cmd;
    const esp_err_t err = spi_device_polling_transmit(spi_, &t);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "命令 0x%02X 发送失败: %s", cmd, esp_err_to_name(err));
        tx_failed_ = true;
    }
    SetCs(1);
}

void Epd::SendData(uint8_t data) {
    SetDc(1);
    SetCs(0);
    spi_transaction_t t = {};
    t.length = 8;
    t.tx_buffer = &data;
    const esp_err_t err = spi_device_polling_transmit(spi_, &t);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "数据 0x%02X 发送失败: %s", data, esp_err_to_name(err));
        tx_failed_ = true;
    }
    SetCs(1);
}

void Epd::Write(const uint8_t* data, size_t len) {
    SetDc(1);
    SetCs(0);
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = (len - offset) > kChunkBytes ? kChunkBytes : (len - offset);
        spi_transaction_t t = {};
        t.length = chunk * 8;
        t.tx_buffer = data + offset;
        // 之前这里忽略返回值：传输被拒后数据静默丢失，画面就断在上半幅。
        const esp_err_t err = spi_device_polling_transmit(spi_, &t);
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "像素数据发送失败 @%u: %s", (unsigned)offset, esp_err_to_name(err));
            tx_failed_ = true;
            break;
        }
        offset += chunk;
    }
    SetCs(1);
}

bool Epd::WaitBusy(uint32_t timeout_ms) {
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    // 忙 = 低电平。空闲变高才继续。
    while (gpio_get_level(kPinEpdBusy) == 0) {
        if ((xTaskGetTickCount() - start) > limit) {
            ESP_LOGW(kTag, "等待 BUSY 超时 %u ms", (unsigned)timeout_ms);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

bool Epd::Busy() const {
    return gpio_get_level(kPinEpdBusy) == 0;
}

void Epd::Reset() {
    SetCs(1);
    SetDc(1);
    gpio_set_level(kPinEpdRst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(kPinEpdRst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(kPinEpdRst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    WaitBusy(kRefreshTimeoutMs);
}

void Epd::PanelInit() {
    // 四色面板只认这一条：0xE9 0x01。波形参数全在面板 OTP 里，
    // 不需要（也不能）自己灌 LUT。
    SendCmd(0xE9);
    SendData(0x01);
}

esp_err_t Epd::Flush() {
    if (!spi_) return ESP_ERR_INVALID_STATE;

    tx_failed_ = false;

    // 面板刷新后会进自己的 deep sleep（0x07 0xA5），
    // 必须重新上电 + 硬件复位才能再收命令。这与 ESP32 是否睡眠无关。
    Board::Instance().EpdPowerOn();

    Reset();
    PanelInit();

    // DTM1 写图像数据
    SendCmd(0x10);
    if (!WaitBusy(kRefreshTimeoutMs)) {
        Board::Instance().EpdPowerOff();
        return ESP_ERR_TIMEOUT;
    }

    for (int y = 0; y < kScreenHeight; ++y) {
        Write(frame_ + y * kBytesPerRow, kBytesPerRow);
        // 每 16 行让一下 CPU：SPI DMA 连续跑 300 行会长时间占住总线，
        // 按键与 Wi-Fi 任务会得不到调度
        if ((y % 16) == 15) {
            vTaskDelay(1);
        }
    }

    // 数据没发完就绝不能进入刷新阶段：否则屏上留下半幅，且上层会
    // 把这一帧当成成功（dirty_ 被清掉），之后不再重试。
    if (tx_failed_) {
        ESP_LOGE(kTag, "像素数据不完整，放弃本次刷新");
        Board::Instance().EpdPowerOff();
        return ESP_FAIL;
    }

    // 上电 → 刷新 → 断电 → 面板深睡
    SendCmd(0x04);          // power on
    if (!WaitBusy(kRefreshTimeoutMs)) {
        Board::Instance().EpdPowerOff();
        return ESP_ERR_TIMEOUT;
    }

    SendCmd(0x12);          // display refresh
    SendData(0x00);
    if (!WaitBusy(kRefreshTimeoutMs)) {
        Board::Instance().EpdPowerOff();
        return ESP_ERR_TIMEOUT;
    }

    SendCmd(0x02);          // power off
    SendData(0x00);
    if (!WaitBusy(kRefreshTimeoutMs)) {
        Board::Instance().EpdPowerOff();
        return ESP_ERR_TIMEOUT;
    }

    vTaskDelay(pdMS_TO_TICKS(20));
    SendCmd(0x07);          // deep sleep，参数必须是 0xA5
    SendData(0xA5);

    Board::Instance().EpdPowerOff();

    return ESP_OK;
}

}  // namespace yan
