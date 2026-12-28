#pragma once

#include "lvgl.h"
#include "screen_util.h"

// ---------------------------------------------------------------------------
// PocketScreen — Pocket 隨身核准器的入口畫面(v1 slice 1:配對)。
//
// 未配對:輸入一次性配對碼(桌面端 pocket-pair / /pair/new 產生)→ 依候選
// host 順序 POST /pair/claim 換 pdev- 裝置 token → AuthCheck 驗證 → 存 NVS。
// 已配對:顯示 host / device_id,可測試連線、解除配對。
//
// 配對 worker 跑在獨立 FreeRTOS task(HTTPS+TLS,16KB 棧),UI 更新一律
// 經 esp_lv_adapter_lock;右滑返回主屏。
// ---------------------------------------------------------------------------
class PocketScreen {
 public:
    static lv_obj_t* Create();
    static void LifecycleCallback(screen_lifecycle_event_t event);
};
