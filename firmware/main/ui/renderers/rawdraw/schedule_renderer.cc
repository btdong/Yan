/**
 * @file schedule_renderer.cc
 * @brief 日程页面实现：本地数据驱动的日/月/详情三视图
 */

#include "schedule_renderer.h"

#include "rawdraw/rawdraw.h"
#include "rawdraw/style.h"
#include "rawdraw/font_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace rawdraw {

// ============================================================
// 小工具
// ============================================================

static const char* kWeekdays[] = {"日", "一", "二", "三", "四", "五", "六"};
static const int kDaysInMonth[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

static bool IsLeap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int DaysInMonth(int y, int m) {
    if (m < 1 || m > 12) return 30;
    return (m == 2 && IsLeap(y)) ? 29 : kDaysInMonth[m];
}

static int WeekdayOf(int y, int m, int d) {
    struct tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_hour = 12;  // 避开午夜边界
    time_t ts = mktime(&t);
    struct tm out = {};
    localtime_r(&ts, &out);
    return out.tm_wday;  // 0=周日
}

static void ShiftDate(int& y, int& m, int& d, int delta) {
    struct tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_hour = 12;
    time_t ts = mktime(&t) + (time_t)delta * 86400;
    struct tm out = {};
    localtime_r(&ts, &out);
    y = out.tm_year + 1900;
    m = out.tm_mon + 1;
    d = out.tm_mday;
}

static Color CategoryColor(int category) {
    switch (category) {
        case schedule::kHearing:  return RED;
        case schedule::kDeadline: return YELLOW;
        case schedule::kReminder: return YELLOW;
        default:                  return BLACK;
    }
}

static const char* CategoryLabel(int category) {
    switch (category) {
        case schedule::kHearing:  return "开庭";
        case schedule::kDeadline: return "截止";
        case schedule::kMeeting:  return "会议";
        case schedule::kReminder: return "提醒";
        default:                  return "事项";
    }
}

static std::string Ellipsize(const std::string& text, const lv_font_t* font, int max_width) {
    if (MeasureTextWidth(text.c_str(), font) <= max_width) return text;
    std::string out = text;
    while (!out.empty() && MeasureTextWidth((out + "…").c_str(), font) > max_width) {
        // 按 UTF-8 码点回退，避免截出半个汉字
        size_t pos = out.size() - 1;
        while (pos > 0 && ((unsigned char)out[pos] & 0xC0) == 0x80) --pos;
        out.erase(pos);
    }
    return out + "…";
}

static std::vector<std::string> WrapText(const char* text, const lv_font_t* font, int max_width) {
    std::vector<std::string> lines;
    if (!text || !*text) return lines;

    std::string current;
    int current_width = 0;
    const char* p = text;
    while (*p) {
        const char* start = p;
        uint32_t ch = utf8_next(&p);
        if (ch == '\n') {
            lines.push_back(current);
            current.clear();
            current_width = 0;
            continue;
        }
        std::string one(start, (size_t)(p - start));
        int w = MeasureTextWidth(one.c_str(), font);
        if (current_width + w > max_width && !current.empty()) {
            lines.push_back(current);
            current = one;
            current_width = w;
        } else {
            current += one;
            current_width += w;
        }
    }
    if (!current.empty()) lines.push_back(current);
    return lines;
}

// ============================================================
// Lifecycle
// ============================================================

ScheduleRenderer::ScheduleRenderer()
    : title_font_(&SourceHanSansSC_Medium_slim)
    , body_font_(&SourceHanSansSC_Regular_slim) {
}

ScheduleRenderer::~ScheduleRenderer() {}

void ScheduleRenderer::Init(int width, int height) {
    width_ = width;
    height_ = height;
    needs_full_refresh_ = true;

    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    year_ = local.tm_year + 1900;
    month_ = local.tm_mon + 1;
    day_ = local.tm_mday;
    cursor_day_ = day_;
    selected_index_ = 0;
    detail_index_ = 0;
    mode_ = kDay;

    ReloadIfChanged();
}

void ScheduleRenderer::ReloadIfChanged() {
    if (schedule::Version() == cached_version_ && !events_.empty()) return;
    cached_version_ = schedule::Version();
    events_ = schedule::EventsOnDate(year_, month_, day_);
    ClampSelection();
}

void ScheduleRenderer::ClampSelection() {
    if (events_.empty()) {
        selected_index_ = 0;
        detail_index_ = 0;
        return;
    }
    if (selected_index_ < 0) selected_index_ = 0;
    if (selected_index_ >= (int)events_.size()) selected_index_ = (int)events_.size() - 1;
    if (detail_index_ < 0) detail_index_ = 0;
    if (detail_index_ >= (int)events_.size()) detail_index_ = (int)events_.size() - 1;
}

void ScheduleRenderer::InvalidateCache() {
    cached_version_ = 0;
    needs_full_refresh_ = true;
}

std::string ScheduleRenderer::GetStatusBarText() const {
    char buf[64];
    snprintf(buf, sizeof(buf), "%d月%d日 %d项", month_, day_, (int)events_.size());
    return buf;
}

void ScheduleRenderer::GoToDate(int year, int month, int day, ViewMode view) {
    if (month < 1) month = 1;
    if (month > 12) month = 12;
    if (day < 1) day = 1;
    // 用 time_t 规范化（自动处理 2 月天数、跨月）
    struct tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = 12;  // 避开 DST 边界
    time_t ts = mktime(&t);
    localtime_r(&ts, &t);
    year_ = t.tm_year + 1900;
    month_ = t.tm_mon + 1;
    day_ = t.tm_mday;
    cursor_day_ = day_;
    selected_index_ = 0;
    detail_index_ = 0;
    mode_ = view;
    cached_version_ = 0;
    needs_full_refresh_ = true;
    ReloadIfChanged();
}

void ScheduleRenderer::SetViewMode(ViewMode mode) {
    mode_ = mode;
    needs_full_refresh_ = true;
}

// ============================================================
// 导航
// ============================================================

void ScheduleRenderer::ShiftDay(int delta) {
    ShiftDate(year_, month_, day_, delta);
    cursor_day_ = day_;
    selected_index_ = 0;
    detail_index_ = 0;
    cached_version_ = 0;  // 强制重载
    ReloadIfChanged();
}

void ScheduleRenderer::ShiftCursor(int delta) {
    ShiftDate(year_, month_, cursor_day_, delta);
    day_ = cursor_day_;
    selected_index_ = 0;
    detail_index_ = 0;
    cached_version_ = 0;
    ReloadIfChanged();
}

bool ScheduleRenderer::HandleInput(const ButtonEvent& event) {
    switch (mode_) {
        case kDay:
            switch (event.type) {
                case ButtonEvent::kUpClick:   ShiftDay(-1); needs_full_refresh_ = true; return true;
                case ButtonEvent::kDownClick: ShiftDay(1);  needs_full_refresh_ = true; return true;
                case ButtonEvent::kBootClick:
                    if (!events_.empty()) mode_ = kDetail;
                    else mode_ = kMonth;
                    needs_full_refresh_ = true;
                    return true;
                case ButtonEvent::kBootLongPress:
                    mode_ = kMonth;
                    needs_full_refresh_ = true;
                    return true;
                default: break;
            }
            break;

        case kMonth:
            switch (event.type) {
                case ButtonEvent::kUpClick:   ShiftCursor(-7); needs_full_refresh_ = true; return true;
                case ButtonEvent::kDownClick: ShiftCursor(7);  needs_full_refresh_ = true; return true;
                case ButtonEvent::kBootClick:
                case ButtonEvent::kBootLongPress:
                    mode_ = kDay;
                    cached_version_ = 0;
                    ReloadIfChanged();
                    needs_full_refresh_ = true;
                    return true;
                default: break;
            }
            break;

        case kDetail:
            switch (event.type) {
                case ButtonEvent::kUpClick:
                    if (detail_index_ > 0) --detail_index_;
                    needs_full_refresh_ = true;
                    return true;
                case ButtonEvent::kDownClick:
                    if (detail_index_ + 1 < (int)events_.size()) ++detail_index_;
                    needs_full_refresh_ = true;
                    return true;
                case ButtonEvent::kBootClick: {
                    // 切换完成状态，写回本地存储
                    schedule::Event ev = events_[detail_index_];
                    ev.done = !ev.done;
                    schedule::Upsert(ev);
                    cached_version_ = 0;
                    ReloadIfChanged();
                    needs_full_refresh_ = true;
                    return true;
                }
                case ButtonEvent::kBootLongPress:
                    mode_ = kDay;
                    needs_full_refresh_ = true;
                    return true;
                default: break;
            }
            break;
    }
    return false;
}

// ============================================================
// Render
// ============================================================

void ScheduleRenderer::Render(uint8_t* fb, int width, int height) {
    if (!fb) return;
    ReloadIfChanged();
    ClampSelection();

    Clear(fb, width, height, WHITE);
    switch (mode_) {
        case kDay:    RenderDay(fb, width, height);    break;
        case kMonth:  RenderMonth(fb, width, height);  break;
        case kDetail: RenderDetail(fb, width, height); break;
    }
    needs_full_refresh_ = false;
}

void ScheduleRenderer::RenderDay(uint8_t* fb, int width, int height) {
    const int content_top = Style::kStatusBarHeight;
    int wd = WeekdayOf(year_, month_, day_);

    char title[64];
    snprintf(title, sizeof(title), "%d月%d日 周%s", month_, day_, kWeekdays[wd]);
    DrawText(fb, width, 10, content_top + 4, title, title_font_, BLACK, height);

    // 今天标记
    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    bool is_today = (local.tm_year + 1900 == year_ &&
                     local.tm_mon + 1 == month_ &&
                     local.tm_mday == day_);
    if (is_today) {
        Rect badge{width - 58, content_top + 6, 48, 20};
        DrawRoundRect(fb, width, height, badge, 4, RED, RED, 1);
        DrawText(fb, width, width - 52, content_top + 8, "今天", body_font_, WHITE, height);
    }

    DrawHLine(fb, width, content_top + 34, 6, width - 6, BLACK);

    if (events_.empty()) {
        DrawText(fb, width, 10, content_top + 60, "当日无日程", body_font_, BLACK, height);
        DrawText(fb, width, 10, content_top + 86, "上下键翻日 · 双击确认进入月历", body_font_, YELLOW, height);
        return;
    }

    const int card_h = 44;
    const int card_gap = 6;
    const int max_cards = 4;
    int count = std::min((int)events_.size(), max_cards);

    for (int i = 0; i < count; ++i) {
        const auto& ev = events_[i];
        int y = content_top + 42 + i * (card_h + card_gap);
        bool selected = (i == selected_index_);
        Color accent = CategoryColor(ev.category);
        Color fg = selected ? WHITE : BLACK;

        Rect card{6, y, width - 12, card_h};
        DrawRoundRect(fb, width, height, card, 5,
                      selected ? BLACK : WHITE, BLACK, 1);

        // 类别色条（黑底选中时改白条，保证可见）
        Color bar_color = (accent == BLACK && selected) ? WHITE : accent;
        Rect bar{9, y + 6, 4, card_h - 12};
        DrawRect(fb, width, bar, bar_color);

        char time_buf[24];
        if (ev.hour < 0) {
            snprintf(time_buf, sizeof(time_buf), "全天");
        } else {
            snprintf(time_buf, sizeof(time_buf), "%02d:%02d", ev.hour, ev.minute);
        }

        std::string line = std::string(time_buf) + "  [" + CategoryLabel(ev.category) + "]  ";
        if (ev.done) line += "[已完成] ";
        line += Ellipsize(ev.title, body_font_, width - 130);
        DrawText(fb, width, 20, y + 5, line.c_str(), body_font_, fg, height);

        std::string second = ev.location.empty() ? ev.note : ev.location;
        if (!second.empty()) {
            DrawText(fb, width, 20, y + 24,
                     Ellipsize(second.c_str(), body_font_, width - 45).c_str(),
                     body_font_, selected ? WHITE : YELLOW, height);
        }
    }

    if ((int)events_.size() > max_cards) {
        char more[32];
        snprintf(more, sizeof(more), "另有 %d 项…", (int)events_.size() - max_cards);
        DrawText(fb, width, 10, content_top + 42 + max_cards * (card_h + card_gap),
                 more, body_font_, BLACK, height);
    }

    DrawText(fb, width, 10, height - 20,
             "上下=换日  确认=详情  长按=月历", body_font_, BLACK, height);
}

void ScheduleRenderer::RenderMonth(uint8_t* fb, int width, int height) {
    const int content_top = Style::kStatusBarHeight;

    char title[48];
    snprintf(title, sizeof(title), "%d年%d月", year_, month_);
    DrawText(fb, width, 10, content_top + 4, title, title_font_, BLACK, height);

    const int left = 10;
    const int cell_w = (width - 20) / 7;
    const int grid_top = content_top + 44;

    // 星期行
    for (int i = 0; i < 7; ++i) {
        int x = left + i * cell_w + (cell_w - 16) / 2;
        DrawText(fb, width, x, content_top + 30, kWeekdays[(i + 1) % 7],
                 body_font_, BLACK, height);
    }

    int first_wd = WeekdayOf(year_, month_, 1);
    int start_col = (first_wd + 6) % 7;  // 周一为第一列
    int days = DaysInMonth(year_, month_);

    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    bool today_in_month = (local.tm_year + 1900 == year_ && local.tm_mon + 1 == month_);

    for (int d = 1; d <= days; ++d) {
        int slot = start_col + d - 1;
        int row = slot / 7;
        int col = slot % 7;
        int x = left + col * cell_w;
        int y = grid_top + row * 30;

        bool is_cursor = (d == day_);
        bool is_today = today_in_month && (d == local.tm_mday);

        if (is_cursor) {
            Rect cell{x + 1, y, cell_w - 2, 28};
            DrawRoundRect(fb, width, height, cell, 4, BLACK, BLACK, 1);
        } else if (is_today) {
            Rect cell{x + 1, y, cell_w - 2, 28};
            DrawRoundRect(fb, width, height, cell, 4, WHITE, RED, 1);
        }

        char num[12];  // 12 covers a full int plus sign so -Wformat-truncation stays quiet
        snprintf(num, sizeof(num), "%d", d);
        DrawText(fb, width, x + (cell_w - 16) / 2, y + 5, num, body_font_,
                 is_cursor ? WHITE : BLACK, height);

        // 有日程的日子画一个彩色小方块
        int n = schedule::CountOnDate(year_, month_, d);
        if (n > 0) {
            auto evs = schedule::EventsOnDate(year_, month_, d);
            Color mark = BLACK;
            for (const auto& ev : evs) {
                if (ev.category == schedule::kHearing) { mark = RED; break; }
                if (ev.category == schedule::kDeadline || ev.category == schedule::kReminder) mark = YELLOW;
            }
            if (is_cursor && mark == BLACK) mark = WHITE;
            Rect dot{x + cell_w - 12, y + 6, 6, 6};
            DrawRect(fb, width, dot, mark);
        }
    }

    DrawText(fb, width, 10, height - 20,
             "上下=移动  确认=查看该日", body_font_, BLACK, height);
}

void ScheduleRenderer::RenderDetail(uint8_t* fb, int width, int height) {
    if (events_.empty()) return;
    const auto& ev = events_[detail_index_];
    const int content_top = Style::kStatusBarHeight;

    // 类别徽章
    Color accent = CategoryColor(ev.category);
    Rect badge{10, content_top + 4, 62, 24};
    DrawRoundRect(fb, width, height, badge, 5, accent, accent, 1);
    DrawText(fb, width, 18, content_top + 7, CategoryLabel(ev.category),
             body_font_, WHITE, height);

    if (ev.done) {
        Rect done{80, content_top + 4, 68, 24};
        DrawRoundRect(fb, width, height, done, 5, WHITE, BLACK, 1);
        DrawText(fb, width, 86, content_top + 7, "已完成", body_font_, BLACK, height);
    }

    char when[64];
    if (ev.hour < 0) {
        snprintf(when, sizeof(when), "%d年%d月%d日 全天", ev.year, ev.month, ev.day);
    } else {
        snprintf(when, sizeof(when), "%d年%d月%d日 %02d:%02d",
                 ev.year, ev.month, ev.day, ev.hour, ev.minute);
    }
    DrawText(fb, width, 10, content_top + 38, when, body_font_, BLACK, height);
    DrawHLine(fb, width, content_top + 62, 6, width - 6, BLACK);

    int y = content_top + 72;
    auto title_lines = WrapText(ev.title.c_str(), title_font_, width - 24);
    for (size_t i = 0; i < title_lines.size() && i < 2; ++i) {
        DrawText(fb, width, 10, y, title_lines[i].c_str(), title_font_, BLACK, height);
        y += 28;
    }
    y += 8;

    if (!ev.location.empty()) {
        std::string loc = "地点：" + ev.location;
        auto lines = WrapText(loc.c_str(), body_font_, width - 24);
        for (size_t i = 0; i < lines.size() && i < 2; ++i) {
            DrawText(fb, width, 10, y, lines[i].c_str(), body_font_, BLACK, height);
            y += 22;
        }
        y += 6;
    }

    if (!ev.note.empty()) {
        auto lines = WrapText(ev.note.c_str(), body_font_, width - 24);
        for (size_t i = 0; i < lines.size() && i < 4; ++i) {
            DrawText(fb, width, 10, y, lines[i].c_str(), body_font_, BLACK, height);
            y += 22;
        }
    }

    DrawText(fb, width, 10, height - 20,
             "上下=切换条目  确认=标记完成  长按=返回",
             body_font_, BLACK, height);
}

}  // namespace rawdraw
