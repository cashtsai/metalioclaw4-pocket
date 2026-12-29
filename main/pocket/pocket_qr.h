#pragma once

#include <string>
#include <vector>

#include "lvgl.h"

// ---------------------------------------------------------------------------
// QR 掃碼配對:掛上 CameraScreen 的外部預覽 + FrameSink,獨立 task 跑
// quirc 解碼(不在相機 worker 裡解,避免卡取流)。解到字串後以
// lv_async_call 回呼(LVGL 執行緒)。
// ---------------------------------------------------------------------------
namespace pocketqr {

using DecodedCb = void (*)(const char* text);

// canvas 必須已用 CameraScreen::PreparePreviewBuffer 配好的尺寸建立。
// 回 false = 相機啟動失敗或距上次 Stop 太近(<1.2s,避開 reuse 競態)。
bool Start(lv_obj_t* canvas, DecodedCb cb);
void Stop();  // 冪等;會摘 FrameSink、停外部預覽、收解碼 task

// pocket://pair QR 解析(iOS PairPayload 同款):
// pocket://pair?scheme=&host=&token=|code=&hosts=a,b
struct PairPayload {
    bool ok = false;
    std::string code;
    std::string token;
    std::vector<std::string> hosts;  // 已組回 scheme://host[:port],依優先序
};
PairPayload ParsePairQr(const std::string& text);

}  // namespace pocketqr
