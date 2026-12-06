#include "net.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_attr.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <ctime>

#include "board_config.h"
#include "power.h"
#include "rtc.h"
#include "store.h"
#include "ui.h"

namespace yan {
namespace {

constexpr const char* kTag = "net";
constexpr const char* kNvsNamespace = "yanwifi";
constexpr const char* kApSsid = "Yan-Setup";
constexpr const char* kApPass = "yan12345";

constexpr int kConnectedBit = BIT0;
constexpr int kFailedBit = BIT1;

EventGroupHandle_t g_wifi_events = nullptr;

// HTTP 请求/响应缓冲。httpd 默认单任务串行处理，GET 与 POST 不会并发，
// 所以共用一块即可——省下 48 KB 静态 RAM（内部 SRAM 在 Wi-Fi 起来后很紧张）。
// EXT_RAM_BSS_ATTR：放进 8 MB Octal PSRAM，不占 dram0_0_seg。
// httpd 的收发接口只按 memcpy 使用这块内存，PSRAM 完全可以承受。
EXT_RAM_BSS_ATTR char g_http_buf[48 * 1024];

void WifiEventHandler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(g_wifi_events, kFailedBit);
        // 只设 event bit 不够：主循环看的是 Connected()，不清就永不重连。
        Net::Instance().MarkDisconnected();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(g_wifi_events, kConnectedBit);
    }
}

// 从 query 里取参数值，找不到返回 false
bool QueryParam(const char* query, const char* key, char* out, size_t out_len) {
    if (!query || !key) return false;
    const size_t klen = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p && *p != '&' && i + 1 < out_len) {
                out[i++] = *p++;
            }
            out[i] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) ++p;
    }
    return false;
}

esp_err_t ReadBody(httpd_req_t* req, char* buf, size_t buf_size, size_t* out_len) {
    const size_t total = req->content_len;
    if (total == 0 || total >= buf_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t received = 0;
    int timeouts = 0;
    while (received < total) {
        const int n = httpd_req_recv(req, buf + received, total - received);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                // 不设上限，客户端挂起不发数据会一直卡住 httpd 任务
                if (++timeouts > 10) return ESP_FAIL;
                continue;
            }
            return ESP_FAIL;
        }
        received += static_cast<size_t>(n);
    }
    buf[received] = '\0';
    *out_len = received;
    return ESP_OK;
}

// ---------------- handlers ----------------

esp_err_t HandleGetEvents(httpd_req_t* req) {
    const int n = EventStore::Instance().ToJson(g_http_buf, sizeof(g_http_buf));
    if (n <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // 注意：g_http_buf 会被 httpd_resp_send 在本次调用内用完，不会被后续请求覆盖
    return httpd_resp_send(req, g_http_buf, n);
}

esp_err_t HandlePostEvents(httpd_req_t* req) {
    size_t len = 0;
    if (ReadBody(req, g_http_buf, sizeof(g_http_buf), &len) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large or empty");
        return ESP_FAIL;
    }

    if (EventStore::Instance().ReplaceAll(g_http_buf, len) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }
    // 只有真的收到推送才算同步；本地 Reload 绝不能记这个时刻。
    EventStore::Instance().MarkSynced();
    Ui::Instance().MarkDirty();
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"version\":%lu}",
             static_cast<unsigned long>(EventStore::Instance().Version()));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HandleStatus(httpd_req_t* req) {
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"events\":%d,\"version\":%lu,\"battery\":%d,\"mv\":%u,"
             "\"charging\":%s,\"view\":%d,\"ip\":\"%s\"}",
             EventStore::Instance().Count(),
             static_cast<unsigned long>(EventStore::Instance().Version()),
             Power::Instance().BatteryPercent(),
             static_cast<unsigned>(Power::Instance().BatteryMillivolts()),
             Power::Instance().Charging() ? "true" : "false",
             static_cast<int>(Ui::Instance().Mode()),
             Net::Instance().Ip());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HandleControl(httpd_req_t* req) {
    char query[128] = {};
    char cmd[24] = {};

    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
    }
    if (!QueryParam(query, "cmd", cmd, sizeof(cmd))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing cmd");
        return ESP_FAIL;
    }

    Ui& ui = Ui::Instance();

    if (strcmp(cmd, "refresh") == 0) {
        ui.MarkDirty();
    } else if (strcmp(cmd, "today") == 0) {
        ui.GoToToday();
    } else if (strcmp(cmd, "day") == 0 || strcmp(cmd, "month") == 0 ||
               strcmp(cmd, "detail") == 0 || strcmp(cmd, "aod") == 0) {
        ui.SetModeByName(cmd);
        // day/month/detail 自己在 SetModeByName 里置脏。
        // aod 只切息屏状态、没有视觉变化，不能替它补 MarkDirty——
        // 那会让一次远程命令白刷十几秒全屏。
    } else if (strcmp(cmd, "next") == 0) {
        ui.OnKey(Board::Key::kDown, KeyPress::kShort);
    } else if (strcmp(cmd, "prev") == 0) {
        ui.OnKey(Board::Key::kUp, KeyPress::kShort);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown cmd");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

// 配网接口：AP 模式下接收 SSID / 密码，写 NVS 后重启
esp_err_t HandleProvision(httpd_req_t* req) {
    static char body[256];
    size_t len = 0;
    if (ReadBody(req, body, sizeof(body), &len) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
        return ESP_FAIL;
    }

    char ssid[33] = {};
    char pass[65] = {};
    if (!QueryParam(body, "ssid", ssid, sizeof(ssid)) ||
        !QueryParam(body, "pass", pass, sizeof(pass))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need ssid & pass");
        return ESP_FAIL;
    }

    if (Net::Instance().SaveCredentials(ssid, pass) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"msg\":\"rebooting\"}", HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

const char kIndexHtml[] =
    "<!doctype html><meta charset=utf-8><title>Yan Setup</title>"
    "<style>body{font-family:sans-serif;max-width:320px;margin:40px auto;padding:0 16px}"
    "input{width:100%;padding:8px;margin:6px 0;box-sizing:border-box}"
    "button{width:100%;padding:10px;margin-top:12px}</style>"
    "<h3>砚 · Wi-Fi 配网</h3><form method=post action=/api/wifi>"
    "<input name=ssid placeholder=WiFi 名称 required>"
    "<input name=pass placeholder=密码 type=password>"
    "<button type=submit>保存并重启</button></form>";

esp_err_t HandleIndex(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kIndexHtml, HTTPD_RESP_USE_STRLEN);
}

}  // namespace

Net& Net::Instance() {
    static Net net;
    return net;
}

esp_err_t Net::LoadCredentials(char* ssid, size_t ssid_len, char* pass, size_t pass_len) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READONLY, &h);
    if (err != ESP_OK) return err;

    size_t sl = ssid_len;
    size_t pl = pass_len;
    err = nvs_get_str(h, "ssid", ssid, &sl);
    if (err == ESP_OK) {
        err = nvs_get_str(h, "pass", pass, &pl);
    }
    nvs_close(h);
    return err;
}

esp_err_t Net::SaveCredentials(const char* ssid, const char* pass) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, "ssid", ssid ? ssid : "");
    if (err == ESP_OK) err = nvs_set_str(h, "pass", pass ? pass : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t Net::Init() {
    // newlib 默认按 UTC 解释时间。不设 TZ，SNTP 校时后写进 PCF8563 的
    // 会是 UTC 时刻，整套日程显示与 mktime 比较都会错位 8 小时。
    setenv("TZ", "CST-8", 1);   // POSIX 格式：UTC+8，无夏令时
    tzset();

    g_wifi_events = xEventGroupCreate();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) return err;

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, WifiEventHandler, nullptr,
                                        nullptr);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, WifiEventHandler, nullptr,
                                        nullptr);
    return ESP_OK;
}

bool Net::Connect(int timeout_ms) {
    char ssid[33] = {};
    char pass[65] = {};

    if (LoadCredentials(ssid, sizeof(ssid), pass, sizeof(pass)) != ESP_OK || ssid[0] == '\0') {
        // 没有 NVS 凭据时退回编译期默认值，并顺手写进 NVS。
        // 这样换网时仍可通过 /api/wifi 覆盖，日常不必每次配网。
        if (kBuiltinWifiSsid[0] != '\0') {
            ESP_LOGW(kTag, "无 NVS 凭据，使用内置 SSID=%s 并写入 NVS", kBuiltinWifiSsid);
            SaveCredentials(kBuiltinWifiSsid, kBuiltinWifiPass);
            strncpy(ssid, kBuiltinWifiSsid, sizeof(ssid) - 1);
            strncpy(pass, kBuiltinWifiPass, sizeof(pass) - 1);
        } else {
            ESP_LOGW(kTag, "没有 Wi-Fi 凭据，进入配网模式");
            StartProvisioningAp();
            return false;
        }
    }

    wifi_config_t wc = {};
    strncpy(reinterpret_cast<char*>(wc.sta.ssid), ssid, sizeof(wc.sta.ssid) - 1);
    strncpy(reinterpret_cast<char*>(wc.sta.password), pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    // 先清事件位再 start：反过来时，快速 DHCP 可能在 start 返回前就置上
    // GOT_IP，随即被清掉，白等一个超时周期。
    xEventGroupClearBits(g_wifi_events, kConnectedBit | kFailedBit);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();
    const EventBits_t bits = xEventGroupWaitBits(g_wifi_events, kConnectedBit | kFailedBit,
                                                 pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));

    if ((bits & kConnectedBit) == 0) {
        ESP_LOGW(kTag, "连接 %s 失败，本次不联网", ssid);
        esp_wifi_stop();
        MarkDisconnected();
        return false;
    }

    esp_netif_ip_info_t info = {};
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
        snprintf(ip_, sizeof(ip_), IPSTR, IP2STR(&info.ip));
    }

    connected_ = true;
    ESP_LOGI(kTag, "已连接 %s，IP %s", ssid, ip_);
    return true;
}

void Net::Disconnect() {
    if (server_) StopServer();
    if (connected_ || ap_mode_) {
        esp_wifi_stop();
        connected_ = false;
        ap_mode_ = false;
    }
}

bool Net::Connected() const {
    return connected_;
}

void Net::MarkDisconnected() {
    connected_ = false;
    snprintf(ip_, sizeof(ip_), "0.0.0.0");
}

esp_err_t Net::StartProvisioningAp() {
    wifi_config_t ap = {};
    strncpy(reinterpret_cast<char*>(ap.ap.ssid), kApSsid, sizeof(ap.ap.ssid) - 1);
    strncpy(reinterpret_cast<char*>(ap.ap.password), kApPass, sizeof(ap.ap.password) - 1);
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    esp_wifi_start();
    ap_mode_ = true;
    ESP_LOGI(kTag, "配网热点 %s / %s", kApSsid, kApPass);
    return StartServer();
}

esp_err_t Net::StartServer() {
    if (server_) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 8;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&server_, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "HTTP 服务启动失败: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t routes[] = {
        {"/", HTTP_GET, HandleIndex, nullptr},
        {"/api/events", HTTP_GET, HandleGetEvents, nullptr},
        {"/api/events", HTTP_POST, HandlePostEvents, nullptr},
        {"/api/status", HTTP_GET, HandleStatus, nullptr},
        {"/api/control", HTTP_POST, HandleControl, nullptr},
        {"/api/control", HTTP_GET, HandleControl, nullptr},
        {"/api/wifi", HTTP_POST, HandleProvision, nullptr},
    };
    for (const auto& r : routes) {
        httpd_register_uri_handler(server_, &r);
    }
    return ESP_OK;
}

void Net::StopServer() {
    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

// 上次成功校时的日期序号（YYYYMMDD），存 RTC 内存：复位不丢，断电才归零。
// 配合 RestoreClockFromRtc()，复位后不必每次都阻塞等 SNTP。
RTC_DATA_ATTR uint32_t g_last_ntp_day = 0;

uint32_t DayCode(const struct tm& t) {
    return static_cast<uint32_t>(t.tm_year + 1900) * 10000u +
           static_cast<uint32_t>(t.tm_mon + 1) * 100u +
           static_cast<uint32_t>(t.tm_mday);
}

bool Net::SyncTime(int timeout_ms) {
    if (!connected_) return false;

    // 当日已经校过、RTC 也没掉过电 → 直接用系统时间（已由 PCF8563 灌回）。
    // PCF8563 日差几秒，一天校一次足够；省掉每次开机/重连等 NTP 的 8 秒。
    const time_t boot_now = time(nullptr);
    struct tm boot_tm = {};
    localtime_r(&boot_now, &boot_tm);
    if (boot_tm.tm_year + 1900 >= 2020 && !Rtc::Instance().LostPower() &&
        DayCode(boot_tm) == g_last_ntp_day) {
        ESP_LOGI(kTag, "今日已校时（%u），跳过 SNTP", (unsigned)g_last_ntp_day);
        return true;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, kNtpServer);
    esp_sntp_init();

    const TickType_t start = xTaskGetTickCount();
    while (sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED) {
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout_ms)) {
            ESP_LOGW(kTag, "NTP 校时超时，沿用 RTC 时间");
            esp_sntp_stop();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    esp_sntp_stop();

    // 把校好的时间写回 PCF8563，复位后仍能保持准确
    const time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    Rtc::Instance().WriteTime(local);
    g_last_ntp_day = DayCode(local);

    ESP_LOGI(kTag, "校时完成 %04d-%02d-%02d %02d:%02d", local.tm_year + 1900,
             local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min);
    return true;
}

}  // namespace yan
