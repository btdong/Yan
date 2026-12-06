// iCalendar（RFC 5545）最小解析器
//
// 只做"把 CalDAV 返回的 VCALENDAR 变成 Event 数组"这一件事：
//   - 处理折行（行尾 CRLF + 空格/TAB 续行）
//   - 只认 VEVENT 里的五个字段：UID / DTSTART / SUMMARY / LOCATION / DESCRIPTION
//   - DTSTART 支持 UTC（...Z）、浮动本地时间、全天（VALUE=DATE）三种
//   - 不处理递归（RRULE）、不处理时区库（板子只按东八区显示）
//
// 所有作息都按进程时区（CST-8）解释，与 RTC 写入的约定一致。

#pragma once

#include <cstdint>

#include "store.h"

namespace yan {

// 把一段 VCALENDAR 文本解析进 out 数组（不写 EventStore）。
// 返回写入的条数；超出 max 的部分丢弃（按开始时间先到先得由调用方负责排序）。
// 只接收 begin_epoch 起 days_ahead 天内的日程，避免把整年数据塞进 64 条上限。
int ParseIcalEvents(const char* ical, size_t len, Event* out, int max,
                    int64_t now_epoch, int days_past, int days_ahead);

// 解析 "20261207T090000Z" / "20261207T090000" / "20261207" 这类 DTSTART。
// 返回 epoch 秒（按本地时区解释）；is_date_only 回填是否全天事件。
bool ParseIcalDateTime(const char* value, int64_t* epoch, bool* is_date_only);

}  // namespace yan
