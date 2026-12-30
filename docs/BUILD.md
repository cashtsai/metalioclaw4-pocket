# 建置與刷機

## 環境

- **ESP-IDF v5.5.4**（安裝於 `~/esp/esp-idf`，`. ~/esp/esp-idf/export.sh` 進環境）
- Target 是 ESP32-P4，但 repo 自帶調校好的 `sdkconfig` —— clone 後**直接 build，不要跑 `idf.py set-target`**（會重生 sdkconfig、毀掉 MIPI-DSI / ESP-Hosted / PSRAM 的全部調校）
- 不要隨意編輯 `sdkconfig`；客製走 `sdkconfig.defaults` 或板級 `config.json` 的 `sdkconfig_append`

## 建置

```bash
IDF_COMPONENT_CHECK_NEW_VERSION=0 idf.py build
```

鐵律：

- 一定帶 `IDF_COMPONENT_CHECK_NEW_VERSION=0`（否則 component manager 連網查版本，慢且可能改依賴）
- **絕不**跑 `idf.py update-dependencies`（managed_components 版本漂移 = 無法重現的建置）
- 在腳本裡接管道時注意 exit code 會被管道吃掉：`idf.py build; echo "BUILD_EXIT=$?"` 另起一行拿
- macOS 沒有 `timeout` 指令

產物：`build/xiaozhi.bin`（~7.2 MiB；app 分區 9 MiB，注意餘裕）。

## 刷機偏移表（32MB Flash，`--flash_mode dio --flash_freq 40m --flash_size 32MB`）

| 偏移 | 檔案 | 說明 |
|---|---|---|
| `0x2000` | `build/bootloader/bootloader.bin` | |
| `0x9000` | `build/partition_table/partition-table.bin` | 分區表在 **0x9000** 不是 0x8000 |
| `0x10E000` | `build/ota_data_initial.bin` | **otadata —— 救磚必刷，見下** |
| `0x111000` | `build/srmodels/srmodels.bin` | 語音模型 |
| `0x200000` | `build/xiaozhi.bin` | app（= ota_0 起點） |
| `0x1400000` | `build/mmap_build/xingzhi-assets/resources/resources.bin` | 資源 |
| `0x1800000` | `build/factory_test.bin` | |

完整清單以 `build/flash_args` / `build/flasher_args.json` 為準。日常更新只需 `idf.py -p <port> app-flash`（或走 OTA）。

分區表全貌（`partitions/v1/32m_dual.csv`）：nvsfactory 0xA000、nvs 0x3C000、**otadata 0x10E000**、phy 0x110000、model 0x111000、**ota_0 0x200000 (9M)**、**ota_1 0xB00000 (9M)**、resources 0x1400000、factory_test 0x1800000、emote 0x1896000、system 0x1C96000、storage 0x1D96000、**coredump 0x1F96000 (64K)**。

## USB 救磚（開機迴圈／刷壞時）

接 USB 進機身口（**不是 dock**）。先確認線是資料線：

```bash
ioreg -p IOUSB -l | grep -i "USB JTAG"
```

什麼都看不到＝充電線或壞埠，換線換埠，**別浪費時間在軟體端找原因**。

救磚最小集合（app + otadata）：

```bash
esptool --chip esp32p4 -p <port> write_flash 0x10e000 build/ota_data_initial.bin 0x200000 build/xiaozhi.bin
```

**為什麼 otadata 必刷**：這是雙 OTA 槽（ota_0/ota_1）。裝置做過一次 OTA 後就開在 ota_1（0xB00000），
這時只刷 `0x200000`（ota_0）**完全沒效果**，機器繼續跑壞韌體——症狀是 panic 的 ELF SHA 跟你剛建置的不一致。
刷 `ota_data_initial.bin` 把開機槽重設回 ota_0，你刷的 app 才會被執行。

## 序列埠監看與驗證

```bash
idf.py -p <port> monitor      # Ctrl+] 離開
```

一次穩定的開機驗證至少看 120 秒：0 panic、0 reset、SSE 連上（log 可見 roster 事件）、heap 平穩。

## Coredump 解碼（panic 事後分析）

panic 會寫入 0x1F96000 的 64K coredump 分區。離線解碼（自動偵測常失敗，因為分區表在 0x9000）：

```bash
esptool --chip esp32p4 -p <port> read_flash 0x1f96000 65536 core.bin
espcoredump.py info_corefile --core core.bin --core-format raw build/xiaozhi.elf
```

注意 `espcoredump.py` 的 `--port` 要放在子命令**前面**。解碼結果會給出崩潰 task 名與呼叫棧——v1.1.x 藍屏就是靠它定位到 `pocket_refresh` task 死在 nano-printf（見 [PITFALLS.md](PITFALLS.md)）。
