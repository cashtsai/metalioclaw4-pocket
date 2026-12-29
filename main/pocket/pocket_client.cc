#include "pocket_client.h"

#include <memory>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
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
//
// 持久連線:TLS 握手在 ESP32 上要 1-3 秒,是「進儀表板很慢」的主因。
// 這裡保留單一 keep-alive 連線重複使用,所有請求以互斥鎖序列化;
// 連線被對端關掉時銷毀重建、同一請求重試一次。
SemaphoreHandle_t s_http_mutex = nullptr;
esp_http_client_handle_t s_http = nullptr;
std::string s_http_base;  // 目前連線的 scheme://host

std::string BaseOf(const std::string& url) {
    size_t p = url.find("://");
    if (p == std::string::npos) return url;
    size_t q = url.find('/', p + 3);
    return q == std::string::npos ? url : url.substr(0, q);
}

void DropConnection() {
    if (s_http != nullptr) {
        esp_http_client_cleanup(s_http);
        s_http = nullptr;
        s_http_base.clear();
    }
}

int DoRequest(esp_http_client_method_t method, const std::string& url,
              const std::string& token, const std::string* body,
              std::string* resp, int timeout_ms) {
    if (s_http_mutex == nullptr) {
        static SemaphoreHandle_t mtx = xSemaphoreCreateMutex();
        s_http_mutex = mtx;
    }
    // 拿不到鎖(前面有長請求,如語音上傳)就當作連不上,輪詢下一輪再來。
    if (xSemaphoreTake(s_http_mutex, pdMS_TO_TICKS(timeout_ms + 5000)) != pdTRUE) {
        return -1;
    }
    const std::string base = BaseOf(url);
    int status = -1;
    for (int attempt = 0; attempt < 2 && status < 0; ++attempt) {
        if (s_http != nullptr && base != s_http_base) DropConnection();
        if (s_http == nullptr) {
            esp_http_client_config_t cfg = {};
            cfg.url = url.c_str();
            cfg.timeout_ms = timeout_ms;
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
            cfg.buffer_size = 2048;
            cfg.buffer_size_tx = 2048;
            cfg.disable_auto_redirect = false;
            cfg.keep_alive_enable = true;
            s_http = esp_http_client_init(&cfg);
            if (s_http == nullptr) break;
            s_http_base = base;
        } else {
            esp_http_client_set_url(s_http, url.c_str());
            esp_http_client_set_timeout_ms(s_http, timeout_ms);
        }
        esp_http_client_set_method(s_http, method);
        if (!token.empty()) {
            std::string bearer = "Bearer " + token;
            esp_http_client_set_header(s_http, "Authorization", bearer.c_str());
        } else {
            esp_http_client_delete_header(s_http, "Authorization");
        }
        esp_http_client_set_header(s_http, "Accept", "application/json");
        if (body != nullptr) {
            esp_http_client_set_header(s_http, "Content-Type", "application/json");
        }
        esp_err_t err = esp_http_client_open(s_http, body ? body->size() : 0);
        if (err == ESP_OK) {
            bool write_ok = true;
            if (body != nullptr && !body->empty()) {
                size_t off = 0;
                while (off < body->size()) {
                    int n = esp_http_client_write(s_http, body->data() + off,
                                                  body->size() - off);
                    if (n <= 0) { write_ok = false; break; }
                    off += static_cast<size_t>(n);
                }
            }
            if (write_ok && esp_http_client_fetch_headers(s_http) >= 0) {
                status = esp_http_client_get_status_code(s_http);
                // resp==nullptr 也要排空 body:錯誤回應的 JSON 殘留在
                // keep-alive 連線上會讓下一個請求讀到髒資料。
                char chunk[1024];
                int n;
                while ((n = esp_http_client_read(s_http, chunk, sizeof(chunk))) > 0) {
                    if (resp != nullptr) resp->append(chunk, static_cast<size_t>(n));
                }
            }
        } else {
            ESP_LOGW(TAG, "http open failed: %s", esp_err_to_name(err));
        }
        if (status < 0) {
            // keep-alive 連線多半是被對端關了:重建後重試這一次。
            DropConnection();
            if (resp != nullptr) resp->clear();
        }
    }
    xSemaphoreGive(s_http_mutex);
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
        // read_state:{last_read_seq,last_read_ts,incoming_seq,incoming_ts,…}
        // 任一裝置讀過即全讀(2026-07-12 拍板);incoming 超前 = 未讀。
        cJSON* rs = cJSON_GetObjectItem(item, "read_state");
        if (cJSON_IsObject(rs)) {
            auto num = [&](const char* k) -> double {
                cJSON* v = cJSON_GetObjectItem(rs, k);
                return cJSON_IsNumber(v) ? v->valuedouble : 0;
            };
            s.unread = num("incoming_seq") > num("last_read_seq") ||
                       num("incoming_ts") > num("last_read_ts") + 0.5;
        }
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
    // 主路:raw 上傳(免 base64、免大 JSON)→ path 附件走 input。
    // raw 失敗(舊 bridge 404 等)才退回 data URI 老路。
    {
        char fname[48];
        snprintf(fname, sizeof(fname), "voice-%08lx.wav",
                 (unsigned long)esp_log_timestamp());
        std::string att_json, up_err;
        int up = UploadRaw(base, token, wav, wav_len, fname, "audio",
                           "audio/wav", &att_json, &up_err);
        if (up == 200 && !att_json.empty()) {
            char cid[16];
            snprintf(cid, sizeof(cid), "%08lx", (unsigned long)esp_log_timestamp());
            std::string body = "{\"content\":\"\",\"stt_lang\":\"zh-Hant\","
                               "\"client_id\":\"claw4v-";
            body += cid;
            body += "\",\"attachments\":[";
            body += att_json;  // 伺服器回的 attachment 原樣塞回(path 款零拷貝)
            body += "]}";
            const std::string url = base + "/app/v2/sessions/" + session_id + "/input";
            std::string resp;
            int status = DoRequest(HTTP_METHOD_POST, url, token, &body, &resp, 120000);
            ESP_LOGI(TAG, "voice raw-input -> %d body=%.160s", status, resp.c_str());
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
                return status;
            }
            if (err != nullptr) {
                *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
            }
            return status;
        }
        ESP_LOGW(TAG, "raw upload unavailable (%d %s), fallback to data URI",
                 up, up_err.c_str());
    }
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

// 原始 bytes 上傳:獨立連線(不佔共用 keep-alive 連線與互斥鎖;
// 上傳少見且耗時,握手成本可接受)。
int UploadRaw(const std::string& base, const std::string& token,
              const uint8_t* data, size_t len, const std::string& filename,
              const std::string& kind, const std::string& mime,
              std::string* attachment_json, std::string* err) {
    const std::string url = base + "/app/v1/uploads/raw";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 60000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 4096;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (h == nullptr) {
        if (err) *err = "client init 失敗";
        return -1;
    }
    esp_http_client_set_method(h, HTTP_METHOD_POST);
    std::string bearer = "Bearer " + token;
    esp_http_client_set_header(h, "Authorization", bearer.c_str());
    {
        size_t need = 0;
        mbedtls_base64_encode(nullptr, 0, &need,
                              reinterpret_cast<const unsigned char*>(filename.data()),
                              filename.size());
        std::string fb64(need, '\0');
        size_t olen = 0;
        mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&fb64[0]), fb64.size(),
                              &olen,
                              reinterpret_cast<const unsigned char*>(filename.data()),
                              filename.size());
        fb64.resize(olen);
        esp_http_client_set_header(h, "x-pocket-filename-b64", fb64.c_str());
    }
    esp_http_client_set_header(h, "x-pocket-kind", kind.c_str());
    esp_http_client_set_header(h, "x-pocket-mime", mime.c_str());
    esp_http_client_set_header(h, "Content-Type", mime.c_str());
    int status = -1;
    std::string resp;
    if (esp_http_client_open(h, len) == ESP_OK) {
        size_t off = 0;
        bool wok = true;
        while (off < len) {
            int n = esp_http_client_write(h, reinterpret_cast<const char*>(data) + off,
                                          len - off);
            if (n <= 0) { wok = false; break; }
            off += static_cast<size_t>(n);
        }
        if (wok && esp_http_client_fetch_headers(h) >= 0) {
            status = esp_http_client_get_status_code(h);
            char chunk[1024];
            int n;
            while ((n = esp_http_client_read(h, chunk, sizeof(chunk))) > 0) {
                resp.append(chunk, static_cast<size_t>(n));
            }
        }
    }
    esp_http_client_cleanup(h);
    ESP_LOGI(TAG, "upload raw %u B -> %d", static_cast<unsigned>(len), status);
    if (status == 200 && attachment_json != nullptr) {
        cJSON* root = cJSON_Parse(resp.c_str());
        if (root != nullptr) {
            cJSON* att = cJSON_GetObjectItem(root, "attachment");
            if (cJSON_IsObject(att)) {
                char* s = cJSON_PrintUnformatted(att);
                if (s != nullptr) {
                    attachment_json->assign(s);
                    cJSON_free(s);
                }
            }
            cJSON_Delete(root);
        }
        if (attachment_json->empty()) {
            status = -2;
            if (err) *err = "回應缺 attachment";
        }
    } else if (status != 200 && err != nullptr) {
        *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
    }
    return status;
}

UsageInfo GetUsage(const std::string& base, const std::string& token) {
    UsageInfo out;
    std::string resp;
    out.status = AuthedGet(token, base + "/app/v1/usage", &resp);
    if (out.status != 200) return out;
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) return out;
    cJSON* cl = cJSON_GetObjectItem(root, "claude");
    if (cJSON_IsObject(cl)) {
        out.claude_available = cJSON_IsTrue(cJSON_GetObjectItem(cl, "available"));
        out.claude_official = cJSON_IsTrue(cJSON_GetObjectItem(cl, "official_synced"));
        auto win = [&](const char* k, UsageWindow* w) {
            cJSON* o = cJSON_GetObjectItem(cl, k);
            if (!cJSON_IsObject(o)) return;
            cJSON* up = cJSON_GetObjectItem(o, "used_percent");
            cJSON* ra = cJSON_GetObjectItem(o, "reset_at");
            if (cJSON_IsNumber(up)) {
                w->present = true;
                w->used_percent = up->valuedouble;
            }
            if (cJSON_IsString(ra)) w->reset_at = ra->valuestring;
        };
        win("five_hour", &out.five_hour);
        win("seven_day", &out.seven_day);
    }
    cJSON* cx = cJSON_GetObjectItem(root, "codex");
    if (cJSON_IsObject(cx)) {
        out.codex_available = cJSON_IsTrue(cJSON_GetObjectItem(cx, "available"));
        cJSON* up = cJSON_GetObjectItem(cx, "used_percent");
        if (cJSON_IsNumber(up)) out.codex_used_percent = up->valuedouble;
    }
    cJSON_Delete(root);
    out.ok = true;
    return out;
}

TaskboardCounts GetTaskboard(const std::string& base, const std::string& token) {
    TaskboardCounts out;
    std::string resp;
    out.status = AuthedGet(token, base + "/app/v2/taskboard", &resp);
    if (out.status != 200) return out;
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) return out;
    cJSON* counts = cJSON_GetObjectItem(root, "counts");
    if (cJSON_IsObject(counts)) {
        auto gi = [&](const char* k) -> int {
            cJSON* v = cJSON_GetObjectItem(counts, k);
            return cJSON_IsNumber(v) ? v->valueint : 0;
        };
        out.queued = gi("queued");
        out.running = gi("running");
        out.stuck = gi("stuck");
        out.done = gi("done");
        out.ok = true;
    }
    cJSON_Delete(root);
    return out;
}

int PostRead(const std::string& base, const std::string& token,
             const std::string& session_id, const std::string& device_id,
             double last_read_ts) {
    char ts[32];
    snprintf(ts, sizeof(ts), "%.3f", last_read_ts);
    std::string body = "{\"session\":\"" + JsonEscape(session_id) +
                       "\",\"device_id\":\"" + JsonEscape(device_id) +
                       "\",\"last_read_ts\":" + ts + "}";
    std::string resp;
    int status = AuthedPostJson(token, base + "/app/v2/read", std::move(body), &resp);
    ESP_LOGI(TAG, "post read %s -> %d", session_id.c_str(), status);
    return status;
}

int SpawnCc2(const std::string& base, const std::string& token,
             const std::string& name, const std::string& workdir,
             const std::string& permission_mode, std::string* err) {
    std::string body = "{\"workdir\":\"" + JsonEscape(workdir) +
                       "\",\"permission_mode\":\"" + JsonEscape(permission_mode) +
                       "\"}";
    std::string resp;
    int status = AuthedPostJson(token, base + "/app/v2/cc2/" + name,
                                std::move(body), &resp);
    ESP_LOGI(TAG, "spawn cc2 %s -> %d", name.c_str(), status);
    if (status != 200 && err != nullptr) {
        if (status == 404) *err = "bridge 未開 CC_SDK(或版本太舊)";
        else *err = status < 0 ? ("連不上 " + base) : JsonDetail(resp, status);
    }
    return status;
}

int HealthProbe(const std::string& base, int* latency_ms) {
    int64_t t0 = esp_timer_get_time();
    int status = DoRequest(HTTP_METHOD_GET, base + "/health", "", nullptr,
                           nullptr, 6000);
    if (latency_ms != nullptr) {
        *latency_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    }
    return status;
}

int AuthCheck(const std::string& base, const std::string& token) {
    int status = AuthedGet(token, base + "/app/v1/approvals?limit=1", nullptr);
    ESP_LOGI(TAG, "auth check %s -> %d", base.c_str(), status);
    return status;
}

}  // namespace pocket
