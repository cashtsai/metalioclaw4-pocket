#include "pocket_client.h"

#include <memory>

#include "cJSON.h"
#include "esp_log.h"
#include "mbedtls/base64.h"

#include "board.h"

namespace pocket {

namespace {

constexpr const char* TAG = "PocketClient";

// 一次性碼字元集是 base64url(A-Za-z0-9_-),不需 JSON 跳脫;這裡仍擋掉
// 引號反斜線,免得手滑貼進奇怪字元時組出壞 JSON。
std::string Sanitize(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
            continue;
        }
        out.push_back(c);
    }
    return out;
}

// 完整 JSON 字串跳脫(自由輸入的 content 用)。
std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        unsigned char u = static_cast<unsigned char>(c);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (u < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", u);
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

// 共用:帶 Bearer 的 GET,回 (status, body)。
int AuthedGet(const std::string& token, const std::string& url, std::string* body) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return -1;
    auto http = network->CreateHttp(0);
    if (http == nullptr) return -1;
    http->SetTimeout(12000);
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    if (!http->Open("GET", url)) return -1;
    int status = http->GetStatusCode();
    if (body != nullptr) *body = http->ReadAll();
    http->Close();
    return status;
}

// 共用:帶 Bearer 的 POST JSON,回 (status, resp)。
int AuthedPostJson(const std::string& token, const std::string& url,
                   std::string body, std::string* resp) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return -1;
    auto http = network->CreateHttp(0);
    if (http == nullptr) return -1;
    http->SetTimeout(15000);
    http->SetContent(std::move(body));
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    if (!http->Open("POST", url)) return -1;
    int status = http->GetStatusCode();
    if (resp != nullptr) *resp = http->ReadAll();
    http->Close();
    return status;
}

std::string JsonDetail(const std::string& resp, int status) {
    std::string err;
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root != nullptr) {
        cJSON* detail = cJSON_GetObjectItem(root, "detail");
        if (cJSON_IsString(detail)) err = detail->valuestring;
        cJSON_Delete(root);
    }
    if (err.empty()) err = "HTTP " + std::to_string(status);
    return err;
}

}  // namespace

ClaimResult ClaimCode(const std::string& base, const std::string& code) {
    ClaimResult r;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        r.status = -1;
        r.error = "no network";
        return r;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        r.status = -1;
        r.error = "create http failed";
        return r;
    }

    std::string body = "{\"code\":\"" + Sanitize(code) +
                       "\",\"device_name\":\"Claw4\",\"platform\":\"claw4\"}";
    http->SetTimeout(15000);
    http->SetContent(std::move(body));
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");

    const std::string url = base + "/pair/claim";
    ESP_LOGI(TAG, "POST %s", url.c_str());
    if (!http->Open("POST", url)) {
        r.status = -1;
        r.error = "連不上 " + base;
        return r;
    }
    r.status = http->GetStatusCode();
    const std::string resp = http->ReadAll();
    http->Close();
    ESP_LOGI(TAG, "claim status=%d body=%.200s", r.status, resp.c_str());

    cJSON* root = cJSON_Parse(resp.c_str());
    if (r.status == 200 && root != nullptr) {
        cJSON* token = cJSON_GetObjectItem(root, "token");
        cJSON* device_id = cJSON_GetObjectItem(root, "device_id");
        if (cJSON_IsString(token) && token->valuestring[0] != '\0') {
            r.ok = true;
            r.token = token->valuestring;
            if (cJSON_IsString(device_id)) {
                r.device_id = device_id->valuestring;
            }
        } else {
            r.error = "回應缺 token";
        }
    } else {
        // bridge 的錯誤格式:{"detail": "..."},拿人話給 UI。
        if (root != nullptr) {
            cJSON* detail = cJSON_GetObjectItem(root, "detail");
            if (cJSON_IsString(detail)) {
                r.error = detail->valuestring;
            }
        }
        if (r.error.empty()) {
            r.error = "HTTP " + std::to_string(r.status);
        }
    }
    if (root != nullptr) {
        cJSON_Delete(root);
    }
    return r;
}

ApprovalList ListPendingApprovals(const std::string& base, const std::string& token) {
    ApprovalList out;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        out.status = -1;
        out.error = "no network";
        return out;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        out.status = -1;
        out.error = "create http failed";
        return out;
    }
    http->SetTimeout(12000);
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    const std::string url = base + "/app/v1/approvals?status=pending&limit=20";
    if (!http->Open("GET", url)) {
        out.status = -1;
        out.error = "連不上 " + base;
        return out;
    }
    out.status = http->GetStatusCode();
    const std::string resp = http->ReadAll();
    http->Close();
    if (out.status != 200) {
        out.error = "HTTP " + std::to_string(out.status);
        return out;
    }
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) {
        out.error = "bad json";
        return out;
    }
    cJSON* total = cJSON_GetObjectItem(root, "total");
    if (cJSON_IsNumber(total)) out.total = total->valueint;
    cJSON* arr = cJSON_GetObjectItem(root, "approvals");
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) continue;
        Approval a;
        auto gets = [&](const char* k) -> std::string {
            cJSON* v = cJSON_GetObjectItem(item, k);
            return cJSON_IsString(v) ? v->valuestring : "";
        };
        a.id = gets("id");
        a.title = gets("title");
        a.detail = gets("detail");
        a.risk = gets("risk");
        a.provider = gets("provider");
        a.kind = gets("kind");
        cJSON* opts = cJSON_GetObjectItem(item, "options");
        cJSON* o = nullptr;
        cJSON_ArrayForEach(o, opts) {
            if (!cJSON_IsObject(o)) continue;
            ApprovalOption opt;
            cJSON* key = cJSON_GetObjectItem(o, "key");
            cJSON* label = cJSON_GetObjectItem(o, "label");
            cJSON* style = cJSON_GetObjectItem(o, "style");
            if (cJSON_IsString(key)) opt.key = key->valuestring;
            if (cJSON_IsString(label)) opt.label = label->valuestring;
            if (cJSON_IsString(style)) opt.style = style->valuestring;
            if (!opt.key.empty()) a.options.push_back(std::move(opt));
        }
        if (!a.id.empty()) out.items.push_back(std::move(a));
    }
    cJSON_Delete(root);
    out.ok = true;
    return out;
}

int DecideApproval(const std::string& base, const std::string& token,
                   const std::string& id, const std::string& key,
                   std::string* err) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        if (err) *err = "no network";
        return -1;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        if (err) *err = "create http failed";
        return -1;
    }
    std::string body = "{\"key\":\"" + Sanitize(key) + "\"}";
    http->SetTimeout(12000);
    http->SetContent(std::move(body));
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    const std::string url = base + "/app/v1/approvals/" + id + "/decision";
    ESP_LOGI(TAG, "POST %s key=%s", url.c_str(), key.c_str());
    if (!http->Open("POST", url)) {
        if (err) *err = "連不上 " + base;
        return -1;
    }
    int status = http->GetStatusCode();
    const std::string resp = http->ReadAll();
    http->Close();
    ESP_LOGI(TAG, "decision status=%d body=%.120s", status, resp.c_str());
    if (status != 200 && err) {
        cJSON* root = cJSON_Parse(resp.c_str());
        if (root != nullptr) {
            cJSON* detail = cJSON_GetObjectItem(root, "detail");
            if (cJSON_IsString(detail)) *err = detail->valuestring;
            cJSON_Delete(root);
        }
        if (err->empty()) *err = "HTTP " + std::to_string(status);
    }
    return status;
}

SessionList ListSessions(const std::string& base, const std::string& token) {
    SessionList out;
    std::string resp;
    out.status = AuthedGet(token, base + "/app/v2/sessions/roster", &resp);
    if (out.status != 200) {
        out.error = out.status < 0 ? ("連不上 " + base) : ("HTTP " + std::to_string(out.status));
        return out;
    }
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) {
        out.error = "bad json";
        return out;
    }
    cJSON* arr = cJSON_GetObjectItem(root, "sessions");
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) continue;
        SessionInfo s;
        auto gets = [&](const char* k) -> std::string {
            cJSON* v = cJSON_GetObjectItem(item, k);
            return cJSON_IsString(v) ? v->valuestring : "";
        };
        s.id = gets("id");
        s.provider = gets("provider");
        s.title = gets("title");
        s.activity = gets("activity");
        s.summary = gets("last_turn_summary");
        if (!s.id.empty()) out.items.push_back(std::move(s));
    }
    cJSON_Delete(root);
    out.ok = true;
    return out;
}

CardsResult GetCards(const std::string& base, const std::string& token,
                     const std::string& session_id, int tail_count) {
    CardsResult out;
    std::string resp;
    std::string url = base + "/app/v2/sessions/" + session_id +
                      "/cards?offset=-" + std::to_string(tail_count) +
                      "&limit=" + std::to_string(tail_count);
    out.status = AuthedGet(token, url, &resp);
    if (out.status != 200) {
        out.error = out.status < 0 ? ("連不上 " + base) : JsonDetail(resp, out.status);
        return out;
    }
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) {
        out.error = "bad json";
        return out;
    }
    cJSON* status = cJSON_GetObjectItem(root, "status");
    if (cJSON_IsObject(status)) {
        cJSON* phase = cJSON_GetObjectItem(status, "phase");
        cJSON* label = cJSON_GetObjectItem(status, "label");
        if (cJSON_IsString(phase)) out.phase = phase->valuestring;
        if (cJSON_IsString(label)) out.label = label->valuestring;
    }
    cJSON* arr = cJSON_GetObjectItem(root, "cards");
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) continue;
        CardInfo c;
        cJSON* role = cJSON_GetObjectItem(item, "role");
        cJSON* kind = cJSON_GetObjectItem(item, "kind");
        if (cJSON_IsString(role)) c.role = role->valuestring;
        if (cJSON_IsString(kind)) c.kind = kind->valuestring;
        cJSON* body = cJSON_GetObjectItem(item, "body");
        if (cJSON_IsObject(body)) {
            cJSON* fb = cJSON_GetObjectItem(body, "fallback_text");
            if (cJSON_IsString(fb)) c.text = fb->valuestring;
            if (c.text.empty()) {
                cJSON* tx = cJSON_GetObjectItem(body, "text");
                if (cJSON_IsString(tx)) c.text = tx->valuestring;
            }
        }
        if (!c.text.empty()) out.cards.push_back(std::move(c));
    }
    cJSON_Delete(root);
    out.ok = true;
    return out;
}

int SendInput(const std::string& base, const std::string& token,
              const std::string& session_id, const std::string& content,
              bool* queued, std::string* err) {
    char cid[32];
    snprintf(cid, sizeof(cid), "claw4-%08lx", (unsigned long)(esp_log_timestamp()));
    std::string body = "{\"content\":\"" + JsonEscape(content) +
                       "\",\"client_id\":\"" + cid + "\"}";
    std::string resp;
    int status = AuthedPostJson(token, base + "/app/v2/sessions/" + session_id + "/input",
                                std::move(body), &resp);
    ESP_LOGI(TAG, "input %s -> %d", session_id.c_str(), status);
    if (status == 200) {
        if (queued != nullptr) {
            *queued = false;
            cJSON* root = cJSON_Parse(resp.c_str());
            if (root != nullptr) {
                cJSON* q = cJSON_GetObjectItem(root, "queued");
                *queued = cJSON_IsTrue(q);
                cJSON_Delete(root);
            }
        }
    } else if (err != nullptr) {
        *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
    }
    return status;
}

int InterruptSession(const std::string& base, const std::string& token,
                     const std::string& session_id, std::string* err) {
    std::string resp;
    int status = AuthedPostJson(token, base + "/app/v2/sessions/" + session_id + "/interrupt",
                                "{}", &resp);
    ESP_LOGI(TAG, "interrupt %s -> %d", session_id.c_str(), status);
    if (status != 200 && err != nullptr) {
        *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
    }
    return status;
}

int SendVoiceInput(const std::string& base, const std::string& token,
                   const std::string& session_id, const uint8_t* wav,
                   size_t wav_len, bool* queued, std::string* err,
                   std::string* transcript) {
    // base64(mbedtls)→ data URI。大塊配置走 malloc(此板大配置落 PSRAM)。
    size_t b64_need = 0;
    mbedtls_base64_encode(nullptr, 0, &b64_need, wav, wav_len);
    std::string body;
    body.reserve(b64_need + wav_len / 256 + 512);
    body = "{\"content\":\"\",\"stt_lang\":\"zh-Hant\",\"client_id\":\"claw4v-";
    char cid[16];
    snprintf(cid, sizeof(cid), "%08lx", (unsigned long)esp_log_timestamp());
    body += cid;
    body += "\",\"attachments\":[{\"kind\":\"audio\",\"filename\":\"voice.wav\","
            "\"mime\":\"audio/wav\",\"data\":\"data:audio/wav;base64,";
    {
        std::string b64(b64_need, '\0');
        size_t olen = 0;
        int rc = mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&b64[0]),
                                       b64.size(), &olen, wav, wav_len);
        if (rc != 0) {
            if (err) *err = "base64 失敗";
            return -1;
        }
        b64.resize(olen);
        body += b64;
    }
    body += "\"}]}";

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        if (err) *err = "no network";
        return -1;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        if (err) *err = "create http failed";
        return -1;
    }
    // 轉寫在 bridge 端同步完成才回 ack(iOS 給 180 秒,我們給 120)。
    http->SetTimeout(120000);
    http->SetContent(std::move(body));
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    const std::string url = base + "/app/v2/sessions/" + session_id + "/input";
    ESP_LOGI(TAG, "voice input %s (%u B wav)", session_id.c_str(),
             static_cast<unsigned>(wav_len));
    if (!http->Open("POST", url)) {
        if (err) *err = "連不上 " + base;
        return -1;
    }
    int status = http->GetStatusCode();
    const std::string resp = http->ReadAll();
    http->Close();
    ESP_LOGI(TAG, "voice input -> %d body=%.160s", status, resp.c_str());
    if (status == 200) {
        cJSON* root = cJSON_Parse(resp.c_str());
        if (root != nullptr) {
            if (queued != nullptr) {
                *queued = cJSON_IsTrue(cJSON_GetObjectItem(root, "queued"));
            }
            if (transcript != nullptr) {
                cJSON* content = cJSON_GetObjectItem(root, "content");
                if (cJSON_IsString(content)) *transcript = content->valuestring;
            }
            cJSON_Delete(root);
        }
    } else if (err != nullptr) {
        *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
    }
    return status;
}

int AuthCheck(const std::string& base, const std::string& token) {
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return -1;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        return -1;
    }
    http->SetTimeout(10000);
    http->SetHeader("Authorization", ("Bearer " + token).c_str());
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    const std::string url = base + "/app/v1/approvals?limit=1";
    if (!http->Open("GET", url)) {
        return -1;
    }
    int status = http->GetStatusCode();
    http->ReadAll();
    http->Close();
    ESP_LOGI(TAG, "auth check %s -> %d", base.c_str(), status);
    return status;
}

}  // namespace pocket
