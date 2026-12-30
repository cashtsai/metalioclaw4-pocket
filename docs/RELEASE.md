# 發佈與 OTA

## OTA 流程（裝置端）

設定頁「系統更新」→ `OtaWorkerTask` 讀 NVS `pocket/ota_url`，預設：

```
https://github.com/cashtsai/metalioclaw4-pocket/releases/latest/download/xiaozhi.bin
```

- GitHub 這個 URL 會 302 兩跳到 `release-assets.githubusercontent.com`；`main/ota.cc` 的 `Ota::Upgrade`
  手動跟隨 301/302/303/307/308（讀 `Location` header、關閉重建 client，最多 5 跳）
- OTA 前會先停掉 UI 輪詢（OTA 需要大 buffer + TLS，疊加刷新 task 會耗盡 heap）；失敗 10s 後恢復輪詢
- OTA 寫入另一個槽（ota_0 ⟷ ota_1）並切換 otadata——所以 **OTA 過的機器用 USB 刷 0x200000 不會生效**，
  要連 `ota_data_initial.bin`（0x10E000）一起刷，見 [BUILD.md](BUILD.md)

開發期可把 `pocket/ota_url` 覆寫成 LAN 位址（例如區網 python http server），不用每次都過 GitHub。

## 發佈一個新版本

1. 改版號：`idf.py build` 用的版本來自專案（`esp_app_get_description()->version` 顯示在設定頁「關於」）。
2. 完整建置並**上機驗證**（序列埠看 ≥120s：0 panic、SSE 連上、heap 平穩）。沒上機驗證過的建置絕不發佈
   ——v1.1.0 的教訓：發佈前要做對抗式審查，使用者可能在你驗完之前就按了更新。
3. 提交、打 tag、推送：

```bash
git tag vX.Y.Z && git push pocket pocket-client --tags
```

4. 建 GitHub Release 並附上 `xiaozhi.bin`（資產檔名必須就叫 `xiaozhi.bin`，OTA URL 寫死這個名字）。
   用 `gh` CLI：

```bash
gh release create vX.Y.Z --repo cashtsai/metalioclaw4-pocket --target pocket-client \
  --title "vX.Y.Z 標題" --notes "變更說明" build/xiaozhi.bin
```

5. 確認 `releases/latest` 指向新版（GitHub 以發佈時間最新的非 prerelease 為 latest）。發佈即生效——
   全世界的裝置下一次按「系統更新」抓到的就是它。

壞版救濟：發現新版有致命問題，立刻把前一個好版本重新標為 latest（或刪掉壞 release），再出修復版。

## 分支與遠端

- 本 repo（`pocket` 遠端）：`git@github.com:cashtsai/metalioclaw4-pocket.git`，預設分支 **pocket-client**
- `origin` 指向上游 CloudZao/MetalioClaw4（僅拉取參考，不推送）
- `.gitignore`：`build/`、`managed_components/`、`.env`、`releases/`、全域 `*.bin`（少數例外）都不入庫
