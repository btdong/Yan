/**
 * @file http_control.h
 * @brief 局域网 HTTP 控制面：与 BLE 控制共用同一个命令队列
 *
 * 为什么存在：
 *   这是一台**桌面设备**——位置固定、Wi-Fi 常连、人就在旁边。此时 BLE 的唯一优势
 *   （无需基础设施）不成立，而 BLE 只有 10 米，远程用不上。所以控制的主通道是
 *   Wi-Fi HTTP，BLE 降级为"近场备用"。
 *
 * 设计要点：
 *   - HTTP handler 跑在 httpd 任务里，**不能**直接碰 framebuffer 或 UI 管理器。
 *   - 因此命令统一交给 `ble_control::Enqueue()`（它本来就是"别的任务入队、UI 线程
 *     在 Application::Run() 里 Drain()"的线程安全队列），这样两套入口共用一套语义、
 *     一套执行路径，不会出现"BLE 能做的 HTTP 做不了"。
 *   - 只读查询（status）同步返回，避免等下一拍主循环。
 *
 * 路由：
 *   GET  /api/control?token=XXXXXX&cmd=status     读取 32 字节状态快照（转 JSON）
 *   GET  /api/control?token=XXXXXX&cmd=help       列出可用命令
 *   POST /api/control                             body 为 JSON 命令，等价于 BLE 的 0xF002
 *                                                 token 走查询参数或 X-Control-Token 头
 *   GET  /api/pair                                **仅 AP 模式**返回配对码；LAN 模式返回 403
 *
 * 命令集（与 BLE 完全一致，见 ble_control.h）：page / key / goto / refresh / sleep
 *
 * 认证：
 *   6 位配对码，首次开机生成并存 NVS（namespace `yanctl`，key `token`），开机日志打印一次。
 *   已知局限：AP 模式下的 /api/pair 只要连上热点就能取码，而热点密码是上游硬编码的
 *   `12345678`。也就是说这里的信任边界是"物理近场"，不是密码学。局域网（STA）模式下
 *   必须手工填一次配对码。
 */
#ifndef HTTP_CONTROL_H
#define HTTP_CONTROL_H

#include <string>

namespace http_control {

/** 读取或生成配对码（幂等，需要 NVS 已初始化） */
void EnsureToken();

/** 当前配对码，6 位数字；未初始化时返回空串 */
const std::string& GetToken();

/**
 * @brief 在已启动的 httpd 上挂载控制路由。
 * @param httpd_handle httpd 实例句柄（与传图/日程/OTA 共用）
 * @param ap_mode      true 表示当前是 AP 传图模式，允许 /api/pair 取码
 * @return 是否至少成功挂载了主路由
 */
bool RegisterHttpApi(void* httpd_handle, bool ap_mode);

}  // namespace http_control

#endif  // HTTP_CONTROL_H
