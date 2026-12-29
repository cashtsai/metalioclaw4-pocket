#include "display_sleep.h"

#include <atomic>

#include <esp_log.h>
#include <lvgl.h>

#include "board.h"
#include "esp_lv_adapter.h"

namespace {

constexpr const char* TAG = "DisplaySleep";

std::atomic<bool> s_asleep{false};
lv_obj_t* s_cover = nullptr;  // 只在 LVGL task 裡碰

void SwallowEventCb(lv_event_t* /*e*/) {
    // 黑幕吞掉所有輸入;喚醒只走電源鍵 / ChimeAndWake。
}

void EnterAsync(void* /*arg*/) {
    if (s_cover != nullptr) {
        return;
    }
    // 蓋在 top layer:跨 screen 存活(主題重建、換頁都壓不掉)。
    lv_obj_t* cover = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(cover);
    lv_obj_set_size(cover, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_set_style_bg_color(cover, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(cover, SwallowEventCb, LV_EVENT_ALL, nullptr);
    s_cover = cover;
}

void ExitAsync(void* /*arg*/) {
    if (s_cover != nullptr) {
        lv_obj_delete(s_cover);
        s_cover = nullptr;
    }
}

}  // namespace

void DisplaySleep_Enter() {
    if (s_asleep.exchange(true)) {
        return;
    }
    ESP_LOGI(TAG, "enter: backlight off, cover on");
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr) {
        backlight->SetBrightness(0);  // 不落 NVS,RestoreBrightness 可還原
    }
    // LVGL 9 公開 API 不自帶鎖;從按鍵/哨兵 task 進來必須拿 adapter 鎖,
    // 否則與 lv_timer_handler 併發改 timer 鏈表會把整個 UI 弄崩。
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        EnterAsync(nullptr);
        esp_lv_adapter_unlock();
    }
}

void DisplaySleep_Exit() {
    if (!s_asleep.exchange(false)) {
        return;
    }
    ESP_LOGI(TAG, "exit: restore brightness, cover off");
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        ExitAsync(nullptr);
        esp_lv_adapter_unlock();
    }
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr) {
        backlight->RestoreBrightness();
    }
}

bool DisplaySleep_IsAsleep() {
    return s_asleep.load();
}
