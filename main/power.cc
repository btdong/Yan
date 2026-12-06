#include "power.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <esp_log.h>
#include <esp_pm.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "store.h"

namespace yan {
namespace {

constexpr const char* kTag = "power";

// 遍历日程，找最近的"时间点尚未过去"的未完成事件。
int MinutesUntil(const EventStore& store) {
    const time_t now = time(nullptr);
    const Event* all = store.All();
    const int n = store.Count();

    int best = -1;
    for (int i = 0; i < n; ++i) {
        const Event& e = all[i];
        if (e.done || e.time[0] == '\0') continue;

        struct tm ev = {};
        ev.tm_year = atoi(e.date) - 1900;
        ev.tm_mon = atoi(e.date + 5) - 1;
        ev.tm_mday = atoi(e.date + 8);
        ev.tm_hour = atoi(e.time);
        ev.tm_min = atoi(e.time + 3);
        ev.tm_isdst = 0;

        const time_t et = mktime(&ev);
        const int diff = static_cast<int>((et - now) / 60);
        if (diff < 0) continue;   // 已经过去的不管
        if (best < 0 || diff < best) best = diff;
    }
    return best;
}

}  // namespace

Power& Power::Instance() {
    static Power instance;
    return instance;
}

esp_err_t Power::Init() {
    SampleBattery();

    // 常在线：绝不打开 light sleep 的自动门控。
    // Wi-Fi 保持关联时让 FreeRTOS 进入 light sleep 会造成丢包/断连，
    // 而本固件放弃深睡后，sleep 已经没有任何收益。
    esp_pm_config_t cfg = {};
    cfg.max_freq_mhz = 240;
    cfg.min_freq_mhz = 80;
    cfg.light_sleep_enable = false;
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "PM 配置失败(%s)，按默认频率运行", esp_err_to_name(err));
    }

    ESP_LOGI(kTag, "电量 %d%% (%u mV)；常在线运行，无深度睡眠",
             percent_, millivolts_);
    return ESP_OK;
}

void Power::SampleBattery() {
    uint16_t mv = 0;
    uint8_t pct = 0;
    if (Board::Instance().ReadBattery(mv, pct)) {
        millivolts_ = mv;
        percent_ = pct;
    }
}

bool Power::Charging() const {
    return Board::Instance().IsCharging();
}

PowerPolicy Power::CurrentPolicy() const {
    PowerPolicy p{};

    // 所有档位都保持 Wi-Fi 与 HTTP 在线——这是"固件级不深睡"的直接结果。
    // 低电量只能降频、拉长同步、关 LED，不能把设备变成一块砖。
    // 所有档位统一 30 分钟：与 Kindle 日程簿同一上报节奏，服务端按 w 参数看下次同步。
    // 低电量不靠拉长间隔省电——省电靠 Wi-Fi modem sleep + DFS 降频，间隔统一好对账。
    if (Charging() || percent_ >= 50) {
        p.sync_seconds = 1800;
        p.cpu_freq_mhz = 240;
        p.led_enabled = true;
    } else if (percent_ >= 20) {
        p.sync_seconds = 1800;
        p.cpu_freq_mhz = 160;
        p.led_enabled = true;
    } else if (percent_ >= 5) {
        p.sync_seconds = 1800;
        p.cpu_freq_mhz = 80;
        p.led_enabled = false;
    } else {
        // 濒死档：仍然在线（否则远程控制就没了），只是尽量少做事。
        // 屏幕保持原样，按键照常可用。
        p.sync_seconds = 1800;
        p.cpu_freq_mhz = 80;
        p.led_enabled = false;
        ESP_LOGW(kTag, "电量低于 5%%，请尽快充电；设备保持在线但已降到最低功耗");
    }
    return p;
}

esp_err_t Power::ApplyPolicy(const PowerPolicy& policy) {
    esp_pm_config_t cfg = {};
    cfg.max_freq_mhz = policy.cpu_freq_mhz;
    cfg.min_freq_mhz = std::min(80, policy.cpu_freq_mhz);
    cfg.light_sleep_enable = false;   // 常在线，不进入任何睡眠态
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) return err;

    // Modem sleep 只关射频的空转部分，Wi-Fi 关联保持不变。
    // 用 MAX 档：按 listen interval 才醒一次，比 MIN（每个 DTIM 醒）省电。
    // 桌面终端对推送延迟不敏感，换来的射频电流下降更划算。
    // 若 Wi-Fi 尚未初始化，这里会返回 ESP_ERR_WIFI_NOT_INIT，忽略即可。
    esp_wifi_set_ps(policy.wifi_modem_sleep ? WIFI_PS_MAX_MODEM : WIFI_PS_NONE);
    return ESP_OK;
}

int Power::MinutesUntilNextEvent() const {
    return MinutesUntil(EventStore::Instance());
}

}  // namespace yan
