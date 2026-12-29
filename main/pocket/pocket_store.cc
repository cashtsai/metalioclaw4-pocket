#include "pocket_store.h"

#include <cstdio>
#include <cstring>
#include <mutex>

#include "esp_timer.h"
#include "settings.h"

namespace pocket {

namespace {
// 機主自己的 funnel(公網 HTTPS,Let's Encrypt,cert bundle 直接信任)。
// QR 掃碼(slice 2)落地後,hosts 會改由 QR 的 hosts= 清單覆蓋。
constexpr const char* kDefaultHost = "https://bridge.tsai.cash";

// RAM 快取:Load()/IsPaired()/TileProviders() 被每次重繪與每個 worker 叫,
// NVS 讀是 flash 行程,快取掉。Save/Clear/SetTileProviders 時同步更新。
std::mutex s_mtx;
bool s_pair_cached = false;
PairingInfo s_pair_cache;
bool s_tiles_cached = false;
std::vector<std::string> s_tiles_cache;
}  // namespace

bool IsPaired() {
    return !Load().token.empty();
}

PairingInfo Load() {
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_pair_cached) return s_pair_cache;
    }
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
    std::lock_guard<std::mutex> lk(s_mtx);
    s_pair_cache = info;
    s_pair_cached = true;
    return info;
}

void Save(const PairingInfo& info) {
    Settings s("pocket", true);
    s.SetString("token", info.token);
    s.SetString("device_id", info.device_id);
    s.SetString("host", info.host);
    std::lock_guard<std::mutex> lk(s_mtx);
    s_pair_cache = info;
    s_pair_cached = true;
}

void Clear() {
    Settings s("pocket", true);
    s.EraseAll();
    std::lock_guard<std::mutex> lk(s_mtx);
    s_pair_cache = PairingInfo{};
    s_pair_cached = true;  // 快取「未配對」也成立
    s_tiles_cache.clear();
    s_tiles_cached = false;
}

std::vector<std::string> TileProviders() {
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_tiles_cached) return s_tiles_cache;
    }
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
    std::lock_guard<std::mutex> lk(s_mtx);
    s_tiles_cache = out;
    s_tiles_cached = true;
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
    std::lock_guard<std::mutex> lk(s_mtx);
    s_tiles_cached = false;  // 下次 TileProviders() 重新解析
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

// ---------------------------------------------------------------------------
// 儀表板快照(NVS pocket/snap,緊湊 CSV 一條字串)
// 格式 v1: v1|epoch|pending|prov:w:n:i:u;...|clav:clof:5hp:5hv:7dp:7dv|cxav:cxp|tbv:q:r:s:d
// ---------------------------------------------------------------------------
DashSnapshot LoadSnapshot() {
    DashSnapshot out;
    Settings s("pocket");
    std::string v = s.GetString("snap");
    if (v.empty()) return out;
    // 手拆:欄位用 | 分段
    std::vector<std::string> seg;
    size_t pos = 0;
    while (pos <= v.size()) {
        size_t bar = v.find('|', pos);
        seg.push_back(v.substr(pos, bar == std::string::npos ? std::string::npos
                                                             : bar - pos));
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    if (seg.size() < 7 || seg[0] != "v1") return out;
    out.epoch = atoll(seg[1].c_str());
    out.pending_total = atoi(seg[2].c_str());
    // provs
    const std::string& ps = seg[3];
    size_t p = 0;
    while (p < ps.size() && out.provs.size() < 4) {
        size_t semi = ps.find(';', p);
        std::string item = ps.substr(p, semi == std::string::npos
                                            ? std::string::npos : semi - p);
        DashSnapshot::Prov pr;
        int w = 0, n = 0, i = 0, u = 0;
        char name[16] = {0};
        if (sscanf(item.c_str(), "%15[^:]:%d:%d:%d:%d", name, &w, &n, &i, &u) == 5) {
            pr.prov = name; pr.working = w; pr.needs = n; pr.idle = i; pr.unread = u != 0;
            out.provs.push_back(std::move(pr));
        }
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
    int clav=0, clof=0, h5p=0, h5v=0, d7p=0, d7v=0;
    if (sscanf(seg[4].c_str(), "%d:%d:%d:%d:%d:%d", &clav,&clof,&h5p,&h5v,&d7p,&d7v) == 6) {
        out.cl_avail = clav; out.cl_official = clof;
        out.cl_5h = h5p; out.cl_5h_pct = h5v;
        out.cl_7d = d7p; out.cl_7d_pct = d7v;
    }
    int cxav=0, cxp=0;
    if (sscanf(seg[5].c_str(), "%d:%d", &cxav, &cxp) == 2) {
        out.cx_avail = cxav; out.cx_pct = cxp;
    }
    int tbv=0,q=0,r=0,st=0,d=0;
    if (sscanf(seg[6].c_str(), "%d:%d:%d:%d:%d", &tbv,&q,&r,&st,&d) == 5) {
        out.tb_valid = tbv; out.tb_q=q; out.tb_r=r; out.tb_s=st; out.tb_d=d;
    }
    out.valid = true;
    return out;
}

void SaveSnapshot(const DashSnapshot& snap) {
    char buf[320];
    std::string provs;
    int n = 0;
    for (const auto& p : snap.provs) {
        if (++n > 4) break;
        char pb[48];
        snprintf(pb, sizeof(pb), "%s%s:%d:%d:%d:%d", provs.empty() ? "" : ";",
                 p.prov.c_str(), p.working, p.needs, p.idle, p.unread ? 1 : 0);
        provs += pb;
    }
    // 注意:newlib-nano printf(CONFIG_LIBC_NEWLIB_NANO_FORMAT)不支援
    // %lld!參數會錯位,後面的 %s 直接拿到垃圾指標 → Load fault 開機循環
    // (v1.1.0/v1.1.1 災情根因)。epoch 到 2038 前都在 32 位內,用 %ld。
    snprintf(buf, sizeof(buf), "v1|%ld|%d|%s|%d:%d:%d:%d:%d:%d|%d:%d|%d:%d:%d:%d:%d",
             (long)snap.epoch, snap.pending_total, provs.c_str(),
             snap.cl_avail?1:0, snap.cl_official?1:0, snap.cl_5h?1:0, snap.cl_5h_pct,
             snap.cl_7d?1:0, snap.cl_7d_pct,
             snap.cx_avail?1:0, snap.cx_pct,
             snap.tb_valid?1:0, snap.tb_q, snap.tb_r, snap.tb_s, snap.tb_d);
    // 節流:60 秒內或內容沒變就不落 NVS(flash 壽命)
    static std::string s_last_written;
    static int64_t s_last_us = 0;
    std::lock_guard<std::mutex> lk(s_mtx);
    if (buf == s_last_written) return;
    int64_t now = esp_timer_get_time();
    if (now - s_last_us < 60LL * 1000 * 1000 && !s_last_written.empty()) return;
    Settings s("pocket", true);
    s.SetString("snap", buf);
    s_last_written = buf;
    s_last_us = now;
}

}  // namespace pocket
