// 砚（Yan）主程序
//
// 运行模型：**常在线，永不进入深度睡眠**。
//
//   上电 → 初始化 → 连 Wi-Fi → 起 HTTP 服务 → 刷首帧 → 进入主循环
//   主循环：轮询按键 / 检查日程到点 / 定期同步 / 内容变了才刷屏
//
// 电子纸断电后画面保留，所以"息屏"不是一个省电动作，只是状态栏的一个标记：
// 屏幕停在离开前那一帧，ESP32 和网络仍然醒着，推送过来能立刻显示。
// 没有唤醒原因、没有定时醒来再睡、没有在线窗口——那些都属于深睡模型。

#include <cstring>
#include <ctime>
#include <sys/time.h>
#include <driver/i2c_master.h>
#include <esp_attr.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "board.h"
#include "board_config.h"
#include "epd.h"
#include "ical.h"
#include "server_cert.h"
#include "net.h"
#include "power.h"
#include "rtc.h"
#include "store.h"
#include "ui.h"

using namespace yan;

namespace {

constexpr const char* kTag = "main";

// 按键消抖与长按判定
constexpr int kDebounceMs = 20;
constexpr int kLongPressMs = 800;
constexpr int kPollMs = 20;

// 无操作多久后给屏幕加"息屏"角标。只是标记，设备不睡。
constexpr int kIdleMs = 60000;

// 周期性任务
constexpr int kAlarmCheckMs = 10000;     // 检查日程到点
constexpr int kBatterySampleMs = 60000;  // 重采样电量
constexpr int kReconnectMs = 120000;     // Wi-Fi 掉线后的重连间隔

struct KeyTrack {
    bool stable = false;
    bool raw_last = false;
    TickType_t raw_changed_at = 0;
    TickType_t pressed_at = 0;
    bool long_fired = false;
};

KeyTrack g_keys[3];
Board::Key g_key_ids[3] = {Board::Key::kConfirm, Board::Key::kUp, Board::Key::kDown};

// 返回 true 表示这次轮询产生了按键事件
bool PollKeys(Ui& ui) {
    bool any = false;
    const TickType_t now = xTaskGetTickCount();

    for (int i = 0; i < 3; ++i) {
        KeyTrack& k = g_keys[i];
        const bool raw = Board::Instance().KeyDown(g_key_ids[i]);

        if (raw != k.raw_last) {
            k.raw_last = raw;
            k.raw_changed_at = now;
        }

        if (raw != k.stable && (now - k.raw_changed_at) >= pdMS_TO_TICKS(kDebounceMs)) {
            k.stable = raw;
            if (raw) {
                k.pressed_at = now;
                k.long_fired = false;
            } else if (!k.long_fired) {
                ui.OnKey(g_key_ids[i], KeyPress::kShort);
                any = true;
            }
        }

        if (k.stable && !k.long_fired &&
            (now - k.pressed_at) >= pdMS_TO_TICKS(kLongPressMs)) {
            k.long_fired = true;
            ui.OnKey(g_key_ids[i], KeyPress::kLong);
            any = true;
        }
    }
    return any;
}

// 从日程平台（CalDAV / Radicale）拉一份日程。
// 用 REPORT calendar-query 取全部 VEVENT，Basic 认证，然后解析 iCalendar。
// 拿不到就静默跳过——设备不能因为服务器挂了就不显示已有日程。
//
// 两处纯客户端优化（不要求服务端做任何改动）：
//   1) HTTPS client 句柄常驻：省掉每 60 秒一次的 init、header 设置与根证书包挂载。
//      注意 IDF 的 connect() 每次都会重建 TCP，只有 TLS session ticket 可能复用，
//      不能当成"整条连接复用"。
//   2) 响应体哈希短路：原文与当天日期都没变就跳过解析和 SPIFFS 写盘。
//      哈希必须含日期，否则滚动窗口会被冻住；落盘失败也不记哈希，避免复位后卡旧数据。

// FNV-1a，只用于判断 iCal 原文是否变化，不要求抗碰撞。
uint32_t IcalHash(const char* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 16777619u;
    }
    return h ? h : 1;   // 0 留作"从未成功拉取"
}

// 解析窗口是"过去 7 天到未来 120 天"的滚动窗口。原文一字不变时，
// 新进入窗口的日程和已过期的日程仍该跟着日期变。把本地日期混进哈希 key，
// 跨零点必然重解析一次；只用 UTC 日号会晚 8 小时，所以按 localtime 取。
uint32_t IcalDayKey(int64_t epoch) {
    const time_t t = static_cast<time_t>(epoch);
    struct tm lt = {};
    localtime_r(&t, &lt);
    uint32_t h = static_cast<uint32_t>((lt.tm_year + 1900) * 10000 +
                                       (lt.tm_mon + 1) * 100 + lt.tm_mday);
    h ^= 0x9E3779B9u;
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    return h;
}

// 上次成功拉取的 iCal 原文哈希（已混入当天日期）。
// 放 RTC 内存：复位不丢，第一次同步就能短路。
RTC_DATA_ATTR uint32_t g_last_ical_hash = 0;
esp_http_client_handle_t g_caldav_client = nullptr;

void ResetCaldavClient() {
    if (!g_caldav_client) return;
    esp_http_client_close(g_caldav_client);
    esp_http_client_cleanup(g_caldav_client);
    g_caldav_client = nullptr;
}

esp_http_client_handle_t EnsureCaldavClient() {
    if (g_caldav_client) return g_caldav_client;

    esp_http_client_config_t cfg = {};
    cfg.url = kCalDavUrl;
    cfg.timeout_ms = 15000;
    // 用 ESP-IDF 内置的根证书包校验（sdkconfig 已开 FULL bundle，200 张根证书）。
    // 之前试过 cert_pem 单证书 pinning，握手在 ESP_ERR_HTTP_CONNECT 阶段就失败，
    // 原因是服务器返回的是中间 CA 签发的叶子证书，单证书无法完成链校验。
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.skip_cert_common_name_check = true;   // 板子时钟可能早于证书生效期
    // keep_alive 只作用于底层 TCP。IDF 每次 open 都会重建 TCP，这里
    // 真正可能复用的只有 TLS session ticket；保留配置成本低，不指望它续命。
    cfg.keep_alive_enable = true;
    cfg.keep_alive_idle = 30;
    cfg.keep_alive_interval = 10;
    cfg.keep_alive_count = 3;

    g_caldav_client = esp_http_client_init(&cfg);
    if (!g_caldav_client) return nullptr;

    // Basic 认证头（句柄常驻，这些 header 只需设一次）
    char cred[128];
    snprintf(cred, sizeof(cred), "%s:%s", kCalDavUser, kCalDavPass);
    char b64[200];
    {
        static const char* kTable =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        size_t si = 0;
        size_t di = 0;
        const size_t n = strlen(cred);
        while (si + 2 < n + 1 && si < n) {
            const uint32_t b0 = static_cast<uint8_t>(cred[si]);
            const uint32_t b1 = (si + 1 < n) ? static_cast<uint8_t>(cred[si + 1]) : 0;
            const uint32_t b2 = (si + 2 < n) ? static_cast<uint8_t>(cred[si + 2]) : 0;
            const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
            b64[di++] = kTable[(triple >> 18) & 0x3F];
            b64[di++] = kTable[(triple >> 12) & 0x3F];
            b64[di++] = (si + 1 < n) ? kTable[(triple >> 6) & 0x3F] : '=';
            b64[di++] = (si + 2 < n) ? kTable[triple & 0x3F] : '=';
            si += 3;
            if (di + 8 >= sizeof(b64)) break;
        }
        b64[di] = '\0';
    }
    char auth[256];
    snprintf(auth, sizeof(auth), "Basic %s", b64);
    esp_http_client_set_header(g_caldav_client, "Authorization", auth);
    esp_http_client_set_header(g_caldav_client, "Depth", "1");
    esp_http_client_set_header(g_caldav_client, "Content-Type", "application/xml; charset=utf-8");
    esp_http_client_set_method(g_caldav_client, HTTP_METHOD_REPORT);
    return g_caldav_client;
}

// 顺带上报设备状态：与配套的日程服务端约定同一套查询参数。
//   b=电量%  u=开机秒数  w=下次同步 epoch  s=normal|lowbat
// 查询串不影响 Radicale 的 REPORT 行为（实测仍返回 207）。
// 注意：URL 根以 '/' 结尾，问号必须写，漏掉会 404。
static void BuildHandshakeUrl(char* out, size_t size) {
    const int level = Power::Instance().BatteryPercent();
    const unsigned long up = static_cast<unsigned long>(esp_timer_get_time() / 1000000LL);
    const long next = static_cast<long>(time(nullptr)) +
                      Power::Instance().CurrentPolicy().sync_seconds;
    const char* state = (level >= 0 && level < 30) ? "lowbat" : "normal";
    snprintf(out, size, "%s?b=%d&u=%lu&w=%ld&s=%s", kCalDavUrl, level, up, next, state);
}

void TryFetchRemoteEvents() {
    // β 脱敏版：未配置日程服务器时直接跳过，避免 set_url("") 每轮报错刷屏。
    // 此时日程走 HTTP POST /api/events 本地推送，功能完整。
    if (kCalDavUrl[0] == '\0') return;

    esp_http_client_handle_t client = EnsureCaldavClient();
    if (!client) return;

    // 每次拉取刷新握手参数。句柄常驻，用 set_url 只改 path/query；
    // host/port 未变，IDF 不会关连接（见 esp_http_client_set_url 实现）。
    // 不能在 EnsureCaldavClient 里设死：电量与开机秒数每轮都不同。
    static char url_buf[256];
    BuildHandshakeUrl(url_buf, sizeof(url_buf));
    const esp_err_t eu = esp_http_client_set_url(client, url_buf);
    if (eu != ESP_OK) {
        ESP_LOGW(kTag, "CalDAV 握手 URL 设置失败: %s", esp_err_to_name(eu));
        ResetCaldavClient();
        return;
    }

    // REPORT calendar-query：只要 VEVENT 的属性，不要整站
    static const char kQuery[] =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:prop><D:getetag/><C:calendar-data/></D:prop>"
        "<C:filter><C:comp-filter name=\"VCALENDAR\">"
        "<C:comp-filter name=\"VEVENT\"/>"
        "</C:comp-filter></C:filter></C:calendar-query>";

    const esp_err_t eo = esp_http_client_open(client, strlen(kQuery));
    if (eo != ESP_OK) {
        ESP_LOGW(kTag, "CalDAV 连接失败: %s (0x%x)", esp_err_to_name(eo), (unsigned)eo);
        ResetCaldavClient();
        return;
    }
    if (esp_http_client_write(client, kQuery, strlen(kQuery)) < 0) {
        ESP_LOGW(kTag, "CalDAV 请求发送失败");
        ResetCaldavClient();
        return;
    }
    const int content_len = esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    ESP_LOGD(kTag, "CalDAV 状态=%d 长度=%d", status, content_len);
    if (status != 207 && status != 200) {
        ResetCaldavClient();
        return;
    }

    // 拉日程的接收缓冲。48 KB 放 PSRAM，不占内部 DRAM。
    EXT_RAM_BSS_ATTR static char buf[48 * 1024];
    const int capacity = static_cast<int>(sizeof(buf)) - 1;
    int total = 0;
    while (total < capacity) {
        const int n = esp_http_client_read(client, buf + total, capacity - total);
        if (n <= 0) break;
        total += n;
    }

    // 缓冲塞满就当截断处理：半截 iCal 会把完整日程替换成残缺的一份并落盘。
    // content_len 是 fetch_headers 的返回：>0 为 Content-Length，<=0 为 chunked/未知。
    const bool truncated = (content_len > capacity) || (content_len <= 0 && total >= capacity);
    if (truncated) {
        // 排空剩余字节，不让半包留在 transport 里。
        char sink[256];
        while (esp_http_client_read(client, sink, sizeof(sink)) > 0) {}
        ESP_LOGW(kTag, "CalDAV 响应超过 %d 字节，本次丢弃", capacity);
        ResetCaldavClient();   // 内含 close + cleanup，句柄重建
        return;
    }
    // 每次显式 close：IDF 的 connect() 无条件把 state 重置为 CONNECTING，
    // 不 close 也复用不了 TCP；close 是为了让下一次 open 从干净状态开始。
    // 句柄本身仍常驻，省掉 init、header 设置和根证书包挂载。
    esp_http_client_close(client);

    if (total <= 0) {
        ESP_LOGW(kTag, "CalDAV 返回为空");
        ResetCaldavClient();
        return;
    }

    buf[total] = '\0';

    // 哈希 key 必须含"解析当天的本地日期"，否则滚动窗口被冻住：
    // 原文一字不变时，跨天也该重新解析，把新进窗口的日程拉进来、过期的剔出去。
    const int64_t now = static_cast<int64_t>(time(nullptr));
    const uint32_t hash = IcalHash(buf, static_cast<size_t>(total)) ^ IcalDayKey(now);
    if (hash == g_last_ical_hash) {
        // 原文与当天都没变：跳过解析、跳过写盘，只记"刚核对过"。
        EventStore::Instance().MarkSynced();
        ESP_LOGD(kTag, "CalDAV 内容未变（%u），跳过解析与写盘", (unsigned)hash);
        return;
    }

    // 解析成 Event，窗口取"过去 7 天到未来 120 天"，覆盖台历的翻页范围
    EXT_RAM_BSS_ATTR static Event parsed[kMaxEvents];
    const int n = ParseIcalEvents(buf, static_cast<size_t>(total), parsed, kMaxEvents,
                                  now, 7, 120);
    if (n <= 0) {
        ESP_LOGW(kTag, "CalDAV 解析出 0 条");
        return;   // 不记 hash：下次原文变了要重新试
    }

    // 内容版本号没变就不刷屏：四色屏全刷十来秒且有寿命，不能跟着空转。
    const uint32_t before = EventStore::Instance().Version();
    // 落盘失败也照样刷屏：数据已经在内存里，屏幕应该反映真实日程。
    const esp_err_t ers = EventStore::Instance().ReplaceAllEvents(parsed, n);
    if (EventStore::Instance().Version() != before) {
        ESP_LOGW(kTag, "日程已更新，%d 条", EventStore::Instance().Count());
        Ui::Instance().MarkDirty();
    }
    if (ers != ESP_OK) {
        // 落盘失败绝不能记 hash：复位后 Reload 读回磁盘旧数据，
        // 若 hash 还在就会短路，旧日程被永久冻结在屏幕上。
        ESP_LOGW(kTag, "日程落盘失败，保留哈希以便下轮重试");
        return;
    }
    g_last_ical_hash = hash;
    EventStore::Instance().MarkSynced();
}


// 到点提醒的事件指纹。存 RTC 内存，复位后不会重复提醒同一条。
// 只存一个不够：5 分钟窗口内多条日程会互相覆盖，10 秒轮询下反复弹醒。
// 用 8 槽环形缓冲，记住最近 8 条，覆盖个人日程的正常密度。
constexpr int kAlarmFingerprintSlots = 8;
RTC_DATA_ATTR uint32_t g_alarm_fps[kAlarmFingerprintSlots] = {};
RTC_DATA_ATTR int g_alarm_fp_next = 0;

uint32_t EventFingerprint(const Event& e) {
    uint32_t h = 2166136261u;
    const char* fields[] = {e.id, e.date, e.time};
    for (const char* f : fields) {
        for (const char* p = f; *p; ++p) {
            h ^= static_cast<uint8_t>(*p);
            h *= 16777619u;
        }
    }
    return h ? h : 1;   // 0 是数组初始值，留作"空槽"
}

bool AlarmFingerprintSeen(uint32_t fp) {
    for (int i = 0; i < kAlarmFingerprintSlots; ++i) {
        if (g_alarm_fps[i] == fp) return true;
    }
    return false;
}

void RememberAlarmFingerprint(uint32_t fp) {
    g_alarm_fps[g_alarm_fp_next] = fp;
    g_alarm_fp_next = (g_alarm_fp_next + 1) % kAlarmFingerprintSlots;
}

// 常在线就不需要 RTC 闹钟中断：主循环每 10 秒看一次系统时间即可。
// 只提醒"刚开始 5 分钟内"的事件，错过太久的不再弹出来打扰。
void CheckEventAlarm() {
    const time_t now = time(nullptr);
    const Event* all = EventStore::Instance().All();
    const int n = EventStore::Instance().Count();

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
        const int age = static_cast<int>(now - et);
        if (age < 0 || age > 300) continue;

        const uint32_t fp = EventFingerprint(e);
        if (AlarmFingerprintSeen(fp)) continue;
        RememberAlarmFingerprint(fp);

        ESP_LOGI(kTag, "日程到点：%s", e.title);
        Ui::Instance().SetSleeping(false);
        Ui::Instance().GoToToday();
        Ui::Instance().SetView(ViewMode::kDay);
        Board::Instance().LedPulse(300);
        return;   // 一次只提醒一条，避免多条同时到点互相覆盖
    }
}

void InitNvs() {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
}

// RTC 挂在 I2C 上，Ui 需要它读时间与掉电标志。
i2c_master_bus_handle_t g_i2c_bus = nullptr;

// 复位后 newlib 的 time(nullptr) 不自动继承 PCF8563——不灌回去就是 1970，
// CalDAV 的"过去 7 天~未来 120 天"窗口、到点提醒、新鲜度全部失效。
// 只有在 RTC 没掉过电（VL=0）且年份合理时才认它，否则宁可等 SNTP。
void RestoreClockFromRtc() {
    if (!g_i2c_bus || Rtc::Instance().LostPower()) return;
    struct tm t = {};
    if (!Rtc::Instance().ReadTime(t)) return;
    if (t.tm_year + 1900 < 2020 || t.tm_year + 1900 > 2099) return;
    const time_t epoch = mktime(&t);   // TZ 已在 Net::Init 设为 CST-8
    if (epoch <= 0) return;
    struct timeval tv = {};
    tv.tv_sec = epoch;
    tv.tv_usec = 0;
    if (settimeofday(&tv, nullptr) == 0) {
        ESP_LOGI(kTag, "系统时间已从 PCF8563 恢复，跳过 SNTP 阻塞");
    }
}

void InitI2c() {
    i2c_master_bus_config_t cfg = {};
    cfg.i2c_port = I2C_NUM_0;
    cfg.sda_io_num = kPinI2cSda;
    cfg.scl_io_num = kPinI2cScl;
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
    cfg.flags.enable_internal_pullup = true;

    if (i2c_new_master_bus(&cfg, &g_i2c_bus) != ESP_OK) {
        ESP_LOGW(kTag, "I2C 总线初始化失败，RTC 不可用");
        g_i2c_bus = nullptr;
    } else {
        ESP_LOGW(kTag, "I2C 总线就绪 (SDA=%d SCL=%d)", (int)kPinI2cSda, (int)kPinI2cScl);
    }
}

}  // namespace

extern "C" void app_main(void) {
    ESP_LOGW("main", "=== boot ===");
    InitNvs();

    Board::Instance().Init();
    InitI2c();

    if (g_i2c_bus) {
        if (Rtc::Instance().Init(g_i2c_bus) != ESP_OK) {
            ESP_LOGW(kTag, "RTC 初始化失败，时间将退回内部时钟");
        } else {
            // 启动时把 RTC 的原始寄存器打出来（WARN 级，正常也能看到）。
            // 时间不对时，这里能直接区分"RTC 没走"和"读到了但没地方显示"。
            uint8_t raw[7] = {};
            if (Rtc::Instance().DebugRead(0x02, raw, sizeof(raw))) {
                ESP_LOGW(kTag, "RTC 原始寄存器 02..08 = %02X %02X %02X %02X %02X %02X %02X (VL=%d)",
                         raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6],
                         (raw[0] & 0x80) ? 1 : 0);
            } else {
                ESP_LOGW(kTag, "RTC 寄存器读取失败");
            }
            struct tm t = {};
            if (Rtc::Instance().ReadTime(t)) {
                ESP_LOGW(kTag, "RTC 解析时间 = %04d-%02d-%02d %02d:%02d:%02d",
                         t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                         t.tm_hour, t.tm_min, t.tm_sec);
            }
        }
    }

    Epd::Instance().Init();
    EventStore::Instance().Init();
    Power::Instance().Init();     // 必须早于 Ui，Ui 初始化要读电量
    Ui::Instance().Init();
    const bool cold_boot = Ui::Instance().ColdBoot();
    Net::Instance().Init();   // 这里设 TZ=CST-8，下面 mktime 才能正确换算
    RestoreClockFromRtc();    // 先让 time(nullptr) 从 PCF8563 起来，再看是否需要 SNTP

    // 启动时连一次。连不上不阻塞——主循环会定期重试。
    // 没有凭据时 Net 会开配网热点，热点一直保持到用户配置完。
    if (Net::Instance().Connect(15000)) {
        Net::Instance().SyncTime();
        TryFetchRemoteEvents();
    }
    Net::Instance().StartServer();

    PowerPolicy policy = Power::Instance().CurrentPolicy();
    Power::Instance().ApplyPolicy(policy);

    // 诊断：EPD 纯色自检。四色横条各占 1/4 屏。
    // 编译期开关放在 board_config.h 的 kEpdColorSelfTest。
    if (kEpdColorSelfTest) {
        uint8_t* fb = Epd::Instance().Frame();
        const int band = kScreenHeight / 4;
        // 每条色带的 2bpp 整字节值：白 0x55 / 黑 0x00 / 红 0xFF / 黄 0xAA
        const uint8_t band_bytes[4] = {0x55, 0x00, 0xFF, 0xAA};
        for (int y = 0; y < kScreenHeight; ++y) {
            int idx = y / band;
            if (idx > 3) idx = 3;
            memset(fb + y * kBytesPerRow, band_bytes[idx], kBytesPerRow);
        }
        ESP_LOGI(kTag, "EPD 自检：上到下 白/黑/红/黄 四条横带，之后停在此画面");
        const esp_err_t serr = Epd::Instance().Flush();
        ESP_LOGI(kTag, "EPD 自检刷新结果=%s", esp_err_to_name(serr));
        // 自检模式下不再画 UI，避免 16 秒后又把测试图案覆盖掉
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    // 冷启动屏上可能还是雪花，必须重画；
    // 复位后电子纸留着上一帧，只摘掉"息屏"角标（SetSleeping(false) 会置脏）。
    if (cold_boot) {
        Ui::Instance().GoToToday();
        Ui::Instance().SetView(ViewMode::kDay);
        Ui::Instance().MarkDirty();
    } else {
        Ui::Instance().SetSleeping(false);
    }
    // 诊断：直接切到指定视图（验证月历版面）
    if (kEpdStartupView == 1) {
        Ui::Instance().SetView(ViewMode::kMonth);
        Ui::Instance().MarkDirty();
    }
    Ui::Instance().FlushIfDirty();

    // 诊断：把 UI 渲染后的帧缓冲原样导出到串口，供 PC 端解码成图片。
    if (kEpdFrameDump) {
        const uint8_t* fb = Epd::Instance().Frame();
        ESP_LOGW(kTag, "DUMP-BEGIN %d %d %d", kScreenWidth, kScreenHeight, kBytesPerRow);
        char hex[kBytesPerRow * 2 + 1];
        for (int y = 0; y < kScreenHeight; ++y) {
            const uint8_t* row = fb + y * kBytesPerRow;
            for (int x = 0; x < kBytesPerRow; ++x) {
                snprintf(hex + x * 2, 3, "%02x", row[x]);
            }
            ESP_LOGW(kTag, "D %03d %s", y, hex);
        }
        ESP_LOGW(kTag, "DUMP-END");
    }

    ESP_LOGI(kTag, "固件常在线：不进入深度睡眠；HTTP 服务已就绪 %s", Net::Instance().Ip());

    TickType_t last_key = xTaskGetTickCount();
    TickType_t last_sync = xTaskGetTickCount();
    TickType_t last_battery = xTaskGetTickCount();
    TickType_t last_reconnect = xTaskGetTickCount();
    TickType_t last_alarm = 0;
    TickType_t last_beat = xTaskGetTickCount();

    // 永不返回的常驻循环。
    while (true) {
        const TickType_t now = xTaskGetTickCount();

        // 心跳：默认级别 WARN 时不打印；打开 DEBUG 日志即可看到主循环还活着。
        if ((now - last_beat) >= pdMS_TO_TICKS(5000)) {
            last_beat = now;
            ESP_LOGD(kTag, "心跳 t=%us heap=%u dirty=%d",
                     (unsigned)(now * portTICK_PERIOD_MS / 1000),
                     (unsigned)esp_get_free_heap_size(),
                     Ui::Instance().Dirty() ? 1 : 0);
        }

        if (PollKeys(Ui::Instance())) {
            last_key = now;
            if (policy.led_enabled) Board::Instance().LedPulse(30);
        }

        if ((now - last_alarm) >= pdMS_TO_TICKS(kAlarmCheckMs)) {
            last_alarm = now;
            CheckEventAlarm();
        }

        if ((now - last_battery) >= pdMS_TO_TICKS(kBatterySampleMs)) {
            last_battery = now;
            Power::Instance().SampleBattery();
            policy = Power::Instance().CurrentPolicy();
            Power::Instance().ApplyPolicy(policy);
        }

        // 有凭据但暂时连不上：后台重试，不睡、不退化为配网。
        if (!Net::Instance().Connected() && !Net::Instance().ProvisioningApActive() &&
            (now - last_reconnect) >= pdMS_TO_TICKS(kReconnectMs)) {
            last_reconnect = now;
            if (Net::Instance().Connect(10000)) {
                Net::Instance().SyncTime();
                TryFetchRemoteEvents();
                Net::Instance().StartServer();
            }
        }

        if (Net::Instance().Connected() &&
            (now - last_sync) >= pdMS_TO_TICKS(policy.sync_seconds * 1000u)) {
            last_sync = now;
            TryFetchRemoteEvents();
        }

        // 空闲只记状态，不关任何东西。角标已取消，SetSleeping 不再置脏，
        // 这里也绝不补 MarkDirty——否则每 60 秒白刷一次完全相同的画面。
        // last_key 一并推进，避免反复进入这个分支。
        if ((now - last_key) >= pdMS_TO_TICKS(kIdleMs) && !Ui::Instance().Sleeping()) {
            Ui::Instance().SetSleeping(true);
            last_key = now;
        }

        // HTTP 推送、按键、闹钟、定时同步都可能把界面弄脏，统一在这里落屏。
        if (Ui::Instance().Dirty()) {
            Ui::Instance().FlushIfDirty();
        }

        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}
