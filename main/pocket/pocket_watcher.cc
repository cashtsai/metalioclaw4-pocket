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
#include "display_sleep.h"
#include "pocket_client.h"
#include "pocket_store.h"

namespace pocket {

namespace {

constexpr const char* TAG = "PocketWatch";

std::atomic<bool> s_started{false};
std::atomic<int> s_pending{-1};
// taskboard 快取(儀表板顯示用;watcher 每 60 秒更新一次)
std::atomic<bool> s_tb_valid{false};
std::atomic<int> s_tb_queued{0}, s_tb_running{0}, s_tb_stuck{0}, s_tb_done{0};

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

void ChimeAndWake(const char* why) {
    ESP_LOGI(TAG, "chime + wake: %s", why);
    DisplaySleep_Exit();  // 熄屏休眠中也要點亮(no-op when awake)
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr) backlight->RestoreBrightness();
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
}

void WatcherTask(void*) {
    SetupTime();
    int last = -1;
    int last_stuck = -1;
    int cycle = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20000));
        if (!IsPaired()) continue;
        auto info = Load();
        auto r = ListPendingApprovals(info.host, info.token);
        if (r.ok) {
            s_pending = r.total;
            if (last >= 0 && r.total > last) ChimeAndWake("new approval");
            last = r.total;
        }
        // taskboard 每 3 圈(60 秒)看一次;卡住數增加也響鈴亮屏
        if (++cycle % 3 == 0) {
            auto tb = GetTaskboard(info.host, info.token);
            if (tb.ok) {
                s_tb_queued = tb.queued;
                s_tb_running = tb.running;
                s_tb_stuck = tb.stuck;
                s_tb_done = tb.done;
                s_tb_valid = true;
                if (last_stuck >= 0 && tb.stuck > last_stuck) {
                    ChimeAndWake("agent stuck");
                }
                last_stuck = tb.stuck;
            }
        }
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

bool TaskboardCache(int* queued, int* running, int* stuck, int* done) {
    if (!s_tb_valid.load()) return false;
    if (queued) *queued = s_tb_queued.load();
    if (running) *running = s_tb_running.load();
    if (stuck) *stuck = s_tb_stuck.load();
    if (done) *done = s_tb_done.load();
    return true;
}

}  // namespace pocket
