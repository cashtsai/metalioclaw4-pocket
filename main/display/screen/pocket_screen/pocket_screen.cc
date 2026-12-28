#include "pocket_screen.h"

#include <atomic>
#include <string>
#include <vector>

#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "home_screen/home_screen.h"
#include "pocket/pocket_client.h"
#include "pocket/pocket_store.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "PocketScreen";

constexpr uint32_t kColorBg = 0x0E0E12;
constexpr uint32_t kColorText = 0xF2F2F2;
constexpr uint32_t kColorHint = 0x8A8A93;
constexpr uint32_t kColorAccent = 0xE54D4D;  // Pocket 紅
constexpr uint32_t kColorOk = 0x4DC274;
constexpr uint32_t kColorErr = 0xE06C5A;
constexpr uint32_t kColorBlue = 0x2F86D6;
constexpr uint32_t kColorCard = 0x17171D;
constexpr uint32_t kColorBtn = 0x2A2A33;

enum View { kViewApprovals, kViewSessions, kViewDetail };

lv_obj_t* s_scr = nullptr;
lv_obj_t* s_body = nullptr;      // 配對/已配對兩種內容都掛這下面
lv_obj_t* s_content = nullptr;   // 頁籤以下的內容容器(已配對)
lv_obj_t* s_status = nullptr;    // 狀態文字(各版面共用)
lv_obj_t* s_ta = nullptr;        // 配對碼/自由輸入共用指標
lv_obj_t* s_pair_btn = nullptr;
lv_obj_t* s_list = nullptr;      // 目前視圖的清單容器
lv_obj_t* s_input_overlay = nullptr;  // 接力自由輸入浮層
lv_timer_t* s_poll_timer = nullptr;   // 10 秒自動收斂

View s_view = kViewApprovals;
std::atomic<bool> s_worker_running{false};
std::string s_code_for_worker;
std::vector<pocket::Approval> s_approvals;    // 只在 LVGL 鎖內讀寫
std::vector<pocket::SessionInfo> s_sessions;  // 同上
std::vector<pocket::CardInfo> s_cards;        // 同上
std::string s_decide_id;
std::string s_decide_key;
std::string s_detail_id;      // 進入接力面的 session
std::string s_detail_title;
std::string s_input_content;  // 待送出的接力指令

void BuildBody();
void RebuildApprovalCards();
void RebuildSessionList();
void RebuildDetailCards();
void StartRefresh();

bool ScreenAlive() {
    return s_scr != nullptr && lv_screen_active() == s_scr;
}

// 只能在「非 LVGL 執行緒」呼叫(worker task)。
void PostStatus(const std::string& text, uint32_t color) {
    if (esp_lv_adapter_lock(-1) != ESP_OK) return;
    if (ScreenAlive() && s_status != nullptr) {
        lv_label_set_text(s_status, text.c_str());
        lv_obj_set_style_text_color(s_status, lv_color_hex(color), LV_PART_MAIN);
    }
    esp_lv_adapter_unlock();
}

void SetPairButtonEnabled(bool enabled) {
    if (s_pair_btn == nullptr) return;
    if (enabled) {
        lv_obj_remove_state(s_pair_btn, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(s_pair_btn, LV_STATE_DISABLED);
    }
}

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
lv_obj_t* MakeButton(lv_obj_t* parent, const char* text, lv_event_cb_t cb,
                     uint32_t bg_color, int w = 280, int h = 64,
                     void* user_data = nullptr) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_color), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 12, LV_PART_MAIN);
    lv_obj_t* lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    return btn;
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, const lv_font_t* font,
                    uint32_t color) {
    lv_obj_t* lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), LV_PART_MAIN);
    return lbl;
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
    lv_obj_set_style_pad_row(list, 10, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    return list;
}

// activity 六態 → 顏色/文案
void ActivityStyle(const std::string& a, uint32_t* color, const char** label) {
    if (a == "needs_input") { *color = kColorAccent; *label = "等你回"; }
    else if (a == "working") { *color = kColorBlue; *label = "工作中"; }
    else if (a == "completed") { *color = kColorOk; *label = "已完成"; }
    else if (a == "dead") { *color = kColorErr; *label = "故障"; }
    else if (a == "idle") { *color = kColorHint; *label = "待命"; }
    else { *color = 0x55555E; *label = "休眠"; }
}

// ---------------------------------------------------------------------------
// 配對 worker
// ---------------------------------------------------------------------------
void PairWorkerTask(void*) {
    const std::string code = s_code_for_worker;
    auto hosts = pocket::CandidateHosts();
    pocket::ClaimResult last;

    for (const auto& host : hosts) {
        PostStatus("连接 " + host + " …", kColorHint);
        last = pocket::ClaimCode(host, code);
        if (last.ok) {
            PostStatus("验证 token …", kColorHint);
            int st = pocket::AuthCheck(host, last.token);
            if (st == 200) {
                pocket::PairingInfo info;
                info.token = last.token;
                info.device_id = last.device_id;
                info.host = host;
                pocket::Save(info);
                ESP_LOGI(TAG, "paired with %s", host.c_str());
                if (esp_lv_adapter_lock(-1) == ESP_OK) {
                    if (ScreenAlive()) BuildBody();
                    esp_lv_adapter_unlock();
                }
                s_worker_running = false;
                vTaskDelete(nullptr);
                return;
            }
            last.ok = false;
            last.error = "token 验证失败 HTTP " + std::to_string(st);
        }
        if (last.status == 400 || last.status == 429) break;
    }

    PostStatus("配对失败:" + last.error, kColorErr);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive()) SetPairButtonEnabled(true);
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void OnPairClicked(lv_event_t*) {
    if (s_worker_running || s_ta == nullptr) return;
    std::string code = lv_textarea_get_text(s_ta);
    while (!code.empty() && (code.front() == ' ' || code.front() == '\n')) code.erase(code.begin());
    while (!code.empty() && (code.back() == ' ' || code.back() == '\n')) code.pop_back();
    if (code.empty()) {
        lv_label_set_text(s_status, "先输入配对码");
        lv_obj_set_style_text_color(s_status, lv_color_hex(kColorErr), LV_PART_MAIN);
        return;
    }
    s_code_for_worker = code;
    s_worker_running = true;
    SetPairButtonEnabled(false);
    lv_label_set_text(s_status, "配对中…");
    lv_obj_set_style_text_color(s_status, lv_color_hex(kColorHint), LV_PART_MAIN);
    if (xTaskCreate(PairWorkerTask, "pocket_pair", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_worker_running = false;
        SetPairButtonEnabled(true);
        lv_label_set_text(s_status, "系统忙,稍后再试");
    }
}

// ---------------------------------------------------------------------------
// 刷新 worker(依視圖分流)
// ---------------------------------------------------------------------------
void RefreshApprovalsTask(void*) {
    auto info = pocket::Load();
    auto r = pocket::ListPendingApprovals(info.host, info.token);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive() && s_view == kViewApprovals) {
            if (r.ok) {
                s_approvals = std::move(r.items);
                RebuildApprovalCards();
                if (s_status != nullptr) {
                    std::string msg = s_approvals.empty()
                        ? "没有待核准事项"
                        : ("待核准 " + std::to_string(s_approvals.size()) + " 件");
                    lv_label_set_text(s_status, msg.c_str());
                    lv_obj_set_style_text_color(
                        s_status,
                        lv_color_hex(s_approvals.empty() ? kColorHint : kColorAccent),
                        LV_PART_MAIN);
                }
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("刷新失败:" + r.error).c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(kColorErr), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void RefreshRosterTask(void*) {
    auto info = pocket::Load();
    auto r = pocket::ListSessions(info.host, info.token);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive() && s_view == kViewSessions) {
            if (r.ok) {
                s_sessions = std::move(r.items);
                RebuildSessionList();
                if (s_status != nullptr) {
                    lv_label_set_text(s_status,
                        ("共 " + std::to_string(s_sessions.size()) + " 条 session").c_str());
                    lv_obj_set_style_text_color(s_status, lv_color_hex(kColorHint), LV_PART_MAIN);
                }
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("刷新失败:" + r.error).c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(kColorErr), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void RefreshCardsTask(void*) {
    auto info = pocket::Load();
    auto r = pocket::GetCards(info.host, info.token, s_detail_id, 12);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive() && s_view == kViewDetail) {
            if (r.ok) {
                s_cards = std::move(r.cards);
                RebuildDetailCards();
                if (s_status != nullptr && (!r.label.empty() || !r.phase.empty())) {
                    std::string msg = r.label.empty() ? r.phase : r.label;
                    uint32_t c = kColorHint;
                    if (r.phase == "run") c = kColorBlue;
                    else if (r.phase == "waiting") c = kColorAccent;
                    else if (r.phase == "error") c = kColorErr;
                    else if (r.phase == "usage_limited") c = kColorErr;
                    lv_label_set_text(s_status, msg.c_str());
                    lv_obj_set_style_text_color(s_status, lv_color_hex(c), LV_PART_MAIN);
                }
            } else if (s_status != nullptr) {
                lv_label_set_text(s_status, ("载入失败:" + r.error).c_str());
                lv_obj_set_style_text_color(s_status, lv_color_hex(kColorErr), LV_PART_MAIN);
            }
        }
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void StartRefresh() {
    if (s_worker_running) return;
    s_worker_running = true;
    TaskFunction_t fn = RefreshApprovalsTask;
    if (s_view == kViewSessions) fn = RefreshRosterTask;
    else if (s_view == kViewDetail) fn = RefreshCardsTask;
    if (xTaskCreate(fn, "pocket_refresh", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_worker_running = false;
    }
}

void OnRefreshClicked(lv_event_t*) { StartRefresh(); }

void PollTimerCb(lv_timer_t*) { StartRefresh(); }

void StopPollTimer() {
    if (s_poll_timer != nullptr) {
        lv_timer_delete(s_poll_timer);
        s_poll_timer = nullptr;
    }
}

void ArmPollTimer() {
    StopPollTimer();
    s_poll_timer = lv_timer_create(PollTimerCb, 10000, nullptr);
}

// ---------------------------------------------------------------------------
// 核准:決定 worker
// ---------------------------------------------------------------------------
void DecideWorkerTask(void*) {
    auto info = pocket::Load();
    std::string err;
    int st = pocket::DecideApproval(info.host, info.token, s_decide_id,
                                    s_decide_key, &err);
    if (st == 200) {
        PostStatus("已送出决定 ✓", kColorOk);
    } else {
        PostStatus("决定失败:" + err, kColorErr);
    }
    auto r = pocket::ListPendingApprovals(info.host, info.token);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive() && s_view == kViewApprovals && r.ok) {
            s_approvals = std::move(r.items);
            RebuildApprovalCards();
        }
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void OnOptionClicked(lv_event_t* e) {
    if (s_worker_running) return;
    uintptr_t packed = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    size_t ai = packed >> 8;
    size_t oi = packed & 0xFF;
    if (ai >= s_approvals.size() || oi >= s_approvals[ai].options.size()) return;
    s_decide_id = s_approvals[ai].id;
    s_decide_key = s_approvals[ai].options[oi].key;
    s_worker_running = true;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "送出决定…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(kColorHint), LV_PART_MAIN);
    }
    if (xTaskCreate(DecideWorkerTask, "pocket_decide", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_worker_running = false;
    }
}

// ---------------------------------------------------------------------------
// 接力:送指令 / 喊停 worker
// ---------------------------------------------------------------------------
void SendInputTask(void*) {
    auto info = pocket::Load();
    bool queued = false;
    std::string err;
    int st = pocket::SendInput(info.host, info.token, s_detail_id,
                               s_input_content, &queued, &err);
    if (st == 200) {
        PostStatus(queued ? "已排队(对方忙,回合结束后送入)" : "已送出 ✓",
                   kColorOk);
    } else {
        PostStatus("送出失败:" + err, kColorErr);
    }
    // 送完小等一拍再拉卡片,讓回覆有機會進流。
    vTaskDelay(pdMS_TO_TICKS(1200));
    auto r = pocket::GetCards(info.host, info.token, s_detail_id, 12);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (ScreenAlive() && s_view == kViewDetail && r.ok) {
            s_cards = std::move(r.cards);
            RebuildDetailCards();
        }
        esp_lv_adapter_unlock();
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void StartSendInput(const std::string& content) {
    if (s_worker_running || content.empty()) return;
    s_input_content = content;
    s_worker_running = true;
    if (s_status != nullptr) {
        lv_label_set_text(s_status, "送出中…");
        lv_obj_set_style_text_color(s_status, lv_color_hex(kColorHint), LV_PART_MAIN);
    }
    if (xTaskCreate(SendInputTask, "pocket_send", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_worker_running = false;
    }
}

void InterruptTask(void*) {
    auto info = pocket::Load();
    std::string err;
    int st = pocket::InterruptSession(info.host, info.token, s_detail_id, &err);
    if (st == 200) {
        PostStatus("已喊停 ✓", kColorOk);
    } else if (st == 409) {
        PostStatus("它现在没有在跑的回合", kColorHint);
    } else {
        PostStatus("喊停失败:" + err, kColorErr);
    }
    s_worker_running = false;
    vTaskDelete(nullptr);
}

void OnInterruptClicked(lv_event_t*) {
    if (s_worker_running) return;
    s_worker_running = true;
    if (xTaskCreate(InterruptTask, "pocket_stop", 16384, nullptr, 5, nullptr) != pdPASS) {
        s_worker_running = false;
    }
}

// 快捷指令鍵(user_data = 要送的字串常量)
void OnQuickSendClicked(lv_event_t* e) {
    const char* text = static_cast<const char*>(lv_event_get_user_data(e));
    if (text != nullptr) StartSendInput(text);
}

// ---------------------------------------------------------------------------
// 接力:自由輸入浮層
// ---------------------------------------------------------------------------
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
    s_input_overlay = lv_obj_create(s_body);
    lv_obj_set_size(s_input_overlay, 720, 444);
    lv_obj_align(s_input_overlay, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_input_overlay, lv_color_hex(0x12121A), LV_PART_MAIN);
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
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x1C1C22), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(kColorText), LV_PART_MAIN);

    lv_obj_t* send_btn = MakeButton(s_input_overlay, "送出", OnInputSendClicked,
                                    kColorAccent, 100, 60);
    lv_obj_align(send_btn, LV_ALIGN_TOP_LEFT, 496, 10);

    lv_obj_t* cancel_btn = MakeButton(s_input_overlay, "取消", OnInputCancelClicked,
                                      kColorBtn, 100, 60);
    lv_obj_align(cancel_btn, LV_ALIGN_TOP_LEFT, 606, 10);

    lv_obj_t* kb = lv_keyboard_create(s_input_overlay);
    lv_obj_set_size(kb, 720, 360);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_ta);
}

// ---------------------------------------------------------------------------
// 版面
// ---------------------------------------------------------------------------
void BuildUnpaired(lv_obj_t* body) {
    lv_obj_t* prompt = MakeLabel(body, "输入配对码(桌面端 pocket-pair 产生)",
                                 &font_puhui_20_4, kColorHint);
    lv_obj_align(prompt, LV_ALIGN_TOP_LEFT, 32, 8);

    s_ta = lv_textarea_create(body);
    lv_obj_set_size(s_ta, 656, 60);
    lv_obj_align(s_ta, LV_ALIGN_TOP_LEFT, 32, 48);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_placeholder_text(s_ta, "code");
    lv_textarea_set_max_length(s_ta, 32);
    lv_obj_set_style_text_font(s_ta, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x1C1C22), LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ta, lv_color_hex(kColorText), LV_PART_MAIN);

    s_pair_btn = MakeButton(body, "开始配对", OnPairClicked, kColorAccent);
    lv_obj_align(s_pair_btn, LV_ALIGN_TOP_LEFT, 32, 128);

    s_status = MakeLabel(body, "", &font_puhui_20_4, kColorHint);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 336, 148);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status, 352);

    lv_obj_t* kb = lv_keyboard_create(body);
    lv_obj_set_size(kb, 720, 300);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, s_ta);
}

void SwitchView(View v);

void OnTabApprovalsClicked(lv_event_t*) { SwitchView(kViewApprovals); }
void OnTabSessionsClicked(lv_event_t*) { SwitchView(kViewSessions); }
void OnBackToSessionsClicked(lv_event_t*) { SwitchView(kViewSessions); }

void OnUnpairClicked(lv_event_t*) {
    if (s_worker_running) return;
    pocket::Clear();
    s_view = kViewApprovals;
    BuildBody();
}

void OnSessionClicked(lv_event_t* e) {
    uintptr_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (idx >= s_sessions.size()) return;
    s_detail_id = s_sessions[idx].id;
    s_detail_title = s_sessions[idx].title.empty() ? s_sessions[idx].id
                                                   : s_sessions[idx].title;
    SwitchView(kViewDetail);
}

void BuildApprovalsView(lv_obj_t* parent) {
    s_status = MakeLabel(parent, "加载中…", &font_puhui_20_4, kColorHint);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 4);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_status, 500);

    lv_obj_t* refresh_btn = MakeButton(parent, "刷新", OnRefreshClicked, kColorBtn, 110, 48);
    lv_obj_align(refresh_btn, LV_ALIGN_TOP_RIGHT, -24, -6);

    s_list = MakeListContainer(parent, 52, 440);

    lv_obj_t* unpair_btn = MakeButton(parent, "解除配对", OnUnpairClicked, 0x55343B, 160, 48);
    lv_obj_align(unpair_btn, LV_ALIGN_BOTTOM_RIGHT, -24, -2);

    RebuildApprovalCards();
}

void BuildSessionsView(lv_obj_t* parent) {
    s_status = MakeLabel(parent, "加载中…", &font_puhui_20_4, kColorHint);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 4);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 500);

    lv_obj_t* refresh_btn = MakeButton(parent, "刷新", OnRefreshClicked, kColorBtn, 110, 48);
    lv_obj_align(refresh_btn, LV_ALIGN_TOP_RIGHT, -24, -6);

    s_list = MakeListContainer(parent, 52, 496);
    RebuildSessionList();
}

void BuildDetailView(lv_obj_t* parent) {
    lv_obj_t* back_btn = MakeButton(parent, "‹ 返回", OnBackToSessionsClicked, kColorBtn, 110, 48);
    lv_obj_align(back_btn, LV_ALIGN_TOP_LEFT, 24, -6);

    lv_obj_t* title = MakeLabel(parent, s_detail_title.c_str(), &font_puhui_20_4, kColorText);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 150, 8);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title, 420);

    lv_obj_t* stop_btn = MakeButton(parent, "停", OnInterruptClicked, 0x8A3A3A, 90, 48);
    lv_obj_align(stop_btn, LV_ALIGN_TOP_RIGHT, -24, -6);

    s_status = MakeLabel(parent, "载入中…", &font_puhui_20_4, kColorHint);
    lv_obj_align(s_status, LV_ALIGN_TOP_LEFT, 32, 52);
    lv_label_set_long_mode(s_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status, 656);

    s_list = MakeListContainer(parent, 92, 376);

    // 快捷指令列
    static const char* kQuickGo = "繼續";
    static const char* kQuickOk = "可以,照做";
    lv_obj_t* go_btn = MakeButton(parent, "继续", OnQuickSendClicked, kColorBlue, 150, 56,
                                  const_cast<char*>(kQuickGo));
    lv_obj_align(go_btn, LV_ALIGN_BOTTOM_LEFT, 24, -6);
    lv_obj_t* ok_btn = MakeButton(parent, "可以,照做", OnQuickSendClicked, kColorBtn, 190, 56,
                                  const_cast<char*>(kQuickOk));
    lv_obj_align(ok_btn, LV_ALIGN_BOTTOM_LEFT, 186, -6);
    lv_obj_t* type_btn = MakeButton(parent, "打字", OnTypeClicked, kColorBtn, 130, 56);
    lv_obj_align(type_btn, LV_ALIGN_BOTTOM_RIGHT, -24, -6);

    RebuildDetailCards();
}

void RebuildApprovalCards() {
    if (s_list == nullptr) return;
    lv_obj_clean(s_list);
    if (s_approvals.empty()) {
        lv_obj_t* empty = MakeLabel(s_list, "没有待核准事项", &font_puhui_20_4, kColorHint);
        lv_obj_set_width(empty, 656);
        return;
    }
    for (size_t i = 0; i < s_approvals.size() && i < 20; ++i) {
        const auto& a = s_approvals[i];
        lv_obj_t* card = lv_obj_create(s_list);
        lv_obj_set_width(card, 672);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(card, lv_color_hex(kColorCard), LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 16, LV_PART_MAIN);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 8, LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* title = MakeLabel(card, a.title.c_str(), &font_puhui_20_4, kColorText);
        lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(title, 640);

        std::string sub = a.provider;
        if (!a.kind.empty()) sub += (sub.empty() ? "" : " · ") + a.kind;
        if (!a.risk.empty()) sub += (sub.empty() ? "" : " · ") + a.risk;
        if (!sub.empty()) {
            lv_obj_t* sub_lbl = MakeLabel(card, sub.c_str(), &font_puhui_20_4, kColorHint);
            lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
            lv_obj_set_width(sub_lbl, 640);
        }

        if (!a.detail.empty()) {
            std::string d = a.detail.substr(0, 160);
            lv_obj_t* det = MakeLabel(card, d.c_str(), &font_puhui_20_4, kColorHint);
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
            uint32_t bg = kColorBtn;
            if (opt.style == "primary") bg = kColorAccent;
            else if (opt.style == "danger") bg = 0x8A3A3A;
            lv_obj_t* btn = lv_button_create(row);
            lv_obj_set_height(btn, 56);
            lv_obj_set_width(btn, LV_SIZE_CONTENT);
            lv_obj_set_style_min_width(btn, 140, LV_PART_MAIN);
            lv_obj_set_style_pad_hor(btn, 22, LV_PART_MAIN);
            lv_obj_set_style_bg_color(btn, lv_color_hex(bg), LV_PART_MAIN);
            lv_obj_set_style_radius(btn, 12, LV_PART_MAIN);
            lv_obj_t* bl = lv_label_create(btn);
            lv_label_set_text(bl, opt.label.c_str());
            lv_obj_set_style_text_font(bl, &font_puhui_20_4, LV_PART_MAIN);
            lv_obj_set_style_text_color(bl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
            lv_obj_center(bl);
            uintptr_t packed = (static_cast<uintptr_t>(i) << 8) | j;
            lv_obj_add_event_cb(btn, OnOptionClicked, LV_EVENT_CLICKED,
                                reinterpret_cast<void*>(packed));
        }
    }
}

void RebuildSessionList() {
    if (s_list == nullptr) return;
    lv_obj_clean(s_list);
    if (s_sessions.empty()) {
        lv_obj_t* empty = MakeLabel(s_list, "没有 session", &font_puhui_20_4, kColorHint);
        lv_obj_set_width(empty, 656);
        return;
    }
    for (size_t i = 0; i < s_sessions.size() && i < 30; ++i) {
        const auto& s = s_sessions[i];
        lv_obj_t* card = lv_obj_create(s_list);
        lv_obj_set_width(card, 672);
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(card, lv_color_hex(kColorCard), LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 14, LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 14, LV_PART_MAIN);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, 6, LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, OnSessionClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        uint32_t act_color = kColorHint;
        const char* act_label = "休眠";
        ActivityStyle(s.activity, &act_color, &act_label);

        // 標題列:狀態點 + 名稱 + 狀態字
        lv_obj_t* head = lv_obj_create(card);
        lv_obj_set_width(head, 640);
        lv_obj_set_height(head, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(head, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(head, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(head, 0, LV_PART_MAIN);
        lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(head, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* name = MakeLabel(head, s.title.empty() ? s.id.c_str() : s.title.c_str(),
                                   &font_puhui_20_4, kColorText);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, 500);
        lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* act = MakeLabel(head, act_label, &font_puhui_20_4, act_color);
        lv_obj_align(act, LV_ALIGN_TOP_RIGHT, 0, 0);
        lv_obj_remove_flag(act, LV_OBJ_FLAG_CLICKABLE);

        std::string sub = s.provider;
        if (!s.summary.empty()) sub += (sub.empty() ? "" : " · ") + s.summary;
        if (!sub.empty()) {
            lv_obj_t* sum = MakeLabel(card, sub.c_str(), &font_puhui_20_4, kColorHint);
            lv_label_set_long_mode(sum, LV_LABEL_LONG_DOT);
            lv_obj_set_width(sum, 640);
            lv_obj_remove_flag(sum, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

void RebuildDetailCards() {
    if (s_list == nullptr) return;
    lv_obj_clean(s_list);
    if (s_cards.empty()) {
        lv_obj_t* empty = MakeLabel(s_list, "(还没有内容)", &font_puhui_20_4, kColorHint);
        lv_obj_set_width(empty, 656);
        return;
    }
    for (const auto& c : s_cards) {
        uint32_t color = kColorHint;
        std::string prefix;
        if (c.role == "user") { color = kColorText; prefix = "你:"; }
        else if (c.role == "assistant" && (c.kind == "markdown" || c.kind == "text")) {
            color = kColorText;
        }
        std::string text = prefix + c.text;
        if (text.size() > 400) text = text.substr(0, 400) + "…";
        lv_obj_t* lbl = MakeLabel(s_list, text.c_str(), &font_puhui_20_4, color);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lbl, 656);
    }
    // 捲到最新
    lv_obj_scroll_to_y(s_list, LV_COORD_MAX, LV_ANIM_OFF);
}

// 已配對:頁籤列 + 內容
void BuildPaired(lv_obj_t* body) {
    lv_obj_t* tab_appr = MakeButton(body, "核准", OnTabApprovalsClicked,
                                    s_view == kViewApprovals ? kColorAccent : kColorBtn,
                                    150, 52);
    lv_obj_align(tab_appr, LV_ALIGN_TOP_LEFT, 24, 2);
    lv_obj_t* tab_work = MakeButton(body, "工作", OnTabSessionsClicked,
                                    s_view != kViewApprovals ? kColorAccent : kColorBtn,
                                    150, 52);
    lv_obj_align(tab_work, LV_ALIGN_TOP_LEFT, 190, 2);

    s_content = lv_obj_create(body);
    lv_obj_set_size(s_content, 720, 566);
    lv_obj_align(s_content, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_content, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_content, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    if (s_view == kViewApprovals) BuildApprovalsView(s_content);
    else if (s_view == kViewSessions) BuildSessionsView(s_content);
    else BuildDetailView(s_content);

    StartRefresh();
    ArmPollTimer();
}

void SwitchView(View v) {
    s_view = v;
    BuildBody();
}

void BuildBody() {
    if (s_body == nullptr) return;
    StopPollTimer();
    CloseInputOverlay();
    s_ta = nullptr;
    s_pair_btn = nullptr;
    s_status = nullptr;
    s_list = nullptr;
    s_content = nullptr;
    lv_obj_clean(s_body);
    if (pocket::IsPaired()) {
        BuildPaired(s_body);
    } else {
        BuildUnpaired(s_body);
    }
}

void OnSwipeBack() {
    lv_obj_t* old_scr = lv_screen_active();
    lv_obj_t* home = HomeScreen::Create();
    lv_screen_load(home);
    if (old_scr != nullptr && old_scr != home) {
        lv_obj_delete_async(old_scr);
    }
}

}  // namespace

lv_obj_t* PocketScreen::Create() {
    lv_obj_t* scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(kColorBg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(scr);
    lv_label_set_text(title, "Pocket");
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 40, 24);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* hint = lv_label_create(scr);
    lv_label_set_text(hint, "右滑→管理区");
    lv_obj_set_style_text_font(hint, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(kColorHint), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -40, 32);
    lv_obj_remove_flag(hint, LV_OBJ_FLAG_CLICKABLE);

    s_body = lv_obj_create(scr);
    lv_obj_set_size(s_body, 720, 636);
    lv_obj_align(s_body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_body, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_body, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_body, 0, LV_PART_MAIN);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    s_scr = scr;
    BuildBody();

    screen_attach_swipe_back(scr, OnSwipeBack);
    return scr;
}

void PocketScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load");
    } else {
        ESP_LOGI(TAG, "unload");
        StopPollTimer();
        s_scr = nullptr;
        s_body = nullptr;
        s_content = nullptr;
        s_ta = nullptr;
        s_pair_btn = nullptr;
        s_status = nullptr;
        s_list = nullptr;
        s_input_overlay = nullptr;
    }
}
