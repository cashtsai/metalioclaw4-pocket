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

}  // namespace pocket
