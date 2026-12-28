#include "pocket_watcher.h"

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <string>

#include "esp_log.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "application.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "board.h"
#include "pocket_client.h"
#include "pocket_store.h"

namespace pocket {

namespace {

constexpr const char* TAG = "PocketWatch";

std::atomic<bool> s_started{false};
std::atomic<int> s_pending{-1};

void SetupTime() {
    // xiaozhi 的對時走它的雲(專用機模式已關),自己補 SNTP。
    setenv("TZ", "CST-8", 1);  // 台北
    tzset();
    if (esp_sntp_enabled()) return;
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started");
}

void WatcherTask(void*) {
    SetupTime();
    int last = -1;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20000));
        if (!IsPaired()) continue;
        auto info = Load();
        auto r = ListPendingApprovals(info.host, info.token);
        if (!r.ok) continue;
        s_pending = r.total;
        if (last >= 0 && r.total > last) {
            ESP_LOGI(TAG, "pending %d -> %d: chime + wake", last, r.total);
            auto* backlight = Board::GetInstance().GetBacklight();
            if (backlight != nullptr) backlight->RestoreBrightness();
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
        last = r.total;
    }
}

}  // namespace

void StartWatcher() {
    bool expected = false;
    if (!s_started.compare_exchange_strong(expected, true)) return;
    xTaskCreate(WatcherTask, "pocket_watch", 16384, nullptr, 4, nullptr);
    ESP_LOGI(TAG, "watcher started");
}

int PendingCount() { return s_pending.load(); }

}  // namespace pocket
