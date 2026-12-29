#include "pocket_events.h"

#include <atomic>
#include <cstring>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "pocket_store.h"

namespace pocket {
namespace {

constexpr const char* TAG = "PocketSse";

std::atomic<bool> s_run{false};
std::atomic<bool> s_kick{false};
std::atomic<bool> s_task_alive{false};
std::atomic<int64_t> s_last_byte_us{0};
RosterDiffCb s_cb = nullptr;

// 解析一筆 "data: {...}" 的 sessions.changed 事件並回呼。
void HandleEventLine(const std::string& json, bool* first_done) {
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr) return;
    cJSON* type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "sessions.changed") != 0) {
        cJSON_Delete(root);
        return;
    }
    cJSON* data = cJSON_GetObjectItem(root, "data");
    std::vector<SessionInfo> ups;
    std::vector<std::string> removed;
    if (cJSON_IsObject(data)) {
        cJSON* arr = cJSON_GetObjectItem(data, "upserted");
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, arr) {
            if (!cJSON_IsObject(item)) continue;
            SessionInfo s;
            auto gets = [&](const char* k) -> std::string {
                cJSON* v = cJSON_GetObjectItem(item, k);
                return cJSON_IsString(v) ? v->valuestring : "";
            };
            s.id = gets("id");
            s.provider = gets("provider");
            s.title = gets("title");
            s.activity = gets("activity");
            s.summary = gets("last_turn_summary");
            cJSON* rs = cJSON_GetObjectItem(item, "read_state");
            if (cJSON_IsObject(rs)) {
                auto num = [&](const char* k) -> double {
                    cJSON* v = cJSON_GetObjectItem(rs, k);
                    return cJSON_IsNumber(v) ? v->valuedouble : 0;
                };
                s.unread = num("incoming_seq") > num("last_read_seq") ||
                           num("incoming_ts") > num("last_read_ts") + 0.5;
            }
            if (!s.id.empty()) ups.push_back(std::move(s));
        }
        cJSON* rm = cJSON_GetObjectItem(data, "removed");
        cJSON_ArrayForEach(item, rm) {
            if (cJSON_IsString(item)) removed.emplace_back(item->valuestring);
        }
    }
    cJSON_Delete(root);
    if (s_cb != nullptr && (!ups.empty() || !removed.empty() || !*first_done)) {
        s_cb(ups, removed, !*first_done);
        *first_done = true;
    }
}

// 讀一條 SSE 連線直到斷線/被叫停。回傳是否曾收到 byte(供退避重置)。
bool StreamOnce(const std::string& base, const std::string& token) {
    const std::string url = base + "/app/v2/sessions/roster/events";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 8000;  // keepalive 2s,8 秒收不到 byte 即判死
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == nullptr) return false;
    std::string bearer = "Bearer " + token;
    esp_http_client_set_header(h, "Authorization", bearer.c_str());
    esp_http_client_set_header(h, "Accept", "text/event-stream");
    bool got_bytes = false;
    if (esp_http_client_open(h, 0) == ESP_OK &&
        esp_http_client_fetch_headers(h) >= 0 &&
        esp_http_client_get_status_code(h) == 200) {
        ESP_LOGI(TAG, "roster sse connected");
        std::string acc;
        bool first_done = false;
        char chunk[512];
        while (s_run.load()) {
            int n = esp_http_client_read(h, chunk, sizeof(chunk));
            if (n <= 0) break;  // 斷線或 8s 無 byte
            got_bytes = true;
            s_last_byte_us = esp_timer_get_time();
            acc.append(chunk, static_cast<size_t>(n));
            // 事件以空行分隔;": keepalive" 註解行只更新判活
            size_t pos;
            while ((pos = acc.find('\n')) != std::string::npos) {
                std::string line = acc.substr(0, pos);
                acc.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("data: ", 0) == 0) {
                    HandleEventLine(line.substr(6), &first_done);
                }
            }
            if (acc.size() > 96 * 1024) acc.clear();  // 異常防線
        }
    } else {
        ESP_LOGW(TAG, "roster sse connect failed (%d)",
                 esp_http_client_get_status_code(h));
    }
    esp_http_client_cleanup(h);
    return got_bytes;
}

void SseTask(void*) {
    int fail = 0;
    while (s_run.load()) {
        auto info = Load();
        if (info.token.empty()) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        bool got = StreamOnce(info.host, info.token);
        if (!s_run.load()) break;
        // 活得夠久(>60s)就重置退避;否則指數退避 min(30, 2^n)
        if (got && (esp_timer_get_time() - t0) > 60LL * 1000 * 1000) fail = 0;
        else if (fail < 5) ++fail;
        int delay_s = 1 << fail;
        if (delay_s > 30) delay_s = 30;
        ESP_LOGI(TAG, "roster sse reconnect in %ds", delay_s);
        for (int i = 0; i < delay_s * 10 && s_run.load(); ++i) {
            if (s_kick.exchange(false)) {
                fail = 0;  // WiFi 剛連上:清退避立刻重連
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    s_task_alive = false;
    ESP_LOGI(TAG, "roster sse task exit");
    vTaskDelete(nullptr);
}

}  // namespace

void StartRosterSse(RosterDiffCb cb) {
    s_cb = cb;
    if (s_task_alive.load()) {
        s_run = true;
        return;
    }
    s_run = true;
    s_task_alive = true;
    if (xTaskCreate(SseTask, "pocket_sse", 12288, nullptr, 4, nullptr) != pdPASS) {
        s_task_alive = false;
        s_run = false;
    }
}

void StopRosterSse() { s_run = false; }

void KickRosterSse() { s_kick = true; }

bool RosterSseHealthy() {
    if (!s_run.load() || !s_task_alive.load()) return false;
    const int64_t last = s_last_byte_us.load();
    if (last == 0) return false;  // 還沒收過任何 byte,不能謊稱「即時」
    return (esp_timer_get_time() - last) < 10LL * 1000 * 1000;
}

bool ProbeSse(const std::string& base, const std::string& token, int* latency_ms) {
    const std::string url =
        base + "/app/v2/sessions/_/events?profile=probe&since_seq=0";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 3500;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 1024;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == nullptr) return false;
    std::string bearer = "Bearer " + token;
    esp_http_client_set_header(h, "Authorization", bearer.c_str());
    esp_http_client_set_header(h, "Accept", "text/event-stream");
    bool ok = false;
    int64_t t0 = esp_timer_get_time();
    if (esp_http_client_open(h, 0) == ESP_OK &&
        esp_http_client_fetch_headers(h) >= 0 &&
        esp_http_client_get_status_code(h) == 200) {
        char buf[128];
        int n = esp_http_client_read(h, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            ok = strstr(buf, "pocket-sse-probe") != nullptr;
        }
    }
    if (latency_ms != nullptr) {
        *latency_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    }
    esp_http_client_cleanup(h);
    return ok;
}

}  // namespace pocket
