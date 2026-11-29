/**
 * @file schedule_storage.cc
 * @brief 日程持久化（SPIFFS + cJSON）与局域网 CRUD API
 */

#include "schedule_storage.h"

#include <esp_http_server.h>
#include <esp_log.h>

#include <algorithm>
#include <atomic>
#include <cJSON.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace schedule {

static const char* kTag = "schedule";
static const char* kEventsPath = "/spiffs/events.json";
static const char* kEventsTmpPath = "/spiffs/events.tmp";

static std::mutex g_mutex;
static std::atomic<uint32_t> g_version{0};
static std::function<void()> g_change_cb;

// ============================================================
// JSON 转换
// ============================================================

static const char* JsonString(const cJSON* obj, const char* key) {
    if (!obj) return nullptr;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) return item->valuestring;
    return nullptr;
}

static int JsonInt(const cJSON* obj, const char* key, int fallback) {
    if (!obj) return fallback;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(item)) return (int)item->valuedouble;
    return fallback;
}

static bool EventFromJson(const cJSON* obj, Event& ev) {
    if (!cJSON_IsObject(obj)) return false;

    const char* title = JsonString(obj, "title");
    if (!title || title[0] == '\0') return false;  // 标题是唯一必填字段

    ev.id = JsonString(obj, "id") ? JsonString(obj, "id") : "";
    ev.year = JsonInt(obj, "year", 0);
    ev.month = JsonInt(obj, "month", 0);
    ev.day = JsonInt(obj, "day", 0);
    ev.hour = JsonInt(obj, "hour", -1);
    ev.minute = JsonInt(obj, "minute", -1);
    ev.title = title;

    const char* location = JsonString(obj, "location");
    ev.location = location ? location : "";
    const char* note = JsonString(obj, "note");
    ev.note = note ? note : "";

    ev.category = JsonInt(obj, "category", kGeneral);
    if (ev.category < kGeneral || ev.category > kReminder) ev.category = kGeneral;

    cJSON* done = cJSON_GetObjectItemCaseSensitive(obj, "done");
    ev.done = cJSON_IsBool(done) && cJSON_IsTrue(done);

    if (ev.id.empty()) {
        char buf[48];
        snprintf(buf, sizeof(buf), "auto-%08x", (unsigned)rand());
        ev.id = buf;
    }
    return true;
}

static cJSON* EventToJson(const Event& ev) {
    cJSON* obj = cJSON_CreateObject();
    if (!obj) return nullptr;
    cJSON_AddStringToObject(obj, "id", ev.id.c_str());
    cJSON_AddNumberToObject(obj, "year", ev.year);
    cJSON_AddNumberToObject(obj, "month", ev.month);
    cJSON_AddNumberToObject(obj, "day", ev.day);
    cJSON_AddNumberToObject(obj, "hour", ev.hour);
    cJSON_AddNumberToObject(obj, "minute", ev.minute);
    cJSON_AddStringToObject(obj, "title", ev.title.c_str());
    cJSON_AddStringToObject(obj, "location", ev.location.c_str());
    cJSON_AddStringToObject(obj, "note", ev.note.c_str());
    cJSON_AddNumberToObject(obj, "category", ev.category);
    cJSON_AddBoolToObject(obj, "done", ev.done ? 1 : 0);
    return obj;
}

// ============================================================
// 持久化
// ============================================================

bool Init() {
    // 首次运行时创建一个空数组，便于外部 API 直接读取。
    std::lock_guard<std::mutex> lock(g_mutex);
    FILE* f = fopen(kEventsPath, "rb");
    if (f) {
        fclose(f);
        return true;
    }
    f = fopen(kEventsPath, "wb");
    if (!f) {
        ESP_LOGW(kTag, "cannot create %s (SPIFFS not mounted?)", kEventsPath);
        return false;
    }
    fputs("[]", f);
    fclose(f);
    return true;
}

bool Load(std::vector<Event>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(g_mutex);

    FILE* f = fopen(kEventsPath, "rb");
    if (!f) return false;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long size = ftell(f);
    if (size < 0 || size > 512 * 1024) { fclose(f); return false; }
    rewind(f);

    std::string buf((size_t)size, '\0');
    size_t got = fread(&buf[0], 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) return false;

    cJSON* root = cJSON_Parse(buf.c_str());
    if (!root) {
        ESP_LOGW(kTag, "events.json 解析失败，按空列表处理");
        return false;
    }
    if (cJSON_IsArray(root)) {
        int n = cJSON_GetArraySize(root);
        out.reserve(n);
        for (int i = 0; i < n; ++i) {
            Event ev;
            if (EventFromJson(cJSON_GetArrayItem(root, i), ev)) out.push_back(ev);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool Save(const std::vector<Event>& events) {
    cJSON* root = cJSON_CreateArray();
    if (!root) return false;
    for (const auto& ev : events) {
        cJSON* obj = EventToJson(ev);
        if (obj) cJSON_AddItemToArray(root, obj);
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return false;

    // 先写临时文件再替换，避免掉电把数据写成半截
    FILE* f = fopen(kEventsTmpPath, "wb");
    if (!f) { free(text); return false; }
    bool ok = fputs(text, f) >= 0;
    fclose(f);
    free(text);
    if (!ok) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (rename(kEventsTmpPath, kEventsPath) != 0) {
        ESP_LOGE(kTag, "rename events.json failed");
        return false;
    }
    g_version.fetch_add(1);
    return true;
}

bool Upsert(const Event& event) {
    std::vector<Event> events;
    // 读取失败时绝不能继续写：否则一次 SPIFFS 抖动就会把日程清空
    if (!Load(events)) {
        ESP_LOGE(kTag, "Upsert aborted: cannot read existing events");
        return false;
    }
    bool found = false;
    for (auto& ev : events) {
        if (ev.id == event.id) { ev = event; found = true; break; }
    }
    if (!found) events.push_back(event);
    bool ok = Save(events);
    if (ok) NotifyChanged();
    return ok;
}

bool Remove(const std::string& id) {
    std::vector<Event> events;
    if (!Load(events)) {
        ESP_LOGE(kTag, "Remove aborted: cannot read existing events");
        return false;
    }
    auto it = std::remove_if(events.begin(), events.end(),
                             [&id](const Event& ev) { return ev.id == id; });
    if (it == events.end()) return true;  // 幂等
    events.erase(it, events.end());
    bool ok = Save(events);
    if (ok) NotifyChanged();
    return ok;
}

bool ReplaceAll(const std::vector<Event>& events) {
    bool ok = Save(events);
    if (ok) NotifyChanged();
    return ok;
}

std::vector<Event> EventsOnDate(int year, int month, int day) {
    std::vector<Event> result;
    std::vector<Event> all;
    if (!Load(all)) return result;

    for (const auto& ev : all) {
        if (ev.year == year && ev.month == month && ev.day == day) result.push_back(ev);
    }
    std::sort(result.begin(), result.end(), [](const Event& a, const Event& b) {
        if (a.done != b.done) return !a.done;              // 未完成优先
        if (a.hour < 0 && b.hour >= 0) return true;        // 全天事件排最前
        if (a.hour >= 0 && b.hour < 0) return false;
        if (a.hour != b.hour) return a.hour < b.hour;
        return a.minute < b.minute;
    });
    return result;
}

int CountOnDate(int year, int month, int day) {
    return (int)EventsOnDate(year, month, day).size();
}

uint32_t Version() { return g_version.load(); }

void SetChangeCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_change_cb = std::move(cb);
}

void NotifyChanged() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        cb = g_change_cb;
    }
    if (cb) cb();
}

// ============================================================
// HTTP API
// ============================================================

static void SendJson(httpd_req_t* req, const std::string& json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, json.c_str(), HTTPD_RESP_USE_STRLEN);
}

static std::string ReadBody(httpd_req_t* req) {
    size_t total = req->content_len;
    if (total == 0 || total > 256 * 1024) return "";
    std::string body;
    body.reserve(total);
    char chunk[1024];
    size_t remain = total;
    while (remain > 0) {
        int got = httpd_req_recv(req, chunk, (int)std::min<size_t>(remain, sizeof(chunk)));
        if (got <= 0) return "";
        body.append(chunk, (size_t)got);
        remain -= (size_t)got;
    }
    return body;
}

static esp_err_t EventsHandler(httpd_req_t* req) {
    if (req->method == HTTP_GET) {
        std::vector<Event> events;
        Load(events);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", 1);
        cJSON_AddNumberToObject(root, "count", (double)events.size());
        cJSON_AddNumberToObject(root, "version", (double)Version());
        cJSON* arr = cJSON_AddArrayToObject(root, "events");
        for (const auto& ev : events) cJSON_AddItemToArray(arr, EventToJson(ev));
        char* text = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!text) { httpd_resp_send_500(req); return ESP_FAIL; }
        SendJson(req, text);
        free(text);
        return ESP_OK;
    }

    if (req->method == HTTP_POST) {
        std::string body = ReadBody(req);
        cJSON* root = cJSON_Parse(body.c_str());
        if (!root) {
            SendJson(req, "{\"ok\":false,\"error\":\"invalid json\"}");
            return ESP_OK;
        }
        bool ok = false;
        cJSON* single = cJSON_GetObjectItemCaseSensitive(root, "event");
        cJSON* many = cJSON_GetObjectItemCaseSensitive(root, "events");
        if (cJSON_IsObject(single)) {
            Event ev;
            if (EventFromJson(single, ev)) ok = Upsert(ev);
        } else if (cJSON_IsArray(many)) {
            std::vector<Event> events;
            int n = cJSON_GetArraySize(many);
            for (int i = 0; i < n; ++i) {
                Event ev;
                if (EventFromJson(cJSON_GetArrayItem(many, i), ev)) events.push_back(ev);
            }
            ok = ReplaceAll(events);
        }
        cJSON_Delete(root);
        std::string reply = ok
            ? "{\"ok\":true,\"version\":" + std::to_string(Version()) + "}"
            : "{\"ok\":false,\"error\":\"invalid event payload\"}";
        SendJson(req, reply);
        return ESP_OK;
    }

    if (req->method == HTTP_DELETE) {
        char id[128] = {0};
        if (httpd_req_get_url_query_str(req, id, sizeof(id)) == ESP_OK) {
            char value[96] = {0};
            if (httpd_query_key_value(id, "id", value, sizeof(value)) == ESP_OK) {
                bool ok = Remove(value);
                std::string reply = ok ? "{\"ok\":true}" : "{\"ok\":false}";
                SendJson(req, reply);
                return ESP_OK;
            }
        }
        SendJson(req, "{\"ok\":false,\"error\":\"missing id\"}");
        return ESP_OK;
    }

    httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "method not allowed");
    return ESP_OK;
}

static esp_err_t EventsSummaryHandler(httpd_req_t* req) {
    std::vector<Event> events;
    Load(events);
    std::string reply = "{\"ok\":true,\"count\":" + std::to_string(events.size()) +
                        ",\"version\":" + std::to_string(Version()) + "}";
    SendJson(req, reply);
    return ESP_OK;
}

void RegisterHttpApi(void* handle) {
    httpd_handle_t server = static_cast<httpd_handle_t>(handle);
    if (!server) return;

    httpd_uri_t events = {};
    events.uri = "/api/events";
    events.method = HTTP_GET;
    events.handler = EventsHandler;
    if (httpd_register_uri_handler(server, &events) != ESP_OK) {
        ESP_LOGE(kTag, "register GET /api/events failed");
        return;
    }
    events.method = HTTP_POST;
    if (httpd_register_uri_handler(server, &events) != ESP_OK)
        ESP_LOGE(kTag, "register POST /api/events failed");
    events.method = HTTP_DELETE;
    if (httpd_register_uri_handler(server, &events) != ESP_OK)
        ESP_LOGE(kTag, "register DELETE /api/events failed");

    httpd_uri_t summary = {};
    summary.uri = "/api/events/summary";
    summary.method = HTTP_GET;
    summary.handler = EventsSummaryHandler;
    if (httpd_register_uri_handler(server, &summary) != ESP_OK)
        ESP_LOGE(kTag, "register /api/events/summary failed");

    ESP_LOGI(kTag, "HTTP API ready: /api/events");
}

}  // namespace schedule
