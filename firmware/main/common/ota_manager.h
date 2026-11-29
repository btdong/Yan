#pragma once

// OTA firmware update + rollback confirmation for NOTE4C schedule firmware.
//
// Two responsibilities:
//   1. Rollback confirmation chain (the missing piece in upstream firmware):
//      after an OTA the new app boots in ESP_OTA_IMG_PENDING_VERIFY state. We
//      observe it for a window while the main loop feeds a heartbeat; only if
//      the app is alive AND rendering do we call
//      esp_ota_mark_app_valid_cancel_rollback(). If it white-screens or hangs,
//      no confirmation happens and the bootloader rolls back on next reboot.
//   2. A Wi-Fi HTTP OTA endpoint that writes ONLY the spare ota slot, verifies
//      SHA256 before committing, and never touches the assets (schedule/photo)
//      or nvs (Wi-Fi credentials) partitions.
//
// All HTTP OTA traffic is routed through the existing httpd instance started
// by ApTransferServer; see RegisterHttpApi().

#include <cstddef>
#include <cstdint>
#include <string>

namespace ota_manager {

enum class State {
    kIdle = 0,
    kBegun,      // esp_ota_begin called, receiving chunks
    kCommitted,  // boot partition switched, awaiting reboot
    kError,
};

const char* StateName(State s);

// ---- Boot-time rollback confirmation -------------------------------------

// Call once at the end of Application::Initialize(). If the running partition
// is in PENDING_VERIFY (i.e. this boot came from an OTA), starts the observation
// timer. No-op for a normal/valid boot.
void Init();

// Call every second from Application::Run() to prove the main loop is alive.
void FeedHeartbeat();

// Call whenever the EPD refresh pipeline completes a cycle (wired to
// CustomLcdDisplay::SetOnRefreshIdle). Combined with FeedHeartbeat this proves
// BOTH the main loop and the screen rendering pipeline are alive — a firmware
// that white-screens (render task dead) never pulses and is never confirmed.
void PulseRender();

// Confirm the running firmware immediately (used before deep sleep: being able
// to reach sleep proves the firmware is healthy). No-op if not pending.
void ConfirmBootNow();

bool IsPendingVerify();
bool WasRollbackDetected();  // true if bootloader rolled back into this app

// ---- HTTP OTA session -----------------------------------------------------

bool Begin(uint32_t image_size, const std::string& sha256_hex, std::string& error);
bool WriteChunk(uint32_t offset, const uint8_t* data, size_t len, std::string& error);
bool Commit(std::string& error);
void Abort();

State GetState();
uint32_t GetReceivedBytes();
uint32_t GetExpectedSize();
const std::string& GetExpectedSha256();
const std::string& GetTargetLabel();
const std::string& GetLastError();
std::string GetStatusJson();

// Register the following routes on the shared httpd instance:
//   GET  /api/ota/status
//   POST /api/ota/begin      {"size":N,"sha256":"...hex..."}
//   POST /api/ota/data?offset=N   (raw binary body)
//   POST /api/ota/commit     {"reboot":true|false}
//   POST /api/ota/abort
void RegisterHttpApi(void* httpd_handle);

}  // namespace ota_manager
