#include "pocket_store.h"

#include "settings.h"

namespace pocket {

namespace {
// 機主自己的 funnel(公網 HTTPS,Let's Encrypt,cert bundle 直接信任)。
// QR 掃碼(slice 2)落地後,hosts 會改由 QR 的 hosts= 清單覆蓋。
constexpr const char* kDefaultHost = "https://bridge.tsai.cash";
}  // namespace

bool IsPaired() {
    Settings s("pocket");
    return !s.GetString("token").empty();
}

PairingInfo Load() {
    Settings s("pocket");
    PairingInfo info;
    info.token = s.GetString("token");
    info.device_id = s.GetString("device_id");
    info.host = s.GetString("host");
    // ticket #98 去個人化:connect.pocketone.app 已從 tunnel 下線,
    // 舊配對一次性遷移到個人網域(同一台橋,token 不變)。
    if (info.host.find("connect.pocketone.app") != std::string::npos) {
        info.host = kDefaultHost;
        Settings w("pocket", true);
        w.SetString("host", info.host);
    }
    return info;
}

void Save(const PairingInfo& info) {
    Settings s("pocket", true);
    s.SetString("token", info.token);
    s.SetString("device_id", info.device_id);
    s.SetString("host", info.host);
}

void Clear() {
    Settings s("pocket", true);
    s.EraseAll();
}

std::vector<std::string> TileProviders() {
    Settings s("pocket");
    std::string csv = s.GetString("tiles");
    if (csv.empty()) csv = "cc2,codex,hermes,openclaw";  // 預設
    std::vector<std::string> out;
    if (csv == "-") return out;  // 全不選的哨兵值
    size_t pos = 0;
    while (pos <= csv.size() && out.size() < 4) {
        size_t comma = csv.find(',', pos);
        std::string item = csv.substr(pos, comma == std::string::npos
                                               ? std::string::npos
                                               : comma - pos);
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return out;
}

void SetTileProviders(const std::vector<std::string>& provs) {
    std::string csv;
    size_t n = 0;
    for (const auto& p : provs) {
        if (p.empty()) continue;
        if (++n > 4) break;
        if (!csv.empty()) csv += ",";
        csv += p;
    }
    if (csv.empty()) csv = "-";  // 與「未設定(用預設)」區隔
    Settings s("pocket", true);
    s.SetString("tiles", csv);
}

std::vector<std::string> CandidateHosts() {
    std::vector<std::string> hosts;
    Settings s("pocket");
    std::string saved = s.GetString("host");
    if (!saved.empty()) {
        hosts.push_back(saved);
    }
    if (saved != kDefaultHost) {
        hosts.push_back(kDefaultHost);
    }
    return hosts;
}

}  // namespace pocket
