#include "pocket_qr.h"

#include <atomic>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "quirc.h"

#include "camera_screen/camera_screen.h"

namespace pocketqr {
namespace {

constexpr const char* TAG = "PocketQr";

std::atomic<bool> s_running{false};
std::atomic<bool> s_frame_ready{false};
std::atomic<bool> s_task_alive{false};
SemaphoreHandle_t s_sem = nullptr;
uint8_t* s_gray = nullptr;  // PSRAM,w*h
int s_w = 0, s_h = 0;
DecodedCb s_cb = nullptr;
char* s_decoded = nullptr;  // lv_async 載荷
int64_t s_last_stop_us = 0;

// 相機 worker 上的回呼:解碼器閒著才轉灰階(RGB888 → luma),然後叫醒
// 解碼 task。必須快、不可阻塞。
void FrameSink(const uint8_t* rgb888, int w, int h, void*) {
    if (!s_running.load() || s_frame_ready.load() || s_gray == nullptr) return;
    if (w != s_w || h != s_h) return;
    const int n = w * h;
    const uint8_t* p = rgb888;
    for (int i = 0; i < n; ++i, p += 3) {
        // 預覽緩衝是 RGB888(轉換函式命名如此);係數對 BGR 誤差也無妨,
        // quirc 只需要對比度。
        s_gray[i] = static_cast<uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8);
    }
    s_frame_ready = true;
    xSemaphoreGive(s_sem);
}

void AsyncDeliver(void*) {
    char* text = s_decoded;
    s_decoded = nullptr;
    if (text != nullptr) {
        if (s_cb != nullptr) s_cb(text);
        heap_caps_free(text);
    }
}

void DecodeTask(void*) {
    struct quirc* q = quirc_new();
    if (q == nullptr || quirc_resize(q, s_w, s_h) != 0) {
        ESP_LOGE(TAG, "quirc init failed");
        if (q) quirc_destroy(q);
        s_task_alive = false;
        vTaskDelete(nullptr);
        return;
    }
    // quirc_code/quirc_data 很大(~9KB),放 heap 不放 stack。
    auto* code = static_cast<struct quirc_code*>(malloc(sizeof(struct quirc_code)));
    auto* data = static_cast<struct quirc_data*>(malloc(sizeof(struct quirc_data)));
    while (s_running.load()) {
        if (xSemaphoreTake(s_sem, pdMS_TO_TICKS(500)) != pdTRUE) continue;
        if (!s_running.load() || !s_frame_ready.load()) continue;
        uint8_t* img = quirc_begin(q, nullptr, nullptr);
        memcpy(img, s_gray, static_cast<size_t>(s_w) * s_h);
        s_frame_ready = false;  // 放行下一幀
        quirc_end(q);
        int cnt = quirc_count(q);
        for (int i = 0; i < cnt && s_running.load(); ++i) {
            quirc_extract(q, i, code);
            if (quirc_decode(code, data) != QUIRC_SUCCESS) continue;
            size_t len = data->payload_len;
            char* text = static_cast<char*>(heap_caps_malloc(len + 1, MALLOC_CAP_DEFAULT));
            if (text == nullptr) continue;
            memcpy(text, data->payload, len);
            text[len] = '\0';
            ESP_LOGI(TAG, "QR decoded (%u B)", static_cast<unsigned>(len));
            s_running = false;  // 解到一個就收工
            if (s_decoded != nullptr) heap_caps_free(s_decoded);
            s_decoded = text;
            lv_async_call(AsyncDeliver, nullptr);
            break;
        }
    }
    free(code);
    free(data);
    quirc_destroy(q);
    s_task_alive = false;
    ESP_LOGI(TAG, "decode task exit");
    vTaskDelete(nullptr);
}

}  // namespace

bool Start(lv_obj_t* canvas, DecodedCb cb) {
    if (s_running.load() || s_task_alive.load()) return false;
    // CameraScreen 的 stop/start 競態(worker 收尾中 re-start 會走 reuse
    // 分支拿不到新 worker):距上次 Stop 太近就拒絕。
    if (esp_timer_get_time() - s_last_stop_us < 1200 * 1000) return false;
    CameraScreen::PreviewBuffer pb;
    if (!CameraScreen::PreparePreviewBuffer(&pb)) return false;
    s_w = pb.width;
    s_h = pb.height;
    if (s_gray == nullptr) {
        s_gray = static_cast<uint8_t*>(
            heap_caps_malloc(static_cast<size_t>(s_w) * s_h, MALLOC_CAP_SPIRAM));
        if (s_gray == nullptr) return false;
    }
    if (s_sem == nullptr) s_sem = xSemaphoreCreateBinary();
    s_cb = cb;
    s_frame_ready = false;
    s_running = true;
    s_task_alive = true;
    if (xTaskCreate(DecodeTask, "pocket_qr", 16384, nullptr, 3, nullptr) != pdPASS) {
        s_running = false;
        s_task_alive = false;
        return false;
    }
    if (CameraScreen::StartExternalPreview(canvas) != ESP_OK) {
        s_running = false;  // 解碼 task 會自行退場
        return false;
    }
    CameraScreen::SetFrameSink(FrameSink, nullptr);
    return true;
}

void Stop() {
    CameraScreen::SetFrameSink(nullptr, nullptr);
    CameraScreen::StopExternalPreview();
    s_running = false;
    if (s_sem != nullptr) xSemaphoreGive(s_sem);  // 叫醒收工
    s_last_stop_us = esp_timer_get_time();
}

PairPayload ParsePairQr(const std::string& text) {
    PairPayload out;
    // 接受 pocket://pair?... 或直接貼配對碼(無 scheme 時當 code)
    if (text.rfind("pocket://", 0) != 0) {
        if (!text.empty() && text.find(' ') == std::string::npos &&
            text.size() <= 64 && text.find("://") == std::string::npos) {
            out.code = text;
            out.ok = true;
        }
        return out;
    }
    size_t qm = text.find('?');
    std::string head = text.substr(0, qm == std::string::npos ? text.size() : qm);
    if (head.find("pair") == std::string::npos) return out;
    std::string scheme = "https", host;
    std::vector<std::string> v2hosts;
    if (qm != std::string::npos) {
        std::string qs = text.substr(qm + 1);
        size_t pos = 0;
        while (pos < qs.size()) {
            size_t amp = qs.find('&', pos);
            std::string kv = qs.substr(pos, amp == std::string::npos
                                                ? std::string::npos
                                                : amp - pos);
            pos = amp == std::string::npos ? qs.size() : amp + 1;
            size_t eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq);
            std::string v = kv.substr(eq + 1);
            // percent-decode(QR 內只需處理 %xx)
            std::string dec;
            dec.reserve(v.size());
            for (size_t i = 0; i < v.size(); ++i) {
                if (v[i] == '%' && i + 2 < v.size()) {
                    char hex[3] = {v[i + 1], v[i + 2], 0};
                    dec += static_cast<char>(strtol(hex, nullptr, 16));
                    i += 2;
                } else if (v[i] == '+') {
                    dec += ' ';
                } else {
                    dec += v[i];
                }
            }
            if (k == "code") out.code = dec;
            else if (k == "token") out.token = dec;
            else if (k == "scheme") scheme = dec;
            else if (k == "host") host = dec;
            else if (k == "hosts") {
                size_t p2 = 0;
                while (p2 <= dec.size()) {
                    size_t c = dec.find(',', p2);
                    std::string e = dec.substr(p2, c == std::string::npos
                                                       ? std::string::npos
                                                       : c - p2);
                    if (!e.empty() && (e.rfind("http://", 0) == 0 ||
                                       e.rfind("https://", 0) == 0)) {
                        v2hosts.push_back(e);
                    }
                    if (c == std::string::npos) break;
                    p2 = c + 1;
                }
            }
        }
    }
    // candidates:v1 主 host 永遠第一,其後 v2 清單去重(iOS 同款)
    if (!host.empty()) out.hosts.push_back(scheme + "://" + host);
    for (const auto& h2 : v2hosts) {
        bool dup = false;
        for (const auto& e : out.hosts) {
            if (e == h2) { dup = true; break; }
        }
        if (!dup) out.hosts.push_back(h2);
    }
    out.ok = !out.code.empty() || !out.token.empty();
    return out;
}

}  // namespace pocketqr
