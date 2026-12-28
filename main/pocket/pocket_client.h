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

}  // namespace pocket
