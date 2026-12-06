// 界面层：日 / 月 / 详情三种画面
//
// 全部直接画到 Epd 的帧缓冲上，没有控件树、没有布局引擎。
// 400×300 只有这么大，手算坐标比引入框架更可靠。

#pragma once

#include <cstdint>
#include <esp_err.h>

#include "board.h"
#include "canvas.h"
#include "font.h"
#include "store.h"

namespace yan {

enum class ViewMode {
    kDay,      // 当天日程列表
    kMonth,    // 月历
    kDetail,   // 单条详情
    // 注意：没有"静息页"这个视图。
    // 息屏时屏幕保持离开前的那一帧，只多一个"息屏"角标，
    // 见 SetSleeping()。这样画面是连续的，像一张留在桌上的纸。
};

enum class KeyPress {
    kShort,
    kLong,
};

class Ui {
public:
    static Ui& Instance();

    esp_err_t Init();

    void Render();

    // 有内容变化时才真正刷屏。返回 true 表示这次真的刷了。
    bool FlushIfDirty();

    void OnKey(Board::Key key, KeyPress press);

    void GoToToday();
    void SetView(ViewMode mode) { mode_ = mode; dirty_ = true; }

    // 远程控制入口：跳日期 / 切视图
    void GoToDate(int year, int month, int day);
    void SetModeByName(const char* name);

    // 置脏并让当天日程缓存失效：HTTP 推送或后台同步换数据时必须一起做，
    // 否则同日重绘会直接返回旧缓存。
    void MarkDirty();
    bool Dirty() const { return dirty_; }

    // 息屏标志：只影响状态栏角标，不改变页面布局。
    // 设备不会深睡；这个标记只表示"用户离开后画面被冻结"。
    // 摘掉标记会置脏（必须重绘），加上标记由调用方决定。
    void SetSleeping(bool on);
    bool Sleeping() const { return sleeping_; }

    // Init 之后可读：RTC 保留内存里没有有效状态，说明是冷启动
    bool ColdBoot() const { return cold_boot_; }

    ViewMode Mode() const { return mode_; }
    int Year() const { return year_; }
    int Month() const { return month_; }
    int Day() const { return day_; }

private:
    Ui() = default;

    void SyncToday();
    void RenderDay(Canvas& c);
    void RenderMonth(Canvas& c);
    void RenderDetail(Canvas& c);

    void RenderStatusBar(Canvas& c);
    void RenderEventCard(Canvas& c, int x, int y, int w, int h, const struct Event& e,
                         bool selected);
    void RenderEmptyState(Canvas& c, const char* line1, const char* line2);

    // 月历专用
    void RenderMonthHeader(Canvas& c, int y);
    void RenderMonthGrid(Canvas& c, int y);
    void RenderMonthFooter(Canvas& c, int y);

    // 某天日程条数（0 表示没有）。超过 9 条按 9 显示，避免撑破格子。
    int EventsOnDay(int year, int month, int day) const;
    // 整月统计：总数与开庭数
    void MonthSummary(int year, int month, int& total, int& hearings) const;

    // 在月历里把选中日前后移动 delta 天（跨月自动切换 year_/month_）
    void MonthMoveDays(int delta);

    // 从 EventStore 取当天日程到缓存，返回条数
    int LoadDayEvents();

    // 视图状态存 RTC 保留内存：复位后电子纸还留着上一帧，
    // 不存的话状态就跟屏幕对不上了。
    void SavePersist();
    // 返回 true 表示是冷启动（RTC 内存里没有有效状态），需要重画
    bool RestorePersist();

    ViewMode mode_ = ViewMode::kDay;
    int year_ = 2026;
    int month_ = 1;
    int day_ = 1;
    int selected_ = 0;      // 日视图里被选中的条目下标
    int detail_index_ = 0;
    bool dirty_ = true;
    bool cold_boot_ = false;
    bool sleeping_ = false;   // 息屏中：状态栏追加角标，页面本身不变
    // 月历里焦点在"当前选中日"所在的周；上下键按周移动，长按下键按月移动
    int month_focus_day_ = 1;
    // PCF8563 掉过电就说明时间不可信，此时连"13:22 更新"都不能写，
    // 否则是在用一个错的时间骗人
    bool clock_valid_ = true;

    // 当天日程缓存，避免每次重绘都去过滤全量
    struct Event day_cache_[16];
    int day_count_ = 0;
    char day_cache_key_[11] = {};
};

}  // namespace yan
