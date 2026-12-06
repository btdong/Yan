#include "ui.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_log.h>

#include "epd.h"
#include "power.h"
#include "rtc.h"
#include "theme.h"

namespace yan {

// 字体对象定义在 font_16.cc / font_24.cc 里。
// 注意必须声明在 namespace yan 这一层：放进匿名 namespace 会变成
// yan::(anonymous)::font_16，链接时找不到定义。
extern const Font font_16;
extern const Font font_24;
extern const Font font_12;

namespace {

constexpr const char* kTag = "ui";

const Font* kBody = &font_16;
// 24px 字库的 glyph_dsc 与 glyph_bitmap 顺序不自洽，先用 16px 顶替标题。
constexpr bool kUseLargeTitle = false;
const Font* kTitle = kUseLargeTitle ? &font_24 : &font_16;
// 12px：由 16px 位图按 3/4 降采样生成，只用于月历格子里的短文本。
const Font* kSmall = &font_12;

const char* kWeekdaysShort[] = {"日", "一", "二", "三", "四", "五", "六"};

// ---- 视图状态的 RTC 保留副本 ----
// 复位会清空普通 RAM，而电子纸上的画面不会消失。
// 不把"停在哪一天、哪个视图"存进 RTC 慢速内存，状态就和屏幕对不上了，
// 所谓"息屏就是息屏前那一帧"也就不成立了。
struct PersistState {
    uint32_t magic;
    uint8_t mode;
    int16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t selected;
    uint8_t detail_index;
    uint8_t sleeping;
};
constexpr uint32_t kPersistMagic = 0x59414E31u;   // "YAN1"
RTC_DATA_ATTR PersistState g_persist = {};

// 数据新鲜度：决定角标的颜色，也就决定"这段内容可不可信"
enum class Freshness { kNever, kFresh, kStale, kOld };

Freshness FreshnessOf(uint32_t last, uint32_t now) {
    if (last == 0) return Freshness::kNever;
    const uint32_t age = (now > last) ? (now - last) : 0;
    if (age <= 2u * 3600u) return Freshness::kFresh;
    if (age <= 24u * 3600u) return Freshness::kStale;
    return Freshness::kOld;
}

Color2 FreshnessColor(Freshness f) {
    switch (f) {
        case Freshness::kNever: return kRed;
        case Freshness::kStale: return kYellow;
        case Freshness::kOld:   return kRed;
        default:                return kBlack;
    }
}

// "13:22 更新" / "昨天 21:40 更新" / "12-04 更新" / "未同步"
void FormatSyncTime(uint32_t last, uint32_t now, char* out, size_t n) {
    if (last == 0) {
        snprintf(out, n, "未同步");
        return;
    }
    struct tm t1 = {};
    time_t lt = static_cast<time_t>(last);
    localtime_r(&lt, &t1);

    // 一律带日期：光看 "17:51 更新" 分不清是今天还是昨天的同一时刻。
    // 当年内不重复写年份，跨年才补，给状态栏省出字宽。
    struct tm t0 = {};
    time_t nt = static_cast<time_t>(now);
    localtime_r(&nt, &t0);
    const int month = t1.tm_mon + 1;
    const int day = t1.tm_mday;
    const int hour = t1.tm_hour;
    const int minute = t1.tm_min;
    if (t1.tm_year != t0.tm_year) {
        snprintf(out, n, "%04d-%02d-%02d %02d:%02d",
                 t1.tm_year + 1900, month, day, hour, minute);
    } else {
        snprintf(out, n, "%02d-%02d %02d:%02d", month, day, hour, minute);
    }
}

int DaysIn(int year, int month) {
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 30;
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        return leap ? 29 : 28;
    }
    return kDays[month - 1];
}

// 0=周日 … 6=周六
int WeekdayOf(int year, int month, int day) {
    struct tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_isdst = 0;
    mktime(&t);
    return t.tm_wday;
}

// 周一为一周第一列
int ColumnOf(int year, int month, int day) {
    return (WeekdayOf(year, month, day) + 6) % 7;
}

Color2 CategoryColor(EventCategory c) {
    switch (c) {
        case EventCategory::kHearing:  return kRed;
        case EventCategory::kDeadline: return kYellow;
        case EventCategory::kMeeting:  return kBlack;
        default:                       return kBlack;
    }
}


}  // namespace

Ui& Ui::Instance() {
    static Ui ui;
    return ui;
}

void Ui::MarkDirty() {
    dirty_ = true;
    // 数据可能已经被 HTTP 推送或后台同步换掉。只置脏不清缓存的话，
    // 同一天重绘会直接返回 day_cache_ 里的旧数据，屏上永远看不到新日程。
    day_cache_key_[0] = '\0';
}

esp_err_t Ui::Init() {
    // 复位后要回到离开时的位置；只有冷启动（RTC 内存里没有有效标记）
    // 才停在今天。这一步是"息屏画面 = 息屏前那一帧"的前提。
    cold_boot_ = RestorePersist();

    // RTC 的 VL 位：掉过电说明走时不可信。
    // 这时屏幕上的"13:22 更新"会变成谎话，必须在状态栏如实说明。
    clock_valid_ = !Rtc::Instance().LostPower();

    // 只有冷启动才必须重画（屏上可能还是雪花）。
    // 复位后屏上留着上一帧，保持不动才连续。
    dirty_ = cold_boot_;
    return ESP_OK;
}

void Ui::SavePersist() {
    g_persist.magic = kPersistMagic;
    g_persist.mode = static_cast<uint8_t>(mode_);
    g_persist.year = static_cast<int16_t>(year_);
    g_persist.month = static_cast<uint8_t>(month_);
    g_persist.day = static_cast<uint8_t>(day_);
    g_persist.selected = static_cast<uint8_t>(selected_ < 0 ? 0 : (selected_ > 255 ? 255 : selected_));
    g_persist.detail_index = static_cast<uint8_t>(detail_index_ < 0 ? 0 : (detail_index_ > 255 ? 255 : detail_index_));
    g_persist.sleeping = sleeping_ ? 1 : 0;
}

bool Ui::RestorePersist() {
    if (g_persist.magic != kPersistMagic) {
        SyncToday();
        SavePersist();
        return true;
    }

    const int m = g_persist.mode;
    if (m < 0 || m > static_cast<int>(ViewMode::kDetail)) {
        SyncToday();
        SavePersist();
        return true;
    }

    // 日历字段先校验再采用，避免 RTC 内存被噪声污染后显示不存在的日期
    if (g_persist.month < 1 || g_persist.month > 12 ||
        g_persist.year < 2020 || g_persist.year > 2099 ||
        g_persist.day < 1 || g_persist.day > DaysIn(g_persist.year, g_persist.month)) {
        SyncToday();
        SavePersist();
        return true;
    }

    mode_ = static_cast<ViewMode>(m);
    year_ = g_persist.year;
    month_ = g_persist.month;
    day_ = g_persist.day;
    selected_ = g_persist.selected;
    detail_index_ = g_persist.detail_index;
    sleeping_ = g_persist.sleeping != 0;
    return false;
}

void Ui::SetSleeping(bool on) {
    if (sleeping_ == on) return;
    sleeping_ = on;
    // 角标已取消，进出息屏都没有视觉变化，不能因此刷整屏——
    // 四色全刷十几秒且伤面板，刷一帧和上一帧像素完全相同的画面是纯浪费。
    // 但视图状态必须同步进 RTC：复位后普通 RAM 清空，屏上的画面还在，
    // 两者必须对齐。
    SavePersist();
}

void Ui::SyncToday() {
    struct tm now = {};
    bool got = false;
    // PCF8563 是走时真相源；读不到才退回内部 RTC 域（复位期间也能保持）
    if (Rtc::Instance().ReadTime(now)) {
        got = true;
    } else {
        const time_t t = time(nullptr);
        localtime_r(&t, &now);
        got = (t > 1600000000);   // 2020-09 之前说明 RTC 从未校准过
    }
    // RTC 掉电后寄存器读出来是 2000-01-01 或 1970，这种"时间"不能拿去排月历：
    // 显示一个错年份比显示"未校准"更有害。
    if (!got || now.tm_year + 1900 < 2020) {
        clock_valid_ = false;
    }
    year_ = now.tm_year + 1900;
    month_ = now.tm_mon + 1;
    day_ = now.tm_mday;
    // 年月必须落在可显示范围，否则月历网格会算出负的行列
    if (year_ < 2020 || year_ > 2099) { year_ = 2026; month_ = 1; day_ = 1; }
}

void Ui::GoToToday() {
    SyncToday();
    selected_ = 0;
    dirty_ = true;
}

void Ui::GoToDate(int year, int month, int day) {
    year_ = year;
    month_ = month;
    day_ = day;
    selected_ = 0;
    dirty_ = true;
}

void Ui::SetModeByName(const char* name) {
    if (!name) return;
    if (strcmp(name, "day") == 0) mode_ = ViewMode::kDay;
    else if (strcmp(name, "month") == 0) mode_ = ViewMode::kMonth;
    else if (strcmp(name, "detail") == 0) mode_ = ViewMode::kDetail;
    else if (strcmp(name, "aod") == 0) {
        // 兼容旧接口：aod 不再是独立视图，只是"加个息屏角标"
        SetSleeping(true);
        return;
    } else {
        return;
    }
    dirty_ = true;
}

int Ui::LoadDayEvents() {
    char key[11];
    snprintf(key, sizeof(key), "%04d-%02d-%02d", year_, month_, day_);
    if (strcmp(key, day_cache_key_) == 0) return day_count_;

    day_count_ = EventStore::Instance().ForDate(key, day_cache_, 16);
    strncpy(day_cache_key_, key, sizeof(day_cache_key_) - 1);
    day_cache_key_[sizeof(day_cache_key_) - 1] = '\0';
    if (selected_ >= day_count_) selected_ = day_count_ > 0 ? day_count_ - 1 : 0;
    return day_count_;
}

void Ui::Render() {
    Canvas c(Epd::Instance().Frame());
    c.Clear(kWhite);

    // 息屏不是一种视图——页面照旧，只在状态栏多一个角标。
    // 这样画面是连续的，不会在用户离开时突然变成另一套布局。
    switch (mode_) {
        case ViewMode::kDay:    RenderDay(c);    break;
        case ViewMode::kMonth:  RenderMonth(c);  break;
        case ViewMode::kDetail: RenderDetail(c); break;
    }
}

bool Ui::FlushIfDirty() {
    if (!dirty_) return false;
    Render();
    // 只有真正刷成功才清脏标记。之前无论成败都清 dirty_，
    // 一次超时/丢数据之后画面就永远停在半截，主循环也不会再重试。
    const esp_err_t err = Epd::Instance().Flush();
    if (err != ESP_OK) {
        ESP_LOGW("ui", "刷屏失败（%s），保留脏标记稍后重试", esp_err_to_name(err));
        return false;
    }
    dirty_ = false;
    // 屏幕上的这一帧就是当前状态，同步写进 RTC 内存
    SavePersist();
    return true;
}

void Ui::RenderStatusBar(Canvas& c) {
    // 底部分隔线
    c.HLine(0, Theme::kStatusBarY + Theme::kStatusBarH - 1, c.width(), kBlack);

    const int y = Theme::kStatusBarY + 2;

    // 左：电量
    char left[32];
    const Power& p = Power::Instance();
    if (p.Charging()) {
        snprintf(left, sizeof(left), "充电 %d%%", p.BatteryPercent());
    } else {
        snprintf(left, sizeof(left), "%d%%", p.BatteryPercent());
    }
    DrawText(c, 8, y, left, kBody, kBlack);

    // 右：数据新鲜度。
    // 墨水屏的内容随时可能是几小时前的，"这屏数据是什么时候的"必须写在脸上，
    // 否则它就是在假装自己是实时的。颜色也参与表达：黄=偏旧，红=过期或从未同步。
    const uint32_t now = static_cast<uint32_t>(time(nullptr));
    const uint32_t last = EventStore::Instance().LastSyncEpoch();
    const Freshness fresh = FreshnessOf(last, now);

    char timebuf[32];
    if (!clock_valid_) {
        // 时钟本身不可信时，说"几分钟前"毫无意义
        snprintf(timebuf, sizeof(timebuf), "时间未校准");
    } else {
        FormatSyncTime(last, now, timebuf, sizeof(timebuf));
    }
    const Color2 color = clock_valid_ ? FreshnessColor(fresh) : kRed;

    // 熄屏时不再附加"· 息屏"角标：屏上保留的就是离开前那一帧，
    // 加字反而破坏了"息屏画面 = 息屏前那一帧"这个约定。
    char right[64];
    snprintf(right, sizeof(right), "%s", timebuf);

    const int w = MeasureText(right, kBody);
    const int x = c.width() - w - 8;

    DrawText(c, x, y, right, kBody, color);
}

void Ui::RenderEmptyState(Canvas& c, const char* line1, const char* line2) {
    const int w1 = MeasureText(line1, kBody);
    DrawText(c, (c.width() - w1) / 2, 130, line1, kBody, kBlack);
    if (line2 && line2[0]) {
        const int w2 = MeasureText(line2, kBody);
        DrawText(c, (c.width() - w2) / 2, 160, line2, kBody, kYellow);
    }
}

void Ui::RenderEventCard(Canvas& c, int x, int y, int w, int h, const struct Event& e,
                         bool selected) {
    if (selected) {
        // 四色屏上"反白"的正确表达是黑底白字。
        // 不能画完黑底再 InvertRect——那会把黑底翻成白底，
        // 而文字颜色仍是 white，结果是白底白字，什么都看不见。
        c.RoundRect(x, y, w, h, 4, kBlack);
    } else {
        c.RoundRectOutline(x, y, w, h, 4, kBlack, 1);
    }

    // 左侧语义色条：开庭红、截止黄、其余黑
    const Color2 bar = CategoryColor(e.category);
    if (selected) {
        // 反白后色条也要保持可辨：黑底上画红/黄仍然是红/黄，黑条则改画白
        const Color2 on_black = (bar == kBlack) ? kWhite : bar;
        c.FillRect(x + 1, y + 4, 4, h - 8, on_black);
    } else {
        c.FillRect(x + 1, y + 4, 4, h - 8, bar);
    }

    const Color2 fg = selected ? kWhite : kBlack;

    // 时间（全天事件显示"全天"）
    char timebuf[8];
    if (e.time[0]) {
        snprintf(timebuf, sizeof(timebuf), "%s", e.time);
    } else {
        snprintf(timebuf, sizeof(timebuf), "全天");
    }
    DrawText(c, x + 12, y + 6, timebuf, kBody, selected ? kWhite : (e.done ? kBlack : kBlack));

    // 完成项加删除线，视觉上退后
    if (e.done) {
        const int tw = MeasureText(timebuf, kBody);
        c.HLine(x + 12, y + 15, tw, fg);
    }

    // 标题：与时间同一行，右侧留 8px
    const int title_x = x + 62;
    DrawTextEllipsized(c, title_x, y + 6, e.title, kBody, fg, x + w - title_x - 8);

    // 地点放第二行，没有就不画
    if (e.location[0]) {
        char loc[72];
        snprintf(loc, sizeof(loc), "%s", e.location);
        DrawTextEllipsized(c, title_x, y + 26, loc, kBody, selected ? kWhite : kBlack,
                           x + w - title_x - 8);
    }
}

void Ui::RenderDay(Canvas& c) {
    RenderStatusBar(c);

    const int top = Theme::kStatusBarH + 4;
    char title[32];
    snprintf(title, sizeof(title), "%d月%d日 周%s", month_, day_, kWeekdaysShort[WeekdayOf(year_, month_, day_)]);
    DrawText(c, 10, top, title, kTitle, kBlack);

    c.HLine(6, top + 30, c.width() - 12, kBlack);

    const int n = LoadDayEvents();
    if (n == 0) {
        RenderEmptyState(c, "当日无日程", "上下键翻日 · 确认键进月历");
        return;
    }

    const int list_top = top + 36;
    const int card_h = 48;
    const int card_gap = 4;
    const int max_visible = (c.height() - list_top - 22) / (card_h + card_gap);

    // 让选中项始终可见：列表窗口跟随选择滚动
    int first = 0;
    if (selected_ >= max_visible) first = selected_ - max_visible + 1;

    for (int i = 0; i < max_visible && first + i < n; ++i) {
        const int idx = first + i;
        const int y = list_top + i * (card_h + card_gap);
        RenderEventCard(c, 8, y, c.width() - 16, card_h, day_cache_[idx], idx == selected_);
    }

    // 底部提示
    char hint[64];
    snprintf(hint, sizeof(hint), "%d 项 · 确认看详情 · 长按进月历", n);
    DrawText(c, 10, c.height() - 20, hint, kBody, kBlack);
}

// ============================================================
// 月历
// ============================================================
//
// 版面（400x300，从上到下）：
//   y  0.. 25  状态栏
//   y 26.. 55  标题：年/月，左右各一个翻月箭头
//   y 56.. 77  星期表头（周六、周日红字）
//   y 78..279  日期网格：6 行 x 7 列，每格 54x33
//   y280..299  底部统计 + 操作提示
//
// 每格布局（54x33）：
//   左侧 x+5      日号（16px）
//   右侧 x+54-13  当天日程条数（16px），没有就不画
//   选中：黑色实心圆角块，日号与条数反白
//   今天：黑色描边圆角框
//   周末：日号用红色

namespace {

constexpr int kMonthGridX = 8;
constexpr int kMonthCellW = 54;
constexpr int kMonthCellH = 30;
constexpr int kMonthGridTop = 60;
constexpr int kMonthTitleTop = 28;
constexpr int kMonthWeekHeaderTop = 44;
constexpr int kMonthFooterTop = 244;

// 显示用的日号与条数都从格子左上角开始。
// DrawText 的 y 是"行顶"，字形在行盒内垂直居中，即 y + (line_height - box_h)/2 - ofs_y。
// font_16 行高 18，15 高的数字 ofs_y=-2，于是字形落在 y+6..y+20；
// 取 DY=3 让它在 30 高的格子里上下各留 6 / 9 像素。
constexpr int kDayNumDX = 5;
constexpr int kDayNumDY = 3;
constexpr int kCountDX = 38;   // 条数文字左边界（距格子左边）
constexpr int kCountDY = 3;

}  // namespace

int Ui::EventsOnDay(int year, int month, int day) const {
    const auto& store = EventStore::Instance();
    char date[11];
    snprintf(date, sizeof(date), "%04d-%02d-%02d", year, month, day);
    int n = 0;
    const Event* all = store.All();
    const int count = store.Count();
    for (int i = 0; i < count; ++i) {
        if (strcmp(all[i].date, date) == 0) ++n;
    }
    return n;
}

void Ui::MonthSummary(int year, int month, int& total, int& hearings) const {
    total = 0;
    hearings = 0;
    char prefix[8];
    snprintf(prefix, sizeof(prefix), "%04d-%02d", year, month);
    const auto& store = EventStore::Instance();
    const Event* all = store.All();
    const int count = store.Count();
    for (int i = 0; i < count; ++i) {
        if (strncmp(all[i].date, prefix, 7) != 0) continue;
        ++total;
        if (all[i].category == EventCategory::kHearing) ++hearings;
    }
}

void Ui::MonthMoveDays(int delta) {
    struct tm d = {};
    d.tm_year = year_ - 1900;
    d.tm_mon = month_ - 1;
    d.tm_mday = day_ + delta;
    mktime(&d);
    year_ = d.tm_year + 1900;
    month_ = d.tm_mon + 1;
    day_ = d.tm_mday;
    day_cache_key_[0] = '\0';
}

void Ui::RenderMonthHeader(Canvas& c, int y) {
    char title[24];
    snprintf(title, sizeof(title), "%d年%d月", year_, month_);
    const int tw = MeasureText(title, kTitle);
    // 标题居中
    const int tx = (c.width() - tw) / 2;
    DrawText(c, tx, y, title, kTitle, kBlack);

    // 左右箭头提示可以翻月：用 16px 的 < > 字形
    const int arrow_y = y + (kTitle->line_height - kBody->line_height) / 2;
    DrawText(c, 10, arrow_y, "<", kBody, kBlack);
    DrawText(c, c.width() - 16, arrow_y, ">", kBody, kBlack);

    // 标题下的分隔线
    c.HLine(6, y + kTitle->line_height, c.width() - 12, kBlack);
}

void Ui::RenderMonthGrid(Canvas& c, int y) {
    // 星期表头：周一起始，表头与网格列一一对应
    static const char* kColNames[7] = {"一", "二", "三", "四", "五", "六", "日"};
    for (int i = 0; i < 7; ++i) {
        const int x = kMonthGridX + i * kMonthCellW;
        const int w = MeasureText(kColNames[i], kSmall);
        const Color2 col = (i >= 5) ? kRed : kBlack;
        DrawText(c, x + (kMonthCellW - w) / 2, kMonthWeekHeaderTop, kColNames[i], kSmall, col);
    }

    const int days = DaysIn(year_, month_);
    const int lead = ColumnOf(year_, month_, 1);   // 1 号的列号（周一起）

    struct tm now = {};
    const time_t t = time(nullptr);
    localtime_r(&t, &now);
    const bool same_month = (now.tm_year + 1900 == year_) && (now.tm_mon + 1 == month_);

    const Event* all = EventStore::Instance().All();
    const int total = EventStore::Instance().Count();

    for (int d = 1; d <= days; ++d) {
        const int pos = lead + d - 1;
        const int col = pos % 7;
        const int row = pos / 7;
        const int cx = kMonthGridX + col * kMonthCellW;
        const int cy = y + row * kMonthCellH;
        if (cy + kMonthCellH > kMonthFooterTop) break;

        const bool is_today = same_month && (now.tm_mday == d);
        const bool is_selected = (d == day_);
        const bool is_weekend = (col >= 5);

        // 先画底，再画字（字必须在底色之上）
        if (is_selected) {
            c.RoundRect(cx + 1, cy + 1, kMonthCellW - 2, kMonthCellH - 2, 3, kBlack);
        } else if (is_today) {
            c.RoundRectOutline(cx + 1, cy + 1, kMonthCellW - 2, kMonthCellH - 2, 3, kBlack, 1);
        }

        // ---- 第一行：日号 + 时间（12px）----
        // 格子只有 54px 宽，"0930 开庭" 加起来 54px 会顶到分隔线上，
        // 所以拆成两行：第一行「6 0930」，第二行「开庭+2」。
        char head[16] = {};
        size_t hlen = 0;
        head[hlen++] = static_cast<char>('0' + (d / 10) % 10);
        if (d >= 10) {
            head[0] = static_cast<char>('0' + (d / 10) % 10);
            head[1] = static_cast<char>('0' + d % 10);
            hlen = 2;
        } else {
            head[0] = static_cast<char>('0' + d);
            hlen = 1;
        }
        head[hlen] = '\0';

        Color2 num_col = kBlack;
        if (is_selected) num_col = kWhite;
        else if (is_weekend) num_col = kRed;
        DrawText(c, cx + 3, cy + 2, head, kSmall, num_col);

        // 日号右边补时间（HHMM，24px 宽）：先查当天第一条的时间
        {
            char date_key0[11];
            date_key0[0] = static_cast<char>('0' + (year_ / 1000) % 10);
            date_key0[1] = static_cast<char>('0' + (year_ / 100) % 10);
            date_key0[2] = static_cast<char>('0' + (year_ / 10) % 10);
            date_key0[3] = static_cast<char>('0' + year_ % 10);
            date_key0[4] = '-';
            date_key0[5] = static_cast<char>('0' + (month_ / 10) % 10);
            date_key0[6] = static_cast<char>('0' + month_ % 10);
            date_key0[7] = '-';
            date_key0[8] = static_cast<char>('0' + (d / 10) % 10);
            date_key0[9] = static_cast<char>('0' + d % 10);
            date_key0[10] = '\0';
            const Event* earliest = nullptr;
            for (int i = 0; i < total; ++i) {
                if (strcmp(all[i].date, date_key0) != 0) continue;
                if (!earliest) { earliest = &all[i]; continue; }
                if (earliest->time[0] == '\0' && all[i].time[0]) { earliest = &all[i]; continue; }
                if (all[i].time[0] && earliest->time[0] && strcmp(all[i].time, earliest->time) < 0) {
                    earliest = &all[i];
                }
            }
            if (earliest && earliest->time[0] && is_selected == false) {
                char tb[8];
                tb[0] = earliest->time[0];
                tb[1] = earliest->time[1];
                tb[2] = earliest->time[3];
                tb[3] = earliest->time[4];
                tb[4] = '\0';
                DrawText(c, cx + kMonthCellW - 26, cy + 2, tb, kSmall, kBlack);
            }
        }

        // ---- 第二行：当天第一条日程的「类型 + 剩余条数」----
        // 日期键手拼，避开 %02d 的截断告警
        char date_key[11];
        date_key[0] = static_cast<char>('0' + (year_ / 1000) % 10);
        date_key[1] = static_cast<char>('0' + (year_ / 100) % 10);
        date_key[2] = static_cast<char>('0' + (year_ / 10) % 10);
        date_key[3] = static_cast<char>('0' + year_ % 10);
        date_key[4] = '-';
        date_key[5] = static_cast<char>('0' + (month_ / 10) % 10);
        date_key[6] = static_cast<char>('0' + month_ % 10);
        date_key[7] = '-';
        date_key[8] = static_cast<char>('0' + (d / 10) % 10);
        date_key[9] = static_cast<char>('0' + d % 10);
        date_key[10] = '\0';
        int matched = 0;
        const Event* first = nullptr;
        for (int i = 0; i < total; ++i) {
            if (strcmp(all[i].date, date_key) != 0) continue;
            if (!first || (!all[i].time[0] && first->time[0])) first = &all[i];
            ++matched;
        }
        if (matched > 0 && first) {
            // 第二行：类型两字 + 剩余条数（"开庭+2" 宽 36px，稳在 49px 格宽内）
            char line[16] = {};
            size_t l = 0;
            const char* tp = first->title;
            int take = 0;
            while (*tp && take < 2) {
                const unsigned char c0 = static_cast<unsigned char>(*tp);
                size_t clen = 1;
                if ((c0 & 0x80) == 0x00)      clen = 1;
                else if ((c0 & 0xE0) == 0xC0) clen = 2;
                else if ((c0 & 0xF0) == 0xE0) clen = 3;
                else if ((c0 & 0xF8) == 0xF0) clen = 4;
                for (size_t k = 1; k < clen; ++k) {
                    if (tp[k] == '\0') { clen = k; break; }
                }
                if (l + clen + 3 >= sizeof(line)) break;
                memcpy(line + l, tp, clen);
                l += clen;
                line[l] = '\0';
                tp += clen;
                ++take;
            }
            if (matched > 1 && l + 3 < sizeof(line)) {
                const int more = (matched - 1) > 9 ? 9 : (matched - 1);
                line[l++] = '+';
                line[l++] = static_cast<char>('0' + more);
                line[l] = '\0';
            }
            const Color2 txt_col = is_selected ? kWhite : kBlack;
            DrawText(c, cx + 3, cy + 15, line, kSmall, txt_col);
        }
    }

    // 列分隔线最后画：格子里的日程文字常顶到右边缘，相邻两格的文字
    // 不切开会连成一片（"开庭0930" 看起来像一格）。点状竖线，视觉上够用又不抢眼。
    const int sep_top = kMonthGridTop;
    const int sep_bottom = kMonthFooterTop - 24;
    for (int i = 1; i < 7; ++i) {
        const int sx = kMonthGridX + i * kMonthCellW - 1;
        for (int yy = sep_top; yy < sep_bottom; yy += 3) {
            c.Pixel(sx, yy, kBlack);
        }
    }
}

void Ui::RenderMonthFooter(Canvas& c, int y) {
    int total = 0;
    int hearings = 0;
    MonthSummary(year_, month_, total, hearings);

    // 左侧统计。两种键位提示合计会超宽，所以提示只留最关键的一句。
    char left[40];
    if (total == 0) {
        snprintf(left, sizeof(left), "本月无日程");
    } else {
        snprintf(left, sizeof(left), "%d条 开庭%d", total, hearings);
    }
    DrawText(c, 8, y, left, kBody, kBlack);

    // 右侧提示：短到不会和左边撞上（16px 汉字宽 16，8 字 = 128px）
    const char* hint = "长按上下翻月";
    const int hw = MeasureText(hint, kBody);
    const int lw = MeasureText(left, kBody);
    const int hx = c.width() - 8 - hw;
    if (hx > 8 + lw + 6) {          // 放得下才画，避免两段文字叠在一起
        DrawText(c, hx, y, hint, kBody, kBlack);
    }
}

void Ui::RenderMonth(Canvas& c) {
    RenderStatusBar(c);
    RenderMonthHeader(c, kMonthTitleTop);
    RenderMonthGrid(c, kMonthGridTop);
    RenderMonthFooter(c, kMonthFooterTop);
}

void Ui::RenderDetail(Canvas& c) {
    RenderStatusBar(c);

    const int n = LoadDayEvents();
    if (n == 0) {
        RenderEmptyState(c, "没有可显示的日程", "");
        return;
    }
    if (detail_index_ >= n) detail_index_ = 0;
    const Event& e = day_cache_[detail_index_];

    int y = Theme::kStatusBarH + 6;

    // 标题最多两行，24px
    char lines[2][96];
    const int ln = WrapText(e.title, kTitle, c.width() - 20, lines, 2);
    for (int i = 0; i < ln; ++i) {
        DrawText(c, 10, y, lines[i], kTitle, kBlack);
        y += kTitle->line_height + 2;
    }

    y += 4;
    c.HLine(8, y, c.width() - 16, kBlack);
    y += 8;

    // 时间 + 地点
    char meta[96];
    if (e.time[0]) {
        snprintf(meta, sizeof(meta), "%d月%d日 %s", month_, day_, e.time);
    } else {
        snprintf(meta, sizeof(meta), "%d月%d日 全天", month_, day_);
    }
    DrawText(c, 10, y, meta, kBody, kBlack);
    y += kBody->line_height + 4;

    if (e.location[0]) {
        DrawTextEllipsized(c, 10, y, e.location, kBody, kBlack, c.width() - 20);
        y += kBody->line_height + 4;
    }

    // 备注折行，占满剩余空间
    if (e.note[0]) {
        const int max_lines = std::max(1, (c.height() - y - 26) / (kBody->line_height + 2));
        char note_lines[10][96];
        const int nn = WrapText(e.note, kBody, c.width() - 20, note_lines,
                                max_lines < 10 ? max_lines : 10);
        for (int i = 0; i < nn; ++i) {
            DrawText(c, 10, y, note_lines[i], kBody, kBlack);
            y += kBody->line_height + 2;
        }
    }

    // 完成状态（"已完成" 9 字节 + " · 确认键标记完成 · 长按返回" 33 字节 + \0 = 43）
    char hint[64];
    snprintf(hint, sizeof(hint), "%s · 确认键标记完成 · 长按返回",
             e.done ? "已完成" : "未完成");
    DrawText(c, 10, c.height() - 20, hint, kBody, e.done ? kBlack : kYellow);
}


void Ui::OnKey(Board::Key key, KeyPress press) {
    const int n = LoadDayEvents();

    // 息屏中收到按键：先结束息屏，这一次按键只用来"点亮"，
    // 不当作翻页/确认，避免用户按一下就把位置挪走
    if (sleeping_) {
        SetSleeping(false);
        return;
    }

    if (press == KeyPress::kLong) {
        if (key == Board::Key::kConfirm) {
            // 确认键长按：在月历和日视图之间切换
            if (mode_ == ViewMode::kMonth) mode_ = ViewMode::kDay;
            else mode_ = ViewMode::kMonth;
        } else if (key == Board::Key::kDown && mode_ == ViewMode::kMonth) {
            // 月历里长按下键：翻到下一月，日号用当前日的近似值
            struct tm d = {};
            d.tm_year = year_ - 1900;
            d.tm_mon = month_;          // +1 月
            d.tm_mday = day_;
            mktime(&d);
            year_ = d.tm_year + 1900;
            month_ = d.tm_mon + 1;
            day_ = d.tm_mday;
            day_cache_key_[0] = '\0';
        } else if (key == Board::Key::kUp && mode_ == ViewMode::kMonth) {
            // 月历里长按上键：翻到上一月
            struct tm d = {};
            d.tm_year = year_ - 1900;
            d.tm_mon = month_ - 2;      // -1 月
            d.tm_mday = day_;
            mktime(&d);
            year_ = d.tm_year + 1900;
            month_ = d.tm_mon + 1;
            day_ = d.tm_mday;
            day_cache_key_[0] = '\0';
        } else if (key == Board::Key::kDown && mode_ == ViewMode::kDay && n > 0) {
            // 长按下键：标记当前项完成
            EventStore::Instance().SetDone(day_cache_[selected_].id,
                                           !day_cache_[selected_].done);
            day_cache_key_[0] = '\0';   // 让缓存失效
        }
        dirty_ = true;
        return;
    }

    switch (mode_) {
        case ViewMode::kDay: {
            if (key == Board::Key::kUp) {
                if (selected_ > 0) {
                    --selected_;
                } else {
                    // 已在首项：翻到前一天
                    struct tm d = {};
                    d.tm_year = year_ - 1900;
                    d.tm_mon = month_ - 1;
                    d.tm_mday = day_ - 1;
                    mktime(&d);
                    year_ = d.tm_year + 1900;
                    month_ = d.tm_mon + 1;
                    day_ = d.tm_mday;
                    day_cache_key_[0] = '\0';
                    selected_ = 99;
                }
            } else if (key == Board::Key::kDown) {
                if (selected_ + 1 < n) {
                    ++selected_;
                } else {
                    struct tm d = {};
                    d.tm_year = year_ - 1900;
                    d.tm_mon = month_ - 1;
                    d.tm_mday = day_ + 1;
                    mktime(&d);
                    year_ = d.tm_year + 1900;
                    month_ = d.tm_mon + 1;
                    day_ = d.tm_mday;
                    day_cache_key_[0] = '\0';
                    selected_ = 0;
                }
            } else {
                // 确认键：有日程进详情，没有进月历
                if (n > 0) {
                    detail_index_ = selected_;
                    mode_ = ViewMode::kDetail;
                } else {
                    mode_ = ViewMode::kMonth;
                }
            }
            break;
        }

        case ViewMode::kMonth: {
            // 短按上下：按周移动（跨月自动切换），长按上下：按月翻（见上面的 kLong 分支）
            if (key == Board::Key::kUp) {
                MonthMoveDays(-7);
            } else if (key == Board::Key::kDown) {
                MonthMoveDays(7);
            } else {
                // 短按确认：进入所选那天的日视图
                mode_ = ViewMode::kDay;
                selected_ = 0;
            }
            break;
        }

        case ViewMode::kDetail: {
            if (key == Board::Key::kUp) {
                if (detail_index_ > 0) --detail_index_;
            } else if (key == Board::Key::kDown) {
                if (detail_index_ + 1 < n) ++detail_index_;
            } else {
                // 确认=标记完成
                EventStore::Instance().SetDone(day_cache_[detail_index_].id,
                                               !day_cache_[detail_index_].done);
                day_cache_key_[0] = '\0';
            }
            break;
        }

    }

    // 详情页切换条目后要刷新缓存引用
    if (mode_ == ViewMode::kDetail) LoadDayEvents();
    dirty_ = true;
}

}  // namespace yan
