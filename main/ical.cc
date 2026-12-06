#include "ical.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <esp_log.h>

namespace yan {
namespace {

constexpr const char* kTag = "ical";

// 取两个指针之间的文本，去掉首尾空白，截断到 dst 容量
void CopyTrimmed(const char* b, const char* e, char* dst, size_t cap) {
    while (b < e && (*b == ' ' || *b == '\t')) ++b;
    while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) --e;
    size_t n = static_cast<size_t>(e - b);
    if (n >= cap) n = cap - 1;
    memcpy(dst, b, n);
    dst[n] = '\0';
}

// 把带反斜杠转义的文本还原：反斜杠逗号、反斜杠分号、反斜杠 n、双反斜杠
void UnescapeText(const char* src, char* dst, size_t cap) {
    size_t o = 0;
    for (const char* p = src; *p && o + 1 < cap; ++p) {
        if (*p == '\\' && p[1]) {
            ++p;
            switch (*p) {
                case 'n':
                case 'N': dst[o++] = ' '; break;   // 换行在单行里退化成空格
                case ',': dst[o++] = ','; break;
                case ';': dst[o++] = ';'; break;
                default:  dst[o++] = *p; break;
            }
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

int Digits(const char* s, int n) {
    int v = 0;
    for (int i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

}  // namespace

bool ParseIcalDateTime(const char* value, int64_t* epoch, bool* is_date_only) {
    if (!value || !epoch) return false;
    const size_t n = strlen(value);
    if (n < 8) return false;

    const int y = Digits(value, 4);
    const int mo = Digits(value + 4, 2);
    const int d = Digits(value + 6, 2);
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return false;

    int hh = 0;
    int mm = 0;
    int ss = 0;
    bool utc = false;
    bool date_only = true;

    if (n >= 13 && value[8] == 'T') {
        date_only = false;
        hh = Digits(value + 9, 2);
        mm = Digits(value + 11, 2);
        if (n >= 15) ss = Digits(value + 13, 2);
        if (hh < 0 || mm < 0) return false;
        if (ss < 0) ss = 0;
        if (n >= 16 && value[15] == 'Z') utc = true;
    } else if (n >= 15 && (value[8] == '_' || value[8] == 'T')) {
        // 极少数客户端写成 20261207T090000，已覆盖；其它形态一律当全天
        date_only = false;
    }

    struct tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = hh;
    t.tm_min = mm;
    t.tm_sec = ss;
    t.tm_isdst = 0;
    // mktime 按本进程时区（CST-8，Net::Init 里设的）解释
    time_t local = mktime(&t);
    if (local == static_cast<time_t>(-1)) return false;

    // 带 Z 的是 UTC，换算成本地
    if (utc) {
        struct tm utc_tm = {};
        utc_tm.tm_year = y - 1900;
        utc_tm.tm_mon = mo - 1;
        utc_tm.tm_mday = d;
        utc_tm.tm_hour = hh;
        utc_tm.tm_min = mm;
        utc_tm.tm_sec = ss;
        // timegm 在 newlib 未必有，这里用手算：UTC 秒 - 时区偏移
        const int months_days[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
        int64_t days = (y - 1970) * 365;
        for (int yy = 1970; yy < y; ++yy) {
            const bool leap = (yy % 4 == 0 && yy % 100 != 0) || (yy % 400 == 0);
            if (leap) ++days;
        }
        days += months_days[mo - 1];
        const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
        if (mo > 2 && leap) ++days;
        days += d - 1;
        int64_t secs = days * 86400 + hh * 3600 + mm * 60 + ss;
        // CST-8 -> 减 8 小时的相反数：UTC 时刻即 epoch，本地显示另加时区
        *epoch = secs;
    } else {
        // 浮动/本地时间（Radicale 返回的就是这种，没有 Z）。
        // mktime 按进程时区（CST-8）把"墙上时间"变成 epoch，返回值本身就是
        // 正确的 UTC 秒，不能再减时区——之前减了 8 小时，显示时又加回 8 小时，
        // 结果 09:30 的日程显示成 01:30。
        *epoch = static_cast<int64_t>(local);
    }

    if (is_date_only) *is_date_only = date_only;
    return true;
}
int ParseIcalEvents(const char* ical, size_t len, Event* out, int max,
                    int64_t now_epoch, int days_past, int days_ahead) {
    if (!ical || len == 0 || !out || max <= 0) return 0;

    const int64_t win_lo = now_epoch - static_cast<int64_t>(days_past) * 86400;
    const int64_t win_hi = now_epoch + static_cast<int64_t>(days_ahead) * 86400;

    int count = 0;
    bool in_event = false;

    // 逐行扫描：CRLF、LF 都认；行首空格/TAB 视为上一行的续行
    const char* p = ical;
    while (p < ical + len && count < max) {
        const char* eol = p;
        while (eol < ical + len && *eol != '\n') ++eol;
        size_t line_len = static_cast<size_t>(eol - p);
        if (line_len && p[line_len - 1] == '\r') --line_len;
        const char* line_end = p + line_len;

        if (line_len >= 11 && strncmp(p, "BEGIN:VEVENT", 11) == 0) {
            in_event = true;
            // 重置当前条目的字段
            Event& ev = out[count];
            memset(&ev, 0, sizeof(ev));
            ev.category = EventCategory::kGeneral;

            int64_t start_epoch = 0;
            bool date_only = false;
            bool has_start = false;
            char summary[96] = {};
            char location[64] = {};
            char note[128] = {};
            char uid[24] = {};

            ++p;
            // 读事件体直到 END:VEVENT
            while (p < ical + len) {
                const char* l = p;
                const char* ee = l;
                while (ee < ical + len && *ee != '\n') ++ee;
                size_t ll = static_cast<size_t>(ee - l);
                if (ll && l[ll - 1] == '\r') --ll;
                const char* le = l + ll;
                if (ll >= 9 && strncmp(l, "END:VEVENT", 9) == 0) {
                    p = ee + (ee < ical + len ? 1 : 0);
                    break;
                }
                // 续行（以空格或 TAB 开头）属于上一条属性。
                // 完整拼接代价高，这里直接跳过：SUMMARY/LOCATION 通常不折行，
                // 折行的多半是 DESCRIPTION（备注），跳过不影响标题与时间。
                if (ll > 0 && (l[0] == ' ' || l[0] == '\t')) {
                    p = ee + (ee < ical + len ? 1 : 0);
                    continue;
                }
                // 找属性名结束位置（第一个 ';' 或 ':'），再到 ':' 之后取值。
                // Radicale 输出形如 DTSTART;TZID=Asia/Shanghai:20261202T150000，
                // 直接把第一个 ':' 当分隔会把 TZID=Asia/Shanghai 也吃进值里。
                const char* name_end = l;
                while (name_end < le && *name_end != ';' && *name_end != ':') ++name_end;
                const char* colon = name_end;
                while (colon < le && *colon != ':') ++colon;
                if (colon < le) {
                    const size_t name_len = static_cast<size_t>(name_end - l);
                    const char* v = colon + 1;
                    const size_t vlen = static_cast<size_t>(le - v);
                    if (name_len >= 7 && strncmp(l, "DTSTART", 7) == 0) {
                        has_start = ParseIcalDateTime(v, &start_epoch, &date_only);
                    } else if (name_len >= 7 && strncmp(l, "SUMMARY", 7) == 0) {
                        UnescapeText(v, summary, sizeof(summary));
                    } else if (name_len >= 8 && strncmp(l, "LOCATION", 8) == 0) {
                        UnescapeText(v, location, sizeof(location));
                    } else if (name_len >= 11 && strncmp(l, "DESCRIPTION", 11) == 0) {
                        UnescapeText(v, note, sizeof(note));
                    } else if (name_len >= 3 && strncmp(l, "UID", 3) == 0) {
                        size_t c = vlen < sizeof(uid) - 1 ? vlen : sizeof(uid) - 1;
                        memcpy(uid, v, c);
                        uid[c] = '\0';
                    }
                }
                p = ee + (ee < ical + len ? 1 : 0);
            }

            if (has_start && start_epoch >= win_lo && start_epoch <= win_hi) {
                // 转成本地日期/时间字符串。
                const time_t local = static_cast<time_t>(start_epoch + 8 * 3600);
                struct tm lt = {};
                gmtime_r(&local, &lt);
                // 手拼定宽字段：gcc 对 %04d/%02d 一律按 int 最大宽度推断，
                // 会误报截断；这里每个字段都夹到 4/2 位，编译期即可证不截断。
                int ly = lt.tm_year + 1900;
                if (ly < 1900 || ly > 9999) ly = 1970;
                const int lmo = (lt.tm_mon >= 0 && lt.tm_mon < 12) ? lt.tm_mon + 1 : 1;
                const int ld = (lt.tm_mday >= 1 && lt.tm_mday <= 31) ? lt.tm_mday : 1;
                ev.date[0] = static_cast<char>('0' + (ly / 1000) % 10);
                ev.date[1] = static_cast<char>('0' + (ly / 100) % 10);
                ev.date[2] = static_cast<char>('0' + (ly / 10) % 10);
                ev.date[3] = static_cast<char>('0' + ly % 10);
                ev.date[4] = '-';
                ev.date[5] = static_cast<char>('0' + lmo / 10);
                ev.date[6] = static_cast<char>('0' + lmo % 10);
                ev.date[7] = '-';
                ev.date[8] = static_cast<char>('0' + ld / 10);
                ev.date[9] = static_cast<char>('0' + ld % 10);
                ev.date[10] = '\0';
                if (date_only) {
                    ev.time[0] = '\0';
                } else {
                    const int lh = (lt.tm_hour >= 0 && lt.tm_hour < 24) ? lt.tm_hour : 0;
                    const int lmin = (lt.tm_min >= 0 && lt.tm_min < 60) ? lt.tm_min : 0;
                    ev.time[0] = static_cast<char>('0' + lh / 10);
                    ev.time[1] = static_cast<char>('0' + lh % 10);
                    ev.time[2] = ':';
                    ev.time[3] = static_cast<char>('0' + lmin / 10);
                    ev.time[4] = static_cast<char>('0' + lmin % 10);
                    ev.time[5] = '\0';
                }
                snprintf(ev.title, sizeof(ev.title), "%s", summary);
                snprintf(ev.location, sizeof(ev.location), "%s", location);
                snprintf(ev.note, sizeof(ev.note), "%s", note);
                // id 优先用 UID，没有就用日期时间拼
                if (uid[0]) {
                    snprintf(ev.id, sizeof(ev.id), "%s", uid);
                } else {
                    snprintf(ev.id, sizeof(ev.id), "%s%s", ev.date, ev.time);
                }
                // 类别：标题里带"开庭"的算开庭，"截止/期限"算截止
                if (strstr(ev.title, "开庭") || strstr(ev.title, "庭审")) {
                    ev.category = EventCategory::kHearing;
                } else if (strstr(ev.title, "截止") || strstr(ev.title, "期限")) {
                    ev.category = EventCategory::kDeadline;
                } else if (strstr(ev.title, "会议") || strstr(ev.title, "会见")) {
                    ev.category = EventCategory::kMeeting;
                }
                ++count;
            }
            in_event = false;
            continue;
        }
        (void)in_event;
        p = eol + (eol < ical + len ? 1 : 0);
    }

    ESP_LOGW(kTag, "解析出 %d 条（窗口 %lld..%lld）", count,
             (long long)win_lo, (long long)win_hi);
    return count;
}

}  // namespace yan
