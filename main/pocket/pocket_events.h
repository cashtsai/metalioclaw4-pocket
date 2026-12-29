#pragma once

#include <string>
#include <vector>

#include "pocket_client.h"

// ---------------------------------------------------------------------------
// Roster SSE 門鈴(GET /app/v2/sessions/roster/events)。
// 選這條流的理由:transient、無游標(首包必推全量,之後差分),
// 不用解決全域 event_log 的游標種子問題;keepalive 2s 當判活。
// 收到 sessions.changed 就把 upserted/removed 丟給 UI 註冊的 callback
// (在 LVGL 鎖內呼叫)。斷線退避重連 min(30, 2^n) 秒。
// ---------------------------------------------------------------------------
namespace pocket {

// first_full=true 表示這包是連線首包全量(UI 應整組替換而非合併)。
using RosterDiffCb = void (*)(const std::vector<SessionInfo>& upserted,
                              const std::vector<std::string>& removed,
                              bool first_full);

void StartRosterSse(RosterDiffCb cb);  // 冪等;未配對時自然連不上並退避
void StopRosterSse();                  // 收尾由 task 自行完成(非同步)
void KickRosterSse();                  // 清退避、立即重連(WiFi 剛連上時用)
bool RosterSseHealthy();               // 10 秒內有收到任何 byte(含 keepalive)

// SSE 通路探針:GET /app/v2/sessions/_/events?profile=probe,
// 3 秒內收到 ": pocket-sse-probe" 即視為通(鑑別會緩衝 SSE 的 tunnel)。
// 回 true/false,latency_ms 填首 byte 耗時。阻塞,只能在 worker task 用。
bool ProbeSse(const std::string& base, const std::string& token, int* latency_ms);

}  // namespace pocket
