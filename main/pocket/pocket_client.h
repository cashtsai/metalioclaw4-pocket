#pragma once

#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Pocket bridge HTTP 客戶端(最小集)。阻塞呼叫,只能在 worker task 裡用,
// 不可在 LVGL 執行緒呼叫。
// ---------------------------------------------------------------------------
namespace pocket {

struct ClaimResult {
    bool ok = false;
    int status = 0;          // HTTP 狀態碼;<0 = 傳輸層失敗
    std::string token;       // pdev-...
    std::string device_id;
    std::string error;       // 人話錯誤(bridge 的 detail 或傳輸錯誤)
};

// POST {base}/pair/claim {code, device_name, platform} → 裝置 token。
// code 即憑證(一次性),不需要任何既有授權。
ClaimResult ClaimCode(const std::string& base, const std::string& code);

// 驗 token 是否可用:GET {base}/app/v1/approvals?limit=1(Bearer)。
// 回 HTTP 狀態碼(200=好,401=token 壞);<0 = 連不上。
int AuthCheck(const std::string& base, const std::string& token);

// ---- 核准(Approval Center,/app/v1/approvals)----

struct ApprovalOption {
    std::string key;
    std::string label;
    std::string style;  // primary | secondary | danger | ""
};

struct Approval {
    std::string id;
    std::string title;
    std::string detail;
    std::string risk;
    std::string provider;  // claude_code | codex | hermes | ...
    std::string kind;      // permission | question | notice | ...
    std::vector<ApprovalOption> options;
};

struct ApprovalList {
    bool ok = false;
    int status = 0;
    int total = 0;
    std::string error;
    std::vector<Approval> items;
};

// GET {base}/app/v1/approvals?status=pending&limit=20
ApprovalList ListPendingApprovals(const std::string& base, const std::string& token);

// POST {base}/app/v1/approvals/{id}/decision {"key": key}
// 回 HTTP 狀態碼(200=成功或冪等回執);err 填人話。
int DecideApproval(const std::string& base, const std::string& token,
                   const std::string& id, const std::string& key,
                   std::string* err);

// ---- 工作(session roster + 卡片 + 接力,/app/v2)----

struct SessionInfo {
    std::string id;        // "cc2:name" | "hermes:persona" | "codex:tid" | ...
    std::string provider;
    std::string title;
    std::string activity;  // needs_input|dead|working|completed|idle|dormant
    std::string summary;   // last_turn_summary
    bool unread = false;   // roster.read_state:incoming > last_read
};

struct SessionList {
    bool ok = false;
    int status = 0;
    std::string error;
    std::vector<SessionInfo> items;
};

// GET {base}/app/v2/sessions/roster
SessionList ListSessions(const std::string& base, const std::string& token);

struct CardInfo {
    std::string role;  // user|assistant|system
    std::string kind;  // text|markdown|tool_call|tool_result|approval|...
    std::string text;  // 對話卡=body.text 全文;其他=fallback_text 摘要
    std::string tool;  // tool_call/tool_result 的工具名(收束列用)
};

struct CardsResult {
    bool ok = false;
    int status = 0;
    std::string error;
    std::vector<CardInfo> cards;
    std::string phase;  // status.phase: run|idle|queued|waiting|stalled|error|usage_limited
    std::string label;  // status.label 人話(空 = 伺服器沒給,沿用舊值)
};

// GET {base}/app/v2/sessions/{id}/cards?offset=-N&limit=N
CardsResult GetCards(const std::string& base, const std::string& token,
                     const std::string& session_id, int tail_count);

// POST {base}/app/v2/sessions/{id}/input {content, client_id}
// 回 HTTP 狀態碼;queued 表示對方忙、已排隊。
int SendInput(const std::string& base, const std::string& token,
              const std::string& session_id, const std::string& content,
              bool* queued, std::string* err);

// POST {base}/app/v2/sessions/{id}/interrupt。409 = 沒有進行中的回合。
int InterruptSession(const std::string& base, const std::string& token,
                     const std::string& session_id, std::string* err);

// 語音訊息:WAV 以 data URI 附件走同一個 input 端點,bridge 端同步轉寫
// (stt_lang=zh-Hant 繁中偏置),文字折進 user turn。transcript 僅
// persona ack 會帶(content 欄),cc2/codex 沒有 → 留空。
int SendVoiceInput(const std::string& base, const std::string& token,
                   const std::string& session_id, const uint8_t* wav,
                   size_t wav_len, bool* queued, std::string* err,
                   std::string* transcript);

// ---- 第二波(2026-12-29):額度 / taskboard / 已讀 / 開新線 / 診斷 ----

struct UsageWindow {
    bool present = false;
    double used_percent = 0;
    std::string reset_at;  // ISO8601,顯示用
};

struct UsageInfo {
    bool ok = false;
    int status = 0;
    // claude(official_synced=false 時百分比不可信,UI 顯「未同步」)
    bool claude_available = false;
    bool claude_official = false;
    UsageWindow five_hour;
    UsageWindow seven_day;
    // codex
    bool codex_available = false;
    double codex_used_percent = 0;
};

// GET {base}/app/v1/usage(伺服器 10s 快取;客戶端 45s 節流由呼叫方負責)
UsageInfo GetUsage(const std::string& base, const std::string& token);

struct TaskboardCounts {
    bool ok = false;
    int status = 0;
    int queued = 0, running = 0, stuck = 0, done = 0;
};

// GET {base}/app/v2/taskboard(六源聚合,單源失敗自動降級不 500)
TaskboardCounts GetTaskboard(const std::string& base, const std::string& token);

// POST {base}/app/v2/read {session, device_id, last_read_ts}
// 任一裝置讀過即全讀;只進不退、冪等。回 HTTP 狀態碼。
int PostRead(const std::string& base, const std::string& token,
             const std::string& session_id, const std::string& device_id,
             double last_read_ts);

// POST {base}/app/v1/uploads/raw(原始 bytes,免 base64)
// 成功回 200 並填 attachment_json = {"kind":...,"filename":...,"mime":...,
// "path":...}(原樣塞進 input attachments 用)。
int UploadRaw(const std::string& base, const std::string& token,
              const uint8_t* data, size_t len, const std::string& filename,
              const std::string& kind, const std::string& mime,
              std::string* attachment_json, std::string* err);

// POST {base}/app/v2/cc2/{name} {workdir, permission_mode}(冪等)
// 回 HTTP 狀態碼;404=CC_SDK 未開,err 填人話。
int SpawnCc2(const std::string& base, const std::string& token,
             const std::string& name, const std::string& workdir,
             const std::string& permission_mode, std::string* err);

// GET {base}/health(無認證)。回 HTTP 狀態碼,latency_ms 填耗時。
int HealthProbe(const std::string& base, int* latency_ms);

}  // namespace pocket
