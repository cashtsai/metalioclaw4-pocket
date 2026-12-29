#pragma once

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Pocket 配對資料(NVS namespace "pocket")。
// token = bridge /pair/claim 發的 pdev- 裝置 token;host = 配對成功那台的
// base URL。候選清單順序沿用 app:先存檔的 host,再內建 funnel。
// ---------------------------------------------------------------------------
namespace pocket {

struct PairingInfo {
    std::string token;
    std::string device_id;
    std::string host;  // e.g. https://bridge.tsai.cash
};

bool IsPaired();
PairingInfo Load();
void Save(const PairingInfo& info);
void Clear();

// 配對時要嘗試的 base URL 清單(優先序)。已配對時第一項是存檔 host。
std::vector<std::string> CandidateHosts();

// 儀表板磚(有序,最多 4;NVS pocket/tiles,CSV)。預設 cc2,codex,hermes,openclaw。
std::vector<std::string> TileProviders();
void SetTileProviders(const std::vector<std::string>& provs);

// ---------------------------------------------------------------------------
// 儀表板快照:開機先畫上次已知狀態,活資料到了再覆蓋(產品化首屏)。
// SaveSnapshot 內部節流(60s + 內容變更才落 NVS,顧 flash 壽命)。
// ---------------------------------------------------------------------------
struct DashSnapshot {
    bool valid = false;
    int64_t epoch = 0;        // 寫入時的 unix 秒(牆鐘;SNTP 前讀到的可能無效)
    int pending_total = -1;
    struct Prov {
        std::string prov;
        int working = 0, needs = 0, idle = 0;
        bool unread = false;
    };
    std::vector<Prov> provs;  // 依磚序,≤4
    bool cl_avail = false, cl_official = false, cl_5h = false, cl_7d = false;
    int cl_5h_pct = 0, cl_7d_pct = 0;
    bool cx_avail = false;
    int cx_pct = 0;
    bool tb_valid = false;
    int tb_q = 0, tb_r = 0, tb_s = 0, tb_d = 0;
};

DashSnapshot LoadSnapshot();
void SaveSnapshot(const DashSnapshot& s);

}  // namespace pocket
