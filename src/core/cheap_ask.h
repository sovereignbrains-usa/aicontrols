#pragma once

#include <atomic>
#include <string>
#include <string_view>

namespace aic {

// One short answer for the client's own chores (a chat's title, a memory note): no tools, no session left behind,
// run from a scratch folder under %TEMP%. Grok's fast model first (AskGrok). When it cannot (its balance spent,
// no grok.exe, an error, no answer), claude.exe's Haiku, as before 0.1.123. After a 401 or 402 Grok is skipped for
// 30 minutes, after a 429 for 5: else every title would wait for its refusal first. A cancelled call does not
// fall back.
struct CheapAsk {
    bool ok = false;
    std::string text;
    std::string error;     // both failures, in Russian: "Grok — кончился баланс (402); Claude — ..."
    std::string grokFail;  // Claude answered after Grok was asked and failed: why (not set while Grok rests)
};
CheapAsk AskCheap(const std::string& prompt, std::string_view systemPrompt, int timeoutSeconds,
                  const std::atomic<bool>* cancel, std::wstring_view scratchName);

// What `claude -p --output-format json` printed: its one result object, stderr perhaps around it. ok only for a
// non-error result with words in it.
struct ClaudeAskJson {
    bool ok = false;
    std::string text;
    std::string error;
};
ClaudeAskJson ParseClaudeAsk(std::string_view output);

// AskGrok's failure in a few Russian words: "кончился баланс (402)", "grok.exe не найден", its own text else.
std::string GrokFailure(const std::string& error, int status);

}  // namespace aic
