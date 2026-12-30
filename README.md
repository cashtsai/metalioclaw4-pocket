# Metalio Claw4 · Pocket 專用機

<p align="center">
  <img src="images/product_en.jpg" alt="Metalio Claw4" width="600"/>
</p>

把 **Metalio Claw4**（ESP32-P4 AI 掌機）刷成一台專職的 **Pocket 隨身審核機**：
口袋裡的「核准信號燈 + 語音接力機」。AI coding agent（Claude Code / Codex 等）在遠端跑，
需要人核准時這台機器響鈴亮屏，你在螢幕上按一下核准、或對它講一句話接力下一步工作。

- 韌體基底：[CloudZao/MetalioClaw4](https://github.com/CloudZao/MetalioClaw4)（[xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 衍生）
- 本 repo：上述韌體的硬 fork，桌面與全部小 app 已從編譯移除，開機直進 Pocket 儀表板
- 後端：自架的 Pocket bridge（HTTP + SSE；API 契約見 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)），裝置端零後端改動即可對接

| | |
|---|---|
| SoC | ESP32-P4（雙核 RISC-V）+ ESP-Hosted SDIO WiFi 共處理器 |
| 螢幕 | 720×720 MIPI-DSI 圓角方屏，電容觸控 |
| 框架 | ESP-IDF **v5.5.4** · LVGL **9.3.0** · 32MB Flash · Hex-PSRAM 200MHz |
| 韌體體積 | ~7.2 MiB（app 分區 9 MiB，餘裕 ~1.8 MiB） |

## 功能

- **儀表板**：開機 <1s 先畫上次 NVS 快照（標「快照 · 更新中…」），活資料到了無感接手；最多 4 塊 provider 磚（cc2 / codex / hermes / openclaw / gemini / grok 任選）、審核警示卡、系統健康卡、時鐘電量狀態列
- **審核中心**：待審核數量增加 → 響鈴 + 自動亮屏；點進去一鍵核准/駁回
- **Session 詳情與接力**：看對話卡片、打斷、語音輸入（WAV 上傳 → bridge 同步轉寫，繁中）
- **即時性**：SSE roster doorbell（首包全量、後續差分）+ 15s 輪詢兜底 + WiFi 回網即刷
- **QR 配對**：儀表板齒輪旁的相機鈕隨時可掃碼重配對（支援 v2 payload 直帶 token 與多 host 優先序）
- **熄屏休眠**：電源鍵短按熄屏（SSE/watcher 照跑、輪詢暫停、休眠時 taskboard 拉長至 180s）；新審核響鈴喚醒；長按叫出重啟/關機
- **設定頁**：WiFi、藍牙音訊（外接模組，可連藍牙耳機）、亮度/主題、音量/靜音、儀表板磚選擇、系統更新（OTA）、連線診斷、解除配對
- **OTA**:預設直抓本 repo 的 GitHub Releases `latest`，任何有網路的地方都能更新

## 快速開始

前置：ESP-IDF v5.5.4（repo 自帶調校好的 `sdkconfig`，**不要** `idf.py set-target`，也不要隨意改 sdkconfig）。

```bash
git clone git@github.com:cashtsai/metalioclaw4-pocket.git
cd metalioclaw4-pocket
IDF_COMPONENT_CHECK_NEW_VERSION=0 idf.py build
idf.py -p <USB JTAG/serial 埠> flash monitor
```

⚠️ 刷機與救磚有幾條血淚規則（`otadata` 槽位、`%lld`、充電線假訊號…），動手前務必讀 [docs/BUILD.md](docs/BUILD.md) 與 [docs/PITFALLS.md](docs/PITFALLS.md)。

## 文件

| 文件 | 內容 |
|---|---|
| [docs/BUILD.md](docs/BUILD.md) | 建置、刷機偏移表、USB 救磚、序列埠監看、coredump 解碼 |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Pocket 端架構、bridge API 契約、SSE/輪詢節奏、NVS key 全表、快照格式、UI 結構 |
| [docs/RELEASE.md](docs/RELEASE.md) | 版本發佈流程、GitHub Releases OTA、LAN 開發覆寫 |
| [docs/PITFALLS.md](docs/PITFALLS.md) | 踩坑錄：兩次開機藍屏事故的完整覆盤與鐵律 |
| [HARDWARE.md](HARDWARE.md) / [HARDWARE_zh.md](HARDWARE_zh.md) | 原廠硬體文件（規格、腳位、原理圖、雙晶片架構）——複製硬體看這份 |

## 要複製一台？

1. 取得 Metalio Claw4 硬體（規格見 [HARDWARE.md](HARDWARE.md)）。
2. Clone 本 repo 建置刷機（上方快速開始；救磚方法見 BUILD.md）。
3. 自架一個實作了 [bridge API 契約](docs/ARCHITECTURE.md#bridge-api-契約) 的後端，掛在有公信 TLS 憑證的網域後面（裝置用 ESP-IDF x509 cert bundle 驗證，Let's Encrypt 即可）。
4. 把 `main/pocket/pocket_store.cc` 的 `kDefaultHost` 改成你的網域（或配對後存 NVS `pocket/host`），產生配對 QR 掃碼即用。

## 關鍵程式碼地圖

```
main/pocket/                 Pocket 核心（無 UI 依賴）
  pocket_store.{h,cc}          NVS 存取、配對資訊、儀表板快照
  pocket_client.{h,cc}         HTTP client(keep-alive 單連線 + mutex 序列化)
  pocket_events.{h,cc}         SSE roster doorbell(指數退避、KickRosterSse)
  pocket_watcher.{h,cc}        背景看守(審核快取單一擁有者、響鈴喚醒)
main/display/screen/pocket_screen/   全部 Pocket UI(儀表板/審核/會話/設定/診斷)
main/display/screen/display_sleep.{h,cc}  熄屏休眠
main/display/screen/pwr_key_handler.cc    電源鍵（專用機模式分派）
main/display/screen/power_control.{h,cc}  重啟/關機
main/Kconfig.projbuild       CONFIG_POCKET_DEDICATED_MODE(default y)
main/CMakeLists.txt          專用機模式的 58 檔編譯排除清單
partitions/v1/32m_dual.csv   分區表（otadata 0x10E000、ota_0 0x200000、coredump 0x1F96000）
```

## 版本

Releases 見 [GitHub Releases](https://github.com/cashtsai/metalioclaw4-pocket/releases)。裝置上的「系統更新」永遠抓 `latest`。

| 版本 | 重點 |
|---|---|
| v1.1.2 | 修復 v1.1.0/v1.1.1 開機藍屏（newlib-nano `%lld` + 快照寫入鎖競態），目前 latest |
| v1.1.0 | 儀表板產品化：首屏快照、原地更新、統一輪詢（含致命 bug，勿刷） |
| v1.0.0 | 純 Pocket 機首版：桌面/小 app 編譯移除、OTA 走 GitHub Releases |

## 授權與出處

硬體與韌體基底版權歸原廠（CloudZao/MetalioClaw4）與 xiaozhi-esp32 專案；本 repo 的 Pocket 改造部分沿用上游授權。原廠出貨韌體請向原廠取得。
