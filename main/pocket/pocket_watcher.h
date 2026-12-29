#pragma once

// ---------------------------------------------------------------------------
// Pocket 哨兵:常駐背景 task。
// - 開機後補對時(SNTP + 台北時區),讓儀表板時鐘有效
// - 每 20 秒盯一次待核准數;數字「增加」時:提示音 + 背光喚醒
// - 每 60 秒抓一次 taskboard;「卡住」數增加時同樣響鈴亮屏
// UI 不在這裡動(PocketScreen 自己的輪詢會收斂);哨兵只負責叫人。
// ---------------------------------------------------------------------------
namespace pocket {

void StartWatcher();   // 冪等;第一次呼叫時啟動
int PendingCount();    // 最近一次已知的待核准數(-1 = 還不知道)
// 最近一次 taskboard 計數(儀表板顯示用);false = 還沒抓到過
bool TaskboardCache(int* queued, int* running, int* stuck, int* done);

}  // namespace pocket
