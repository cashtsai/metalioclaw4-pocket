#include "pwr_key_handler.h"

#include <cstring>

#include "sdkconfig.h"

#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "lvgl.h"

#include "IOExpander.hpp"
#include "application.h"
#include "display_sleep.h"
#include "power_control.h"
#if !CONFIG_POCKET_DEDICATED_MODE
#include "home_screen/home_screen.h"
#include "standby_screen/standby_screen.h"
#include "usb_extend_screen.h"
#endif

namespace {

constexpr const char* TAG = "PwrKey";
// 栈空 / 未知前台：短按不进待机（绝不能回落成 "home"，否则二级页
// 父页 UNLOAD 时会被误判为首页）。
constexpr const char* kNoneScreen = "none";
constexpr const char* kHomeScreen = "home";
constexpr uint32_t kLongPressMs = 1500;
constexpr int kMaxStack = 8;

const char* s_stack[kMaxStack] = {};
int s_depth = 0;
bool s_inited = false;

#if !CONFIG_POCKET_DEDICATED_MODE
bool IsChatToggleScreen(const char* name) {
    return std::strcmp(name, "chat") == 0 ||
           std::strcmp(name, "digital_people") == 0;
}
#endif

void StackPush(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return;
    }
    if (s_depth < kMaxStack) {
        s_stack[s_depth++] = name;
    } else {
        s_stack[kMaxStack - 1] = name;
        ESP_LOGW(TAG, "screen stack full, replace top with %s", name);
    }
}

void StackRemoveTopmost(const char* name) {
    if (name == nullptr || s_depth <= 0) {
        return;
    }
    for (int i = s_depth - 1; i >= 0; --i) {
        if (std::strcmp(s_stack[i], name) == 0) {
            for (int j = i; j < s_depth - 1; ++j) {
                s_stack[j] = s_stack[j + 1];
            }
            --s_depth;
            s_stack[s_depth] = nullptr;
            return;
        }
    }
}

const char* StackTop() {
    return s_depth > 0 ? s_stack[s_depth - 1] : kNoneScreen;
}

#if !CONFIG_POCKET_DEDICATED_MODE
void OnEnterStandbyAsync(void* /*arg*/) { StandbyScreen::Show(); }

void OnLeaveStandbyAsync(void* /*arg*/) { StandbyScreen::ReturnHome(); }
#endif

void OnShortPress() {
    const char* screen = PwrKey_ActiveScreen();
    ESP_LOGI(TAG, "short-press on screen=%s (depth=%d)", screen, s_depth);

    // 熄屏休眠中：短按點亮
    if (DisplaySleep_IsAsleep()) {
        ESP_LOGI(TAG, "dispatch: wake from display sleep");
        DisplaySleep_Exit();
        return;
    }

#if CONFIG_POCKET_DEDICATED_MODE
    // Pocket 專用機：任何畫面短按一律熄屏休眠（SSE/哨兵照常在跑，
    // 新核准由 ChimeAndWake 自動點亮）。
    ESP_LOGI(TAG, "dispatch: enter display sleep (pocket dedicated)");
    DisplaySleep_Enter();
    return;
#else
    // 副屏 USB 扩展运行中：短按退出扩展显示（LVGL 可能已 pause）
    if (usb_extend_screen_is_running()) {
        ESP_LOGI(TAG, "dispatch: stop USB extend screen");
        usb_extend_screen_stop();
        return;
    }

    if (std::strcmp(screen, kHomeScreen) == 0) {
        ESP_LOGI(TAG, "dispatch: enter standby_screen");
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            lv_async_call(OnEnterStandbyAsync, nullptr);
            esp_lv_adapter_unlock();
        }
        return;
    }

    if (std::strcmp(screen, "standby") == 0) {
        ESP_LOGI(TAG, "dispatch: leave standby -> home");
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            lv_async_call(OnLeaveStandbyAsync, nullptr);
            esp_lv_adapter_unlock();
        }
        return;
    }

    if (IsChatToggleScreen(screen)) {
        ESP_LOGI(TAG, "dispatch: ToggleChatState()");
        Application::GetInstance().ToggleChatState();
        return;
    }

    ESP_LOGI(TAG, "dispatch: no-op (screen has no short-press action)");
#endif
}

void OnLongPressAsync(void* /*arg*/) {
    PowerControl_ShowPowerDialog();
}

void OnLongPress() {
    const char* screen = PwrKey_ActiveScreen();

    // 熄屏休眠中：長按只點亮，不彈關機選單（避免選單開在黑幕底下）。
    if (DisplaySleep_IsAsleep()) {
        ESP_LOGI(TAG, "long-press: wake from display sleep only");
        DisplaySleep_Exit();
        return;
    }

    ESP_LOGI(TAG, "long-press %ums on screen=%s -> power dialog",
             static_cast<unsigned>(kLongPressMs), screen);
    // LVGL 公開 API 不自帶鎖:按鍵 task 插 async timer 必須拿 adapter 鎖。
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_async_call(OnLongPressAsync, nullptr);
        esp_lv_adapter_unlock();
    }
}

}  // namespace

void PwrKey_Init() {
    if (s_inited) {
        return;
    }

    auto& io = IOExpander::getInstance();
    const esp_err_t click_err = io.onClick(IOExpander::Pin::PWR_KEY, OnShortPress);
    if (click_err != ESP_OK) {
        ESP_LOGE(TAG, "onClick register failed: 0x%x",
                 static_cast<unsigned>(click_err));
        return;
    }

    const esp_err_t long_err =
        io.onLongPress(IOExpander::Pin::PWR_KEY, kLongPressMs, OnLongPress);
    if (long_err != ESP_OK) {
        ESP_LOGE(TAG, "onLongPress register failed: 0x%x",
                 static_cast<unsigned>(long_err));
        return;
    }

    s_inited = true;
    s_depth = 0;  // 等 HomeScreen LOAD 再入栈，避免残留假 "home"
    ESP_LOGI(TAG,
             "armed: short-press + long-press %ums (active_screen=%s)",
             static_cast<unsigned>(kLongPressMs), PwrKey_ActiveScreen());
}

void PwrKey_OnScreenLifecycle(const char* name,
                              screen_lifecycle_event_t event) {
    if (name == nullptr || name[0] == '\0') {
        name = kNoneScreen;
    }

    if (event == SCREEN_LIFECYCLE_LOAD) {
        StackPush(name);
        ESP_LOGD(TAG, "active_screen -> %s (load %s, depth=%d)", StackTop(),
                 name, s_depth);
        return;
    }

    // UNLOAD：只移除栈里最靠上的同名页，绝不能回落成 "home"。
    // 否则 Test→AutoTest 这类「父页销毁、子页未登记」会误进待机。
    StackRemoveTopmost(name);
    ESP_LOGD(TAG, "active_screen -> %s (unload %s, depth=%d)", StackTop(), name,
             s_depth);
}

const char* PwrKey_ActiveScreen() {
    return StackTop();
}
