// 网络：Wi-Fi 连接 + 局域网 HTTP 接口
//
// 本固件常在线：Wi-Fi 与 HTTP 服务从启动一直保持到断电。
// 掉线由主循环后台重连；没有凭据时开配网热点，配置完自动重启。
//
// 接口刻意做得薄：日程是唯一的数据，不需要 REST 资源树。

#pragma once

#include <cstdint>
#include <esp_err.h>
#include <esp_http_server.h>

namespace yan {

class Net {
public:
    static Net& Instance();

    esp_err_t Init();

    // 连 Wi-Fi。timeout_ms 内连不上就返回 false，主循环稍后重试。
    bool Connect(int timeout_ms = 15000);
    void Disconnect();
    bool Connected() const;

    // Wi-Fi 断连时由事件处理器调用：必须清掉 connected_，
    // 否则主循环的重连条件永远不成立，设备会永久离线。
    void MarkDisconnected();

    esp_err_t StartServer();
    void StopServer();

    // 用 SNTP 校时，并把结果写进 PCF8563。
    // 连不上网络时保持 RTC 走时，不影响日程显示。
    bool SyncTime(int timeout_ms = 8000);

    const char* Ip() const { return ip_; }
    bool ProvisioningApActive() const { return ap_mode_; }

    // 配网写入（HTTP handler 需要调用）
    esp_err_t LoadCredentials(char* ssid, size_t ssid_len, char* pass, size_t pass_len);
    esp_err_t SaveCredentials(const char* ssid, const char* pass);

private:
    Net() = default;

    esp_err_t StartProvisioningAp();

    httpd_handle_t server_ = nullptr;
    bool connected_ = false;
    bool ap_mode_ = false;
    char ip_[16] = "0.0.0.0";
};

}  // namespace yan
