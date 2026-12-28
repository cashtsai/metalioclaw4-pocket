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
