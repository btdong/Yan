/**
 * @file ble_control.h
 * @brief 远程控制命令层：BLE 线程入队，UI 线程消费
 *
 * 设计要点：
 *   - BLE GATT 回调运行在 Bluedroid BTC task，绝不能直接碰 framebuffer
 *     或调用 RawDrawUiManager::SwitchPage()/HandleInput() 等非线程安全方法。
 *   - 本模块提供线程安全的命令队列：BLE 线程 Enqueue()，UI 线程 Drain()。
 *   - Drain() 在 Application::Run() 的 1Hz 循环里调用，执行真正的页面切换。
 *   - 每条命令执行完后通过 NotifyCallback 回传状态快照（0xF004 notify）。
 *
 * 命令集（JSON，写入 0xF002 characteristic）：
 *   {"cmd":"page","page":"schedule|calendar|gallery|settings"}  切换页面
 *   {"cmd":"key","key":"up|down|boot|boot_long"}                  模拟按键
 *   {"cmd":"goto","date":"2026-11-30","view":"day|month|detail"} 跳到指定日期/视图
 *   {"cmd":"refresh"}                                             强制全刷
 *   {"cmd":"sleep"}                                               立即深睡
 *   {"cmd":"status"}                                              主动回传状态
 *
 * 状态回传：0xF004 characteristic（Read + Notify），二进制 StatusSnapshot。
 */
#ifndef BLE_CONTROL_H
#define BLE_CONTROL_H

#include <stdint.h>
#include <functional>
#include <string>

namespace ble_control {

/** 状态码，写入命令后可从 GetLastStatus() 读取 */
enum Status : uint8_t {
    kOk = 0,
    kInvalidJson = 1,
    kUnknownCmd = 2,
    kBadParam = 3,
    kBusy = 4,
};

/**
 * @brief 状态快照布局（32 字节，little-endian），供 0xF004 read/notify 使用。
 *        Python 侧：struct.unpack("<2sBBBBBHB BBBIB3s11s", ...) 见工具脚本。
 */
struct StatusSnapshot {
    uint8_t magic[2];        // 'B','C'
    uint8_t version;         // 1
    uint8_t last_status;     // Status
    uint8_t page_id;         // RawDrawPageId (Schedule=18 等)
    uint8_t view_mode;       // 0=day 1=month 2=detail（仅日程页有效）
    uint16_t year;           //
    uint8_t month;           //
    uint8_t day;             //
    uint8_t event_count;     // 当前日期日程数
    uint8_t battery;         // 0-100
    uint8_t wifi_connected;  // 0/1
    uint8_t ble_enabled;     // 0/1
    uint32_t schedule_version;
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t fw_patch;
    uint8_t reserved[11];
} __attribute__((packed));

static_assert(sizeof(StatusSnapshot) == 32, "StatusSnapshot must be 32 bytes");

/** 通知回调：命令执行后回传快照，运行在 UI 线程 */
using NotifyCallback = std::function<void(const uint8_t* data, uint16_t len)>;
void SetNotifyCallback(NotifyCallback callback);

/**
 * @brief 由 BLE (BTC task) 调用：把一条 JSON 命令放入队列。
 *        线程安全。仅做解析与入队，不触碰 UI。
 * @param data JSON 字节
 * @param len  字节数
 * @return 状态码
 */
Status Enqueue(const uint8_t* data, uint16_t len);

/**
 * @brief 由 UI 线程（Application::Run）调用：消费队列并执行页面操作。
 *        必须在主循环里周期性调用（建议 1Hz）。
 * @return 本次执行的命令条数
 */
int Drain();

/** 最近一次命令的状态（线程安全快照） */
Status GetLastStatus();

/** 最近一次命令的可读描述，便于上位机排查 */
std::string GetLastMessage();

/**
 * @brief 填充状态快照字节，供 GATT 0xF004 read 返回。
 *        线程安全，可在 BTC task 调用。
 * @param out 输出缓冲区
 * @param cap 缓冲区容量
 * @return 写入的字节数
 */
uint16_t FillStatus(uint8_t* out, uint16_t cap);

/** 初始化（队列与锁），幂等 */
void Init();

}  // namespace ble_control

#endif  // BLE_CONTROL_H
