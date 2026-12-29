#include "pocket_watcher.h"

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <mutex>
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
void ChimeAndWake(const char* why);  // forward decl

// 核准清單共用快取(哨兵 20s 抓一次;UI ForceRefresh 抓到也塞進來)
std::mutex s_appr_mtx;
ApprovalList s_appr_cache;
std::atomic<long long> s_appr_ts_us{0};
int s_last_total = -1;  // 響鈴判斷(只在 StoreApprovals 內讀寫,鎖內)

void StoreApprovals(const ApprovalList& r, const char* who) {
    bool chime = false;
    {
        std::lock_guard<std::mutex> lk(s_appr_mtx);
        s_appr_cache = r;
        s_appr_ts_us = esp_timer_get_time();
        s_pending = r.total;
        if (s_last_total >= 0 && r.total > s_last_total) chime = true;
        s_last_total = r.total;
    }
    if (chime) ChimeAndWake(who);
}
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
    int last_stuck = -1;
    int cycle = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20000));
        if (!IsPaired()) continue;
        auto info = Load();
        // UI 在 15 秒內已經抓過就跳過這一拍(單一擁有者,不重複打同端點)
        if (esp_timer_get_time() - s_appr_ts_us.load() > 15LL * 1000 * 1000) {
            auto r = ListPendingApprovals(info.host, info.token);
            if (r.ok) StoreApprovals(r, "new approval");
        }
        // taskboard 每 3 圈(60 秒)看一次;卡住數增加也響鈴亮屏。
        // 熄屏休眠時拉長到每 9 圈(180 秒):口袋裡省電省發熱。
        const int tb_every = DisplaySleep_IsAsleep() ? 9 : 3;
        if (++cycle % tb_every == 0) {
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

bool ApprovalsCache(ApprovalList* out, long long* age_us) {
    std::lock_guard<std::mutex> lk(s_appr_mtx);
    if (s_appr_ts_us.load() == 0) return false;
    if (out) *out = s_appr_cache;
    if (age_us) *age_us = esp_timer_get_time() - s_appr_ts_us.load();
    return true;
}

void ShareApprovals(const ApprovalList& fresh) {
    if (!fresh.ok) return;
    StoreApprovals(fresh, "new approval");
}

bool TaskboardCache(int* queued, int* running, int* stuck, int* done) {
    if (!s_tb_valid.load()) return false;
    if (queued) *queued = s_tb_queued.load();
    if (running) *running = s_tb_running.load();
    if (stuck) *stuck = s_tb_stuck.load();
    if (done) *done = s_tb_done.load();
    return true;
}

}  // namespace pocket
