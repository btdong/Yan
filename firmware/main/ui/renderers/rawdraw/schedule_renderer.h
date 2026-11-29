/**
 * @file schedule_renderer.h
 * @brief 日程页面：日视图 / 月视图 / 详情，数据来自设备本地 SPIFFS
 *
 * 交互：
 *   上/下单击        日视图换日 · 月视图移动光标 · 详情切换条目
 *   BOOT 单击        进入详情 / 月视图选中日期 / 详情标记完成
 *   BOOT 长按        日视图 ↔ 月视图；详情返回日视图
 */

#ifndef SCHEDULE_RENDERER_H
#define SCHEDULE_RENDERER_H

#include "page_renderer.h"
#include "common/schedule_storage.h"

#include <string>
#include <vector>

namespace rawdraw {

class ScheduleRenderer : public PageRenderer {
public:
    enum ViewMode {
        kDay = 0,
        kMonth = 1,
        kDetail = 2,
    };

    ScheduleRenderer();
    ~ScheduleRenderer() override;

    void Init(int width, int height) override;
    void Render(uint8_t* fb, int width, int height) override;
    bool HandleInput(const ButtonEvent& event) override;

    /** 供外部（HTTP 回调）强制重载数据 */
    void InvalidateCache();

    /** 状态栏中央文字，例如 "11月29日 3项" */
    std::string GetStatusBarText() const;

    // ---- 远程控制接口（由 UI 线程的 ble_control::Drain 调用）----

    /** 跳到指定日期并重载；view 取值同 ViewMode */
    void GoToDate(int year, int month, int day, ViewMode view = kDay);

    /** 只切换视图模式（day/month/detail） */
    void SetViewMode(ViewMode mode);

    /** 当前状态查询 */
    ViewMode GetViewMode() const { return mode_; }
    int GetYear() const { return year_; }
    int GetMonth() const { return month_; }
    int GetDay() const { return day_; }
    int GetVisibleEventCount() const { return (int)events_.size(); }

private:
    void RenderDay(uint8_t* fb, int width, int height);
    void RenderMonth(uint8_t* fb, int width, int height);
    void RenderDetail(uint8_t* fb, int width, int height);
    void ReloadIfChanged();
    void ShiftDay(int delta);
    void ShiftCursor(int delta);
    void ClampSelection();

    ViewMode mode_ = kDay;
    int year_ = 0;
    int month_ = 0;
    int day_ = 0;
    int cursor_day_ = 0;       // 月视图光标
    int selected_index_ = 0;   // 日视图高亮项
    int detail_index_ = 0;
    uint32_t cached_version_ = 0;

    const lv_font_t* title_font_ = nullptr;
    const lv_font_t* body_font_ = nullptr;

    std::vector<schedule::Event> events_;
};

}  // namespace rawdraw

#endif  // SCHEDULE_RENDERER_H
