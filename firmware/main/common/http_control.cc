#include "common/http_control.h"

#include <cstdio>
#include <cstring>
#include <string>

#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_random.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "common/ble_control.h"

namespace http_control {
namespace {

constexpr const char* kTag = "http_ctl";
constexpr const char* kNvsNamespace = "yanctl";
constexpr const char* kNvsTokenKey = "token";
constexpr size_t kMaxBody = 512;

std::string g_token;
bool g_ap_mode = false;

void NvsSetStr(const char* key, const std::string& value) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, value.c_str());
    nvs_commit(h);
    nvs_close(h);
}

std::string NvsGetStr(const char* key) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return "";
    size_t len = 0;
    if (nvs_get_str(h, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(h);
        return "";
    }
    std::string out(len, '\0');
    if (nvs_get_str(h, key, &out[0], &len) != ESP_OK) {
        nvs_close(h);
        return "";
    }
    nvs_close(h);
    out.resize(strlen(out.c_str()));
    return out;
}

void SendJson(httpd_req_t* req, const std::string& json, const char* status = nullptr) {
    if (status != nullptr) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, json.c_str(), HTTPD_RESP_USE_STRLEN);
}

bool TokenEquals(const char* candidate) {
    if (candidate == nullptr || g_token.empty()) return false;
    const size_t n = g_token.size();
    if (strlen(candidate) != n) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= static_cast<unsigned>(g_token[i]) ^ static_cast<unsigned>(candidate[i]);
    }
    return diff == 0;
}

/** 从 X-Control-Token 头或 ?token= 查询参数取配对码 */
bool Authorized(httpd_req_t* req) {
    char hdr[24] = {};
    if (httpd_req_get_hdr_value_str(req, "X-Control-Token", hdr, sizeof(hdr)) == ESP_OK) {
        if (TokenEquals(hdr)) return true;
    }
    char query[192] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[24] = {};
        if (httpd_query_key_value(query, "token", val, sizeof(val)) == ESP_OK) {
            if (TokenEquals(val)) return true;
        }
    }
    return false;
}

/** 取查询参数，失败返回空串 */
std::string QueryParam(httpd_req_t* req, const char* key) {
    char query[192] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return "";
    char val[64] = {};
    if (httpd_query_key_value(query, key, val, sizeof(val)) != ESP_OK) return "";
    return std::string(val);
}

const char* PageName(uint8_t id) {
    // 只映射对外暴露的页面；其余保持数字，避免为此把整个 UI 枚举拖进来
    switch (id) {
        case 18: return "schedule";
        default: return "other";
    }
}

std::string StatusJson() {
    uint8_t raw[32] = {};
    const uint16_t n = ble_control::FillStatus(raw, sizeof(raw));
    if (n != sizeof(raw)) {
        return std::string("{\"ok\":false,\"error\":\"status snapshot unavailable\"}");
    }
    ble_control::StatusSnapshot s{};
    memcpy(&s, raw, sizeof(s));

    char buf[320];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"page\":\"%s\",\"page_id\":%u,\"view\":%u,"
             "\"date\":\"%04u-%02u-%02u\",\"events\":%u,"
             "\"battery\":%u,\"wifi\":%s,\"ble\":%s,"
             "\"schedule_version\":%u,\"fw\":\"%u.%u.%u\","
             "\"last_status\":%u,\"last_msg\":\"%s\"}",
             PageName(s.page_id), static_cast<unsigned>(s.page_id),
             static_cast<unsigned>(s.view_mode),
             static_cast<unsigned>(s.year), static_cast<unsigned>(s.month),
             static_cast<unsigned>(s.day), static_cast<unsigned>(s.event_count),
             static_cast<unsigned>(s.battery),
             s.wifi_connected ? "true" : "false", s.ble_enabled ? "true" : "false",
             static_cast<unsigned>(s.schedule_version),
             static_cast<unsigned>(s.fw_major), static_cast<unsigned>(s.fw_minor),
             static_cast<unsigned>(s.fw_patch),
             static_cast<unsigned>(s.last_status),
             ble_control::GetLastMessage().c_str());
    return std::string(buf);
}

const char* kHelp =
    "{\"ok\":true,\"commands\":{"
    "\"GET  /api/control?cmd=status\":\"read 32-byte state snapshot as JSON\","
    "\"GET  /api/control?cmd=help\":\"this text\","
    "\"POST /api/control\":\"body = command JSON, same as BLE 0xF002\","
    "\"GET  /api/pair\":\"returns the pairing code in AP mode only\"},"
    "\"examples\":["
    "{\"cmd\":\"page\",\"page\":\"schedule\"},"
    "{\"cmd\":\"goto\",\"date\":\"2026-12-05\",\"view\":\"day\"},"
    "{\"cmd\":\"key\",\"key\":\"down\"},"
    "{\"cmd\":\"refresh\"},"
    "{\"cmd\":\"sleep\"}],"
    "\"auth\":\"send X-Control-Token header or ?token=XXXXXX\"}";

esp_err_t ControlGetHandler(httpd_req_t* req) {
    if (!Authorized(req)) {
        SendJson(req, "{\"ok\":false,\"error\":\"unauthorized\"}", "401 Unauthorized");
        return ESP_OK;
    }
    const std::string cmd = QueryParam(req, "cmd");
    if (cmd.empty() || cmd == "help") {
        SendJson(req, kHelp);
        return ESP_OK;
    }
    if (cmd == "status") {
        SendJson(req, StatusJson());
        return ESP_OK;
    }
    SendJson(req, "{\"ok\":false,\"error\":\"unsupported GET cmd; use POST for actions\"}",
             "400 Bad Request");
    return ESP_OK;
}

esp_err_t ControlPostHandler(httpd_req_t* req) {
    if (!Authorized(req)) {
        SendJson(req, "{\"ok\":false,\"error\":\"unauthorized\"}", "401 Unauthorized");
        return ESP_OK;
    }
    const size_t total = req->content_len;
    if (total == 0) {
        SendJson(req, "{\"ok\":false,\"error\":\"empty body\"}", "400 Bad Request");
        return ESP_OK;
    }
    if (total > kMaxBody) {
        SendJson(req, "{\"ok\":false,\"error\":\"body too large\"}", "413 Payload Too Large");
        return ESP_OK;
    }
    std::string body(total, '\0');
    size_t got = 0;
    while (got < total) {
        const int n = httpd_req_recv(req, &body[got], static_cast<int>(total - got));
        if (n <= 0) {
            SendJson(req, "{\"ok\":false,\"error\":\"recv failed\"}", "400 Bad Request");
            return ESP_OK;
        }
        got += static_cast<size_t>(n);
    }

    // 与 BLE 同一条路径：解析 + 入队，真正的 UI 操作由主循环 Drain() 执行
    const ble_control::Status st =
        ble_control::Enqueue(reinterpret_cast<const uint8_t*>(body.data()),
                             static_cast<uint16_t>(body.size()));

    char buf[192];
    snprintf(buf, sizeof(buf),
             "{\"ok\":%s,\"accepted\":%s,\"status\":%u,\"msg\":\"%s\"}",
             (st == ble_control::kOk) ? "true" : "false",
             (st == ble_control::kOk) ? "true" : "false",
             static_cast<unsigned>(st), ble_control::GetLastMessage().c_str());
    SendJson(req, buf, (st == ble_control::kOk) ? nullptr : "400 Bad Request");
    return ESP_OK;
}

esp_err_t PairHandler(httpd_req_t* req) {
    if (!g_ap_mode) {
        SendJson(req,
                 "{\"ok\":false,\"error\":\"pairing only available in AP mode\","
                 "\"hint\":\"long-press to open the transfer AP, or enter the code manually\"}",
                 "403 Forbidden");
        return ESP_OK;
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"token\":\"%s\"}", g_token.c_str());
    SendJson(req, buf);
    return ESP_OK;
}

httpd_uri_t MakeRoute(const char* uri, httpd_method_t method, esp_err_t (*fn)(httpd_req_t*)) {
    httpd_uri_t r = {};
    r.uri = uri;
    r.method = method;
    r.handler = fn;
    return r;
}

}  // namespace

void EnsureToken() {
    if (!g_token.empty()) return;
    g_token = NvsGetStr(kNvsTokenKey);
    if (g_token.size() == 6) return;

    const unsigned v = static_cast<unsigned>(esp_random() % 1000000u);
    char buf[8];
    snprintf(buf, sizeof(buf), "%06u", v);
    g_token = buf;
    NvsSetStr(kNvsTokenKey, g_token);
    // 只打印一次：这是局域网控制口令，不是密钥；开机日志是它唯一的离线来源
    ESP_LOGI(kTag, "Control pairing code generated: %s", g_token.c_str());
}

const std::string& GetToken() {
    return g_token;
}

bool RegisterHttpApi(void* httpd_handle, bool ap_mode) {
    httpd_handle_t server = static_cast<httpd_handle_t>(httpd_handle);
    if (server == nullptr) return false;

    EnsureToken();
    g_ap_mode = ap_mode;

    bool ok = true;
    httpd_uri_t control_get = MakeRoute("/api/control", HTTP_GET, ControlGetHandler);
    if (httpd_register_uri_handler(server, &control_get) != ESP_OK) {
        ESP_LOGE(kTag, "register GET /api/control failed");
        ok = false;
    }
    httpd_uri_t control_post = MakeRoute("/api/control", HTTP_POST, ControlPostHandler);
    if (httpd_register_uri_handler(server, &control_post) != ESP_OK) {
        ESP_LOGE(kTag, "register POST /api/control failed");
        ok = false;
    }
    httpd_uri_t pair = MakeRoute("/api/pair", HTTP_GET, PairHandler);
    if (httpd_register_uri_handler(server, &pair) != ESP_OK) {
        ESP_LOGE(kTag, "register GET /api/pair failed");
        ok = false;
    }

    ESP_LOGI(kTag, "control API ready (/api/control, /api/pair%s)", ap_mode ? ", AP" : "");
    return ok;
}

}  // namespace http_control
