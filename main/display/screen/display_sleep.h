#pragma once

// ---------------------------------------------------------------------------
// 熄屏休眠(display sleep)
//
// 短按電源鍵 → 背光關 0 + 最上層黑幕吞掉觸控;再按 → 點亮還原。
// WiFi / SSE / 哨兵照常在跑;新核准進來由 ChimeAndWake 叫 Exit 自動點亮。
// Enter/Exit 任何 task 都能呼叫(LVGL 操作走 lv_async_call)。
// ---------------------------------------------------------------------------

void DisplaySleep_Enter();
void DisplaySleep_Exit();
bool DisplaySleep_IsAsleep();
