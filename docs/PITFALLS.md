# 踩坑錄

兩次「更新完開機藍屏迴圈」事故的完整覆盤，和沿路淬出的鐵律。做同類裝置請先讀完這份。

## 鐵律速查

1. **`%lld`/`%llu` 禁用**：`sdkconfig` 開著 `CONFIG_LIBC_NEWLIB_NANO_FORMAT=y`（nano printf），
   **不支援 64 位元格式**。printf 家族遇到 `%lld` 不會報錯，而是把 varargs 整排錯位——
   後面的 `%s` 拿到垃圾指標 → Load access fault → 開機迴圈。64 位元值一律 cast 成 `long` 用 `%ld`。
2. **鎖契約**：任何 worker task 讀寫 UI 共享狀態（sessions/usage/approvals 快取）必須持
   `esp_lv_adapter_lock`；SSE task 在鎖內做整表替換，鎖外迭代＝use-after-free。
   LVGL 9 公開 API **不自鎖**：非 LVGL task 呼叫 `lv_async_call` 等也要先拿 adapter lock。
3. **USB 救磚必刷 otadata**：雙 OTA 槽機器 OTA 過就開在 ota_1，只刷 `0x200000` 沒有任何效果。
   識別特徵：panic 印的 ELF SHA 跟你的 build 不一致。解法見 [BUILD.md](BUILD.md)。
4. **`MarkCurrentVersionValid` 跑得太早**：`application.cc` 開機早期就標記版本有效，
   所以**壞韌體不會自動回滾**——這就是藍屏能無限迴圈的原因。發佈前的上機驗證是唯一防線。
5. **網路失敗要退避**：bridge 全 404/斷線時若每 15s 硬重試，TLS 握手反覆吃內部 RAM →
   `LV_ASSERT_MALLOC` abort 迴圈。輪詢必須指數退避，HTTP 回應 body 必須讀乾（防 keep-alive 毒化）。
6. **新中文字串先驗字**：puhui 字型是 7,415 字子集，缺字渲染成豆腐。上 UI 前對 cmap 驗證。
7. **usb_extend 原始檔不可從編譯移除**：tinyusb 的 `tud_hid_*` callback 住在裡面，排除即斷鏈。
8. **充電線假訊號**：`ioreg` 看不到 "USB JTAG/serial debug unit" ＝線或埠的問題，不是韌體問題。
9. **發佈前做對抗式審查**：使用者會在你還在驗證時就按下 OTA。審查沒過的建置不打 release。

## 事故一：v1.0.x 期間，OTA 後藍屏迴圈（根因不在韌體）

症狀：更新後儀表板「讀取快到資訊出現時」藍屏重啟，無限迴圈。

根因鏈：bridge 主機端把 tunnel ingress 換了網域（舊網域從設定移除、落到 404）→
裝置所有請求瞬間 404 → 無退避的重連風暴 → TLS 握手耗盡內部 RAM → `LV_ASSERT_MALLOC` abort。
因為 `MarkCurrentVersionValid` 已跑過，無回滾，變成永久迴圈。

修法（commit `cd15cf2`）：NVS host 一次性遷移到新網域、輪詢指數退避、HTTP body 讀乾、
`lv_async_call` 補 adapter lock。救機靠 USB 刷入。

教訓：**裝置永遠要假設後端會搬家/壞掉**，失敗路徑的資源消耗要有上限。

## 事故二：v1.1.0 產品化版，OTA 後藍屏迴圈（三層疊加）

症狀同上，時間點一樣是「第一次刷新成功的瞬間」。排查被三層問題疊加拖長：

1. **刷機烏龍**：裝置 OTA 後開在 ota_1，第一次 USB 刷修正版只寫了 0x200000（ota_0）——
   機器根本沒跑到修正版。識破靠 panic ELF SHA 不匹配。
2. **競態 bug**（對抗式審查獨立確認）：`SaveDashSnapshot` 在鎖外讀 `s_sessions`/`s_usage`，
   與 SSE 首包全量替換競爭 → UAF。
3. **真兇**（coredump 實錘）：快照序列化 `snprintf` 用了 `%lld` 印 epoch——nano printf 參數錯位，
   後面 `%s` 拿到垃圾指標，`pocket_refresh` task 在 `_printf_i` Load fault。
   這解釋了「為什麼每次都在資料快出現時崩」：第一次刷新成功 → 存快照 → 必崩。

修法：`aa19fed`（鎖競態 + 審查 6 項確認問題）+ `ff99e54`（`%lld` → `%ld`）= **v1.1.2**。
驗證：序列埠 120s，0 panic、0 reset、SSE 22s 連上、heap 215–227KB 平穩。

Coredump 定位全程見 [BUILD.md](BUILD.md) 的解碼章節——分區表在 0x9000 所以自動偵測會失敗，
手動讀 0x1F96000 離線解碼。

## 其他沿路的坑

- **espcoredump 參數順序**：`--port` 要在子命令前面。
- **shallow clone 推不上去**（"did not receive expected object"）：`git fetch origin --unshallow` 再推。
- **OTA 失敗流落桌面**：專用機模式下 `ota_screen.cc` 的 Dismiss 原本回 HomeScreen（已被編譯移除的畫面），
  改回 PocketScreen。改造這類 fork 時，所有「返回首頁」的路徑都要掃一遍。
- **sdkconfig 連鎖**：條件化 tinyusb 的 `tusb_config.h` 注入會讓其他板卡斷鏈——維持無條件注入。
- **`/app/v1/usage` 的 `five_hour` 閒置時是 null**：這不是「未同步」，渲染端要能顯示只有 7d 視窗的狀態。
- **SSE 探針**：有些 tunnel 會緩衝 SSE。上線前用 probe 端點驗證（3.5s 內要收到探針註解行）。
