#include "ota_manager.h"

#include <esp_log.h>
#include <esp_err.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <nvs.h>
#include <cJSON.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_http_server.h>

#include <psa/crypto.h>

// Hash API note: ESP-IDF 5.x shipped mbedTLS 2.28 (mbedtls_sha256_*_ret),
// ESP-IDF 6.0 ships mbedTLS 4.x where <mbedtls/sha256.h> is now a *private*
// header and the public hash API is PSA Crypto. PSA_ALG_SHA_256 exists in both
// mbedTLS 3 and 4, so going through PSA keeps this portable across IDF versions.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static const char* kTag = "ota_mgr";

// Observation window after an OTA boot. The main loop must keep feeding the
// heartbeat during this window for the firmware to be confirmed valid.
static constexpr int64_t kObserveWindowUs = 15LL * 1000000LL;      // 15 s
static constexpr uint32_t kMinHeartbeats = 5;
static constexpr int64_t kObserveTimeoutUs = 180LL * 1000000LL;    // 3 min

// Max accepted firmware image: the ota slot is 0x3f0000 (3.94 MB). Leave a
// small margin so a corrupt oversized image is rejected before esp_ota_begin.
static constexpr uint32_t kMaxImageSize = 0x3E0000;  // 3.875 MB

static constexpr const char* kNvsNamespace = "ota_mgr";
static constexpr const char* kNvsPendingSlot = "pending_slot";  // NVS key for target label
static constexpr const char* kNvsLastGood = "last_good";        // NVS key for confirmed label

namespace {

ota_manager::State g_state = ota_manager::State::kIdle;
esp_ota_handle_t g_ota_handle = 0;
const esp_partition_t* g_target = nullptr;

uint32_t g_expected_size = 0;
uint32_t g_received = 0;
std::string g_expected_sha;
std::string g_target_label;
std::string g_last_error;

// Confirmation can be triggered from the main loop (FeedHeartbeat) and from
// the esp_timer task (ConfirmBootNow via EnterScheduledSleep), so shared flags
// must be atomic.
std::atomic<bool> g_pending_verify{false};
bool g_rollback_detected = false;
int64_t g_observe_start_us = 0;
std::atomic<int64_t> g_last_heartbeat_us{0};
std::atomic<uint32_t> g_heartbeat_count{0};
std::atomic<uint32_t> g_render_pulses{0};
bool g_confirm_logged = false;

psa_hash_operation_t g_sha_op = PSA_HASH_OPERATION_INIT;
bool g_sha_active = false;

bool ShaStart() {
    // Idempotent; needed before the first PSA call in the process.
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    psa_hash_abort(&g_sha_op);  // release anything left from a previous session
    g_sha_op = psa_hash_operation_init();
    return psa_hash_setup(&g_sha_op, PSA_ALG_SHA_256) == PSA_SUCCESS;
}

bool ShaUpdate(const void* data, size_t len) {
    if (!g_sha_active) return false;
    return psa_hash_update(&g_sha_op, static_cast<const uint8_t*>(data), len) == PSA_SUCCESS;
}

bool ShaFinish(uint8_t out[32]) {
    size_t olen = 0;
    psa_status_t st = psa_hash_finish(&g_sha_op, out, 32, &olen);
    g_sha_active = false;
    return st == PSA_SUCCESS && olen == 32;
}

void ShaAbort() {
    if (g_sha_active) {
        psa_hash_abort(&g_sha_op);
        g_sha_active = false;
    }
}

void SendJson(httpd_req_t* req, const std::string& json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, json.c_str(), HTTPD_RESP_USE_STRLEN);
}

std::string ReadBody(httpd_req_t* req, size_t cap) {
    size_t total = req->content_len;
    if (total == 0 || total > cap) return "";
    std::string body;
    body.resize(total);
    size_t remain = total;
    size_t off = 0;
    while (remain > 0) {
        int got = httpd_req_recv(req, &body[off], (int)std::min<size_t>(remain, 4096));
        if (got <= 0) return "";
        off += (size_t)got;
        remain -= (size_t)got;
    }
    return body;
}

void NvsSetStr(const char* key, const std::string& value) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, value.c_str());
    nvs_commit(h);
    nvs_close(h);
}

std::string NvsGetStr(const char* key) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return "";
    size_t len = 0;
    if (nvs_get_str(h, key, nullptr, &len) != ESP_OK || len == 0) {
        nvs_close(h);
        return "";
    }
    std::string out(len, '\0');
    nvs_get_str(h, key, &out[0], &len);
    nvs_close(h);
    out.resize(strlen(out.c_str()));
    return out;
}

void NvsEraseKey(const char* key) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

bool HexToBytes(const std::string& hex, uint8_t* out, size_t out_len) {
    if (hex.size() != out_len * 2) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < out_len; ++i) {
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

void ResetSession() {
    ShaAbort();
    if (g_ota_handle != 0) {
        // Release the ota_ops entry. For an already-ended handle this returns
        // ESP_ERR_NOT_FOUND (harmless); for a live/failed handle it frees the
        // leaked list entry.
        esp_ota_abort(g_ota_handle);
        g_ota_handle = 0;
    }
    g_state = ota_manager::State::kIdle;
    g_target = nullptr;
    g_expected_size = 0;
    g_received = 0;
    g_expected_sha.clear();
    g_target_label.clear();
    g_last_error.clear();
}

// ---- HTTP handlers -------------------------------------------------------

esp_err_t StatusHandler(httpd_req_t* req) {
    SendJson(req, ota_manager::GetStatusJson());
    return ESP_OK;
}

esp_err_t BeginHandler(httpd_req_t* req) {
    std::string body = ReadBody(req, 4096);
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) {
        SendJson(req, "{\"ok\":false,\"error\":\"invalid json\"}");
        return ESP_OK;
    }
    const cJSON* size_item = cJSON_GetObjectItemCaseSensitive(root, "size");
    const cJSON* sha_item = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    if (!cJSON_IsNumber(size_item) || !cJSON_IsString(sha_item)) {
        cJSON_Delete(root);
        SendJson(req, "{\"ok\":false,\"error\":\"missing size or sha256\"}");
        return ESP_OK;
    }
    std::string error;
    bool ok = ota_manager::Begin((uint32_t)size_item->valuedouble,
                                 sha_item->valuestring, error);
    cJSON_Delete(root);
    std::string reply = ok
        ? "{\"ok\":true,\"target\":\"" + ota_manager::GetTargetLabel() + "\"}"
        : "{\"ok\":false,\"error\":\"" + error + "\"}";
    SendJson(req, reply);
    return ESP_OK;
}

esp_err_t DataHandler(httpd_req_t* req) {
    char query[128] = {};
    uint32_t offset = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char value[32] = {};
        if (httpd_query_key_value(query, "offset", value, sizeof(value)) == ESP_OK) {
            offset = (uint32_t)strtoul(value, nullptr, 10);
        }
    }
    // 64 KB per chunk caps memory and keeps httpd responsive.
    std::string body = ReadBody(req, 64 * 1024);
    std::string error;
    bool ok = ota_manager::WriteChunk(offset,
                                      reinterpret_cast<const uint8_t*>(body.data()),
                                      body.size(), error);
    std::string reply = ok
        ? "{\"ok\":true,\"received\":" + std::to_string(ota_manager::GetReceivedBytes()) + "}"
        : "{\"ok\":false,\"error\":\"" + error + "\"}";
    SendJson(req, reply);
    return ESP_OK;
}

esp_err_t CommitHandler(httpd_req_t* req) {
    std::string body = ReadBody(req, 1024);
    bool reboot = true;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root) {
        const cJSON* rb = cJSON_GetObjectItemCaseSensitive(root, "reboot");
        if (cJSON_IsBool(rb)) reboot = cJSON_IsTrue(rb);
        cJSON_Delete(root);
    }
    std::string error;
    bool ok = ota_manager::Commit(error);
    std::string reply = ok
        ? "{\"ok\":true,\"reboot\":" + std::string(reboot ? "true" : "false") + "}"
        : "{\"ok\":false,\"error\":\"" + error + "\"}";
    SendJson(req, reply);
    if (ok && reboot) {
        esp_timer_handle_t t = nullptr;
        esp_timer_create_args_t args = {};
        args.callback = [](void*) { esp_restart(); };
        args.name = "ota_reboot";
        if (esp_timer_create(&args, &t) == ESP_OK) {
            esp_timer_start_once(t, 1200000ULL);  // 1.2 s: let HTTP response flush
        } else {
            // 极端内存不足时无法建定时器，仍要确保重启让新固件生效
            ESP_LOGE(kTag, "reboot timer create failed; restarting immediately");
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    }
    return ESP_OK;
}

esp_err_t AbortHandler(httpd_req_t* req) {
    ota_manager::Abort();
    SendJson(req, "{\"ok\":true}");
    return ESP_OK;
}

httpd_uri_t MakeRoute(const char* uri, httpd_method_t method, esp_err_t (*fn)(httpd_req_t*)) {
    httpd_uri_t r = {};
    r.uri = uri;
    r.method = method;
    r.handler = fn;
    return r;
}

}  // namespace

namespace ota_manager {

const char* StateName(State s) {
    switch (s) {
        case State::kIdle:      return "idle";
        case State::kBegun:     return "receiving";
        case State::kCommitted: return "committed";
        case State::kError:     return "error";
        default:                return "unknown";
    }
}

void Init() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        ESP_LOGE(kTag, "No running app partition");
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Cannot read OTA image state: %s", esp_err_to_name(err));
    }

    // Rollback detection: a pending_slot recorded by Commit() that differs from
    // the running partition means the bootloader rolled back on the last boot.
    std::string pending = NvsGetStr(kNvsPendingSlot);
    std::string running_label = running->label;  // label is a fixed char[] array
    if (!pending.empty() && !running_label.empty() && pending != running_label) {
        g_rollback_detected = true;
        ESP_LOGE(kTag, "ROLLBACK DETECTED: expected slot '%s', running '%s'",
                 pending.c_str(), running_label.c_str());
        NvsEraseKey(kNvsPendingSlot);
    }

    g_pending_verify = (state == ESP_OTA_IMG_PENDING_VERIFY);
    g_observe_start_us = esp_timer_get_time();
    g_last_heartbeat_us = g_observe_start_us;
    g_heartbeat_count = 0;
    g_render_pulses = 0;
    g_confirm_logged = false;

    if (g_pending_verify) {
        ESP_LOGW(kTag, "Firmware in PENDING_VERIFY — observing %lld s before confirming",
                 (long long)(kObserveWindowUs / 1000000LL));
    } else {
        ESP_LOGI(kTag, "Running slot '%s' state=%d — no confirmation needed",
                 running_label.c_str(), (int)state);
    }
}

void PulseRender() {
    ++g_render_pulses;
}

void FeedHeartbeat() {
    g_last_heartbeat_us = esp_timer_get_time();
    ++g_heartbeat_count;
    if (!g_pending_verify) return;

    int64_t elapsed = g_last_heartbeat_us.load() - g_observe_start_us;
    uint32_t beats = g_heartbeat_count.load();
    uint32_t pulses = g_render_pulses.load();
    if (elapsed < kObserveWindowUs) return;

    // Window elapsed. Confirmation requires BOTH liveness signals:
    //   - main loop heartbeats (firmware not hung), AND
    //   - EPD refresh pulses (screen actually rendering, not white-screened).
    // A firmware that boots but renders nothing (wrong panel driver, dead
    // render task) has heartbeats but no render pulses, so it is NOT confirmed
    // and the bootloader rolls back on the next reboot. Both signals are only
    // advanced by live application tasks, so a wedged firmware cannot fake them.
    if (beats >= kMinHeartbeats && pulses >= 1) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            g_pending_verify = false;
            NvsEraseKey(kNvsPendingSlot);
            NvsSetStr(kNvsLastGood, esp_ota_get_running_partition()->label);
            if (!g_confirm_logged) {
                ESP_LOGI(kTag, "Firmware CONFIRMED VALID; rollback cancelled "
                               "(%u heartbeats, %u render pulses)",
                         beats, pulses);
                g_confirm_logged = true;
            }
        } else {
            ESP_LOGE(kTag, "mark_app_valid failed: %s", esp_err_to_name(err));
        }
    } else if (elapsed > kObserveTimeoutUs && !g_confirm_logged) {
        // Observation timed out without meeting both health signals. Deliberately
        // do NOT confirm: leave the partition in PENDING_VERIFY so a reboot makes
        // the bootloader roll back to the previous slot.
        ESP_LOGE(kTag, "Firmware UNHEALTHY after %lld s (heartbeats=%u, render_pulses=%u) — "
                       "NOT confirming; reboot will roll back",
                 (long long)(elapsed / 1000000LL), beats, pulses);
        g_confirm_logged = true;  // log once; g_pending_verify stays true
    }
}

void ConfirmBootNow() {
    if (!g_pending_verify) return;
    // Do not let a bad image escape rollback by sleeping before the observation
    // window completes. Only confirm early if both health signals already met;
    // otherwise keep PENDING_VERIFY and let a normal reboot trigger rollback.
    uint32_t beats = g_heartbeat_count.load();
    uint32_t pulses = g_render_pulses.load();
    if (beats < kMinHeartbeats || pulses < 1) {
        ESP_LOGW(kTag, "Pre-sleep confirm skipped: health not established "
                       "(heartbeats=%u, render_pulses=%u)",
                 beats, pulses);
        return;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        g_pending_verify = false;
        NvsEraseKey(kNvsPendingSlot);
        const esp_partition_t* r = esp_ota_get_running_partition();
        if (r) NvsSetStr(kNvsLastGood, r->label);
        ESP_LOGI(kTag, "Firmware confirmed valid before sleep");
    } else {
        ESP_LOGW(kTag, "Pre-sleep confirm failed: %s", esp_err_to_name(err));
    }
}

bool IsPendingVerify() { return g_pending_verify.load(); }

bool WasRollbackDetected() { return g_rollback_detected; }

bool Begin(uint32_t image_size, const std::string& sha256_hex, std::string& error) {
    if (g_state != State::kIdle) {
        error = "OTA already in progress (state=" + std::string(StateName(g_state)) + ")";
        return false;
    }
    if (image_size == 0 || image_size > kMaxImageSize) {
        error = "image size out of range";
        return false;
    }
    if (sha256_hex.size() != 64) {
        error = "sha256 must be 64 hex chars";
        return false;
    }
    uint8_t digest[32] = {};
    if (!HexToBytes(sha256_hex, digest, sizeof(digest))) {
        error = "sha256 contains invalid hex";
        return false;
    }

    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        error = "no running partition";
        return false;
    }
    const esp_partition_t* target = esp_ota_get_next_update_partition(running);
    if (!target) {
        error = "no spare OTA partition";
        return false;
    }
    if (image_size > target->size) {
        error = "image larger than OTA slot";
        return false;
    }

    if (!ShaStart()) {
        error = "sha256 init failed";
        return false;
    }
    g_sha_active = true;

    esp_err_t err = esp_ota_begin(target, image_size, &g_ota_handle);
    if (err != ESP_OK) {
        error = std::string("esp_ota_begin: ") + esp_err_to_name(err);
        ShaAbort();
        return false;
    }

    g_target = target;
    g_target_label = target->label;  // label is a fixed char[] array
    g_expected_size = image_size;
    g_expected_sha = sha256_hex;
    for (char& c : g_expected_sha) {
        if (c >= 'A' && c <= 'F') c = c - 'A' + 'a';
    }
    g_received = 0;
    g_last_error.clear();
    g_state = State::kBegun;

    ESP_LOGI(kTag, "OTA begun: target='%s' size=%u sha256=%s",
             g_target_label.c_str(), image_size, g_expected_sha.c_str());
    return true;
}

bool WriteChunk(uint32_t offset, const uint8_t* data, size_t len, std::string& error) {
    if (g_state != State::kBegun) {
        error = "no OTA session in progress";
        return false;
    }
    if (offset != g_received) {
        error = "out-of-order chunk: got offset " + std::to_string(offset) +
                ", expected " + std::to_string(g_received);
        return false;
    }
    if (len == 0) return true;
    if (g_received + len > g_expected_size) {
        error = "chunk exceeds declared image size";
        return false;
    }

    esp_err_t err = esp_ota_write(g_ota_handle, data, len);
    if (err != ESP_OK) {
        error = std::string("esp_ota_write: ") + esp_err_to_name(err);
        g_state = State::kError;
        g_last_error = error;
        return false;
    }
    if (!ShaUpdate(data, len)) {
        error = "sha256 update failed";
        g_state = State::kError;
        g_last_error = error;
        return false;
    }
    g_received += (uint32_t)len;
    return true;
}

bool Commit(std::string& error) {
    if (g_state != State::kBegun) {
        error = "no OTA session in progress";
        return false;
    }
    if (g_received != g_expected_size) {
        error = "incomplete image: got " + std::to_string(g_received) +
                ", expected " + std::to_string(g_expected_size);
        return false;
    }

    uint8_t digest[32] = {};
    if (!ShaFinish(digest)) {
        error = "sha256 finalize failed";
        esp_ota_abort(g_ota_handle);
        g_ota_handle = 0;
        g_state = State::kError;
        g_last_error = error;
        return false;
    }

    char hex[65] = {};
    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, sizeof(hex) - i * 2, "%02x", digest[i]);
    if (strcmp(hex, g_expected_sha.c_str()) != 0) {
        error = std::string("SHA256 mismatch: got ") + hex + ", expected " + g_expected_sha;
        esp_ota_abort(g_ota_handle);
        g_ota_handle = 0;
        g_state = State::kError;
        g_last_error = error;
        ESP_LOGE(kTag, "%s", error.c_str());
        return false;
    }

    esp_err_t err = esp_ota_end(g_ota_handle);
    g_ota_handle = 0;
    if (err != ESP_OK) {
        error = std::string("esp_ota_end: ") + esp_err_to_name(err);
        g_state = State::kError;
        g_last_error = error;
        return false;
    }

    err = esp_ota_set_boot_partition(g_target);
    if (err != ESP_OK) {
        error = std::string("esp_ota_set_boot_partition: ") + esp_err_to_name(err);
        g_state = State::kError;
        g_last_error = error;
        return false;
    }

    // Record the intended boot slot so the next boot can detect a rollback.
    NvsSetStr(kNvsPendingSlot, g_target_label);

    g_state = State::kCommitted;
    ESP_LOGI(kTag, "OTA COMMITTED: boot partition -> '%s'; awaiting reboot",
             g_target_label.c_str());
    return true;
}

void Abort() {
    // ResetSession aborts any live handle regardless of state (kBegun or kError).
    ESP_LOGW(kTag, "OTA aborted");
    ResetSession();
}

State GetState() { return g_state; }
uint32_t GetReceivedBytes() { return g_received; }
uint32_t GetExpectedSize() { return g_expected_size; }
const std::string& GetExpectedSha256() { return g_expected_sha; }
const std::string& GetTargetLabel() { return g_target_label; }
const std::string& GetLastError() { return g_last_error; }

std::string GetStatusJson() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    std::string running_label = running ? running->label : "";  // label is a fixed char[] array
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (running) esp_ota_get_state_partition(running, &state);

    std::string out = "{";
    out += "\"ok\":true,";
    out += "\"state\":\"" + std::string(StateName(g_state)) + "\",";
    out += "\"running\":\"" + running_label + "\",";
    out += "\"img_state\":" + std::to_string((int)state) + ",";
    out += "\"pending_verify\":" + std::string(g_pending_verify ? "true" : "false") + ",";
    out += "\"rollback_detected\":" + std::string(g_rollback_detected ? "true" : "false") + ",";
    out += "\"received\":" + std::to_string(g_received) + ",";
    out += "\"size\":" + std::to_string(g_expected_size) + ",";
    out += "\"target\":\"" + g_target_label + "\",";
    out += "\"heartbeats\":" + std::to_string(g_heartbeat_count.load());
    out += ",\"render_pulses\":" + std::to_string(g_render_pulses.load());
    if (!g_last_error.empty()) {
        out += ",\"error\":\"" + g_last_error + "\"";
    }
    out += "}";
    return out;
}

void RegisterHttpApi(void* handle) {
    httpd_handle_t server = static_cast<httpd_handle_t>(handle);
    if (!server) return;

    httpd_uri_t status = MakeRoute("/api/ota/status", HTTP_GET, StatusHandler);
    if (httpd_register_uri_handler(server, &status) != ESP_OK)
        ESP_LOGE(kTag, "register GET /api/ota/status failed");

    httpd_uri_t begin = MakeRoute("/api/ota/begin", HTTP_POST, BeginHandler);
    if (httpd_register_uri_handler(server, &begin) != ESP_OK)
        ESP_LOGE(kTag, "register POST /api/ota/begin failed");

    httpd_uri_t data = MakeRoute("/api/ota/data", HTTP_POST, DataHandler);
    if (httpd_register_uri_handler(server, &data) != ESP_OK)
        ESP_LOGE(kTag, "register POST /api/ota/data failed");

    httpd_uri_t commit = MakeRoute("/api/ota/commit", HTTP_POST, CommitHandler);
    if (httpd_register_uri_handler(server, &commit) != ESP_OK)
        ESP_LOGE(kTag, "register POST /api/ota/commit failed");

    httpd_uri_t abort = MakeRoute("/api/ota/abort", HTTP_POST, AbortHandler);
    if (httpd_register_uri_handler(server, &abort) != ESP_OK)
        ESP_LOGE(kTag, "register POST /api/ota/abort failed");

    ESP_LOGI(kTag, "OTA HTTP API ready: /api/ota/*");
}

}  // namespace ota_manager
