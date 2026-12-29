#pragma once

// ---------------------------------------------------------------------------
// 電源控制(從 home_screen 抽出,讓專用機模式可以不帶桌面編譯)
//
// - PowerControl_RequestShutdown:軟體關機 —— 黑底轉圈畫面 + IOExpander
//   PWR_KEY_PULSE 持續脈衝,直到電源 IC 斷電。
// - PowerControl_ShowPowerDialog:全螢幕電源選項(重啟/關機),蓋在
//   目前畫面上,任何 screen 都能用。LVGL 執行緒呼叫。
// ---------------------------------------------------------------------------

void PowerControl_RequestShutdown(const char* reason);
void PowerControl_ShowPowerDialog();
