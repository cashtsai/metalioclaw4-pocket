#include "pocket_theme.h"

#include <cstring>

#include "settings.h"

namespace pocket {

namespace {

// token 來源:design.pocketone.app(Pocket CIS v1.1)/ pocket-cis tokens。
// CIS 校正(2026-12-29):warning 0x775800/0xEEBC4A(SDS 固定狀態色)、
// raised 與 accent_surface 分離、新增 tray 與 prov_hermes(persona-4)。
// 暗色 provider 提亮值為裝置自有延伸(深底對比需要),非 CIS 正本。
const Theme kThemes[] = {
    // 0 本色(奶油紙,預設)
    {
        "本色",
        0xFFF2D6,  // bg paper-cream
        0xFFFFFF,  // surface
        0xF7EACB,  // sunken
        0xFFFFFF,  // raised
        0xE9E6DF,  // tray
        0x17171A, 0x6B6760, 0x8A847A, 0xDFD3BC,
        0xEE2D2A, 0xFFFFFF, 0xFBDFD6,
        0xFBD000, 0x17171A,
        0x1D7A4A, 0xB42318, 0x1F6AA1, 0x775800,
        0xD47345, 0x338C80, 0xC41E30, 0x4285F4, 0xDE5C95,
    },
    // 1 工作台(中性亮)
    {
        "工作台",
        0xF5F5F7, 0xFFFFFF, 0xE9E9EC, 0xFFFFFF,
        0xE9E6DF,
        0x17171A, 0x68686D, 0x84848D, 0xD6D6D8,
        0xEE2D2A, 0xFFFFFF, 0xFBDFDE,
        0xFBD000, 0x17171A,
        0x1D7A4A, 0xB42318, 0x1F6AA1, 0x775800,
        0xD47345, 0x338C80, 0xC41E30, 0x4285F4, 0xDE5C95,
    },
    // 2 暗色(高密度監控;「艙」puhui 字型缺字,故名暗色)
    {
        "暗色",
        0x131317, 0x1E1E25, 0x0E0E12, 0x2A2A33,
        0x2A2A33,
        0xF2F2F5, 0x9A9AA2, 0x70707A, 0x2F2F33,
        0xFF4D4A, 0xFFFFFF, 0x4A2B2C,
        0xFFD426, 0x17171A,
        0x6FD39D, 0xF59A90, 0x7CC0EC, 0xEEBC4A,
        0xE0875C, 0x4AAD9F, 0xE04A5C, 0x6FA5F7, 0xE878A8,
    },
};

int s_index = -1;  // -1 = 尚未從 NVS 載入

void EnsureLoaded() {
    if (s_index >= 0) return;
    Settings s("pocket");
    int idx = s.GetInt("theme", 0);
    if (idx < 0 || idx >= ThemeCount()) idx = 0;
    s_index = idx;
}

}  // namespace

int ThemeCount() { return sizeof(kThemes) / sizeof(kThemes[0]); }

int ThemeIndex() {
    EnsureLoaded();
    return s_index;
}

void SetThemeIndex(int idx) {
    if (idx < 0 || idx >= ThemeCount()) idx = 0;
    s_index = idx;
    Settings s("pocket", true);
    s.SetInt("theme", idx);
}

const Theme& T() {
    EnsureLoaded();
    return kThemes[s_index];
}

void ActivityStyle(const char* activity, const Theme& t, uint32_t* color,
                   const char** label) {
    const char* a = activity ? activity : "";
    // CIS 10 態正本:waitingInput=靛(紅是訊號不是地毯,紅只留主鈕/選取)。
    if (strcmp(a, "needs_input") == 0) { *color = t.info; *label = "等待你回應"; }
    else if (strcmp(a, "working") == 0) { *color = t.success; *label = "執行中"; }
    else if (strcmp(a, "completed") == 0) { *color = t.success; *label = "已完成"; }
    else if (strcmp(a, "dead") == 0) { *color = t.danger; *label = "失敗"; }
    else if (strcmp(a, "idle") == 0) { *color = t.muted; *label = "閒置"; }
    else { *color = t.faint; *label = "休眠"; }
}

uint32_t PhaseColor(const char* phase, const Theme& t) {
    const char* p = phase ? phase : "";
    if (strcmp(p, "run") == 0 || strcmp(p, "queued") == 0) return t.success;
    if (strcmp(p, "waiting") == 0) return t.warning;
    if (strcmp(p, "error") == 0 || strcmp(p, "stalled") == 0) return t.danger;
    if (strcmp(p, "usage_limited") == 0) return t.warning;
    return t.muted;  // idle 等
}

uint32_t ProviderColor(const char* provider, const Theme& t) {
    const char* p = provider ? provider : "";
    if (strcmp(p, "cc2") == 0 || strcmp(p, "claude_code") == 0) return t.prov_claude;
    if (strcmp(p, "codex") == 0) return t.prov_codex;
    if (strcmp(p, "openclaw") == 0) return t.prov_openclaw;
    if (strcmp(p, "gemini") == 0) return t.prov_gemini;
    if (strcmp(p, "hermes") == 0) return t.prov_hermes;
    return t.muted;
}

const char* ProviderName(const char* provider) {
    const char* p = provider ? provider : "";
    if (strcmp(p, "cc2") == 0 || strcmp(p, "claude_code") == 0) return "Claude Code";
    if (strcmp(p, "codex") == 0) return "Codex";
    if (strcmp(p, "hermes") == 0) return "人格";
    if (strcmp(p, "openclaw") == 0) return "OpenClaw";
    if (strcmp(p, "gemini") == 0) return "Gemini";
    return p;
}

}  // namespace pocket
