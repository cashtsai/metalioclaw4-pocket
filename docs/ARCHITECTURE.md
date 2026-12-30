# 架構

## 總覽

```
┌─ Metalio Claw4 (ESP32-P4) ──────────────────────────────┐
│  pocket_screen  儀表板/審核/會話/設定 UI（LVGL 9.3）      │
│     ▲ 原地更新(DashHandles)   ▲ 快照首屏(NVS snap)       │
│  pocket_watcher 背景看守 ──── pocket_client HTTP ───────┼──► bridge（自架，HTTPS）
│  pocket_events  SSE doorbell ───────────────────────────┼──► /app/v2/sessions/roster/events
│  pocket_store   NVS(配對/磚/快照)                        │
│  display_sleep  熄屏休眠  pwr_key_handler 電源鍵         │
└─────────────────────────────────────────────────────────┘
```

設計原則：**裝置是薄客戶端**，所有狀態權威在 bridge；裝置端只做快取（RAM + NVS 快照）與呈現。
bridge 零改動——裝置用的就是手機 app 同一套 API。

## 專用機模式（CONFIG_POCKET_DEDICATED_MODE）

`main/Kconfig.projbuild` 定義，**default y**。效果：

- 開機直進 Pocket 儀表板，不跑 xiaozhi 雲（activation / MQTT / WebSocket 全跳過）
- `main/CMakeLists.txt` 的 `list(REMOVE_ITEM SOURCES ...)` 區塊把 **58 個檔案**排除出編譯：
  桌面 launcher、全部小 app（2048/計算機/音樂/天氣/聊天/數字人…）、7 個設定分頁（含 settings_screen 本體與 settings_common）、19 個工廠測試畫面、一個 120px 數字大字型。韌體 9.08MB → 7.49MB
- **usb_extend_screen 的來源檔不可排除**：CMakeLists 無條件把它的 `tusb_config.h` 注入 tinyusb 元件，
  而 tinyusb 連結時需要的 `tud_hid_*` 等 callback 實作就住在 `app_hid.c`/`usb_descriptors.c` 裡——
  排除這些來源檔即斷鏈（UI 入口 secondary_screen 已排除，所以功能到不了，只是陪編譯）
- 保留：pocket_*、網路/藍牙/OTA/相機（掃 QR 用）、電源鍵/熄屏/關機、WiFi 必要對話框

## Bridge API 契約

裝置對 bridge 的全部依賴如下（自架後端實作這些端點即可相容）。
認證：`Authorization: Bearer <pdev- 裝置 token>`，配對與 `/health` 免認證。
TLS：裝置用 ESP-IDF x509 cert bundle 驗證，網域要有公信憑證（Let's Encrypt 可）。

| 方法 | 路徑 | 用途 |
|---|---|---|
| POST | `/pair/claim` | 配對：`{code, device_name, platform}` → 回 token + device_id（免認證） |
| GET | `/app/v1/approvals?status=pending&limit=20` | 待審核清單 |
| GET | `/app/v1/approvals?limit=1` | token 有效性檢查（200/401） |
| POST | `/app/v1/approvals/{id}/decision` | 核准/駁回 `{"key":...}` |
| GET | `/app/v2/sessions/roster` | 會話總表 |
| GET | `/app/v2/sessions/{id}/cards?prose_limit=N&limit=80` | 對話卡片 |
| POST | `/app/v2/sessions/{id}/input` | 送文字/附件輸入 `{content, client_id}` |
| POST | `/app/v2/sessions/{id}/interrupt` | 打斷（409 = 沒有進行中回合） |
| POST | `/app/v1/uploads/raw` | 語音 WAV 上傳（raw bytes，metadata 走 `x-pocket-*` header） |
| GET | `/app/v1/usage` | 額度（`five_hour` 閒置時可為 null —— 不代表未同步） |
| GET | `/app/v2/taskboard` | 任務板 queued/running/stuck/done |
| POST | `/app/v2/read` | 已讀同步（任一裝置讀過＝到處已讀，單調冪等） |
| POST | `/app/v2/cc2/{name}` | 起新 session（404 = bridge 無 CC_SDK） |
| GET | `/health` | 健康探測（免認證，6s timeout） |
| SSE | `/app/v2/sessions/roster/events` | roster doorbell：只聽 `sessions.changed`，首包全量、後續 upserted/removed 差分 |
| SSE | `/app/v2/sessions/_/events?profile=probe&since_seq=0` | 連通性探針：3.5s 內要讀到 `: pocket-sse-probe`（抓會緩衝 SSE 的 tunnel） |

語音輸入：WAV 經 `/uploads/raw` 上傳後把回傳的 attachment JSON POST 到 input（`stt_lang=zh-Hant`，120s timeout，bridge 同步轉寫）；舊 bridge 404 時退回 base64 data URI。

## HTTP 傳輸層

`pocket_client.cc`：單一 keep-alive `esp_http_client` 連線 + FreeRTOS mutex 序列化，對端斷線重建重試一次。
為什麼：ESP32 上 TLS 握手要 1–3 秒，是「進儀表板慢」的主因，連線重用是命。
GET 15s / POST 20s timeout，buffer 2048。**所有呼叫皆阻塞，只能在 worker task 跑，絕不可在 LVGL 執行緒。**
另一條教訓：回應 body 一定要讀乾（即使錯誤路徑），否則毒化 keep-alive 連線。

## 即時性三層

1. **SSE doorbell**（`pocket_events.cc`，task `pocket_sse`）：指數退避 `min(30, 2^fail)`、fail≤5；連線收過 bytes 且活過 60s 才歸零。`KickRosterSse()` 設 atomic 旗標讓退避等待立即中斷（WiFi 回網時用）。`RosterSseHealthy()`＝task 活著且 10s 內收過 byte（keepalive 註解行也算；server 每 2s 發、client read timeout 8s 斷線重連）。
2. **15s UI 輪詢**兜底：bridge 不通時指數退避跳拍（跳 1,3,7 拍 → 最多每 8 拍一次 TLS 重試，防 RAM 耗盡）；熄屏時完全停。
3. **watcher**（`pocket_watcher.cc`，task `pocket_watch`，20s tick）：審核快取的**單一擁有者**——UI 15s 內剛抓過就跳過自己的抓取（`ApprovalsCache`/`ShareApprovals` 雙向共享）；taskboard 醒時每 3 tick（60s）、睡時每 9 tick（180s）；待審核總數**增加**或 taskboard stuck 增加 → `ChimeAndWake()`（退出熄屏 + 響鈴）。

## 儀表板渲染

- **快照首屏**：`Create()` 時若無活資料，從 NVS `pocket/snap` 載入上次快照（<100ms 上屏，標「快照 · 更新中…」），活資料到了接手。快照格式（單一 packed 字串）：
  `v1|epoch|pending|prov:w:n:i:u;...|clav:clof:5hp:5hv:7dp:7dv|cxav:cxp|tbv:q:r:s:d`
  寫入節流：內容沒變或距上次 <60s 不寫（護 flash）。**epoch 用 `%ld` 印，絕不可 `%lld`**（見 PITFALLS）。
- **原地更新**：`DashHandles` 快取所有 label 的 `lv_obj_t*`，刷新只改字與顏色；結構變了（審核卡 variant 翻轉、磚組合變更）才整頁重建。重建會閃爍、吃觸控、捲動歸零——這是產品化的核心手段。
- SSE 差分進來走 800ms 合併計時器再重建清單；熄屏時只設 `s_dash_dirty`，醒來第一個 StatusBarTick 補畫。

## NVS key 全表（namespace `pocket`）

| key | 內容 |
|---|---|
| `token` | pdev- 裝置 token（`/pair/claim` 發） |
| `device_id` | bridge 配的裝置 id |
| `host` | 配對的 bridge base URL（`kDefaultHost` 在 `pocket_store.cc:15`） |
| `tiles` | 磚 CSV，預設 `cc2,codex,hermes,openclaw`，`-`＝全不選 |
| `snap` | 儀表板快照 packed 字串 |
| `ota_url` | OTA 覆寫（預設 GitHub Releases latest） |
| `premute` | 靜音前音量（復原預設 70） |
| `theme` | 主題索引 |

另：namespace `wifi` 的 `ota_url` 是上游 xiaozhi 的版本檢查 URL（`api.tenclass.net`），與 `pocket/ota_url` 無關，別搞混。

## UI 視圖

`enum View { Dashboard, Approvals, Sessions, Detail, Settings, Bluetooth, Diag }` + 未配對畫面。
儀表板：hero 卡（狀態一句話 + 時鐘 + 齒輪/掃碼鈕）→ 審核警示卡（兩種 variant）→ 4 磚（點磚進該 provider 的會話清單）→ 系統健康卡。
狀態列每秒 tick：時鐘（SNTP 年份 ≥2025 才顯示）、電量、WiFi RSSI 燈、bridge 燈；3 分鐘無觸控降亮度到 12（熄屏時跳過此邏輯）。

## 熄屏休眠

`display_sleep.cc`：背光歸 0（不落 NVS）+ `lv_layer_top()` 全屏黑蓋吞掉所有輸入（蓋在 top layer 所以主題切換/重建都壓不掉）。
電源鍵（專用機模式）：醒→短按熄屏；睡→短按亮屏、長按**只亮屏不開電源選單**（防選單開在黑蓋下面）；醒→長按 1.5s 開重啟/關機選單。
喚醒路徑只有兩條：電源鍵、`ChimeAndWake`。

## 字型約束

UI 只有四個字型：`font_puhui_20_4` / `font_puhui_30_4`（7,415 字子集）、`font_puhui_number_50_4`（**只有 0-9 和 %**）、`font_awesome_20_4`。
新增任何中文 UI 字串前要對 cmap 驗字——子集缺字就渲染成豆腐。已知缺：艙韌緯錶⚙✕佇。
