// 日程数据：内存镜像 + SPIFFS 持久化
//
// 设计取舍：
//   - 全量常驻内存（上限 kMaxEvents 条），查询是纯内存过滤，翻页不等 IO
//   - 写入走 "先写 .tmp 再 rename"，SPIFFS 的 rename 是原子的，
//     掉电最坏只丢这一次写入，不会把已有日程写坏
//   - 版本号由内容哈希得出，服务器比对版本号就知道要不要重刷屏

#pragma once

#include <cstdint>
#include <esp_err.h>

namespace yan {

enum class EventCategory : uint8_t {
    kGeneral = 0,
    kHearing = 1,    // 开庭
    kDeadline = 2,   // 截止
    kMeeting = 3,    // 会议
    kReminder = 4,   // 提醒
};

struct Event {
    char id[24];
    char date[11];        // "YYYY-MM-DD"
    char time[6];         // "HH:MM"，全天事件为空串
    char title[96];
    char location[64];
    char note[128];
    EventCategory category;
    bool done;
};

// 64 条：单条满字段（id+日期+标题96+地点64+备注128）约 400 字节 JSON，
// 64 条约 26 KB，稳落在 48 KB 序列化缓冲内。
// 上限只是保险丝，不是设计容量——个人日程一天不会超过这个数。
inline constexpr int kMaxEvents = 64;

class EventStore {
public:
    static EventStore& Instance();

    esp_err_t Init();

    // 从磁盘重载。文件不存在时视为空日程，不算错误。
    esp_err_t Reload();

    // 用一段 JSON 数组整体替换并落盘。成功返回 ESP_OK。
    // persist=false 只更新内存（Reload 用：读盘后原样写回是纯 flash 磨损）。
    esp_err_t ReplaceAll(const char* json, size_t len, bool persist = true);

    // 用已经排好序的 Event 数组整体替换并落盘（CalDAV 解析后用这条）。
    // 内部会按日期+时间排序，并重新计算版本号。
    esp_err_t ReplaceAllEvents(const Event* src, int n);

    // 查询：把 date 当天的日程复制到 out，按"全天优先、时间升序"排好。
    // 返回条数。
    int ForDate(const char* date, Event* out, int max) const;

    // 月视图：返回该月每一天是否有日程（day_flags[1..31]，下标即日号）
    void MonthFlags(int year, int month, uint8_t* day_flags) const;

    int Count() const { return count_; }
    const Event* All() const { return events_; }

    // 内容版本号。任何改动都会变，供服务器做"要不要刷屏"的判断。
    uint32_t Version() const { return version_; }

    // ---- 数据新鲜度 ----
    // 记录"最后一次成功同步"的时刻（epoch 秒），存在 RTC 保留内存里：
    // 复位不丢，只有彻底断电才归零。
    // 屏幕角标据此知道自己显示的是几点的数据——这是"诚实显示"的底座。
    uint32_t LastSyncEpoch() const;
    bool EverSynced() const { return LastSyncEpoch() != 0; }

    // 只有真的和服务器对过账才能调用。本地加载与标记完成都不算同步，
    // 否则一块断电三天的旧数据会被伪装成刚刚更新。
    void MarkSynced();

    // 把某条标记为完成/未完成，并落盘
    esp_err_t SetDone(const char* id, bool done);

    // 生成当前内容的 JSON（用于 GET /api/events 回读）
    int ToJson(char* out, size_t out_size) const;

private:
    EventStore() = default;

    esp_err_t Save();
    esp_err_t ApplyJson(const char* json, size_t len);

    Event events_[kMaxEvents] = {};
    int count_ = 0;
    uint32_t version_ = 0;
    bool ready_ = false;
};

}  // namespace yan
