#include "store.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"

namespace yan {
namespace {

constexpr const char* kTag = "store";
constexpr const char* kMountPoint = "/spiffs";
constexpr const char* kDataPath = "/spiffs/events.json";
constexpr const char* kTempPath = "/spiffs/events.json.tmp";

// FNV-1a，用来做内容版本号。不需要抗碰撞，只需要"内容变了版本就变"。
uint32_t Fnv1a(const char* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 16777619u;
    }
    return h;
}

void CopyStr(char* dst, size_t dst_size, const char* src) {
    if (dst_size == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

EventCategory ParseCategory(const char* s) {
    if (!s) return EventCategory::kGeneral;
    if (strcmp(s, "hearing") == 0) return EventCategory::kHearing;
    if (strcmp(s, "deadline") == 0) return EventCategory::kDeadline;
    if (strcmp(s, "meeting") == 0) return EventCategory::kMeeting;
    if (strcmp(s, "reminder") == 0) return EventCategory::kReminder;
    return EventCategory::kGeneral;
}

const char* CategoryName(EventCategory c) {
    switch (c) {
        case EventCategory::kHearing:  return "hearing";
        case EventCategory::kDeadline: return "deadline";
        case EventCategory::kMeeting:  return "meeting";
        case EventCategory::kReminder: return "reminder";
        default:                       return "general";
    }
}

// 标题关键词兜底判色：推送端没给 category 时，靠这个推断语义
EventCategory GuessFromTitle(const char* title) {
    if (!title) return EventCategory::kGeneral;
    struct Rule {
        const char* key;
        EventCategory cat;
    };
    static const Rule kRules[] = {
        {"开庭", EventCategory::kHearing},
        {"庭审", EventCategory::kHearing},
        {"调解", EventCategory::kHearing},
        {"截止", EventCategory::kDeadline},
        {"提交", EventCategory::kDeadline},
        {"上诉", EventCategory::kDeadline},
        {"会议", EventCategory::kMeeting},
        {"会见", EventCategory::kMeeting},
        {"提醒", EventCategory::kReminder},
    };
    for (const auto& r : kRules) {
        if (strstr(title, r.key)) return r.cat;
    }
    return EventCategory::kGeneral;
}

// 全天事件（time 为空）排在最前，其余按时间升序
bool Before(const Event& a, const Event& b) {
    const bool a_all_day = a.time[0] == '\0';
    const bool b_all_day = b.time[0] == '\0';
    if (a_all_day != b_all_day) return a_all_day;
    return strcmp(a.time, b.time) < 0;
}

// 序列化缓冲。放静态区而不是栈上：默认任务栈只有 6 KB，而全量日程
// 序列化最大能到几十 KB。只有 UI 线程调用 Save()，无并发风险。
// EXT_RAM_BSS_ATTR：放进 PSRAM，避免 48 KB 挤占内部 DRAM。
EXT_RAM_BSS_ATTR char g_json_buf[48 * 1024];

// 解析时的暂存区。kMaxEvents 个 Event 约 43 KB，放栈上必然溢出。
// 用独立的暂存区而不是直接写 events_，是为了保证解析失败时旧数据不被破坏。
// 纯内存结构，同样放 PSRAM（events_ 本身是类成员，在对象固定位置）。
EXT_RAM_BSS_ATTR Event g_parse_buf[kMaxEvents];

// 最后同步时刻。RTC 慢速内存复位不掉，断电才归零。
// 归零不是错误状态，而是"不知道数据是哪来的"——UI 会照实显示"未同步"。
RTC_DATA_ATTR uint32_t g_last_sync_epoch = 0;

}  // namespace

EventStore& EventStore::Instance() {
    static EventStore store;
    return store;
}

esp_err_t EventStore::Init() {
    esp_vfs_spiffs_conf_t conf = {};
    conf.base_path = kMountPoint;
    conf.partition_label = "storage";
    conf.max_files = 4;
    conf.format_if_mount_failed = true;

    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "SPIFFS 挂载失败: %s", esp_err_to_name(err));
        return err;
    }

    ready_ = true;
    return Reload();
}

// Reload 专用：解析并排序，但不写盘。
// 旧实现走 ReplaceAll()，末尾无条件 Save()，等于每次开机把刚读进来的
// 同一份数据原样写回 SPIFFS——日程不改也天天磨损 flash。
esp_err_t EventStore::ApplyJson(const char* json, size_t len) {
    return ReplaceAll(json, len, false);
}

esp_err_t EventStore::Reload() {
    struct stat st = {};
    if (stat(kDataPath, &st) != 0) {
        // 没有文件就是空日程，正常状态
        count_ = 0;
        version_ = 0;
        return ESP_OK;
    }
    if (st.st_size <= 0 || st.st_size > 512 * 1024) {
        ESP_LOGW(kTag, "events.json 大小异常(%ld)，按空日程处理", (long)st.st_size);
        count_ = 0;
        version_ = 0;
        return ESP_OK;
    }

    FILE* f = fopen(kDataPath, "rb");
    if (!f) return ESP_FAIL;

    char* buf = static_cast<char*>(malloc(st.st_size + 1));
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    const size_t n = fread(buf, 1, st.st_size, f);
    fclose(f);
    buf[n] = '\0';

    esp_err_t err = ApplyJson(buf, n);
    free(buf);
    return err;
}

esp_err_t EventStore::ReplaceAll(const char* json, size_t len, bool persist) {
    if (!json) return ESP_ERR_INVALID_ARG;

    // 内容一字未变就不解析、不写盘。服务器每分钟推同一份数据是常态，
    // flash 不该跟着空转；同步时刻由调用方通过 MarkSynced() 单独记录。
    const uint32_t new_version = Fnv1a(json, len);
    if (version_ != 0 && new_version == version_) return ESP_OK;

    cJSON* root = cJSON_ParseWithLength(json, len);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        ESP_LOGW(kTag, "日程 JSON 不是数组，拒绝写入");
        return ESP_ERR_INVALID_ARG;
    }

    Event* fresh = g_parse_buf;
    memset(fresh, 0, sizeof(Event) * kMaxEvents);
    int n = 0;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        if (n >= kMaxEvents) break;
        if (!cJSON_IsObject(item)) continue;

        Event& e = fresh[n];
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "id");
        const cJSON* date = cJSON_GetObjectItemCaseSensitive(item, "date");
        const cJSON* time = cJSON_GetObjectItemCaseSensitive(item, "time");
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(item, "title");
        const cJSON* loc = cJSON_GetObjectItemCaseSensitive(item, "location");
        const cJSON* note = cJSON_GetObjectItemCaseSensitive(item, "note");
        const cJSON* cat = cJSON_GetObjectItemCaseSensitive(item, "category");
        const cJSON* done = cJSON_GetObjectItemCaseSensitive(item, "done");

        if (!cJSON_IsString(date) || !cJSON_IsString(title)) continue;
        if (strlen(date->valuestring) != 10) continue;

        CopyStr(e.id, sizeof(e.id), cJSON_IsString(id) ? id->valuestring : "");
        if (e.id[0] == '\0') snprintf(e.id, sizeof(e.id), "auto-%d", n);
        CopyStr(e.date, sizeof(e.date), date->valuestring);
        CopyStr(e.time, sizeof(e.time), cJSON_IsString(time) ? time->valuestring : "");
        CopyStr(e.title, sizeof(e.title), title->valuestring);
        CopyStr(e.location, sizeof(e.location), cJSON_IsString(loc) ? loc->valuestring : "");
        CopyStr(e.note, sizeof(e.note), cJSON_IsString(note) ? note->valuestring : "");

        e.category = cJSON_IsString(cat) ? ParseCategory(cat->valuestring)
                                         : GuessFromTitle(e.title);
        e.done = cJSON_IsBool(done) ? cJSON_IsTrue(done) : false;
        ++n;
    }
    cJSON_Delete(root);

    memcpy(events_, fresh, sizeof(Event) * n);
    count_ = n;

    // 排序一次，后续所有查询都依赖这个顺序
    for (int i = 1; i < count_; ++i) {
        Event key = events_[i];
        int j = i - 1;
        while (j >= 0 && !Before(events_[j], key)) {
            events_[j + 1] = events_[j];
            --j;
        }
        events_[j + 1] = key;
    }

    version_ = new_version;
    // 注意：这里只更新内存内容，不写同步时刻。
    // 本地 Reload 也是走这条路，一旦在这里记时间，断电三天的旧数据
    // 上电就会被伪装成刚刚更新——诚实显示会当场失效。
    return persist ? Save() : ESP_OK;
}

esp_err_t EventStore::ReplaceAllEvents(const Event* src, int n) {
    if (!src || n < 0) return ESP_ERR_INVALID_ARG;
    if (n > kMaxEvents) n = kMaxEvents;

    // 先把上一轮的"已完成"标记读出来：服务器不知道用户在板子上勾过哪条，
    // 若每次同步都覆盖掉，勾过的待办会反复变回未完成。
    static bool prev_done[kMaxEvents];
    static char prev_id[kMaxEvents][24];
    const int prev_n = count_ > kMaxEvents ? kMaxEvents : count_;
    for (int j = 0; j < prev_n; ++j) {
        prev_done[j] = events_[j].done;
        snprintf(prev_id[j], sizeof(prev_id[j]), "%s", events_[j].id);
    }

    memcpy(events_, src, sizeof(Event) * static_cast<size_t>(n));
    count_ = n;

    for (int i = 0; i < count_; ++i) {
        for (int j = 0; j < prev_n; ++j) {
            if (prev_done[j] && strcmp(prev_id[j], events_[i].id) == 0) {
                events_[i].done = true;
                break;
            }
        }
    }

    // 排序一次，后续所有查询都依赖这个顺序
    for (int i = 1; i < count_; ++i) {
        const Event key = events_[i];
        int j = i - 1;
        while (j >= 0 && !Before(events_[j], key)) {
            events_[j + 1] = events_[j];
            --j;
        }
        events_[j + 1] = key;
    }

    // 版本号直接对 Event 数组做哈希。
    // 不走 ToJson：那会建一整棵 cJSON 树，HTTPS 拉取刚结束、堆碎片化时容易失败，
    // 而版本号本身只需要"内容变了就变"这一个性质。
    uint32_t h = 2166136261u;
    for (int i = 0; i < count_; ++i) {
        const Event& e = events_[i];
        const char* parts[] = {e.id, e.date, e.time, e.title, e.location, e.note};
        for (const char* s : parts) {
            for (const char* p = s; *p; ++p) {
                h ^= static_cast<uint8_t>(*p);
                h *= 16777619u;
            }
            h ^= 0xFFu;      // 字段分隔，避免 "ab"+"c" 与 "a"+"bc" 撞哈希
            h *= 16777619u;
        }
        h ^= static_cast<uint32_t>(e.category);
        h *= 16777619u;
        h ^= e.done ? 1u : 0u;
        h *= 16777619u;
    }
    version_ = (count_ == 0) ? 0 : h;

    // 只更新内存内容，不写同步时刻（由调用方 MarkSynced 显式记录）
    // Save 失败不算致命：内存里已经是新数据，屏幕能立刻反映出来，
    // 下次开机 Reload 会退回旧内容——但比"拉到了却完全看不到"要好。
    const esp_err_t serr = Save();
    if (serr != ESP_OK) {
        ESP_LOGW(kTag, "日程已更新到内存，但落盘失败；重启后会退回旧数据");
    }
    return serr;
}

uint32_t EventStore::LastSyncEpoch() const {
    return g_last_sync_epoch;
}

void EventStore::MarkSynced() {
    g_last_sync_epoch = static_cast<uint32_t>(time(nullptr));
}

esp_err_t EventStore::Save() {
    const int n = ToJson(g_json_buf, sizeof(g_json_buf));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(g_json_buf)) {
        ESP_LOGE(kTag, "序列化失败或超出缓冲 n=%d cap=%u count=%d", n,
                 (unsigned)sizeof(g_json_buf), count_);
        return ESP_FAIL;
    }

    // 先写临时文件，再原子改名
    FILE* f = fopen(kTempPath, "wb");
    if (!f) {
        ESP_LOGE(kTag, "无法创建临时文件 %s（ready=%d）", kTempPath, ready_ ? 1 : 0);
        return ESP_FAIL;
    }
    const size_t written = fwrite(g_json_buf, 1, n, f);
    fflush(f);
    fclose(f);

    if (written != static_cast<size_t>(n)) {
        ESP_LOGE(kTag, "写入不完整 %u/%d", (unsigned)written, n);
        remove(kTempPath);
        return ESP_FAIL;
    }

    // 直接覆盖写：SPIFFS 的 rename 在目标已存在/未存在两种情况下都不稳定，
    // 实测 rename(tmp, data) 一律返回失败。SPIFFS 本身是日志式结构，
    // 直接 fopen("wb") 重写同一文件不会产生 POSIX 那种"截断到一半留空文件"
    // 之外的风险，且比 rename 可靠得多。最坏情况是这次掉电丢这一份日程，
    // 下次开机 Reload 返回空表，再同步即可恢复。
    FILE* out = fopen(kDataPath, "wb");
    if (!out) {
        ESP_LOGE(kTag, "无法打开 %s", kDataPath);
        remove(kTempPath);
        return ESP_FAIL;
    }
    const size_t n2 = fwrite(g_json_buf, 1, n, out);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    remove(kTempPath);

    if (n2 != static_cast<size_t>(n)) {
        ESP_LOGE(kTag, "写入不完整 %u/%d", (unsigned)n2, n);
        return ESP_FAIL;
    }
    return ESP_OK;
}

int EventStore::ForDate(const char* date, Event* out, int max) const {
    if (!date || !out || max <= 0) return 0;
    int n = 0;
    for (int i = 0; i < count_ && n < max; ++i) {
        if (strcmp(events_[i].date, date) == 0) {
            out[n++] = events_[i];
        }
    }
    return n;
}

void EventStore::MonthFlags(int year, int month, uint8_t* day_flags) const {
    if (!day_flags) return;
    memset(day_flags, 0, 32);
    /* 年月先夹到合法范围。gcc 的 -Wformat-truncation 对 %04d/%02d 一律按 int
       最大宽度推断（年份负值或 5 位数时会超 8 字节），无法证明安全，故改用
       逐字段定宽写法：各字段都被夹到 4/2 位且中间有 '-' 分隔，不会截断。 */
    if (year < 1970 || year > 9999) return;
    if (month < 1 || month > 12) return;

    char prefix[8];
    prefix[0] = static_cast<char>('0' + (year / 1000) % 10);
    prefix[1] = static_cast<char>('0' + (year / 100) % 10);
    prefix[2] = static_cast<char>('0' + (year / 10) % 10);
    prefix[3] = static_cast<char>('0' + year % 10);
    prefix[4] = '-';
    prefix[5] = static_cast<char>('0' + (month / 10) % 10);
    prefix[6] = static_cast<char>('0' + month % 10);
    prefix[7] = '-';

    for (int i = 0; i < count_; ++i) {
        if (strncmp(events_[i].date, prefix, 7) != 0) continue;
        const int day = atoi(events_[i].date + 8);
        if (day >= 1 && day <= 31) {
            // 用分类占位：1=有开庭（红），2=有截止（黄），3=仅有普通（黑）
            uint8_t& flag = day_flags[day];
            uint8_t level = 3;
            if (events_[i].category == EventCategory::kHearing) level = 1;
            else if (events_[i].category == EventCategory::kDeadline) level = 2;
            if (flag == 0 || level < flag) flag = level;
        }
    }
}

esp_err_t EventStore::SetDone(const char* id, bool done) {
    if (!id) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < count_; ++i) {
        if (strcmp(events_[i].id, id) == 0) {
            if (events_[i].done == done) return ESP_OK;
            events_[i].done = done;
            const int n = ToJson(g_json_buf, sizeof(g_json_buf));
            if (n > 0) version_ = Fnv1a(g_json_buf, n);
            return Save();
        }
    }
    return ESP_ERR_NOT_FOUND;
}

int EventStore::ToJson(char* out, size_t out_size) const {
    if (!out || out_size == 0) return 0;

    // 手写序列化，不建 cJSON 树。
    // 建树在"刚拉完 HTTPS、堆已高度碎片化"时经常分配失败，
    // 导致日程明明拉到了却存不下去。这里只往 out 里追加字符。
    size_t o = 0;
    auto put = [&](const char* s) {
        while (*s && o + 1 < out_size) out[o++] = *s++;
    };
    auto put_escaped = [&](const char* s) {
        if (o + 1 < out_size) out[o++] = '"';
        for (const char* p = s; *p && o + 2 < out_size; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c == '"' || c == '\\') {
                if (o + 3 >= out_size) break;
                out[o++] = '\\';
                out[o++] = static_cast<char>(c);
            } else if (c == '\n') {
                if (o + 3 >= out_size) break;
                out[o++] = '\\';
                out[o++] = 'n';
            } else if (c < 0x20) {
                // 控制字符直接丢弃，避免破坏 JSON
            } else {
                out[o++] = static_cast<char>(c);
            }
        }
        if (o + 1 < out_size) out[o++] = '"';
    };

    put("[");
    for (int i = 0; i < count_; ++i) {
        const Event& e = events_[i];
        if (i) put(",");
        put("{\"id\":");
        put_escaped(e.id);
        put(",\"date\":");
        put_escaped(e.date);
        if (e.time[0]) {
            put(",\"time\":");
            put_escaped(e.time);
        }
        put(",\"title\":");
        put_escaped(e.title);
        if (e.location[0]) {
            put(",\"location\":");
            put_escaped(e.location);
        }
        if (e.note[0]) {
            put(",\"note\":");
            put_escaped(e.note);
        }
        put(",\"category\":");
        put_escaped(CategoryName(e.category));
        if (e.done) put(",\"done\":true");
        put("}");
    }
    put("]");
    out[o] = '\0';
    return static_cast<int>(o);
}

}  // namespace yan
