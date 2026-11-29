/**
 * @file ble_control.cc
 * @brief 远程控制命令层实现
 *
 * 线程模型：
 *   Enqueue() 在 Bluedroid BTC task 调用 —— 只解析 JSON、写入原子队列。
 *   Drain()   在 Application::Run() 的 UI 线程调用 —— 执行页面切换/刷新/休眠。
 *   二者之间通过 FreeRTOS queue 传递，不共享可变 UI 状态。
 */
#include "ble_control.h"

#include "application.h"
#include "ui/rawdraw_ui_manager.h"
#include "ui/renderers/rawdraw/schedule_renderer.h"
#include "ui/renderers/rawdraw/page_renderer.h"
#include "common/schedule_storage.h"
#include "common/bluetooth_manager.h"
#include "common/ble_gatt_service.h"
#include "wifi_manager.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <cJSON.h>
#include <atomic>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>

namespace {
constexpr char kTag[] = "BleControl";
constexpr int kQueueLength = 8;

/** 单条命令：UI 线程执行时需要的全部信息，已解析成 POD，不持有 cJSON 指针 */
struct Command {
    enum Type { kNone, kPage, kKey, kGoto, kRefresh, kSleep, kStatus } type = kNone;
    int page_id = 0;                 // kPage 目标页
    rawdraw::ButtonEvent::Type key = rawdraw::ButtonEvent::kBootClick;  // kKey
    int year = 0, month = 0, day = 0;  // kGoto
    int view = 0;                       // kGoto 视图
};

QueueHandle_t cmd_queue = nullptr;
std::atomic<ble_control::Status> last_status{ble_control::kOk};
std::mutex result_mutex;             // 保护 last_message 的跨任务读写
std::string last_message = "ok";
ble_control::NotifyCallback notify_cb = nullptr;

void SetResult(ble_control::Status st, const char* msg) {
    last_status.store(st, std::memory_order_release);
    std::lock_guard<std::mutex> lock(result_mutex);
    last_message = msg ? msg : "";
}

/** 把当前 UI/设备状态打包成 32 字节快照（UI 线程或 BTC task 均可调用） */
void BuildSnapshot(ble_control::StatusSnapshot& snap) {
    memset(&snap, 0, sizeof(snap));
    snap.magic[0] = 'B';
    snap.magic[1] = 'C';
    snap.version = 1;
    snap.last_status = (uint8_t)last_status.load(std::memory_order_acquire);

    auto* app = &Application::GetInstance();
    auto* mgr = app->GetRawDrawUiManager();
    if (mgr != nullptr) {
        snap.page_id = (uint8_t)mgr->GetCurrentPage();
        auto* sr = mgr->GetScheduleRenderer();
        if (sr != nullptr && mgr->GetCurrentPage() == ui::RawDrawPageId::Schedule) {
            snap.view_mode = (uint8_t)sr->GetViewMode();
            snap.year = (uint16_t)sr->GetYear();
            snap.month = (uint8_t)sr->GetMonth();
            snap.day = (uint8_t)sr->GetDay();
            snap.event_count = (uint8_t)sr->GetVisibleEventCount();
        } else {
            // 不在日程页时，从系统时间填日期
            time_t now = time(nullptr);
            struct tm local = {};
            localtime_r(&now, &local);
            snap.year = (uint16_t)(local.tm_year + 1900);
            snap.month = (uint8_t)(local.tm_mon + 1);
            snap.day = (uint8_t)local.tm_mday;
        }
    }
    snap.schedule_version = schedule::Version();

    // 电量用 UI 线程维护的缓存快照，避免在 BTC task 里做阻塞式 ADC 读板级状态。
    // 缓存由 Application::UpdateStatusBarForUi() 定期刷新。
    if (mgr != nullptr) {
        int cached_battery = mgr->GetStatusBarData().battery_level;
        if (cached_battery >= 0) snap.battery = (uint8_t)cached_battery;
    }
    snap.wifi_connected = WifiManager::GetInstance().IsConnected() ? 1 : 0;
    snap.ble_enabled = bluetooth_manager::IsEnabled() ? 1 : 0;
    snap.fw_major = 6;
    snap.fw_minor = 7;
    snap.fw_patch = 0;
}

/** 页面名 -> RawDrawPageId（避免 include 管理器内部枚举造成强耦合，用值） */
int ResolvePage(const char* name) {
    // 与 rawdraw_ui_manager.h 中 RawDrawPageId 保持一致
    if (strcmp(name, "schedule") == 0) return 18;
    if (strcmp(name, "calendar") == 0) return 14;
    if (strcmp(name, "gallery") == 0) return 5;
    if (strcmp(name, "settings") == 0) return 4;
    if (strcmp(name, "aptransfer") == 0) return 17;
    return -1;
}

/** 视图名 -> ScheduleRenderer::ViewMode */
int ResolveView(const char* name) {
    if (strcmp(name, "day") == 0) return 0;
    if (strcmp(name, "month") == 0) return 1;
    if (strcmp(name, "detail") == 0) return 2;
    return -1;
}

/** 日期解析 "YYYY-MM-DD" -> year/month/day，返回 false 表示格式错 */
bool ParseDate(const char* s, int& y, int& m, int& d) {
    if (s == nullptr || strlen(s) != 10) return false;
    if (s[4] != '-' || s[7] != '-') return false;
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) continue;
        if (s[i] < '0' || s[i] > '9') return false;
    }
    y = (s[0]-'0')*1000 + (s[1]-'0')*100 + (s[2]-'0')*10 + (s[3]-'0');
    m = (s[5]-'0')*10 + (s[6]-'0');
    d = (s[8]-'0')*10 + (s[9]-'0');
    return y >= 2000 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

/** 把解析好的命令推入队列；队列满返回 kBusy */
ble_control::Status PushCommand(const Command& cmd) {
    if (cmd_queue == nullptr) return ble_control::kBusy;
    BaseType_t ok = xQueueSend(cmd_queue, &cmd, 0);
    return ok == pdTRUE ? ble_control::kOk : ble_control::kBusy;
}

/** 通知上位机：命令已执行，附最新快照 */
void NotifyStatus() {
    if (notify_cb == nullptr) return;
    ble_control::StatusSnapshot snap;
    BuildSnapshot(snap);
    notify_cb(reinterpret_cast<const uint8_t*>(&snap), sizeof(snap));
}

/** UI 线程执行单条命令 */
void Execute(const Command& cmd) {
    auto* app = &Application::GetInstance();
    auto* mgr = app->GetRawDrawUiManager();

    switch (cmd.type) {
        case Command::kPage: {
            if (mgr == nullptr) { SetResult(ble_control::kBusy, "no ui manager"); break; }
            mgr->SwitchPage(static_cast<ui::RawDrawPageId>(cmd.page_id));
            SetResult(ble_control::kOk, "page switched");
            break;
        }
        case Command::kKey: {
            if (mgr == nullptr) { SetResult(ble_control::kBusy, "no ui manager"); break; }
            mgr->HandleInput(rawdraw::ButtonEvent{cmd.key});
            SetResult(ble_control::kOk, "key injected");
            break;
        }
        case Command::kGoto: {
            if (mgr == nullptr) { SetResult(ble_control::kBusy, "no ui manager"); break; }
            mgr->SwitchPage(ui::RawDrawPageId::Schedule);
            auto* sr = mgr->GetScheduleRenderer();
            if (sr == nullptr) { SetResult(ble_control::kBusy, "no schedule renderer"); break; }
            sr->GoToDate(cmd.year, cmd.month, cmd.day,
                         static_cast<rawdraw::ScheduleRenderer::ViewMode>(cmd.view));
            mgr->RequestActivePageRefresh();
            SetResult(ble_control::kOk, "date set");
            break;
        }
        case Command::kRefresh: {
            if (mgr == nullptr) { SetResult(ble_control::kBusy, "no ui manager"); break; }
            mgr->RequestActivePageRefresh();
            SetResult(ble_control::kOk, "refresh queued");
            break;
        }
        case Command::kSleep: {
            SetResult(ble_control::kOk, "sleeping");
            // 先回传状态，再进深睡（深睡后 BLE 连接断开，无法再回传）
            NotifyStatus();
            app->RequestManualSleep();
            break;
        }
        case Command::kStatus: {
            SetResult(ble_control::kOk, "status");
            break;
        }
        default:
            SetResult(ble_control::kUnknownCmd, "unknown");
            break;
    }
}

}  // namespace

namespace ble_control {

void Init() {
    if (cmd_queue == nullptr) {
        cmd_queue = xQueueCreate(kQueueLength, sizeof(Command));
    }
}

void SetNotifyCallback(NotifyCallback callback) {
    notify_cb = std::move(callback);
}

Status Enqueue(const uint8_t* data, uint16_t len) {
    if (data == nullptr || len == 0) {
        SetResult(kInvalidJson, "empty payload");
        return kInvalidJson;
    }
    std::string json(reinterpret_cast<const char*>(data), len);
    cJSON* root = cJSON_ParseWithLength(json.c_str(), json.size());
    if (root == nullptr) {
        SetResult(kInvalidJson, "json parse failed");
        return kInvalidJson;
    }

    cJSON* cmd_item = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(cmd_item) || cmd_item->valuestring == nullptr) {
        cJSON_Delete(root);
        SetResult(kBadParam, "missing cmd");
        return kBadParam;
    }
    const char* cmd = cmd_item->valuestring;
    Command out;

    if (strcmp(cmd, "page") == 0) {
        cJSON* p = cJSON_GetObjectItemCaseSensitive(root, "page");
        int id = cJSON_IsString(p) ? ResolvePage(p->valuestring) : -1;
        if (id < 0) {
            cJSON_Delete(root);
            SetResult(kBadParam, "bad page name");
            return kBadParam;
        }
        out.type = Command::kPage;
        out.page_id = id;
    } else if (strcmp(cmd, "key") == 0) {
        cJSON* k = cJSON_GetObjectItemCaseSensitive(root, "key");
        if (!cJSON_IsString(k)) {
            cJSON_Delete(root);
            SetResult(kBadParam, "missing key");
            return kBadParam;
        }
        const char* kn = k->valuestring;
        out.type = Command::kKey;
        if (strcmp(kn, "up") == 0) out.key = rawdraw::ButtonEvent::kUpClick;
        else if (strcmp(kn, "down") == 0) out.key = rawdraw::ButtonEvent::kDownClick;
        else if (strcmp(kn, "boot") == 0) out.key = rawdraw::ButtonEvent::kBootClick;
        else if (strcmp(kn, "boot_long") == 0) out.key = rawdraw::ButtonEvent::kBootLongPress;
        else {
            cJSON_Delete(root);
            SetResult(kBadParam, "bad key name");
            return kBadParam;
        }
    } else if (strcmp(cmd, "goto") == 0) {
        cJSON* d = cJSON_GetObjectItemCaseSensitive(root, "date");
        int y, m, day;
        if (!cJSON_IsString(d) || !ParseDate(d->valuestring, y, m, day)) {
            cJSON_Delete(root);
            SetResult(kBadParam, "bad date (need YYYY-MM-DD)");
            return kBadParam;
        }
        int view = 0;
        cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "view");
        if (cJSON_IsString(v)) {
            view = ResolveView(v->valuestring);
            if (view < 0) view = 0;
        }
        out.type = Command::kGoto;
        out.year = y; out.month = m; out.day = day; out.view = view;
    } else if (strcmp(cmd, "refresh") == 0) {
        out.type = Command::kRefresh;
    } else if (strcmp(cmd, "sleep") == 0) {
        out.type = Command::kSleep;
    } else if (strcmp(cmd, "status") == 0) {
        out.type = Command::kStatus;
    } else {
        cJSON_Delete(root);
        SetResult(kUnknownCmd, "unknown cmd");
        return kUnknownCmd;
    }

    cJSON_Delete(root);
    Status st = PushCommand(out);
    SetResult(st, st == kOk ? "queued" : "queue full");
    return st;
}

int Drain() {
    if (cmd_queue == nullptr) return 0;
    int count = 0;
    Command cmd;
    while (xQueueReceive(cmd_queue, &cmd, 0) == pdTRUE) {
        Execute(cmd);
        ++count;
        if (cmd.type == Command::kSleep) break;  // 深睡后不再处理
        if (count >= kQueueLength) break;
    }
    if (count > 0 && notify_cb != nullptr) {
        // kSleep 已在 Execute 内单独回传，避免重复
        Command last = cmd;
        if (last.type != Command::kSleep) NotifyStatus();
    }
    return count;
}

Status GetLastStatus() {
    return last_status.load(std::memory_order_acquire);
}

std::string GetLastMessage() {
    std::lock_guard<std::mutex> lock(result_mutex);
    return last_message;
}

uint16_t FillStatus(uint8_t* out, uint16_t cap) {
    if (out == nullptr || cap < sizeof(StatusSnapshot)) return 0;
    StatusSnapshot snap;
    BuildSnapshot(snap);
    memcpy(out, &snap, sizeof(snap));
    return sizeof(snap);
}

}  // namespace ble_control
