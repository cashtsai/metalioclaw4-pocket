#include "pocket_screen.h"

#include <atomic>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_lv_adapter.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "audio_service.h"
#include "backlight.h"
#include "bluetooth_screen/bluetooth_screen.h"
#include "board.h"
#include "camera_screen/camera_screen.h"
#include "display_sleep.h"
#include "esp_app_desc.h"
#include "font_awesome.h"
#if !CONFIG_POCKET_DEDICATED_MODE
#include "home_screen/home_screen.h"
#endif
#include "network_screen/network_screen.h"
#include "ota.h"
#include "pocket/pocket_client.h"
#include "pocket/pocket_events.h"
#include "pocket/pocket_qr.h"
#include "pocket/pocket_store.h"
#include "pocket/pocket_theme.h"
#include "pocket/pocket_watcher.h"
#include "settings.h"
#include "wifi_station.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);
LV_FONT_DECLARE(font_puhui_number_50_4);
LV_FONT_DECLARE(font_awesome_20_4);

namespace {

constexpr const char* TAG = "PocketScreen";

enum View { kViewDashboard, kViewApprovals, kViewSessions, kViewDetail,
            kViewSettings, kViewBluetooth, kViewDiag };

// ---- 全域 UI 狀態(只在 LVGL 執行緒 / 鎖內讀寫) -------------------------
lv_obj_t* s_scr = nullptr;
lv_obj_t* s_body = nullptr;
lv_obj_t* s_status = nullptr;       // 各視圖的狀態文字
lv_obj_t* s_ta = nullptr;           // 配對碼/自由輸入共用
lv_obj_t* s_pair_btn = nullptr;
lv_obj_t* s_list = nullptr;         // 目前視圖清單容器
lv_obj_t* s_input_overlay = nullptr;
lv_timer_t* s_poll_timer = nullptr;
lv_timer_t* s_loading_timer = nullptr;  // 1.5s 載入提示門檻(CIS 弱資訊態)
// 狀態列元件
lv_obj_t* s_sb_time = nullptr;
lv_obj_t* s_sb_batt = nullptr;
lv_obj_t* s_sb_wifi_dot = nullptr;
lv_obj_t* s_sb_bridge_dot = nullptr;
lv_timer_t* s_sb_timer = nullptr;
// 儀表板元件(1 秒 tick 更新)
lv_obj_t* s_dash_clock = nullptr;

// 儀表板原地更新用的控制代碼:資料刷新只動字和顏色,不整頁重蓋
// (閃爍、吃掉點擊、重置捲動的禍源)。結構變了(磚組、審核卡版型、
// 配對狀態、主題)才 fallback 回 BuildBody。
struct DashTileH {
    std::string prov;
    lv_obj_t* tile = nullptr;
    lv_obj_t* strip = nullptr;   // 左緣相位條(常駐,hidden 切換)
    lv_obj_t* udot = nullptr;    // 未讀點(常駐,hidden 切換)
    lv_obj_t* word = nullptr;    // 狀態大字
    lv_obj_t* counts = nullptr;  // 計數列
};
struct DashHandles {
    lv_obj_t* hero_lbl = nullptr;
    lv_obj_t* appr_badge_cnt = nullptr;  // 琥珀徽章數字(variant 1 才有)
    lv_obj_t* appr_dot = nullptr;        // variant 0 的狀態點
    lv_obj_t* appr_msg = nullptr;        // variant 0 的訊息字
    int appr_variant = -9;               // 1 = pending>0 版型,0 = 無待審版型
    DashTileH tiles[4];
    int tile_n = 0;
    lv_obj_t* bdot = nullptr;
    lv_obj_t* sync_lbl = nullptr;
    lv_obj_t* usage_lbl = nullptr;
    lv_obj_t* tb_lbl = nullptr;
};
DashHandles s_dash;

// 開機快照(上次已知狀態;活資料到了就不再用)
pocket::DashSnapshot s_snap;
bool s_snap_in_use = false;

// 熄屏休眠時 SSE 差分不重繪,醒來補一次
std::atomic<bool> s_dash_dirty{false};

// 輪詢退避(檔案級,WiFi 連上事件要能歸零)
uint8_t s_poll_skip = 0;
uint8_t s_poll_backoff = 0;

// 接力面卡片內容指紋:沒變就不重建(detail 10-80 張卡,重建很貴)
std::string s_cards_key;
// 清單視圖內容指紋(保捲動、保點擊)
std::string s_appr_key;
std::string s_sess_key;

View s_view = kViewDashboard;
std::string s_filter_provider;      // kViewSessions 顯示哪個 provider
std::string s_detail_id;
std::string s_detail_title;

// ---- 資料(LVGL 鎖內讀寫) ------------------------------------------------
std::vector<pocket::Approval> s_approvals;
std::vector<pocket::SessionInfo> s_sessions;   // 全量 roster
std::vector<pocket::CardInfo> s_cards;
int s_pending_total = -1;
pocket::UsageInfo s_usage;            // 額度快取(45s 節流)
int64_t s_usage_ts_us = 0;
lv_obj_t* s_qr_overlay = nullptr;     // 掃碼配對浮層
lv_obj_t* s_spawn_overlay = nullptr;  // 模板開新線浮層
std::string s_pair_token_override;    // QR 直接帶 token 時用
std::vector<std::string> s_pair_hosts_override;  // QR hosts= 優先序
int64_t s_last_sync_us = 0;
bool s_bridge_ok = false;

// ---- worker 協調 -----------------------------------------------------------
std::atomic<bool> s_action_busy{false};
std::atomic<uint32_t> s_refresh_gen{0};
std::atomic<bool> s_refresh_busy{false};
std::atomic<int64_t> s_refresh_started_us{0};
std::atomic<int> s_refresh_inflight{0};  // 在跑的刷新任務數(上限 2,防堆疊吃光堆)
std::string s_code_for_worker;
std::string s_decide_id;
std::string s_decide_key;
std::string s_input_content;
std::atomic<bool> s_rec_stop{false};
std::atomic<bool> s_rec_active{false};
bool s_dimmed = false;

void BuildBody();
void UpdateDashboard();  // 原地更新優先,結構變更才重建
void ForceRefresh();
void RebuildApprovalCards();
void RebuildSessionList();
void RebuildDetailCards();
void StartRefresh();
void ForceRefresh();
void SwitchView(View v);
void OnGoDiag(lv_event_t*);

bool ScreenAlive() { return s_scr != nullptr && lv_screen_active() == s_scr; }

void PostStatus(const std::string& text, uint32_t color) {
    if (esp_lv_adapter_lock(-1) != ESP_OK) return;
    if (ScreenAlive() && s_status != nullptr) {
        lv_label_set_text(s_status, text.c_str());
        lv_obj_set_style_text_color(s_status, lv_color_hex(color), LV_PART_MAIN);
    }
    esp_lv_adapter_unlock();
}

// ---------------------------------------------------------------------------
// 小部件工具(全部吃主題)
// ---------------------------------------------------------------------------
lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, const lv_font_t* font,
                    uint32_t color) {
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return lbl;
}

lv_obj_t* MakeButton(lv_obj_t* parent, const char* text, lv_event_cb_t cb,
                     uint32_t bg, uint32_t fg, int w, int h,
                     void* user_data = nullptr) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, h / 2, LV_PART_MAIN);  // 膠囊(SDS 簽名)
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_t* lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(fg), LV_PART_MAIN);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    return btn;
}

// 卡片基底:surface + 14 圓角 + 細邊
lv_obj_t* MakeCard(lv_obj_t* parent, int w) {
    const auto& t = pocket::T();
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_width(card, w);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(t.surface), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(t.border), LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(card, 0, LV_PART_MAIN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

// 狀態膠囊(CIS:tray 底 92% + 1px 相位框 35% + 正圓角 + pad 12/6)。
// 閒置/休眠不畫(「閒置不畫」原則由呼叫方把關)。
lv_obj_t* MakeStatusCapsule(lv_obj_t* parent, uint32_t color, const char* text) {
    const auto& t = pocket::T();
    lv_obj_t* cap = lv_obj_create(parent);
    lv_obj_set_size(cap, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(cap, lv_color_hex(t.tray), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(cap, 235, LV_PART_MAIN);
    lv_obj_set_style_border_color(cap, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_border_width(cap, 1, LV_PART_MAIN);
    lv_obj_set_style_border_opa(cap, 90, LV_PART_MAIN);
    lv_obj_set_style_radius(cap, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(cap, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(cap, 6, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(cap, 0, LV_PART_MAIN);
    lv_obj_remove_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(cap, LV_OBJ_FLAG_CLICKABLE);
    MakeLabel(cap, text, &font_puhui_20_4, color);
    return cap;
}

// 左緣 3px 相位條(CIS:強調不加寬框、不鋪紅底,用左條)。
// 放在 pad_all 16 的卡片裡,貼齊卡片內緣。
lv_obj_t* MakeLeftStrip(lv_obj_t* card, uint32_t color) {
    lv_obj_t* strip = lv_obj_create(card);
    lv_obj_set_size(strip, 4, lv_pct(100));
    lv_obj_align(strip, LV_ALIGN_LEFT_MID, -16, 0);
    lv_obj_set_style_bg_color(strip, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(strip, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(strip, 2, LV_PART_MAIN);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(strip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(strip, LV_OBJ_FLAG_IGNORE_LAYOUT);  // flex 卡裡也走絕對定位
    return strip;
}

lv_obj_t* MakeDot(lv_obj_t* parent, int size, uint32_t color) {
    lv_obj_t* dot = lv_obj_create(parent);
    lv_obj_set_size(dot, size, size);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    return dot;
}

lv_obj_t* MakeListContainer(lv_obj_t* parent, int y, int h) {
    lv_obj_t* list = lv_obj_create(parent);
    lv_obj_set_size(list, 720, h);
    lv_obj_align(list, LV_ALIGN_TOP_LEFT, 0, y);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(list, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(list, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(list, 4, LV_PART_MAIN);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 12, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    return list;
}

// ---------------------------------------------------------------------------
// 配對 worker(未配對視圖)
// ---------------------------------------------------------------------------
void SetPairButtonEnabled(bool enabled) {
    if (s_pair_btn == nullptr) return;
    if (enabled) lv_obj_remove_state(s_pair_btn, LV_STATE_DISABLED);
    else lv_obj_add_state(s_pair_btn, LV_STATE_DISABLED);
}

void PairWorkerTask(void*) {
    const std::string code = s_code_for_worker;
    const std::string token_override = s_pair_token_override;
    // QR v2 帶 hosts= 清單時走它的優先序(家網→Tailscale→Funnel)
    auto hosts = s_pair_hosts_override.empty() ? pocket::CandidateHosts()
                                               : s_pair_hosts_override;
    pocket::ClaimResult last;
    for (const auto& host : hosts) {
        PostStatus("連線 " + host + " …", pocket::T().muted);
        if (!token_override.empty()) {
            // QR 直接帶 token:免 claim,逐候選驗證
            last.ok = true;
            last.token = token_override;
            last.device_id = "claw4-qr";
        } else {
            last = pocket::ClaimCode(host, code);
        }
        if (last.ok) {
            PostStatus("驗證 token …", pocket::T().muted);
            int st = pocket::AuthCheck(host, last.token);
            if (st == 200) {
                pocket::PairingInfo info;
                info.token = last.token;
                info.device_id = last.device_id;
                info.host = host;
                pocket::Save(info);
                s_pair_token_override.clear();
                s_pair_hosts_override.clear();
                if (esp_lv_adapter_lock(-1) == ESP_OK) {
                    if (ScreenAlive()) {
                        BuildBody();
                        ForceRefresh();
                    }
                    esp_lv_adapter_unlock();
                }
                s_action_busy = false;
                vTaskDelete(nullptr);
                return;
            }
            last.ok = false;
            last.error = "token 驗證失敗 HTTP " + std::to_string(st);
        }
        if (last.status == 400 || last.status == 429) break;
    }
    s_pair_token_override.clear();
    s_pair_hosts_override.clear();
    PostStatus("配對失敗:" + last.error, pocket::T().danger);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive()) SetPairButtonEnabled(true);
        esp_lv_adapter_unlock();
    }
    s_action_busy = false;
    vTaskDelete(nullptr);
}

void OnPairClicked(lv_event_t*) {
    if (s_action_busy || s_ta == nullptr) return;
    std::string code = lv_textarea_get_text(s_ta);
    while (!code.empty() && (code.front() == ' ' || code.front() == '\n')) code.erase(code.begin());
    while (!code.empty() && (code.back() == ' ' || code.back() == '\n')) code.pop_back();
    if (code.empty()) {
        if (s_status) {
            lv_label_set_text(s_status, "先輸入配對碼");
            lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().danger), LV_PART_MAIN);
        }
        return;
    }
    s_code_for_worker = code;
    s_action_busy = true;
    SetPairButtonEnabled(false);
    if (s_status) {
        lv_label_set_text(s_status, "配對中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted), LV_PART_MAIN);
    }
    if (xTaskCreate(PairWorkerTask, "pocket_pair", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
        SetPairButtonEnabled(true);
    }
}

// ---------------------------------------------------------------------------
// QR 掃碼配對(pocket_qr + CameraScreen 外部預覽)
// ---------------------------------------------------------------------------
void CloseQrOverlay() {
    if (s_qr_overlay != nullptr) {
        pocketqr::Stop();
        lv_obj_delete(s_qr_overlay);
        s_qr_overlay = nullptr;
    }
}

void StartPairWithPayload(const pocketqr::PairPayload& p) {
    if (s_action_busy) return;
    s_code_for_worker = p.code;
    s_pair_token_override = p.token;
    s_pair_hosts_override = p.hosts;
    s_action_busy = true;
    SetPairButtonEnabled(false);
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "配對中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted),
                                    LV_PART_MAIN);
    }
    if (xTaskCreate(PairWorkerTask, "pocket_pair", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
        SetPairButtonEnabled(true);
    }
}

void OnQrDecoded(const char* text) {  // lv_async 上下文
    auto p = pocketqr::ParsePairQr(text ? text : "");
    CloseQrOverlay();
    if (!ScreenAlive()) return;
    if (!p.ok) {
        if (s_status != nullptr) {
            lv_label_set_text(s_status, "這不是 Pocket 配對 QR,再掃一次");
            lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().danger),
                                        LV_PART_MAIN);
        }
        return;
    }
    if (s_ta != nullptr && !p.code.empty()) {
        lv_textarea_set_text(s_ta, p.code.c_str());
    }
    StartPairWithPayload(p);
}

void OnQrCancelClicked(lv_event_t*) { CloseQrOverlay(); }

void OnScanClicked(lv_event_t*) {
    if (s_qr_overlay != nullptr || s_body == nullptr || s_action_busy) return;
    const auto& t = pocket::T();
    CameraScreen::PreviewBuffer pb;
    if (!CameraScreen::PreparePreviewBuffer(&pb)) {
        if (s_status != nullptr) lv_label_set_text(s_status, "相機緩衝配置失敗");
        return;
    }
    s_qr_overlay = lv_obj_create(s_body);
    lv_obj_set_size(s_qr_overlay, 720, 660);
    lv_obj_align(s_qr_overlay, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(s_qr_overlay, lv_color_hex(t.bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_qr_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_qr_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_qr_overlay, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_qr_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* canvas = lv_canvas_create(s_qr_overlay);
    lv_canvas_set_buffer(canvas, pb.data, pb.width, pb.height,
                         LV_COLOR_FORMAT_RGB888);
    lv_obj_align(canvas, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t* hint = MakeLabel(s_qr_overlay, "對準桌面上的配對 QR(啟動約需 1 秒)",
                               &font_puhui_20_4, t.muted);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_LEFT, 24, -12);
    lv_obj_t* cancel = MakeButton(s_qr_overlay, "取消", OnQrCancelClicked,
                                  t.raised, t.text, 130, 52);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_RIGHT, -24, -4);

    if (!pocketqr::Start(canvas, OnQrDecoded)) {
        CloseQrOverlay();
        if (s_status != nullptr) {
            lv_label_set_text(s_status, "相機還在收尾,等一秒再按");
            lv_obj_set_style_text_color(s_status, lv_color_hex(t.warning),
                                        LV_PART_MAIN);
        }
    }
}

// ---------------------------------------------------------------------------
// 刷新(代數+60 秒接管;依視圖分流)
// ---------------------------------------------------------------------------
bool RefreshGenCurrent(void* arg) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg)) == s_refresh_gen.load();
}

void FinishRefresh(void* arg) {
    if (RefreshGenCurrent(arg)) s_refresh_busy = false;
    s_refresh_inflight.fetch_sub(1);
}

void MarkSync(bool ok) {
    s_bridge_ok = ok;
    if (ok) s_last_sync_us = esp_timer_get_time();
}

struct ProvCounts { int busy = 0, idle = 0, needs = 0, unread = 0; };

// 活資料優先;還沒有活資料時用開機快照(s_snap_in_use)。
ProvCounts CountProv(const char* prov) {
    ProvCounts c;
    if (!s_sessions.empty()) {
        for (const auto& si : s_sessions) {
            if (si.provider != prov) continue;
            if (si.activity == "working") ++c.busy;
            else if (si.activity == "needs_input") ++c.needs;
            else ++c.idle;
            if (si.unread) ++c.unread;
        }
    } else if (s_snap_in_use) {
        for (const auto& pr : s_snap.provs) {
            if (pr.prov == prov) {
                c.busy = pr.working; c.needs = pr.needs; c.idle = pr.idle;
                c.unread = pr.unread ? 1 : 0;
                break;
            }
        }
    }
    return c;
}

// 「有沒有任何可畫的資料」:活資料或快照
bool DashHasData() {
    return s_last_sync_us > 0 || !s_sessions.empty() || s_snap_in_use;
}

void ComputeHero(char* buf, size_t n, uint32_t* color) {
    const auto& t = pocket::T();
    int hero_working = 0, hero_needs = 0;
    if (!s_sessions.empty()) {
        for (const auto& si : s_sessions) {
            if (si.activity == "working") ++hero_working;
            else if (si.activity == "needs_input") ++hero_needs;
        }
    } else if (s_snap_in_use) {
        for (const auto& pr : s_snap.provs) {
            hero_working += pr.working;
            hero_needs += pr.needs;
        }
    }
    *color = t.text;
    // 優先序照 CIS:審批(琥珀)> 等待你回應(靛)> 執行中 > 閒置。
    if (!s_bridge_ok && !DashHasData()) {
        snprintf(buf, n, "連線中…");
        *color = t.muted;
    } else if (!s_bridge_ok && s_last_sync_us > 0) {
        snprintf(buf, n, "連不上主機，重試中…");
        *color = t.warning;
    } else if (s_pending_total > 0) {
        snprintf(buf, n, "%d 件待審核", s_pending_total);
        *color = t.warning;
    } else if (hero_needs > 0) {
        snprintf(buf, n, "%d 個 session 等待你回應", hero_needs);
        *color = t.info;
    } else if (hero_working > 0) {
        snprintf(buf, n, "主機連著 · %d 個工作在跑", hero_working);
    } else if (s_pending_total < 0 && s_sessions.empty() && s_snap_in_use) {
        snprintf(buf, n, "更新中…");
        *color = t.muted;
    } else {
        snprintf(buf, n, "主機連著 · 目前都閒著");
    }
}

void ComputeTileTexts(const ProvCounts& c, char* big, size_t bn,
                      uint32_t* big_color, char* cnts, size_t cn) {
    const auto& t = pocket::T();
    const bool no_data = !DashHasData();
    if (no_data) {
        snprintf(big, bn, "—");
        *big_color = t.faint;
        snprintf(cnts, cn, "載入中");
        return;
    }
    if (c.needs > 0) {
        snprintf(big, bn, "等待你回應");
        *big_color = t.info;
    } else if (c.busy > 0) {
        snprintf(big, bn, "執行中");
        *big_color = t.success;
    } else {
        snprintf(big, bn, "閒置");
        *big_color = t.muted;
    }
    if (c.needs > 0) {
        snprintf(cnts, cn, "等待 %d · 執行 %d · 閒置 %d", c.needs, c.busy, c.idle);
    } else {
        snprintf(cnts, cn, "執行中 %d · 閒置 %d", c.busy, c.idle);
    }
}

std::string ComputeSyncText() {
    if (s_last_sync_us > 0) {
        int secs = static_cast<int>((esp_timer_get_time() - s_last_sync_us) / 1000000);
        return pocket::RosterSseHealthy() ? "即時"
                                          : ("同步 " + std::to_string(secs) + "s 前");
    }
    if (s_snap_in_use) return "快照 · 更新中…";
    return "同步 --";
}

std::string ComputeUsageLine() {
    // 活資料;沒有就用快照(欄位同構)
    bool have = s_usage.ok;
    bool cl_av = have ? s_usage.claude_available : s_snap.cl_avail;
    bool cl_of = have ? s_usage.claude_official : s_snap.cl_official;
    bool h5 = have ? s_usage.five_hour.present : s_snap.cl_5h;
    bool d7 = have ? s_usage.seven_day.present : s_snap.cl_7d;
    int h5v = have ? static_cast<int>(s_usage.five_hour.used_percent + 0.5)
                   : s_snap.cl_5h_pct;
    int d7v = have ? static_cast<int>(s_usage.seven_day.used_percent + 0.5)
                   : s_snap.cl_7d_pct;
    bool cx = have ? s_usage.codex_available : s_snap.cx_avail;
    int cxv = have ? static_cast<int>(s_usage.codex_used_percent + 0.5)
                   : s_snap.cx_pct;
    if (!have && !s_snap_in_use) return "額度 --";
    std::string line;
    // 5h 窗閒置時橋回 null 是正常狀態,不是未同步;有哪個窗畫哪個窗。
    if (cl_av && cl_of && (h5 || d7)) {
        char ub[96];
        if (h5 && d7) snprintf(ub, sizeof(ub), "Claude 5h %d%% · 7d %d%%", h5v, d7v);
        else if (h5) snprintf(ub, sizeof(ub), "Claude 5h %d%%", h5v);
        else snprintf(ub, sizeof(ub), "Claude 7d %d%%", d7v);
        line = ub;
    } else {
        line = "Claude 額度未同步";
    }
    if (cx) {
        char cb[32];
        snprintf(cb, sizeof(cb), " · Codex %d%%", cxv);
        line += cb;
    }
    return line;
}

std::string ComputeTbText(uint32_t* color) {
    const auto& t = pocket::T();
    *color = t.faint;
    int q = 0, r = 0, st = 0, d = 0;
    bool have = pocket::TaskboardCache(&q, &r, &st, &d);
    if (!have && s_snap_in_use && s_snap.tb_valid) {
        q = s_snap.tb_q; r = s_snap.tb_r; st = s_snap.tb_s; d = s_snap.tb_d;
        have = true;
    }
    if (!have) return "";
    char tb[72];
    if (st > 0) {
        snprintf(tb, sizeof(tb), "卡住 %d · 執行 %d · 排隊 %d", st, r, q);
        *color = t.warning;
    } else {
        snprintf(tb, sizeof(tb), "執行 %d · 排隊 %d · 完成 %d", r, q, d);
    }
    return tb;
}


// 儀表板時鐘(建卡時立即填 + StatusBarTick 每秒更新)
void UpdateDashClock() {
    if (s_dash_clock == nullptr || s_view != kViewDashboard) return;
    time_t now = time(nullptr);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    if (tm_info.tm_year + 1900 >= 2025) {
        static const char* kWeek[] = {"日", "一", "二", "三", "四", "五", "六"};
        char dbuf[64];
        snprintf(dbuf, sizeof(dbuf), "%02d:%02d · %d月%d日 週%s", tm_info.tm_hour,
                 tm_info.tm_min, tm_info.tm_mon + 1, tm_info.tm_mday,
                 kWeek[tm_info.tm_wday]);
        lv_label_set_text(s_dash_clock, dbuf);
    } else {
        lv_label_set_text(s_dash_clock, "--:--");
    }
}

// SSE 差分後的視圖重建:800ms 合併節流。roster 事件密集時(session
// 活躍期幾秒一發)每發整頁重建會讓儀表板一直閃(時鐘被洗掉重讀)。
lv_timer_t* s_roster_rebuild_timer = nullptr;
void RosterRebuildTimerCb(lv_timer_t*) {
    s_roster_rebuild_timer = nullptr;  // repeat_count=1,LVGL 自刪
    if (!ScreenAlive()) return;
    if (s_qr_overlay != nullptr) return;  // 掃碼中別把 overlay 砍了
    if (DisplaySleep_IsAsleep()) {        // 熄屏不重繪,醒來補
        s_dash_dirty = true;
        return;
    }
    if (s_view == kViewDashboard) UpdateDashboard();
    else if (s_view == kViewSessions) RebuildSessionList();
}
void RosterRebuildAsync(void*) {
    if (!ScreenAlive()) return;
    if (s_roster_rebuild_timer != nullptr) return;  // 已排程,事件合併
    s_roster_rebuild_timer = lv_timer_create(RosterRebuildTimerCb, 800, nullptr);
    lv_timer_set_repeat_count(s_roster_rebuild_timer, 1);
}

// roster SSE 差分(SSE task 上下文呼叫;這裡自己拿 LVGL 鎖)。
// first_full = 連線首包全量 → 整組替換。
void ApplyRosterDiff(const std::vector<pocket::SessionInfo>& upserted,
                     const std::vector<std::string>& removed, bool first_full) {
    if (esp_lv_adapter_lock(200) != ESP_OK) return;  // UI 忙就放掉,下包再來
    if (ScreenAlive()) {
        if (first_full) {
            s_sessions = upserted;
        } else {
            for (const auto& up : upserted) {
                bool found = false;
                for (auto& s : s_sessions) {
                    if (s.id == up.id) { s = up; found = true; break; }
                }
                if (!found) s_sessions.push_back(up);
            }
            for (const auto& id : removed) {
                for (auto it = s_sessions.begin(); it != s_sessions.end(); ++it) {
                    if (it->id == id) { s_sessions.erase(it); break; }
                }
            }
        }
        MarkSync(true);
        s_snap_in_use = false;  // 活 roster 到了,快照退場(空名單=真的空)
        // 正在看的 session 有新事件 → 立刻抓接力卡(不等輪詢)
        if (s_view == kViewDetail && !s_detail_id.empty()) {
            for (const auto& up : upserted) {
                if (up.id == s_detail_id) { ForceRefresh(); break; }
            }
        }
        // 不在 12KB 的 SSE 棧上直接蓋整個儀表板(NVS+主題+幾十個物件,
        // 棧金絲雀會炸);排到 LVGL task(16KB+)再重建。此處持鎖,插
        // async timer 安全。
        lv_async_call(RosterRebuildAsync, nullptr);
    }
    esp_lv_adapter_unlock();
}

// 把目前儀表板狀態打包存成快照(開機首屏用;store 內部節流)。
// 取數一律在 LVGL 鎖內:s_sessions/s_usage 會被 SSE task 與其他
// worker 在鎖內改,裸讀 vector 正好撞上 SSE 首包全量替換 → UAF。
void SaveDashSnapshot() {
    pocket::DashSnapshot snap;
    snap.epoch = static_cast<int64_t>(time(nullptr));
    if (snap.epoch < 1700000000) snap.epoch = 0;  // SNTP 還沒對到就不記時間
    if (esp_lv_adapter_lock(-1) != ESP_OK) return;
    snap.pending_total = s_pending_total;
    for (const auto& prov : pocket::TileProviders()) {
        ProvCounts c = CountProv(prov.c_str());
        pocket::DashSnapshot::Prov pr;
        pr.prov = prov;
        pr.working = c.busy; pr.needs = c.needs; pr.idle = c.idle;
        pr.unread = c.unread > 0;
        snap.provs.push_back(std::move(pr));
    }
    if (s_usage.ok) {
        snap.cl_avail = s_usage.claude_available;
        snap.cl_official = s_usage.claude_official;
        snap.cl_5h = s_usage.five_hour.present;
        snap.cl_5h_pct = static_cast<int>(s_usage.five_hour.used_percent + 0.5);
        snap.cl_7d = s_usage.seven_day.present;
        snap.cl_7d_pct = static_cast<int>(s_usage.seven_day.used_percent + 0.5);
        snap.cx_avail = s_usage.codex_available;
        snap.cx_pct = static_cast<int>(s_usage.codex_used_percent + 0.5);
    }
    snap.tb_valid = pocket::TaskboardCache(&snap.tb_q, &snap.tb_r,
                                           &snap.tb_s, &snap.tb_d);
    esp_lv_adapter_unlock();
    pocket::SaveSnapshot(snap);  // NVS 寫鎖外(flash 行程別佔 UI 鎖)
}

// 儀表板刷新:漸進上屏——核准先畫,roster 再畫,額度最後補一格。
// 核准走哨兵共用快取(單一擁有者);額度 60s 節流、熄屏不抓。
void RefreshDashboardTask(void* arg) {
    auto info = pocket::Load();

    // 1) 核准:15 秒內哨兵抓過就直接用,否則自己抓並回填共用快取
    pocket::ApprovalList a;
    long long age_us = 0;
    bool have_a = pocket::ApprovalsCache(&a, &age_us) && age_us < 15LL * 1000 * 1000;
    if (!have_a) {
        a = pocket::ListPendingApprovals(info.host, info.token);
        if (a.ok) pocket::ShareApprovals(a);
    }
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewDashboard) {
            MarkSync(a.ok);
            if (a.ok) {
                s_approvals = a.items;
                s_pending_total = a.total;
                if (!s_sessions.empty() || !pocket::RosterSseHealthy()) {
                    // roster 可能還沒來:先把核准畫上去
                }
            }
            if (s_qr_overlay == nullptr) UpdateDashboard();
        }
        esp_lv_adapter_unlock();
    }

    // 2) roster(SSE 健康就免抓,差分流會自己來)
    const bool sse_ok = pocket::RosterSseHealthy();
    if (!sse_ok) {
        auto r = pocket::ListSessions(info.host, info.token);
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewDashboard) {
                if (r.ok) {
                    s_sessions = std::move(r.items);
                    s_snap_in_use = false;  // 活 roster 到了,快照退場
                    MarkSync(true);  // roster 成功=橋是通的(審查 CONFIRMED:
                                     // 不能因核准那發失敗就整個標斷線)
                } else {
                    MarkSync(false);
                }
                if (s_qr_overlay == nullptr) UpdateDashboard();
            }
            esp_lv_adapter_unlock();
        }
    }

    // 3) 額度:60s 節流,熄屏不抓;只補一格文字,不重繪整頁
    if (!DisplaySleep_IsAsleep() &&
        esp_timer_get_time() - s_usage_ts_us > 60LL * 1000 * 1000) {
        auto u = pocket::GetUsage(info.host, info.token);
        if (u.ok) {
            if (esp_lv_adapter_lock(-1) == ESP_OK) {
                if (RefreshGenCurrent(arg) && ScreenAlive()) {
                    s_usage = u;
                    s_usage_ts_us = esp_timer_get_time();
                    if (s_view == kViewDashboard && s_dash.usage_lbl != nullptr) {
                        lv_label_set_text(s_dash.usage_lbl,
                                          ComputeUsageLine().c_str());
                    }
                }
                esp_lv_adapter_unlock();
            }
        }
    }

    // 4) 成功才記快照(下次開機首屏)
    if (a.ok) {
        s_snap_in_use = false;  // 已有活資料,之後都走活資料
        SaveDashSnapshot();
    }
    FinishRefresh(arg);
    vTaskDelete(nullptr);
}

void RefreshApprovalsTask(void* arg) {
    auto info = pocket::Load();
    auto r = pocket::ListPendingApprovals(info.host, info.token);
    if (r.ok) pocket::ShareApprovals(r);  // 回填共用快取(響鈴判斷同源)
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewApprovals) {
            MarkSync(r.ok);
            if (r.ok) {
                s_approvals = std::move(r.items);
                s_pending_total = r.total;
                RebuildApprovalCards();
                if (s_status != nullptr) {
                    std::string msg = s_approvals.empty()
                        ? "沒有待審核事項"
                        : ("待審核 " + std::to_string(s_pending_total) + " 件");
                    lv_label_set_text(s_status, msg.c_str());
                    lv_obj_set_style_text_color(
                        s_status,
                        lv_color_hex(s_approvals.empty() ? pocket::T().muted : pocket::T().accent),
                        LV_PART_MAIN);
                }
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("更新失敗:" + r.error + " · 點這裡重試").c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().danger), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    FinishRefresh(arg);
    vTaskDelete(nullptr);
}

void RefreshRosterTask(void* arg) {
    // SSE 門鈴健康時資料由它維護,這裡只重繪快取(零 HTTP)。
    if (pocket::RosterSseHealthy()) {
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewSessions) {
                RebuildSessionList();
            }
            esp_lv_adapter_unlock();
        }
        FinishRefresh(arg);
        vTaskDelete(nullptr);
        return;
    }
    auto info = pocket::Load();
    auto r = pocket::ListSessions(info.host, info.token);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewSessions) {
            MarkSync(r.ok);
            if (r.ok) {
                s_sessions = std::move(r.items);
                RebuildSessionList();
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("更新失敗:" + r.error + " · 點這裡重試").c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().danger), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    FinishRefresh(arg);
    vTaskDelete(nullptr);
}

void RefreshCardsTask(void* arg) {
    auto info = pocket::Load();
    // s_detail_id 由 LVGL 事件執行緒改寫:拿鎖拷一份快照,避免讀到
    // 重指派中被釋放的緩衝(UAF)。
    std::string detail_id;
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        detail_id = s_detail_id;
        esp_lv_adapter_unlock();
    }
    if (detail_id.empty()) {
        FinishRefresh(arg);
        vTaskDelete(nullptr);
        return;
    }
    auto r = pocket::GetCards(info.host, info.token, detail_id, 8);
    // 正在看 = 已讀:回報已讀游標(任一裝置讀過即全讀;30s 節流)。
    if (r.ok) {
        // 最多 2 個本任務實例並行:已讀節流狀態要互斥。
        static SemaphoreHandle_t s_read_mtx = xSemaphoreCreateMutex();
        static std::string s_read_session;
        static int64_t s_read_at_us = 0;
        time_t now = time(nullptr);
        struct tm tmv;
        localtime_r(&now, &tmv);
        if (tmv.tm_year + 1900 >= 2025 &&
            xSemaphoreTake(s_read_mtx, pdMS_TO_TICKS(2000)) == pdTRUE) {
            if (s_read_session != detail_id ||
                esp_timer_get_time() - s_read_at_us > 30LL * 1000 * 1000) {
                std::string dev = info.device_id.empty() ? "claw4" : info.device_id;
                pocket::PostRead(info.host, info.token, detail_id, dev,
                                 static_cast<double>(now));
                s_read_session = detail_id;
                s_read_at_us = esp_timer_get_time();
            }
            xSemaphoreGive(s_read_mtx);
        }
    }
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (RefreshGenCurrent(arg) && ScreenAlive() && s_view == kViewDetail) {
            MarkSync(r.ok);
            if (r.ok) {
                std::string ck = r.phase + "|" + r.label + "|" +
                                 std::to_string(r.cards.size());
                if (!r.cards.empty()) {
                    ck += r.cards.back().text;
                    ck += r.cards.back().kind;
                }
                const bool changed = ck != s_cards_key;
                s_cards_key = std::move(ck);
                s_cards = std::move(r.cards);
                if (changed) RebuildDetailCards();
                if (s_status != nullptr && (!r.label.empty() || !r.phase.empty())) {
                    std::string msg = r.label.empty() ? r.phase : r.label;
                    lv_label_set_text(s_status, msg.c_str());
                    lv_obj_set_style_text_color(
                        s_status, lv_color_hex(pocket::PhaseColor(r.phase.c_str(), pocket::T())),
                        LV_PART_MAIN);
                }
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("載入失敗:" + r.error + " · 點這裡重試").c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().danger), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    FinishRefresh(arg);
    vTaskDelete(nullptr);
}

// 強制開新一輪刷新:舊任務的結果靠世代號作廢,不等它跑完。
// (切視圖必用這個——否則上一個視圖的在途請求會把新視圖的載入
//  擋在 busy 檔後面,最長乾等 60 秒,看起來就是「一直載入中」。)
void ForceRefresh() {
    // 設定/藍牙頁不碰 bridge。
    if (s_view == kViewSettings || s_view == kViewBluetooth ||
        s_view == kViewDiag) return;
    // 在跑的任務 ≥2 就不再疊(16KB 棧+TLS 緩衝會把內部堆吃光,
    // 曾觀測到歷史最低 15KB);每個任務畫面前都會驗 s_view,舊結果
    // 不會畫錯視圖,輪詢稍後自然補上。
    if (s_refresh_inflight.load() >= 2) return;
    uint32_t gen = s_refresh_gen.fetch_add(1) + 1;
    s_refresh_busy = true;
    s_refresh_started_us = esp_timer_get_time();
    TaskFunction_t fn = RefreshDashboardTask;
    if (s_view == kViewApprovals) fn = RefreshApprovalsTask;
    else if (s_view == kViewSessions) fn = RefreshRosterTask;
    else if (s_view == kViewDetail) fn = RefreshCardsTask;
    s_refresh_inflight.fetch_add(1);
    if (xTaskCreate(fn, "pocket_refresh", 16384,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(gen)), 5,
                    nullptr) != pdPASS) {
        s_refresh_busy = false;
        s_refresh_inflight.fetch_sub(1);
    }
}

// 輪詢用:上一輪還在跑(60 秒內)就跳過這一拍。
void StartRefresh() {
    if (s_refresh_busy &&
        (esp_timer_get_time() - s_refresh_started_us.load()) < 60LL * 1000 * 1000) {
        return;
    }
    ForceRefresh();
}

void OnRefreshClicked(lv_event_t*) { ForceRefresh(); }
void OnStatusClicked(lv_event_t*) { ForceRefresh(); }  // 錯誤留痕 → 點一下重試
void PollTimerCb(lv_timer_t*) {
    if (!pocket::IsPaired()) return;
    // 熄屏休眠:UI 輪詢全停(哨兵照常盯核准,響鈴會點亮)
    if (DisplaySleep_IsAsleep()) return;
    // 橋斷線退避:死主機秒回失敗時,每一拍都重做 TLS 握手會把內部
    // RAM 吃光(LV_ASSERT_MALLOC 直接 abort → 開機循環)。失敗後以
    // 2^n 拍跳過,最長每 8 拍試一次;一恢復就歸零。
    if (s_bridge_ok) {
        s_poll_skip = 0;
        s_poll_backoff = 0;
    } else {
        if (s_poll_skip > 0) {
            --s_poll_skip;
            return;
        }
        if (s_poll_backoff < 3) ++s_poll_backoff;
        s_poll_skip = (1 << s_poll_backoff) - 1;  // 1,3,7 拍
    }
    StartRefresh();
}

// 狀態文字可點 = 每個錯誤畫面的「重試」出口(CIS:壞狀態必有下一步)。
void MakeStatusRetryable() {
    if (s_status == nullptr) return;
    lv_obj_add_flag(s_status, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_status, OnStatusClicked, LV_EVENT_CLICKED, nullptr);
}

// CIS 弱資訊態門檻:請求發出 1.5 秒內不顯示「載入中…」,避免每次都閃。
void LoadingHintCb(lv_timer_t*) {
    s_loading_timer = nullptr;  // repeat_count=1,LVGL 會自刪
    if (!ScreenAlive() || s_status == nullptr) return;
    const char* cur = lv_label_get_text(s_status);
    if (s_refresh_busy && (cur == nullptr || cur[0] == '\0')) {
        lv_label_set_text(s_status, "載入中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted),
                                    LV_PART_MAIN);
    }
}

void StopLoadingTimer() {
    if (s_loading_timer != nullptr) {
        lv_timer_delete(s_loading_timer);
        s_loading_timer = nullptr;
    }
}

void ArmLoadingHint() {
    StopLoadingTimer();
    s_loading_timer = lv_timer_create(LoadingHintCb, 1500, nullptr);
    lv_timer_set_repeat_count(s_loading_timer, 1);
}

void StopPollTimer() {
    if (s_poll_timer != nullptr) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = nullptr;
    }
}

void ArmPollTimer(uint32_t ms) {
    StopPollTimer();
    s_poll_timer = lv_timer_create(PollTimerCb, ms, nullptr);
}

// ---------------------------------------------------------------------------
// 核准:決定 worker
// ---------------------------------------------------------------------------
void DecideWorkerTask(void*) {
    auto info = pocket::Load();
    std::string err;
    int st = pocket::DecideApproval(info.host, info.token, s_decide_id, s_decide_key, &err);
    if (st == 200) PostStatus("已送出決定 ✓", pocket::T().success);
    else PostStatus("決定失敗:" + err, pocket::T().danger);
    s_action_busy = false;
    StartRefresh();
    vTaskDelete(nullptr);
}

void OnOptionClicked(lv_event_t* e) {
    if (s_action_busy) return;
    uintptr_t packed = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    size_t ai = packed >> 8;
    size_t oi = packed & 0xFF;
    if (ai >= s_approvals.size() || oi >= s_approvals[ai].options.size()) return;
    s_decide_id = s_approvals[ai].id;
    s_decide_key = s_approvals[ai].options[oi].key;
    s_action_busy = true;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "送出決定…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted), LV_PART_MAIN);
    }
    if (xTaskCreate(DecideWorkerTask, "pocket_decide", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
    }
}

// ---------------------------------------------------------------------------
// 接力:送指令 / 喊停 / 語音 / 打字
// ---------------------------------------------------------------------------
void SendInputTask(void*) {
    auto info = pocket::Load();
    bool queued = false;
    std::string err;
    std::string detail_id;
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        detail_id = s_detail_id;  // 鎖下快照,避免 LVGL 執行緒重指派時 UAF
        esp_lv_adapter_unlock();
    }
    int st = pocket::SendInput(info.host, info.token, detail_id, s_input_content, &queued, &err);
    if (st == 200) PostStatus(queued ? "已排隊(對方忙)" : "已送出 ✓", pocket::T().success);
    else PostStatus("送出失敗:" + err, pocket::T().danger);
    s_action_busy = false;
    vTaskDelay(pdMS_TO_TICKS(1200));
    StartRefresh();
    vTaskDelete(nullptr);
}

void StartSendInput(const std::string& content) {
    if (s_action_busy || content.empty()) return;
    s_input_content = content;
    s_action_busy = true;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "送出中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted), LV_PART_MAIN);
    }
    if (xTaskCreate(SendInputTask, "pocket_send", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
    }
}

void InterruptTask(void*) {
    auto info = pocket::Load();
    std::string err;
    std::string detail_id;
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        detail_id = s_detail_id;  // 鎖下快照,避免 LVGL 執行緒重指派時 UAF
        esp_lv_adapter_unlock();
    }
    int st = pocket::InterruptSession(info.host, info.token, detail_id, &err);
    if (st == 200) PostStatus("已喊停 ✓", pocket::T().success);
    else if (st == 409) PostStatus("它現在沒有在跑的回合", pocket::T().muted);
    else PostStatus("喊停失敗:" + err, pocket::T().danger);
    s_action_busy = false;
    vTaskDelete(nullptr);
}

void OnInterruptClicked(lv_event_t*) {
    if (s_action_busy) return;
    s_action_busy = true;
    if (xTaskCreate(InterruptTask, "pocket_stop", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
    }
}

void OnQuickSendClicked(lv_event_t* e) {
    const char* text = static_cast<const char*>(lv_event_get_user_data(e));
    if (text != nullptr) StartSendInput(text);
}

// 語音
void FillWavHeader(uint8_t* hdr, uint32_t data_bytes) {
    const uint32_t rate = 16000;
    auto put32 = [](uint8_t* p, uint32_t v) {
        p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF;
        p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF;
    };
    auto put16 = [](uint8_t* p, uint16_t v) {
        p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF;
    };
    memcpy(hdr + 0, "RIFF", 4);
    put32(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    put32(hdr + 16, 16);
    put16(hdr + 20, 1);
    put16(hdr + 22, 1);
    put32(hdr + 24, rate);
    put32(hdr + 28, rate * 2);
    put16(hdr + 32, 2);
    put16(hdr + 34, 16);
    memcpy(hdr + 36, "data", 4);
    put32(hdr + 40, data_bytes);
}

void VoiceWorkerTask(void*) {
    auto& app = Application::GetInstance();
    auto& as = app.GetAudioService();
    bool wake_disabled_by_us = false;
    if (as.IsWakeWordRunning()) {
        as.EnableWakeWordDetection(false);
        wake_disabled_by_us = true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    constexpr int kRate = 16000;
    constexpr int kFrame = kRate * 60 / 1000;
    constexpr int kMaxSec = 30;
    constexpr size_t kPcmMax = static_cast<size_t>(kRate) * 2 * kMaxSec;
    uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(kPcmMax + 44, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
        PostStatus("記憶體不足", pocket::T().danger);
        if (wake_disabled_by_us && app.IsVoiceUiActive()) as.EnableWakeWordDetection(true);
        s_rec_active = false;
        vTaskDelete(nullptr);
        return;
    }
    size_t written = 44;
    std::vector<int16_t> frame;
    const int64_t start_us = esp_timer_get_time();
    while (!s_rec_stop.load()) {
        if (!as.ReadAudioData(frame, kRate, kFrame)) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        AudioCodec* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr && codec->input_channels() == 2) {
            size_t n = frame.size() / 2;
            for (size_t i = 0; i < n; ++i) frame[i] = frame[2 * i];
            frame.resize(n);
        }
        const size_t bytes = frame.size() * sizeof(int16_t);
        if (written + bytes > kPcmMax + 44) break;
        memcpy(buf + written, frame.data(), bytes);
        written += bytes;
        if ((esp_timer_get_time() - start_us) / 1000000 >= kMaxSec) break;
    }
    const int dur_ms = static_cast<int>((esp_timer_get_time() - start_us) / 1000);
    if (wake_disabled_by_us && app.IsVoiceUiActive()) as.EnableWakeWordDetection(true);
    const size_t pcm = written - 44;
    if (dur_ms < 400 || pcm < 2048) {
        PostStatus("錄音太短,再試一次", pocket::T().muted);
        heap_caps_free(buf);
        s_rec_active = false;
        vTaskDelete(nullptr);
        return;
    }
    FillWavHeader(buf, static_cast<uint32_t>(pcm));
    char hint[64];
    snprintf(hint, sizeof(hint), "辨識中… (%.1fs)", dur_ms / 1000.0f);
    PostStatus(hint, pocket::T().muted);
    auto info = pocket::Load();
    bool queued = false;
    std::string err, transcript;
    std::string detail_id;
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        detail_id = s_detail_id;  // 鎖下快照,避免 LVGL 執行緒重指派時 UAF
        esp_lv_adapter_unlock();
    }
    int st = pocket::SendVoiceInput(info.host, info.token, detail_id, buf, written,
                                    &queued, &err, &transcript);
    heap_caps_free(buf);
    if (st == 200) {
        if (!transcript.empty()) {
            if (transcript.size() > 60) transcript = transcript.substr(0, 60) + "…";
            PostStatus("已送出:" + transcript, pocket::T().success);
        } else {
            PostStatus(queued ? "已排隊(對方忙)" : "已送出 ✓", pocket::T().success);
        }
    } else {
        PostStatus("語音失敗:" + err, pocket::T().danger);
    }
    s_rec_active = false;
    vTaskDelay(pdMS_TO_TICKS(1500));
    StartRefresh();
    vTaskDelete(nullptr);
}

void OnTalkPressed(lv_event_t*) {
    if (s_rec_active) return;
    s_rec_active = true;
    s_rec_stop = false;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "錄音中…放開送出");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().accent), LV_PART_MAIN);
    }
    if (xTaskCreate(VoiceWorkerTask, "pocket_voice", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_rec_active = false;
    }
}

void OnTalkReleased(lv_event_t*) { s_rec_stop = true; }

// 打字浮層
void CloseInputOverlay() {
    if (s_input_overlay != nullptr) {
        lv_obj_delete(s_input_overlay);
        s_input_overlay = nullptr;
    }
}

void OnInputSendClicked(lv_event_t*) {
    if (s_input_overlay == nullptr || s_ta == nullptr) return;
    std::string text = lv_textarea_get_text(s_ta);
    CloseInputOverlay();
    s_ta = nullptr;
    if (!text.empty()) StartSendInput(text);
}

void OnInputCancelClicked(lv_event_t*) {
    CloseInputOverlay();
    s_ta = nullptr;
}

void OnTypeClicked(lv_event_t*) {
    if (s_body == nullptr || s_input_overlay != nullptr) return;
    const auto& t = pocket::T();
    s_input_overlay = lv_obj_create(s_body);
    lv_obj_set_size(s_input_overlay, 720, 444);
    lv_obj_align(s_input_overlay, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_input_overlay, lv_color_hex(t.sunken), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_input_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_input_overlay, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_input_overlay, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_input_overlay, LV_OBJ_FLAG_SCROLLABLE);

    s_ta = lv_textarea_create(s_input_overlay);
    lv_obj_set_size(s_ta, 470, 60);
    lv_obj_align(s_ta, LV_ALIGN_TOP_LEFT, 16, 10);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_placeholder_text(s_ta, "message");
    lv_obj_set_style_text_font(s_ta, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(t.surface), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(t.text), LV_PART_MAIN);

    lv_obj_t* send_btn = MakeButton(s_input_overlay, "送出", OnInputSendClicked,
                                    t.accent, t.on_accent, 100, 60);
    lv_obj_align(send_btn, LV_ALIGN_TOP_LEFT, 496, 10);
    lv_obj_t* cancel_btn = MakeButton(s_input_overlay, "取消", OnInputCancelClicked,
                                      t.raised, t.text, 100, 60);
    lv_obj_align(cancel_btn, LV_ALIGN_TOP_LEFT, 606, 10);

    lv_obj_t* kb = lv_keyboard_create(s_input_overlay);
    lv_obj_set_size(kb, 720, 360);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_ta);
}

// ---------------------------------------------------------------------------
// OTA / 主題 / 解除配對
// ---------------------------------------------------------------------------
void OtaWorkerTask(void*) {
    std::string url;
    {
        Settings s("pocket");
        // 預設抓 GitHub latest release(302 轉址由 Ota::Upgrade 跟隨);
        // 開發時可在 NVS pocket/ota_url 覆蓋成區網位址。
        url = s.GetString(
            "ota_url",
            "https://github.com/cashtsai/metalioclaw4-pocket/releases/latest/download/xiaozhi.bin");
    }
    ESP_LOGI(TAG, "manual OTA from %s", url.c_str());
    Ota ota;
    bool ok = Application::GetInstance().UpgradeFirmware(ota, url);
    if (!ok) {
        PostStatus("OTA 失敗,維持目前版本", pocket::T().danger);
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            if (ScreenAlive()) ArmPollTimer(10000);  // 失敗才需要恢復輪詢
            esp_lv_adapter_unlock();
        }
    }
    s_action_busy = false;
    vTaskDelete(nullptr);
}

void OnOtaClicked(lv_event_t*) {
    if (s_action_busy || s_rec_active) return;
    s_action_busy = true;
    // OTA 期間停輪詢:下載要大塊緩衝+TLS,再疊刷新任務會把堆榨乾。
    StopPollTimer();
    if (xTaskCreate(OtaWorkerTask, "pocket_ota", 24576, nullptr, 5, nullptr) != pdPASS) {
        s_action_busy = false;
        ArmPollTimer(10000);
    }
}

void OnThemeClicked(lv_event_t*) {
    pocket::SetThemeIndex((pocket::ThemeIndex() + 1) % pocket::ThemeCount());
    // 全畫面重建(狀態列+body 都吃新 token)
    lv_obj_t* old_scr = lv_screen_active();
    lv_obj_t* fresh = PocketScreen::Create();
    screen_attach_lifecycle(fresh, PocketScreen::LifecycleCallback);
    lv_screen_load(fresh);
    if (old_scr != nullptr && old_scr != fresh) lv_obj_delete_async(old_scr);
}

void OnUnpairClicked(lv_event_t*) {
    if (s_action_busy) return;
    pocket::Clear();
    SwitchView(kViewDashboard);  // async:不在事件回呼裡拆自己
}

// ---------------------------------------------------------------------------
// 導航
// ---------------------------------------------------------------------------
// 真正的切頁:只能在 LVGL timer/async 上下文呼叫(不能在事件回呼裡
// 直接跑——BuildBody 會 lv_obj_clean 掉「正在處理點擊事件的那顆按鈕」,
// 這是「按返回沒反應/卡死」的高風險路徑)。
void DoSwitchView(void* param) {
    if (s_scr == nullptr || s_body == nullptr) return;
    View v = static_cast<View>(reinterpret_cast<intptr_t>(param));
    if (s_view == kViewBluetooth && v != kViewBluetooth) {
        BluetoothScreen::ResetUi();  // 離開藍牙頁先清它的 UI 參照
    }
    s_view = v;
    BuildBody();
    ArmPollTimer(15000);
    if (pocket::IsPaired()) ForceRefresh();
}

void SwitchView(View v) {
    lv_async_call(DoSwitchView, reinterpret_cast<void*>(static_cast<intptr_t>(v)));
}

void OnGoApprovals(lv_event_t*) { SwitchView(kViewApprovals); }
void OnGoDashboard(lv_event_t*) { SwitchView(kViewDashboard); }
void OnBackToSessions(lv_event_t*) { SwitchView(kViewSessions); }
void OnGoSettings(lv_event_t*) { SwitchView(kViewSettings); }
void OnGoBluetooth(lv_event_t*) { SwitchView(kViewBluetooth); }
void OnBackToSettings(lv_event_t*) { SwitchView(kViewSettings); }

// WiFi 設定:跳到既有的 NetworkScreen(專用機模式下它返回時會回 Pocket)。
void OnOpenWifiClicked(lv_event_t*) {
    lv_obj_t* old_scr = lv_screen_active();
    lv_obj_t* app = NetworkScreen::Create();
    screen_attach_lifecycle(app, NetworkScreen::LifecycleCallback);
    lv_screen_load(app);
    if (old_scr != nullptr && old_scr != app) lv_obj_delete_async(old_scr);
}

void OnBrightnessChanged(lv_event_t* e) {
    lv_obj_t* slider = static_cast<lv_obj_t*>(lv_event_get_target(e));
    int v = lv_slider_get_value(slider);
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr) backlight->SetBrightness(static_cast<uint8_t>(v), true);
}

void OnVolumeChanged(lv_event_t* e) {
    lv_obj_t* slider = static_cast<lv_obj_t*>(lv_event_get_target(e));
    int v = lv_slider_get_value(slider);
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) return;
    codec->SetOutputVolume(v);  // 內部落 NVS audio/output_volume
    // 放一聲提示鈴讓人聽到這個音量多大
    if (v > 0) Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
}

void OnMuteClicked(lv_event_t*) {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) return;
    Settings s("pocket", true);
    if (codec->output_volume() > 0) {
        s.SetInt("premute", codec->output_volume());  // 記住靜音前音量
        codec->SetOutputVolume(0);
    } else {
        int prev = s.GetInt("premute", 70);
        if (prev <= 0) prev = 70;
        codec->SetOutputVolume(prev);
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
    }
    SwitchView(kViewSettings);  // 重建以更新鈕字與滑桿
}

void OnProviderTileClicked(lv_event_t* e) {
    const char* prov = static_cast<const char*>(lv_event_get_user_data(e));
    if (prov == nullptr) return;
    s_filter_provider = prov;
    SwitchView(kViewSessions);
}

void OnSessionClicked(lv_event_t* e) {
    uintptr_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (idx >= s_sessions.size()) return;
    s_detail_id = s_sessions[idx].id;
    s_cards_key.clear();
    s_detail_title = s_sessions[idx].title.empty() ? s_sessions[idx].id : s_sessions[idx].title;
    SwitchView(kViewDetail);
}

// 視圖頂欄:返回鍵 + 標題
void BuildViewHeader(lv_obj_t* parent, const char* title, lv_event_cb_t on_back) {
    const auto& t = pocket::T();
    lv_obj_t* back = MakeButton(parent, "‹ 返回", on_back, t.raised, t.text, 110, 48);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 24, 0);
    lv_obj_t* lbl = MakeLabel(parent, title, &font_puhui_20_4, t.text);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 150, 12);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, 400);
}

// ---------------------------------------------------------------------------
// 視圖:未配對
// ---------------------------------------------------------------------------
void BuildUnpaired(lv_obj_t* body) {
    const auto& t = pocket::T();
    lv_obj_t* prompt = MakeLabel(body, "輸入配對碼(桌面端 pocket-pair 產生)",
                                 &font_puhui_20_4, t.muted);
    lv_obj_align(prompt, LV_ALIGN_TOP_LEFT, 32, 8);

    s_ta = lv_textarea_create(body);
    lv_obj_set_size(s_ta, 656, 60);
    lv_obj_align(s_ta, LV_ALIGN_TOP_LEFT, 32, 48);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_placeholder_text(s_ta, "code");
    lv_textarea_set_max_length(s_ta, 32);
    lv_obj_set_style_text_font(s_ta, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(t.surface), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(t.text), LV_PART_MAIN);

    s_pair_btn = MakeButton(body, "開始配對", OnPairClicked, t.accent, t.on_accent, 280, 64);
    lv_obj_align(s_pair_btn, LV_ALIGN_TOP_LEFT, 32, 128);
    lv_obj_t* scan_btn = MakeButton(body, "掃碼配對", OnScanClicked,
                                    t.raised, t.text, 200, 64);
    lv_obj_align(scan_btn, LV_ALIGN_TOP_LEFT, 328, 128);

    s_status = MakeLabel(body, "", &font_puhui_20_4, t.muted);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 206);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status, 656);

    lv_obj_t* kb = lv_keyboard_create(body);
    lv_obj_set_size(kb, 720, 300);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_ta);
}

// ---------------------------------------------------------------------------
// 視圖:儀表板(iOS StudioDashboard 同構)
// ---------------------------------------------------------------------------
void BuildDashboard(lv_obj_t* body) {
    const auto& t = pocket::T();
    lv_obj_t* col = lv_obj_create(body);
    lv_obj_set_size(col, 720, 660);
    lv_obj_align(col, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(col, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(col, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(col, 6, LV_PART_MAIN);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 12, LV_PART_MAIN);
    lv_obj_set_scroll_dir(col, LV_DIR_VER);

    s_dash = DashHandles{};  // 重建 = 控制代碼全部重掛

    // 1) hero:主機狀態一句話 + 時間(iOS 儀表板同款)
    lv_obj_t* hero = MakeCard(col, 688);
    lv_obj_set_height(hero, 112);
    char hbuf[96];
    uint32_t hcolor;
    ComputeHero(hbuf, sizeof(hbuf), &hcolor);
    lv_obj_t* hs = MakeLabel(hero, hbuf, &font_puhui_30_4, hcolor);
    s_dash.hero_lbl = hs;
    lv_obj_align(hs, LV_ALIGN_TOP_LEFT, 2, 0);
    lv_label_set_long_mode(hs, LV_LABEL_LONG_DOT);
    lv_obj_set_width(hs, 520);  // 右側讓位給掃碼+齒輪兩顆圓鈕
    s_dash_clock = MakeLabel(hero, "--:--", &font_puhui_20_4, t.muted);
    lv_obj_align(s_dash_clock, LV_ALIGN_BOTTOM_LEFT, 2, 0);
    UpdateDashClock();  // 立刻填好,別讓 SSE 重建把時鐘洗成 --:-- 空窗
    // 齒輪 → 設定(設定入口收進 hero 右側)
    lv_obj_t* gear = lv_button_create(hero);
    lv_obj_set_size(gear, 56, 56);
    lv_obj_align(gear, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(gear, lv_color_hex(t.raised), LV_PART_MAIN);
    lv_obj_set_style_radius(gear, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(gear, 0, LV_PART_MAIN);
    lv_obj_set_style_border_color(gear, lv_color_hex(t.border), LV_PART_MAIN);
    lv_obj_set_style_border_width(gear, 1, LV_PART_MAIN);
    lv_obj_t* gear_lbl = lv_label_create(gear);
    lv_label_set_text(gear_lbl, FONT_AWESOME_GEAR);
    lv_obj_set_style_text_font(gear_lbl, &font_awesome_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(gear_lbl, lv_color_hex(t.muted), LV_PART_MAIN);
    lv_obj_center(gear_lbl);
    lv_obj_add_event_cb(gear, OnGoSettings, LV_EVENT_CLICKED, nullptr);
    // 相機 → 掃配對 QR(常駐:橋搬家/換 token 直接掃新碼覆蓋,不用先解除配對)
    lv_obj_t* scan = lv_button_create(hero);
    lv_obj_set_size(scan, 56, 56);
    lv_obj_align(scan, LV_ALIGN_RIGHT_MID, -68, 0);
    lv_obj_set_style_bg_color(scan, lv_color_hex(t.raised), LV_PART_MAIN);
    lv_obj_set_style_radius(scan, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(scan, 0, LV_PART_MAIN);
    lv_obj_set_style_border_color(scan, lv_color_hex(t.border), LV_PART_MAIN);
    lv_obj_set_style_border_width(scan, 1, LV_PART_MAIN);
    lv_obj_t* scan_lbl = lv_label_create(scan);
    lv_label_set_text(scan_lbl, FONT_AWESOME_CAMERA);
    lv_obj_set_style_text_font(scan_lbl, &font_awesome_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(scan_lbl, lv_color_hex(t.muted), LV_PART_MAIN);
    lv_obj_center(scan_lbl);
    lv_obj_add_event_cb(scan, OnScanClicked, LV_EVENT_CLICKED, nullptr);

    // 2) 核准警示卡(固定位置,靠顏色切換;CIS:紅是訊號不是地毯)
    lv_obj_t* appr = MakeCard(col, 688);
    lv_obj_add_flag(appr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(appr, OnGoApprovals, LV_EVENT_CLICKED, nullptr);
    int pending = s_pending_total;
    s_dash.appr_variant = pending > 0 ? 1 : 0;
    if (pending > 0) {
        // CIS:審批=琥珀訊號(1px 琥珀框 + 左緣相位條),紅只留給主按鈕。
        lv_obj_set_style_border_color(appr, lv_color_hex(t.warning), LV_PART_MAIN);
        lv_obj_set_style_border_opa(appr, 90, LV_PART_MAIN);  // ≈35%
        MakeLeftStrip(appr, t.warning);

        lv_obj_t* title = MakeLabel(appr, "待審核", &font_puhui_30_4, t.text);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

        // Star Yellow 計數徽章(膠囊)
        lv_obj_t* badge = lv_obj_create(appr);
        lv_obj_set_size(badge, 64, 44);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 128, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(t.amber), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_border_width(badge, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(badge, 0, LV_PART_MAIN);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t* cnt = MakeLabel(badge, std::to_string(pending).c_str(),
                                  &font_puhui_20_4, t.on_amber);
        lv_obj_center(cnt);
        s_dash.appr_badge_cnt = cnt;

        lv_obj_t* go = MakeButton(appr, "審核中心 ›", OnGoApprovals,
                                  t.accent, t.on_accent, 190, 52);
        lv_obj_align(go, LV_ALIGN_RIGHT_MID, 0, 0);
        // 固定一列高(預覽內容進審核中心看),儀表板才塞得下四磚不捲動
        lv_obj_set_height(appr, 84);
    } else {
        const bool known = pending == 0 && DashHasData();
        lv_obj_t* dot = MakeDot(appr, 12, known ? t.success : t.faint);
        lv_obj_align(dot, LV_ALIGN_LEFT_MID, 2, 0);
        lv_obj_t* msg = MakeLabel(appr, known ? "目前無待審核" : "待審核 更新中…",
                                  &font_puhui_20_4, t.muted);
        lv_obj_align(msg, LV_ALIGN_LEFT_MID, 26, 0);
        lv_obj_set_height(appr, 64);
        s_dash.appr_dot = dot;
        s_dash.appr_msg = msg;
    }

    // 3) provider 磚(iOS 儀表板同款:雙欄、品牌淡色底、狀態大字 + 計數)
    lv_obj_t* grid = lv_obj_create(col);
    lv_obj_set_width(grid, 688);
    lv_obj_set_height(grid, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(grid, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(grid, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(grid, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_row(grid, 12, LV_PART_MAIN);
    lv_obj_remove_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    // 磚由設定頁挑選(NVS,最多 4)——選了就畫,0 個 session 也畫。
    // event user_data 需要穩定位址,留在 static 容器裡(BuildBody 先清
    // 舊件再重建,舊指標不會再被用)。
    static std::vector<std::string> s_tile_provs;
    s_tile_provs = pocket::TileProviders();
    int tiles_shown = 0;
    for (const auto& prov_str : s_tile_provs) {
        if (tiles_shown >= 4) break;
        DashTileH& th = s_dash.tiles[tiles_shown];
        ++tiles_shown;
        const char* prov = prov_str.c_str();
        th.prov = prov_str;
        ProvCounts pc = CountProv(prov);

        lv_obj_t* tile = lv_obj_create(grid);
        th.tile = tile;
        lv_obj_set_size(tile, 338, 148);
        lv_obj_set_style_bg_color(tile, lv_color_hex(pocket::ProviderColor(prov, t)),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_opa(tile, 36, LV_PART_MAIN);  // 品牌淡色底(≈14%)
        lv_obj_set_style_border_color(tile, lv_color_hex(t.border), LV_PART_MAIN);
        lv_obj_set_style_border_width(tile, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(tile, 14, LV_PART_MAIN);
        lv_obj_set_style_pad_all(tile, 16, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(tile, 0, LV_PART_MAIN);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tile, OnProviderTileClicked, LV_EVENT_CLICKED,
                            const_cast<char*>(prov));
        // CIS:強調不加寬框,左緣 3px 相位條(等待你回應=靛)。
        // 相位條/未讀點常駐建立,hidden 切換(原地更新不動結構)。
        th.strip = MakeLeftStrip(tile, t.info);
        if (pc.needs == 0) lv_obj_add_flag(th.strip, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t* dot = MakeDot(tile, 12, pocket::ProviderColor(prov, t));
        lv_obj_align(dot, LV_ALIGN_TOP_LEFT, 0, 6);
        th.udot = MakeDot(tile, 12, t.amber);  // Star Yellow 未讀點
        lv_obj_align(th.udot, LV_ALIGN_TOP_RIGHT, 0, 6);
        if (pc.unread == 0) lv_obj_add_flag(th.udot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t* name = MakeLabel(tile, pocket::ProviderName(prov), &font_puhui_20_4, t.text);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 22, 0);

        char big[40];
        char cnts[64];
        uint32_t big_color;
        ComputeTileTexts(pc, big, sizeof(big), &big_color, cnts, sizeof(cnts));
        lv_obj_t* word = MakeLabel(tile, big, &font_puhui_30_4, big_color);
        lv_obj_align(word, LV_ALIGN_TOP_LEFT, 0, 42);
        th.word = word;
        lv_obj_t* cl = MakeLabel(tile, cnts, &font_puhui_20_4, t.muted);
        lv_obj_align(cl, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        th.counts = cl;
    }
    s_dash.tile_n = tiles_shown;
    if (tiles_shown == 0) {
        lv_obj_t* hint = MakeLabel(grid, "還沒挑磚 · 到設定「儀表板磚」選最多 4 個",
                                   &font_puhui_20_4, t.muted);
        lv_obj_set_width(hint, 688);
    }

    // 4) 系統健康(兩列:bridge/同步 + 額度/taskboard)
    lv_obj_t* health = MakeCard(col, 688);
    lv_obj_set_height(health, 104);
    // 三態:還沒打過 = faint(不說謊);打過才給 success/danger
    uint32_t dot_color = s_last_sync_us > 0
                             ? (s_bridge_ok ? t.success : t.danger)
                             : (s_bridge_ok ? t.success : t.faint);
    lv_obj_t* bdot = MakeDot(health, 10, dot_color);
    lv_obj_align(bdot, LV_ALIGN_TOP_LEFT, 2, 8);
    s_dash.bdot = bdot;
    auto info = pocket::Load();
    std::string hostline = "Bridge · " + (info.host.empty() ? "未配對" : info.host);
    lv_obj_t* hl = MakeLabel(health, hostline.c_str(), &font_puhui_20_4, t.muted);
    lv_obj_align(hl, LV_ALIGN_TOP_LEFT, 24, 2);
    lv_label_set_long_mode(hl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(hl, 440);

    std::string sync = ComputeSyncText();
    lv_obj_t* sl = MakeLabel(health, sync.c_str(), &font_puhui_20_4, t.faint);
    lv_obj_align(sl, LV_ALIGN_TOP_RIGHT, -2, 2);
    s_dash.sync_lbl = sl;

    // 第二列:Claude/Codex 額度(左)+ taskboard 計數(右)
    std::string usage_line = ComputeUsageLine();
    lv_obj_t* ul = MakeLabel(health, usage_line.c_str(), &font_puhui_20_4, t.muted);
    lv_obj_align(ul, LV_ALIGN_BOTTOM_LEFT, 2, -2);
    lv_label_set_long_mode(ul, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ul, 380);
    s_dash.usage_lbl = ul;

    uint32_t tb_color;
    std::string tb_line = ComputeTbText(&tb_color);
    lv_obj_t* tl2 = MakeLabel(health, tb_line.c_str(), &font_puhui_20_4, tb_color);
    lv_obj_align(tl2, LV_ALIGN_BOTTOM_RIGHT, -2, -2);
    s_dash.tb_lbl = tl2;
}

// 原地更新:只動字和顏色。結構變了回傳 false,呼叫端 fallback BuildBody。
bool UpdateDashboardInPlace() {
    if (s_view != kViewDashboard || s_dash.hero_lbl == nullptr) return false;
    // 結構變更檢查:審核卡版型、磚組
    const int want_variant = s_pending_total > 0 ? 1 : 0;
    if (want_variant != s_dash.appr_variant) return false;
    auto tiles = pocket::TileProviders();
    if (static_cast<int>(tiles.size()) != s_dash.tile_n) return false;
    for (int i = 0; i < s_dash.tile_n; ++i) {
        if (tiles[i] != s_dash.tiles[i].prov) return false;
    }

    const auto& t = pocket::T();
    char hbuf[96];
    uint32_t hcolor;
    ComputeHero(hbuf, sizeof(hbuf), &hcolor);
    lv_label_set_text(s_dash.hero_lbl, hbuf);
    lv_obj_set_style_text_color(s_dash.hero_lbl, lv_color_hex(hcolor), LV_PART_MAIN);

    if (s_dash.appr_badge_cnt != nullptr && s_pending_total > 0) {
        lv_label_set_text(s_dash.appr_badge_cnt,
                          std::to_string(s_pending_total).c_str());
    }
    // variant 0:「更新中…」→「目前無待審核」要能原地轉正(審查 CONFIRMED)
    if (s_dash.appr_variant == 0 && s_dash.appr_msg != nullptr) {
        const bool known = s_pending_total == 0 && DashHasData();
        lv_label_set_text(s_dash.appr_msg,
                          known ? "目前無待審核" : "待審核 更新中…");
        if (s_dash.appr_dot != nullptr) {
            lv_obj_set_style_bg_color(
                s_dash.appr_dot, lv_color_hex(known ? t.success : t.faint),
                LV_PART_MAIN);
        }
    }

    for (int i = 0; i < s_dash.tile_n; ++i) {
        DashTileH& th = s_dash.tiles[i];
        if (th.word == nullptr) continue;
        ProvCounts pc = CountProv(th.prov.c_str());
        char big[40];
        char cnts[64];
        uint32_t big_color;
        ComputeTileTexts(pc, big, sizeof(big), &big_color, cnts, sizeof(cnts));
        lv_label_set_text(th.word, big);
        lv_obj_set_style_text_color(th.word, lv_color_hex(big_color), LV_PART_MAIN);
        lv_label_set_text(th.counts, cnts);
        if (th.strip != nullptr) {
            if (pc.needs > 0) lv_obj_remove_flag(th.strip, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(th.strip, LV_OBJ_FLAG_HIDDEN);
        }
        if (th.udot != nullptr) {
            if (pc.unread > 0) lv_obj_remove_flag(th.udot, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(th.udot, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (s_dash.bdot != nullptr) {
        uint32_t dc = s_last_sync_us > 0 ? (s_bridge_ok ? t.success : t.danger)
                                         : (s_bridge_ok ? t.success : t.faint);
        lv_obj_set_style_bg_color(s_dash.bdot, lv_color_hex(dc), LV_PART_MAIN);
    }
    if (s_dash.sync_lbl != nullptr) {
        lv_label_set_text(s_dash.sync_lbl, ComputeSyncText().c_str());
    }
    if (s_dash.usage_lbl != nullptr) {
        lv_label_set_text(s_dash.usage_lbl, ComputeUsageLine().c_str());
    }
    if (s_dash.tb_lbl != nullptr) {
        uint32_t tb_color;
        std::string tb_line = ComputeTbText(&tb_color);
        lv_label_set_text(s_dash.tb_lbl, tb_line.c_str());
        lv_obj_set_style_text_color(s_dash.tb_lbl, lv_color_hex(tb_color), LV_PART_MAIN);
    }
    return true;
}

// 更新儀表板:能原地就原地,不能就整頁重建(呼叫端需持 LVGL 鎖)
void UpdateDashboard() {
    if (!UpdateDashboardInPlace()) BuildBody();
}

// ---------------------------------------------------------------------------
// 視圖:核准中心
// ---------------------------------------------------------------------------
void BuildApprovalsView(lv_obj_t* parent) {
    const auto& t = pocket::T();
    BuildViewHeader(parent, "審核中心", OnGoDashboard);
    lv_obj_t* refresh_btn = MakeButton(parent, "重新整理", OnRefreshClicked, t.raised, t.text, 150, 48);
    lv_obj_align(refresh_btn, LV_ALIGN_TOP_RIGHT, -24, 0);

    s_status = MakeLabel(parent, "", &font_puhui_20_4, t.muted);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 54);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status, 640);
    MakeStatusRetryable();
    ArmLoadingHint();

    s_list = MakeListContainer(parent, 94, 556);
    s_appr_key.clear();
    RebuildApprovalCards();
}

void RebuildApprovalCards() {
    if (s_list == nullptr) return;
    std::string key;
    for (const auto& a : s_approvals) {
        key += a.id;
        key += '|';
    }
    key += std::to_string(s_pending_total);
    if (key == s_appr_key) return;
    s_appr_key = key;
    const auto& t = pocket::T();
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    if (s_approvals.empty()) {
        lv_obj_t* empty = MakeLabel(s_list, "沒有待審核事項", &font_puhui_20_4, t.muted);
        lv_obj_set_width(empty, 656);
        return;
    }
    for (size_t i = 0; i < s_approvals.size() && i < 20; ++i) {
        const auto& a = s_approvals[i];
        lv_obj_t* card = MakeCard(s_list, 672);
        // CIS:審批=琥珀訊號(1px 琥珀框 ≈35% + 左緣相位條),紅只留主鈕。
        lv_obj_set_style_border_color(card, lv_color_hex(t.warning), LV_PART_MAIN);
        lv_obj_set_style_border_opa(card, 90, LV_PART_MAIN);
        MakeLeftStrip(card, t.warning);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 8, LV_PART_MAIN);

        lv_obj_t* title = MakeLabel(card, a.title.c_str(), &font_puhui_20_4, t.text);
        lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(title, 640);

        std::string sub = pocket::ProviderName(a.provider.c_str());
        if (!a.kind.empty()) sub += std::string(" · ") + a.kind;
        if (!a.risk.empty()) sub += std::string(" · ") + a.risk;
        lv_obj_t* sub_lbl = MakeLabel(card, sub.c_str(), &font_puhui_20_4, t.muted);
        lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(sub_lbl, 640);

        if (!a.detail.empty()) {
            std::string d = a.detail.substr(0, 160);
            lv_obj_t* det = MakeLabel(card, d.c_str(), &font_puhui_20_4, t.muted);
            lv_label_set_long_mode(det, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(det, 640);
        }

        lv_obj_t* row = lv_obj_create(card);
        lv_obj_set_width(row, 640);
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(row, 0, LV_PART_MAIN);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
        lv_obj_set_style_pad_column(row, 12, LV_PART_MAIN);
        lv_obj_set_style_pad_row(row, 10, LV_PART_MAIN);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        for (size_t j = 0; j < a.options.size() && j < 6; ++j) {
            const auto& opt = a.options[j];
            // CIS 按鈕四型:primary=accent 實底(允許)、danger=淡底 deny
            // (拒絕)、其餘 secondary。一張卡至多一顆紅主鈕(bridge 端保證)。
            uint32_t bg = t.raised;
            uint32_t fg = t.text;
            lv_opa_t bg_opa = LV_OPA_COVER;
            if (opt.style == "primary") { bg = t.accent; fg = t.on_accent; }
            else if (opt.style == "danger") { bg = t.danger; fg = t.danger; bg_opa = 31; }
            lv_obj_t* btn = lv_button_create(row);
            lv_obj_set_height(btn, 56);
            lv_obj_set_width(btn, LV_SIZE_CONTENT);
            lv_obj_set_style_min_width(btn, 140, LV_PART_MAIN);
            lv_obj_set_style_pad_hor(btn, 24, LV_PART_MAIN);
            lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(btn, bg_opa, LV_PART_MAIN);
            lv_obj_set_style_radius(btn, 28, LV_PART_MAIN);  // = h/2 膠囊
            lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
            lv_obj_t* bl = lv_label_create(btn);
            lv_label_set_text(bl, opt.label.c_str());
            lv_obj_set_style_text_font(bl, &font_puhui_20_4, LV_PART_MAIN);
            lv_obj_set_style_text_color(bl, lv_color_hex(fg), LV_PART_MAIN);
            lv_obj_center(bl);
            uintptr_t packed = (static_cast<uintptr_t>(i) << 8) | j;
            lv_obj_add_event_cb(btn, OnOptionClicked, LV_EVENT_CLICKED,
                                reinterpret_cast<void*>(packed));
        }
    }    if (scroll_y > 0) lv_obj_scroll_to_y(s_list, scroll_y, LV_ANIM_OFF);
}

// ---------------------------------------------------------------------------
// 模板開新 Claude Code 線(POST /app/v2/cc2/{name},冪等)
// ---------------------------------------------------------------------------
struct SpawnTemplate {
    const char* label;
    const char* name;
    const char* workdir;
};
constexpr SpawnTemplate kSpawnTemplates[] = {
    {"快速差事(home)", "claw4-quick", "/Users/xcash"},
    {"Studio OS", "claw4-studio", "/Users/xcash/apps/studio-os"},
    {"Pocket Droid", "claw4-droid", "/Users/xcash/apps/pocket-android"},
};
std::string s_spawn_name, s_spawn_workdir;

void CloseSpawnOverlay() {
    if (s_spawn_overlay != nullptr) {
        lv_obj_delete(s_spawn_overlay);
        s_spawn_overlay = nullptr;
    }
}

void SpawnWorkerTask(void*) {
    auto info = pocket::Load();
    std::string err;
    int st = pocket::SpawnCc2(info.host, info.token, s_spawn_name,
                              s_spawn_workdir, "auto", &err);
    if (st == 200) PostStatus("已開 " + s_spawn_name + " ✓", pocket::T().success);
    else PostStatus("開新失敗:" + err, pocket::T().danger);
    s_action_busy = false;
    vTaskDelay(pdMS_TO_TICKS(800));
    StartRefresh();
    vTaskDelete(nullptr);
}

void OnSpawnTemplateClicked(lv_event_t* e) {
    uintptr_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (idx >= sizeof(kSpawnTemplates) / sizeof(kSpawnTemplates[0])) return;
    if (s_action_busy) return;
    s_spawn_name = kSpawnTemplates[idx].name;
    s_spawn_workdir = kSpawnTemplates[idx].workdir;
    CloseSpawnOverlay();
    s_action_busy = true;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "開新中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(pocket::T().muted),
                                    LV_PART_MAIN);
    }
    if (xTaskCreate(SpawnWorkerTask, "pocket_spawn", 16384, nullptr, 5, nullptr) !=
        pdPASS) {
        s_action_busy = false;
    }
}

void OnSpawnCancelClicked(lv_event_t*) { CloseSpawnOverlay(); }

void OnSpawnOpenClicked(lv_event_t*) {
    if (s_spawn_overlay != nullptr || s_body == nullptr) return;
    const auto& t = pocket::T();
    s_spawn_overlay = lv_obj_create(s_body);
    lv_obj_set_size(s_spawn_overlay, 720, 660);
    lv_obj_align(s_spawn_overlay, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(s_spawn_overlay, lv_color_hex(t.bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_spawn_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_spawn_overlay, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_spawn_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* title = MakeLabel(s_spawn_overlay, "開新 Claude Code 線",
                                &font_puhui_30_4, t.text);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 24, 16);
    int y = 84;
    for (size_t i = 0; i < sizeof(kSpawnTemplates) / sizeof(kSpawnTemplates[0]);
         ++i) {
        lv_obj_t* btn = MakeButton(s_spawn_overlay, kSpawnTemplates[i].label,
                                   OnSpawnTemplateClicked, t.raised, t.text,
                                   560, 64, reinterpret_cast<void*>(i));
        lv_obj_align(btn, LV_ALIGN_TOP_LEFT, 24, y);
        lv_obj_t* wd = MakeLabel(s_spawn_overlay, kSpawnTemplates[i].workdir,
                                 &font_puhui_20_4, t.faint);
        lv_obj_align(wd, LV_ALIGN_TOP_LEFT, 32, y + 68);
        y += 104;
    }
    lv_obj_t* cancel = MakeButton(s_spawn_overlay, "取消", OnSpawnCancelClicked,
                                  t.raised, t.text, 130, 52);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_RIGHT, -24, -12);
}

// ---------------------------------------------------------------------------
// 視圖:某 provider 的 session 清單
// ---------------------------------------------------------------------------
void BuildSessionsView(lv_obj_t* parent) {
    const auto& t = pocket::T();
    BuildViewHeader(parent, pocket::ProviderName(s_filter_provider.c_str()), OnGoDashboard);
    lv_obj_t* refresh_btn = MakeButton(parent, "重新整理", OnRefreshClicked, t.raised, t.text, 150, 48);
    lv_obj_align(refresh_btn, LV_ALIGN_TOP_RIGHT, -24, 0);
    if (s_filter_provider == "cc2") {
        lv_obj_t* spawn_btn = MakeButton(parent, "開新", OnSpawnOpenClicked,
                                         t.accent, t.on_accent, 110, 48);
        lv_obj_align(spawn_btn, LV_ALIGN_TOP_RIGHT, -186, 0);
    }

    s_status = MakeLabel(parent, "", &font_puhui_20_4, t.muted);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 54);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 640);
    MakeStatusRetryable();

    s_list = MakeListContainer(parent, 94, 556);
    s_sess_key.clear();
    RebuildSessionList();
}

void RebuildSessionList() {
    if (s_list == nullptr) return;
    std::string key = s_filter_provider;
    for (const auto& si : s_sessions) {
        key += si.id;
        key += si.activity;
        key += si.unread ? '1' : '0';
        key += si.title;
        key += '|';
    }
    if (key == s_sess_key) return;
    s_sess_key = key;
    const auto& t = pocket::T();
    int32_t scroll_y = lv_obj_get_scroll_y(s_list);
    lv_obj_clean(s_list);
    int shown = 0;
    for (size_t i = 0; i < s_sessions.size(); ++i) {
        const auto& s = s_sessions[i];
        if (s.provider != s_filter_provider) continue;
        ++shown;
        lv_obj_t* card = MakeCard(s_list, 672);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 6, LV_PART_MAIN);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, OnSessionClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        uint32_t act_color = t.muted;
        const char* act_label = "休眠";
        pocket::ActivityStyle(s.activity.c_str(), t, &act_color, &act_label);
        // CIS 清單列:等待你回應 → 左緣 3px 靛相位條。
        if (s.activity == "needs_input") MakeLeftStrip(card, t.info);

        lv_obj_t* head = lv_obj_create(card);
        lv_obj_set_width(head, 640);
        lv_obj_set_height(head, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(head, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(head, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(head, 0, LV_PART_MAIN);
        lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(head, LV_OBJ_FLAG_CLICKABLE);

        int name_x = 0;
        if (s.unread) {
            lv_obj_t* ud = MakeDot(head, 10, t.amber);
            lv_obj_align(ud, LV_ALIGN_TOP_LEFT, 0, 8);
            name_x = 18;
        }
        lv_obj_t* name = MakeLabel(head, s.title.empty() ? s.id.c_str() : s.title.c_str(),
                                   &font_puhui_20_4, t.text);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, name_x, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, 450);

        // CIS 狀態膠囊;「閒置不畫」:idle/休眠不顯示任何狀態件。
        if (s.activity != "idle" && s.activity != "dormant" && !s.activity.empty()) {
            lv_obj_t* cap = MakeStatusCapsule(head, act_color, act_label);
            lv_obj_align(cap, LV_ALIGN_TOP_RIGHT, 0, -4);
        }

        if (!s.summary.empty()) {
            lv_obj_t* sum = MakeLabel(card, s.summary.c_str(), &font_puhui_20_4, t.muted);
            lv_label_set_long_mode(sum, LV_LABEL_LONG_DOT);
            lv_obj_set_width(sum, 640);
        }
    }
    if (shown == 0) {
        lv_obj_t* empty = MakeLabel(s_list, "還沒看到 session · 開新工作後會出現在這裡", &font_puhui_20_4, t.muted);
        lv_obj_set_width(empty, 656);
    }
    if (s_status != nullptr) {
        lv_label_set_text(s_status, ("共 " + std::to_string(shown) + " 條").c_str());
        lv_obj_set_style_text_color(s_status, lv_color_hex(t.muted), LV_PART_MAIN);
    }    if (scroll_y > 0) lv_obj_scroll_to_y(s_list, scroll_y, LV_ANIM_OFF);
}

// ---------------------------------------------------------------------------
// 視圖:接力面
// ---------------------------------------------------------------------------
void BuildDetailView(lv_obj_t* parent) {
    const auto& t = pocket::T();
    lv_obj_t* back = MakeButton(parent, "‹ 返回", OnBackToSessions, t.raised, t.text, 110, 48);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 24, 0);

    lv_obj_t* title = MakeLabel(parent, s_detail_title.c_str(), &font_puhui_20_4, t.text);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 150, 12);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, 420);

    lv_obj_t* stop_btn = MakeButton(parent, "停", OnInterruptClicked, t.danger, t.danger, 90, 48);
    lv_obj_set_style_bg_opa(stop_btn, 31, LV_PART_MAIN);  // CIS deny 型:danger 12% 淡底
    lv_obj_align(stop_btn, LV_ALIGN_TOP_RIGHT, -24, 0);

    s_status = MakeLabel(parent, "", &font_puhui_20_4, t.muted);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 54);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 640);
    MakeStatusRetryable();
    ArmLoadingHint();

    s_list = MakeListContainer(parent, 94, 478);

    lv_obj_t* talk_btn = lv_button_create(parent);
    lv_obj_set_size(talk_btn, 330, 64);
    lv_obj_align(talk_btn, LV_ALIGN_BOTTOM_LEFT, 24, -4);
    lv_obj_set_style_bg_color(talk_btn, lv_color_hex(t.accent), LV_PART_MAIN);
    lv_obj_set_style_radius(talk_btn, 32, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(talk_btn, 0, LV_PART_MAIN);
    lv_obj_t* talk_lbl = lv_label_create(talk_btn);
    lv_label_set_text(talk_lbl, "按住說話");
    lv_obj_set_style_text_font(talk_lbl, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(talk_lbl, lv_color_hex(t.on_accent), LV_PART_MAIN);
    lv_obj_center(talk_lbl);
    lv_obj_add_event_cb(talk_btn, OnTalkPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(talk_btn, OnTalkReleased, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(talk_btn, OnTalkReleased, LV_EVENT_PRESS_LOST, nullptr);

    static const char* kQuickGo = "繼續";
    lv_obj_t* go_btn = MakeButton(parent, "繼續", OnQuickSendClicked, t.raised, t.text, 140, 64,
                                  const_cast<char*>(kQuickGo));
    lv_obj_align(go_btn, LV_ALIGN_BOTTOM_LEFT, 370, -4);
    lv_obj_t* type_btn = MakeButton(parent, "打字", OnTypeClicked, t.raised, t.text, 150, 64);
    lv_obj_align(type_btn, LV_ALIGN_BOTTOM_RIGHT, -24, -4);

    RebuildDetailCards();
}

void RebuildDetailCards() {
    if (s_list == nullptr) return;
    const auto& t = pocket::T();
    lv_obj_clean(s_list);
    if (s_cards.empty()) {
        lv_obj_t* empty = MakeLabel(s_list, "還沒看到內容 · 回應會出現在這裡", &font_puhui_20_4, t.muted);
        lv_obj_set_width(empty, 656);
        return;
    }

    auto flush_steps = [&](std::vector<std::string>& tools, int& count) {
        if (count == 0) return;
        std::string line = "» ";
        for (size_t i = 0; i < tools.size() && i < 4; ++i) {
            if (i) line += "·";
            line += tools[i];
        }
        if (tools.size() > 4) line += "…";
        if (tools.empty()) line += "操作";
        line += " ×" + std::to_string(count);
        lv_obj_t* lbl = MakeLabel(s_list, line.c_str(), &font_puhui_20_4, t.faint);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, 656);
        tools.clear();
        count = 0;
    };

    std::vector<std::string> run_tools;
    int run_count = 0;
    for (const auto& c : s_cards) {
        const bool is_user = (c.role == "user");
        const bool is_reply = (c.role == "assistant" && c.kind == "markdown");
        const bool is_approval = (c.kind == "approval");
        if (is_user || is_reply || is_approval) {
            flush_steps(run_tools, run_count);
            if (is_approval) {
                lv_obj_t* lbl = MakeLabel(s_list, c.text.c_str(), &font_puhui_20_4, t.accent);
                lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
                lv_obj_set_width(lbl, 656);
                continue;
            }
            std::string text = c.text;
            if (text.size() > 4000) text = text.substr(0, 4000) + "\n…(全文請在手機看)";
            lv_obj_t* bubble = MakeCard(s_list, 672);
                if (is_user) {
                lv_obj_set_style_bg_color(bubble, lv_color_hex(t.accent_surface), LV_PART_MAIN);
                lv_obj_set_style_border_width(bubble, 0, LV_PART_MAIN);
            }
            lv_obj_t* lbl = MakeLabel(bubble, text.c_str(), &font_puhui_20_4, t.text);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(lbl, 640);
            continue;
        }
        ++run_count;
        auto add_tool = [&](const std::string& n) {
            for (const auto& x : run_tools) if (x == n) return;
            run_tools.push_back(n);
        };
        if (!c.tool.empty()) add_tool(c.tool);
        else if (c.kind == "text" && c.role == "assistant") add_tool("思考");
        else if (c.kind == "attachment") add_tool("附件");
    }
    flush_steps(run_tools, run_count);
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
}

// ---------------------------------------------------------------------------
// 視圖:設定(系統 + Pocket 基礎設定)
// ---------------------------------------------------------------------------
// 儀表板磚選擇(最多 4):點一下切換,存 NVS,async 重繪設定頁。
void OnTileChipClicked(lv_event_t* e) {
    const char* prov = static_cast<const char*>(lv_event_get_user_data(e));
    if (prov == nullptr) return;
    auto tiles = pocket::TileProviders();
    bool removed = false;
    for (auto it = tiles.begin(); it != tiles.end(); ++it) {
        if (*it == prov) { tiles.erase(it); removed = true; break; }
    }
    if (!removed) {
        if (tiles.size() >= 4) {
            if (s_status != nullptr) {
                lv_label_set_text(s_status, "最多 4 個磚,先取消一個");
                lv_obj_set_style_text_color(
                    s_status, lv_color_hex(pocket::T().warning), LV_PART_MAIN);
            }
            return;
        }
        tiles.push_back(prov);
    }
    pocket::SetTileProviders(tiles);
    SwitchView(kViewSettings);
}

void BuildSettingsView(lv_obj_t* parent) {
    const auto& t = pocket::T();
    BuildViewHeader(parent, "設定", OnGoDashboard);
    s_list = MakeListContainer(parent, 60, 592);

    // 1) 網路
    auto& wifi = WifiStation::GetInstance();
    const bool conn = wifi.IsConnected();
    lv_obj_t* net = MakeCard(s_list, 672);
    lv_obj_set_height(net, 128);
    lv_obj_t* ndot = MakeDot(net, 10, conn ? t.success : t.danger);
    lv_obj_align(ndot, LV_ALIGN_TOP_LEFT, 2, 10);
    std::string ssid_line = conn ? ("WiFi · " + wifi.GetSsid()) : "WiFi · 未連線";
    lv_obj_t* nl = MakeLabel(net, ssid_line.c_str(), &font_puhui_20_4, t.text);
    lv_obj_align(nl, LV_ALIGN_TOP_LEFT, 24, 2);
    lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nl, 420);
    std::string ip_line;
    if (conn) {
        ip_line = wifi.GetIpAddress() + " · " + std::to_string(wifi.GetRssi()) + " dBm";
    } else {
        ip_line = "點右邊進設定挑網路";
    }
    lv_obj_t* il = MakeLabel(net, ip_line.c_str(), &font_puhui_20_4, t.muted);
    lv_obj_align(il, LV_ALIGN_TOP_LEFT, 24, 36);
    lv_obj_t* wifi_btn = MakeButton(net, "WiFi 設定", OnOpenWifiClicked,
                                    t.raised, t.text, 170, 52);
    lv_obj_align(wifi_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    // 2) 藍牙(外接音訊模組)
    lv_obj_t* bt = MakeCard(s_list, 672);
    lv_obj_set_height(bt, 84);
    lv_obj_t* bl = MakeLabel(bt, "藍牙音訊(外接模組)", &font_puhui_20_4, t.text);
    lv_obj_align(bl, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_t* bt_btn = MakeButton(bt, "開啟", OnGoBluetooth, t.raised, t.text, 130, 52);
    lv_obj_align(bt_btn, LV_ALIGN_RIGHT_MID, 0, 0);

    // 3) 顯示
    lv_obj_t* disp = MakeCard(s_list, 672);
    lv_obj_set_height(disp, 160);
    lv_obj_t* dl = MakeLabel(disp, "顯示", &font_puhui_20_4, t.muted);
    lv_obj_align(dl, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_t* bright_lbl = MakeLabel(disp, "亮度", &font_puhui_20_4, t.text);
    lv_obj_align(bright_lbl, LV_ALIGN_TOP_LEFT, 0, 42);
    lv_obj_t* slider = lv_slider_create(disp);
    lv_obj_set_size(slider, 500, 14);
    lv_obj_align(slider, LV_ALIGN_TOP_LEFT, 100, 52);
    lv_slider_set_range(slider, 5, 100);
    auto* backlight = Board::GetInstance().GetBacklight();
    lv_slider_set_value(slider, backlight ? backlight->brightness() : 80, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(slider, lv_color_hex(t.accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(t.accent), LV_PART_KNOB);
    lv_obj_set_style_bg_color(slider, lv_color_hex(t.sunken), LV_PART_MAIN);
    lv_obj_add_event_cb(slider, OnBrightnessChanged, LV_EVENT_RELEASED, nullptr);
    lv_obj_t* theme_btn = MakeButton(disp, pocket::T().name, OnThemeClicked,
                                     t.raised, t.text, 150, 52);
    lv_obj_align(theme_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_t* theme_hint = MakeLabel(disp, "點一下換主題", &font_puhui_20_4, t.faint);
    lv_obj_align(theme_hint, LV_ALIGN_BOTTOM_LEFT, 166, -14);

    // 3.2) 聲音:音量滑桿 + 靜音切換(音量存 NVS,重開機保留)
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    const int cur_vol = codec ? codec->output_volume() : 70;
    lv_obj_t* snd = MakeCard(s_list, 672);
    lv_obj_set_height(snd, 120);
    lv_obj_t* sl_title = MakeLabel(snd, "聲音", &font_puhui_20_4, t.muted);
    lv_obj_align(sl_title, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_t* vol_lbl = MakeLabel(snd, "音量", &font_puhui_20_4, t.text);
    lv_obj_align(vol_lbl, LV_ALIGN_TOP_LEFT, 0, 42);
    lv_obj_t* vslider = lv_slider_create(snd);
    lv_obj_set_size(vslider, 360, 14);
    lv_obj_align(vslider, LV_ALIGN_TOP_LEFT, 100, 52);
    lv_slider_set_range(vslider, 0, 100);
    lv_slider_set_value(vslider, cur_vol, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vslider, lv_color_hex(t.accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vslider, lv_color_hex(t.accent), LV_PART_KNOB);
    lv_obj_set_style_bg_color(vslider, lv_color_hex(t.sunken), LV_PART_MAIN);
    lv_obj_add_event_cb(vslider, OnVolumeChanged, LV_EVENT_RELEASED, nullptr);
    const bool muted = cur_vol <= 0;
    lv_obj_t* mute_btn = MakeButton(snd, muted ? "解除靜音" : "靜音", OnMuteClicked,
                                    muted ? t.accent_surface : t.raised, t.text,
                                    150, 52);
    lv_obj_align(mute_btn, LV_ALIGN_RIGHT_MID, 0, 8);
    if (muted) {
        lv_obj_set_style_border_width(mute_btn, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(mute_btn, lv_color_hex(t.accent), LV_PART_MAIN);
    }

    // 3.5) 儀表板磚(最多 4)
    lv_obj_t* tiles_card = MakeCard(s_list, 672);
    lv_obj_set_flex_flow(tiles_card, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(tiles_card, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_row(tiles_card, 12, LV_PART_MAIN);
    lv_obj_t* tc_title = MakeLabel(tiles_card, "儀表板磚(最多選 4)",
                                   &font_puhui_20_4, t.muted);
    lv_obj_set_width(tc_title, 640);  // 占滿一行,chips 從下一行開始
    auto sel_tiles = pocket::TileProviders();
    static const char* kAllProvs[] = {"cc2", "codex", "hermes",
                                      "openclaw", "gemini", "grok"};
    for (const char* prov : kAllProvs) {
        bool on = false;
        for (const auto& x : sel_tiles) {
            if (x == prov) { on = true; break; }
        }
        lv_obj_t* chip = lv_button_create(tiles_card);
        lv_obj_set_size(chip, LV_SIZE_CONTENT, 52);
        lv_obj_set_style_pad_hor(chip, 20, LV_PART_MAIN);
        lv_obj_set_style_radius(chip, 26, LV_PART_MAIN);
        lv_obj_set_style_shadow_width(chip, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(
            chip, lv_color_hex(on ? t.accent_surface : t.raised), LV_PART_MAIN);
        lv_obj_set_style_border_width(chip, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(
            chip, lv_color_hex(on ? t.accent : t.border), LV_PART_MAIN);
        lv_obj_t* chip_lbl = lv_label_create(chip);
        lv_label_set_text(chip_lbl, pocket::ProviderName(prov));
        lv_obj_set_style_text_font(chip_lbl, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(chip_lbl, lv_color_hex(t.text), LV_PART_MAIN);
        lv_obj_center(chip_lbl);
        lv_obj_add_event_cb(chip, OnTileChipClicked, LV_EVENT_CLICKED,
                            const_cast<char*>(prov));
    }

    // 4) Pocket
    auto info = pocket::Load();
    lv_obj_t* pk = MakeCard(s_list, 672);
    lv_obj_set_height(pk, 150);
    lv_obj_t* pl = MakeLabel(pk, "Pocket", &font_puhui_20_4, t.muted);
    lv_obj_align(pl, LV_ALIGN_TOP_LEFT, 0, 0);
    std::string hostline = "Bridge · " + (info.host.empty() ? "未配對" : info.host);
    lv_obj_t* hl2 = MakeLabel(pk, hostline.c_str(), &font_puhui_20_4, t.text);
    lv_obj_align(hl2, LV_ALIGN_TOP_LEFT, 0, 34);
    lv_label_set_long_mode(hl2, LV_LABEL_LONG_DOT);
    lv_obj_set_width(hl2, 640);
    lv_obj_t* ota_btn = MakeButton(pk, "系統更新", OnOtaClicked, t.raised, t.text, 170, 52);
    lv_obj_align(ota_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_t* diag_btn = MakeButton(pk, "連線診斷", OnGoDiag, t.raised, t.text, 170, 52);
    lv_obj_align(diag_btn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_t* unpair_btn = MakeButton(pk, "解除配對", OnUnpairClicked,
                                      t.raised, t.danger, 170, 52);
    lv_obj_align(unpair_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    // 5) 關於
    const esp_app_desc_t* app = esp_app_get_description();
    lv_obj_t* about = MakeCard(s_list, 672);
    lv_obj_set_height(about, 76);
    std::string ver = std::string("版本 ") + (app ? app->version : "?") +
                      " · Claw4 Pocket";
    lv_obj_t* vl = MakeLabel(about, ver.c_str(), &font_puhui_20_4, t.muted);
    lv_obj_align(vl, LV_ALIGN_LEFT_MID, 2, 0);
    lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(vl, 630);

    s_status = MakeLabel(parent, "", &font_puhui_20_4, t.muted);
    lv_obj_align(s_status, LV_ALIGN_TOP_RIGHT, -24, 14);
}

// ---------------------------------------------------------------------------
// 視圖:連線診斷(分段:WiFi → 主機 → 憑證 → 即時通道)
// ---------------------------------------------------------------------------
std::atomic<bool> s_diag_busy{false};

void DiagAppend(const std::string& line, uint32_t color) {
    if (esp_lv_adapter_lock(-1) != ESP_OK) return;
    if (ScreenAlive() && s_view == kViewDiag && s_list != nullptr) {
        lv_obj_t* lbl = MakeLabel(s_list, line.c_str(), &font_puhui_20_4, color);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lbl, 640);
    }
    esp_lv_adapter_unlock();
}

void DiagTask(void*) {
    const auto& t = pocket::T();
    auto info = pocket::Load();
    auto& wifi = WifiStation::GetInstance();
    bool wifi_ok = wifi.IsConnected();
    if (wifi_ok) {
        DiagAppend("✓ WiFi " + wifi.GetSsid() + " · " +
                       std::to_string(wifi.GetRssi()) + " dBm · " +
                       wifi.GetIpAddress(),
                   t.success);
    } else {
        DiagAppend("× WiFi 未連線 → 到設定挑網路", t.danger);
    }
    int ms = 0;
    int hs = wifi_ok ? pocket::HealthProbe(info.host, &ms) : -1;
    bool host_ok = (hs == 200);
    if (host_ok) {
        DiagAppend("✓ 主機可達(TLS+HTTP " + std::to_string(ms) + " ms)", t.success);
    } else if (hs < 0) {
        DiagAppend("× 連不上主機(DNS/TLS 層失敗)", t.danger);
    } else {
        DiagAppend("× 主機回 HTTP " + std::to_string(hs), t.danger);
    }
    bool auth_ok = false;
    if (host_ok) {
        int as = pocket::AuthCheck(info.host, info.token);
        auth_ok = (as == 200);
        if (auth_ok) DiagAppend("✓ 配對憑證有效", t.success);
        else if (as == 401 || as == 403)
            DiagAppend("× 憑證失效 → 解除配對後重新配對", t.danger);
        else
            DiagAppend("× 憑證檢查失敗 HTTP " + std::to_string(as), t.danger);
    }
    if (auth_ok) {
        bool sse = pocket::ProbeSse(info.host, info.token, &ms);
        if (sse) {
            DiagAppend("✓ 即時通道通(" + std::to_string(ms) + " ms)", t.success);
        } else {
            DiagAppend("× 即時通道不通(tunnel 可能緩衝 SSE)→ 已退回輪詢",
                       t.warning);
        }
        DiagAppend(sse ? "結論:一切正常"
                       : "結論:功能可用,但更新會慢幾秒(輪詢模式)",
                   t.text);
    } else if (host_ok) {
        DiagAppend("結論:網路通、憑證有問題 → 重新配對", t.text);
    } else if (wifi_ok) {
        DiagAppend("結論:WiFi 通但到不了主機 → 看 cashcamp 的 bridge 有沒有活著",
                   t.text);
    } else {
        DiagAppend("結論:先把 WiFi 連上", t.text);
    }
    s_diag_busy = false;
    vTaskDelete(nullptr);
}

void BuildDiagView(lv_obj_t* parent) {
    BuildViewHeader(parent, "連線診斷", OnBackToSettings);
    s_list = MakeListContainer(parent, 60, 592);
    if (!s_diag_busy.exchange(true)) {
        if (xTaskCreate(DiagTask, "pocket_diag", 12288, nullptr, 4, nullptr) !=
            pdPASS) {
            s_diag_busy = false;
        }
    }
}

void OnGoDiag(lv_event_t*) { SwitchView(kViewDiag); }

// ---------------------------------------------------------------------------
// 視圖:藍牙音訊(內嵌既有 BluetoothScreen 控制面板)
// ---------------------------------------------------------------------------
void BuildBluetoothView(lv_obj_t* parent) {
    BuildViewHeader(parent, "藍牙音訊", OnBackToSettings);
    lv_obj_t* host = lv_obj_create(parent);
    lv_obj_set_size(host, 720, 592);
    lv_obj_align(host, LV_ALIGN_TOP_LEFT, 0, 60);
    lv_obj_set_style_bg_opa(host, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(host, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(host, 8, LV_PART_MAIN);
    BluetoothScreen::BuildInto(host);
}

// ---------------------------------------------------------------------------
// 狀態列(52px:wifi/bridge 燈 + 標題 + 電量 + 時間)+ 閒置調光
// ---------------------------------------------------------------------------
void StatusBarTick(lv_timer_t*) {
    const auto& t = pocket::T();
    time_t now = time(nullptr);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    char buf[24];
    if (tm_info.tm_year + 1900 >= 2025) {
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    if (s_sb_time != nullptr) lv_label_set_text(s_sb_time, buf);
    UpdateDashClock();
    int level = 0;
    bool charging = false, discharging = false;
    if (s_sb_batt != nullptr) {
        if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
            snprintf(buf, sizeof(buf), "%s%d%%", charging ? "+" : "", level);
            lv_label_set_text(s_sb_batt, buf);
            lv_obj_set_style_text_color(
                s_sb_batt, lv_color_hex(level < 20 ? t.danger : t.muted), LV_PART_MAIN);
        } else {
            lv_label_set_text(s_sb_batt, "--%");
        }
    }
    if (s_sb_wifi_dot != nullptr) {
        auto& wifi = WifiStation::GetInstance();
        uint32_t c = t.danger;
        if (wifi.IsConnected()) {
            int8_t rssi = wifi.GetRssi();
            c = rssi >= -70 ? t.success : t.warning;
        }
        lv_obj_set_style_bg_color(s_sb_wifi_dot, lv_color_hex(c), LV_PART_MAIN);
    }
    if (s_sb_bridge_dot != nullptr) {
        lv_obj_set_style_bg_color(s_sb_bridge_dot,
                                  lv_color_hex(s_bridge_ok ? t.success : t.faint),
                                  LV_PART_MAIN);
    }
    // 熄屏期間 SSE 累積的變更,醒來第一拍補繪
    if (!DisplaySleep_IsAsleep() && s_dash_dirty.exchange(false)) {
        if (s_view == kViewDashboard) UpdateDashboard();
        else if (s_view == kViewSessions) RebuildSessionList();
    }
    // 閒置調光:3 分鐘沒碰 → 12%;一碰(或哨兵 RestoreBrightness)就還原
    // 熄屏休眠中不插手(否則 3 分鐘後把背光從 0 調回 12%,黑幕漏光)
    if (DisplaySleep_IsAsleep()) return;
    uint32_t idle_ms = lv_display_get_inactive_time(nullptr);
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr) {
        if (!s_dimmed && idle_ms > 180000) {
            backlight->SetBrightness(12, false);
            s_dimmed = true;
        } else if (s_dimmed && idle_ms < 2000) {
            backlight->RestoreBrightness();
            s_dimmed = false;
        }
    }
}

void BuildStatusBar(lv_obj_t* scr) {
    const auto& t = pocket::T();
    lv_obj_t* bar = lv_obj_create(scr);
    lv_obj_set_size(bar, 720, 52);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(t.bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bar, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 0, LV_PART_MAIN);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    s_sb_wifi_dot = MakeDot(bar, 10, t.faint);
    lv_obj_align(s_sb_wifi_dot, LV_ALIGN_LEFT_MID, 24, 0);
    s_sb_bridge_dot = MakeDot(bar, 10, t.faint);
    lv_obj_align(s_sb_bridge_dot, LV_ALIGN_LEFT_MID, 42, 0);

    lv_obj_t* title = MakeLabel(bar, "Pocket", &font_puhui_20_4, t.text);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 66, 0);

    s_sb_time = MakeLabel(bar, "--:--", &font_puhui_20_4, t.text);
    lv_obj_align(s_sb_time, LV_ALIGN_RIGHT_MID, -24, 0);
    s_sb_batt = MakeLabel(bar, "--%", &font_puhui_20_4, t.muted);
    lv_obj_align(s_sb_batt, LV_ALIGN_RIGHT_MID, -110, 0);

    // 紅色品牌細線(console topbar 簽名)
    lv_obj_t* line = lv_obj_create(scr);
    lv_obj_set_size(line, 720, 3);
    lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 52);
    lv_obj_set_style_bg_color(line, lv_color_hex(t.accent), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(line, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(line, 0, LV_PART_MAIN);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE);
}

// ---------------------------------------------------------------------------
// body 組裝 / 導航根
// ---------------------------------------------------------------------------
void BuildBody() {
    if (s_body == nullptr) return;
    StopPollTimer();
    StopLoadingTimer();
    CloseInputOverlay();
    CloseQrOverlay();
    CloseSpawnOverlay();
    s_ta = nullptr;
    s_pair_btn = nullptr;
    s_status = nullptr;
    s_list = nullptr;
    s_dash_clock = nullptr;
    s_dash = DashHandles{};
    lv_obj_clean(s_body);
    if (!pocket::IsPaired()) {
        BuildUnpaired(s_body);
        return;
    }
    switch (s_view) {
        case kViewDashboard: BuildDashboard(s_body); break;
        case kViewApprovals: BuildApprovalsView(s_body); break;
        case kViewSessions: BuildSessionsView(s_body); break;
        case kViewDetail: BuildDetailView(s_body); break;
        case kViewSettings: BuildSettingsView(s_body); break;
        case kViewBluetooth: BuildBluetoothView(s_body); break;
        case kViewDiag: BuildDiagView(s_body); break;
    }
    // BuildBody 開頭 StopPollTimer 清掉了輪詢:這裡必須重新武裝,否則
    // UpdateDashboard 的結構重建 fallback(審核卡版型翻轉等)會把輪詢
    // 永久殺死(審查 CONFIRMED)。相位漂移比「再也不更新」便宜。
    ArmPollTimer(15000);
}

void OnSwipeBack() {
    // 掃碼/開新浮層開著 → 右滑先關浮層
    if (s_qr_overlay != nullptr) { CloseQrOverlay(); return; }
    if (s_spawn_overlay != nullptr) { CloseSpawnOverlay(); return; }
    // 子視圖右滑 → 上一層;儀表板右滑 → 管理區(原桌面)
    if (s_view == kViewDetail) { SwitchView(kViewSessions); return; }
    if (s_view == kViewBluetooth) { SwitchView(kViewSettings); return; }
    if (s_view == kViewDiag) { SwitchView(kViewSettings); return; }
    if (s_view == kViewSessions || s_view == kViewApprovals ||
        s_view == kViewSettings) { SwitchView(kViewDashboard); return; }
#if CONFIG_POCKET_DEDICATED_MODE
    // 純 Pocket 機:儀表板就是根,右滑不再有桌面管理區
    return;
#else
    lv_obj_t* old_scr = lv_screen_active();
    lv_obj_t* home = HomeScreen::Create();
    lv_screen_load(home);
    if (old_scr != nullptr && old_scr != home) lv_obj_delete_async(old_scr);
#endif
}

}  // namespace

// WiFi 連上 → 立即補打:清輪詢退避、ForceRefresh、踢 SSE 重連。
// 沒這個的話,開機第一發(WiFi 未就緒)會失敗,之後要等輪詢退避
// (10 → 30 → 70 秒)才有資料,首屏就是「讀取有點久」。
void NetUpAsync(void*) {
    s_poll_skip = 0;
    s_poll_backoff = 0;
    if (ScreenAlive() && pocket::IsPaired()) ForceRefresh();
}

void OnGotIp(void*, esp_event_base_t, int32_t, void*) {
    pocket::KickRosterSse();
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        lv_async_call(NetUpAsync, nullptr);
        esp_lv_adapter_unlock();
    }
}

void RegisterNetUpHandler() {
    static bool s_registered = false;
    if (s_registered) return;
    s_registered = true;
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, OnGotIp, nullptr);
}

lv_obj_t* PocketScreen::Create() {
    const auto& t = pocket::T();
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(t.bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    BuildStatusBar(scr);

    s_body = lv_obj_create(scr);
    lv_obj_set_size(s_body, 720, 660);
    lv_obj_align(s_body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_body, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_body, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_body, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    s_scr = scr;
    // 開機首屏:先畫上次已知快照(<100ms),活資料到了再覆蓋
    if (!s_snap.valid && s_last_sync_us == 0 && s_sessions.empty()) {
        s_snap = pocket::LoadSnapshot();
        s_snap_in_use = s_snap.valid;
        if (s_snap.valid && s_pending_total < 0) {
            s_pending_total = s_snap.pending_total;
        }
    }
    BuildBody();
    ArmPollTimer(15000);
    // WiFi 還沒好就不浪費第一發(got-IP 事件會立刻補打)
    if (pocket::IsPaired() && WifiStation::GetInstance().IsConnected()) {
        ForceRefresh();
    }
    RegisterNetUpHandler();

    if (s_sb_timer == nullptr) {
        s_sb_timer = lv_timer_create(StatusBarTick, 1000, nullptr);
    }
    pocket::StartWatcher();
    if (pocket::IsPaired()) pocket::StartRosterSse(ApplyRosterDiff);
    screen_attach_swipe_back(scr, OnSwipeBack);
    return scr;
}

void PocketScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load");
    } else {
        // 主題切換 = 先 Create 新畫面、再卸載舊畫面。這個 UNLOAD 若是
        // 「舊畫面」發的(此刻活躍畫面已經是我們的新畫面),絕不能把
        // 新畫面剛設好的 statics 清掉——否則 ScreenAlive() 永遠 false,
        // 所有按鍵處理器一進門就 return,症狀就是「改完主題按什麼都沒
        // 反應」。真正離開(去 WiFi 設定/管理區)時活躍畫面是別人的,
        // 清理照常執行。
        if (ScreenAlive()) {
            ESP_LOGI(TAG, "stale unload ignored (theme rebuild)");
            return;
        }
        ESP_LOGI(TAG, "unload");
        if (s_view == kViewBluetooth) BluetoothScreen::ResetUi();
        pocketqr::Stop();
        pocket::StopRosterSse();
        StopPollTimer();
        StopLoadingTimer();
        if (s_sb_timer != nullptr) {
            lv_timer_delete(s_sb_timer);
            s_sb_timer = nullptr;
        }
        if (s_roster_rebuild_timer != nullptr) {
            lv_timer_delete(s_roster_rebuild_timer);
            s_roster_rebuild_timer = nullptr;
        }
        s_scr = nullptr;
        s_body = nullptr;
        s_ta = nullptr;
        s_pair_btn = nullptr;
        s_status = nullptr;
        s_list = nullptr;
        s_input_overlay = nullptr;
        s_sb_time = nullptr;
        s_sb_batt = nullptr;
        s_sb_wifi_dot = nullptr;
        s_sb_bridge_dot = nullptr;
        s_dash_clock = nullptr;
        s_dash = DashHandles{};
        }
}
