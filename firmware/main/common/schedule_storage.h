/**
 * @file schedule_storage.h
 * @brief 日程数据存储与局域网 CRUD API
 *
 * 数据落在 SPIFFS /spiffs/events.json，由 cJSON 序列化。
 * 固件本身持有日程数据并完成查询、排序与渲染，不依赖服务端推图。
 */

#ifndef SCHEDULE_STORAGE_H
#define SCHEDULE_STORAGE_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace schedule {

/** 日程类别，直接映射到四色屏的强调色 */
enum Category {
    kGeneral  = 0,  // 普通：黑
    kHearing  = 1,  // 开庭：红
    kDeadline = 2,  // 截止：黄
    kMeeting  = 3,  // 会议：黑
    kReminder = 4,  // 提醒：黄
};

struct Event {
    std::string id;         // 全局唯一 ID，由推送端生成
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = -1;          // -1 表示全天事件
    int minute = -1;
    std::string title;      // 标题（UTF-8 中文）
    std::string location;   // 地点
    std::string note;       // 备注
    int category = kGeneral;
    bool done = false;
};

/** 挂载后调用一次；幂等 */
bool Init();

/** 数据变更时回调（用于在 UI 线程刷新屏幕） */
void SetChangeCallback(std::function<void()> cb);
void NotifyChanged();

/** 全量读写 */
bool Load(std::vector<Event>& out);
bool Save(const std::vector<Event>& events);

/** 增量操作 */
bool Upsert(const Event& event);
bool Remove(const std::string& id);
bool ReplaceAll(const std::vector<Event>& events);

/** 按日期查询，返回按时间升序（全天事件排最前）的列表 */
std::vector<Event> EventsOnDate(int year, int month, int day);
int CountOnDate(int year, int month, int day);

/** 数据版本号，每次写入自增；renderer 用它判断是否需要重载 */
uint32_t Version();

/**
 * 把日程 CRUD 路由注册到已有的 httpd 实例。
 * 需在 ap_transfer_server 的 httpd_start() 之后调用。
 *
 *   GET    /api/events          列出全部日程
 *   POST   /api/events          {"events":[...]} 全量替换；
 *                               {"event":{...}}  单条 upsert
 *   DELETE /api/events?id=xxx  删除单条
 *   GET    /api/events/summary  {"count":N,"version":V}
 */
void RegisterHttpApi(void* httpd_handle);

}  // namespace schedule

#endif  // SCHEDULE_STORAGE_H
