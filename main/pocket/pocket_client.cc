#include "pocket_client.h"

#include <memory>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "mbedtls/base64.h"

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

// 統一傳輸層:IDF 原生 esp_http_client(逾時可靠、x509 bundle)。
// 78__esp-ml307 的手刻 client 在大回應/逾時路徑上會永久卡死,全面棄用。
int DoRequest(esp_http_client_method_t method, const std::string& url,
              const std::string& token, const std::string* body,
              std::string* resp, int timeout_ms) {
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = timeout_ms;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 2048;
    cfg.disable_auto_redirect = false;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == nullptr) return -1;
    esp_http_client_set_method(h, method);
    std::string bearer = "Bearer " + token;
    if (!token.empty()) esp_http_client_set_header(h, "Authorization", bearer.c_str());
    esp_http_client_set_header(h, "Accept", "application/json");
    if (body != nullptr) {
        esp_http_client_set_header(h, "Content-Type", "application/json");
    }
    int status = -1;
    esp_err_t err = esp_http_client_open(h, body ? body->size() : 0);
    if (err == ESP_OK) {
        bool write_ok = true;
        if (body != nullptr && !body->empty()) {
            size_t off = 0;
            while (off < body->size()) {
                int n = esp_http_client_write(h, body->data() + off,
                                              body->size() - off);
                if (n <= 0) { write_ok = false; break; }
                off += static_cast<size_t>(n);
            }
        }
        if (write_ok && esp_http_client_fetch_headers(h) >= 0) {
            status = esp_http_client_get_status_code(h);
            if (resp != nullptr) {
                char chunk[1024];
                int n;
                while ((n = esp_http_client_read(h, chunk, sizeof(chunk))) > 0) {
                    resp->append(chunk, static_cast<size_t>(n));
                }
            }
        }
    } else {
        ESP_LOGW(TAG, "http open failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(h);
    return status;
}

int AuthedGet(const std::string& token, const std::string& url, std::string* body) {
    return DoRequest(HTTP_METHOD_GET, url, token, nullptr, body, 15000);
}

int AuthedPostJson(const std::string& token, const std::string& url,
                   std::string body, std::string* resp) {
    return DoRequest(HTTP_METHOD_POST, url, token, &body, resp, 20000);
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
    std::string body = "{\"code\":\"" + Sanitize(code) +
                       "\",\"device_name\":\"Claw4\",\"platform\":\"claw4\"}";
    std::string resp;
    const std::string url = base + "/pair/claim";
    ESP_LOGI(TAG, "POST %s", url.c_str());
    r.status = DoRequest(HTTP_METHOD_POST, url, "", &body, &resp, 15000);
    if (r.status < 0) {
        r.error = "連不上 " + base;
        return r;
    }
    ESP_LOGI(TAG, "claim status=%d body=%.200s", r.status, resp.c_str());
    cJSON* root = cJSON_Parse(resp.c_str());
    if (r.status == 200 && root != nullptr) {
        cJSON* token = cJSON_GetObjectItem(root, "token");
        cJSON* device_id = cJSON_GetObjectItem(root, "device_id");
        if (cJSON_IsString(token) && token->valuestring[0] != '\0') {
            r.ok = true;
            r.token = token->valuestring;
            if (cJSON_IsString(device_id)) r.device_id = device_id->valuestring;
        } else {
            r.error = "回應缺 token";
        }
    } else {
        if (root != nullptr) {
            cJSON* detail = cJSON_GetObjectItem(root, "detail");
            if (cJSON_IsString(detail)) r.error = detail->valuestring;
        }
        if (r.error.empty()) r.error = "HTTP " + std::to_string(r.status);
    }
    if (root != nullptr) cJSON_Delete(root);
    return r;
}

ApprovalList ListPendingApprovals(const std::string& base, const std::string& token) {
    ApprovalList out;
    std::string resp;
    out.status = AuthedGet(token, base + "/app/v1/approvals?status=pending&limit=20", &resp);
    if (out.status != 200) {
        out.error = out.status < 0 ? ("連不上 " + base) : ("HTTP " + std::to_string(out.status));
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
    std::string body = "{\"key\":\"" + Sanitize(key) + "\"}";
    std::string resp;
    const std::string url = base + "/app/v1/approvals/" + id + "/decision";
    ESP_LOGI(TAG, "POST %s key=%s", url.c_str(), key.c_str());
    int status = AuthedPostJson(token, url, std::move(body), &resp);
    ESP_LOGI(TAG, "decision status=%d body=%.120s", status, resp.c_str());
    if (status != 200 && err != nullptr) {
        *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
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
    // prose_limit = 對話卡(user/markdown/approval)配額,步驟卡不佔量 ——
    // 小螢幕要的正是「完整泡泡 + 步驟卡自己收束」。
    std::string url = base + "/app/v2/sessions/" + session_id +
                      "/cards?prose_limit=" + std::to_string(tail_count) +
                      "&limit=80";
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
            // 對話卡取全文(text),步驟卡取摘要(fallback_text)。
            const bool prose = (c.role == "user") ||
                               (c.kind == "markdown") || (c.kind == "text");
            cJSON* tx = cJSON_GetObjectItem(body, prose ? "text" : "fallback_text");
            if (cJSON_IsString(tx)) c.text = tx->valuestring;
            if (c.text.empty()) {
                cJSON* fb = cJSON_GetObjectItem(body, "fallback_text");
                if (cJSON_IsString(fb)) c.text = fb->valuestring;
            }
            cJSON* tool = cJSON_GetObjectItem(body, "tool");
            if (cJSON_IsString(tool)) c.tool = tool->valuestring;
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

    const std::string url = base + "/app/v2/sessions/" + session_id + "/input";
    ESP_LOGI(TAG, "voice input %s (%u B wav)", session_id.c_str(),
             static_cast<unsigned>(wav_len));
    std::string resp;
    // 轉寫在 bridge 端同步完成才回 ack(iOS 給 180 秒,我們給 120)。
    int status = DoRequest(HTTP_METHOD_POST, url, token, &body, &resp, 120000);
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
    int status = AuthedGet(token, base + "/app/v1/approvals?limit=1", nullptr);
    ESP_LOGI(TAG, "auth check %s -> %d", base.c_str(), status);
    return status;
}

}  // namespace pocket
