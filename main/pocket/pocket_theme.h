#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// Pocket 三主題(對映 console/PocketDesign 的 token,hex 皆取自
// pocket-cis tokens):0=本色(奶油紙)、1=工作台(中性亮)、2=暗色。
// 選擇存 NVS pocket/theme,SetIndex 即時生效(呼叫方負責重繪)。
// ---------------------------------------------------------------------------
namespace pocket {

struct Theme {
    const char* name;      // 顯示名
    uint32_t bg;           // 畫布
    uint32_t surface;      // 卡片
    uint32_t sunken;       // 下沉面(清單底/輸入框)
    uint32_t raised;       // 浮起面(次要鈕底)
    uint32_t tray;         // 狀態膠囊/skeleton 底(CIS tray)
    uint32_t text;
    uint32_t muted;
    uint32_t faint;
    uint32_t border;
    uint32_t accent;       // Pocket 紅
    uint32_t on_accent;
    uint32_t accent_surface;  // 淡紅底(選中/自己的泡泡)
    uint32_t amber;        // Star Yellow(徽章)
    uint32_t on_amber;
    uint32_t success;
    uint32_t danger;
    uint32_t info;
    uint32_t warning;
    // provider 識別色
    uint32_t prov_claude;
    uint32_t prov_codex;
    uint32_t prov_openclaw;
    uint32_t prov_gemini;
    uint32_t prov_hermes;  // persona-4;紅只留給主按鈕/選取(CIS 紅色紀律)
};

int ThemeCount();
int ThemeIndex();                 // 目前主題(NVS)
void SetThemeIndex(int idx);      // 存 NVS;呼叫方重繪
const Theme& T();                 // 目前主題 token

// activity 六態 → 顏色+文案(roster)
void ActivityStyle(const char* activity, const Theme& t, uint32_t* color,
                   const char** label);
// status.phase → 顏色(卡片冷載)
uint32_t PhaseColor(const char* phase, const Theme& t);
// provider → 識別色
uint32_t ProviderColor(const char* provider, const Theme& t);
// provider → 顯示名
const char* ProviderName(const char* provider);

}  // namespace pocket
