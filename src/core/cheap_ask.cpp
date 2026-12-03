#include "core/cheap_ask.h"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

#include "core/auth.h"
#include "core/claude_process.h"
#include "core/grok_process.h"

namespace fs = std::filesystem;

namespace aic {
namespace {

std::atomic<unsigned long long> g_grokRestUntil{0};  // GetTickCount64
std::atomic<int> g_grokRestStatus{0};

bool Blank(std::string_view text) {
    return text.find_first_not_of(" \t\r\n") == std::string_view::npos;
}

// The first 200 bytes on one line, not cut inside a UTF-8 letter.
std::string Snip(std::string_view text) {
    size_t most = std::min(text.size(), size_t{200});
    while (most > 0 && most < text.size() && (static_cast<unsigned char>(text[most]) & 0xC0) == 0x80) {
        --most;
    }
    std::string out(text.substr(0, most));
    for (char& c : out) {
        if (c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return out;
}

int RestMinutes(int status) {
    switch (status) {
        case 401:
        case 402:
            return 30;
        case 429:
            return 5;
        default:
            return 0;
    }
}

struct ClaudeAsk {
    bool ok = false;
    std::string text;
    std::string error;
};

ClaudeAsk AskClaude(const std::string& prompt, std::string_view systemPrompt, int timeoutSeconds,
                    const std::atomic<bool>* cancel, std::wstring_view scratchName) {
    ClaudeAsk result;
    const std::wstring exe = FindClaudeExe();
    if (exe.empty()) {
        result.error = "claude.exe не найден";
        return result;
    }
    wchar_t temp[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(MAX_PATH, temp);
    if (tempLen == 0 || tempLen >= MAX_PATH) {
        result.error = "нет папки TEMP";
        return result;
    }
    const fs::path scratch = fs::path(std::wstring(temp, tempLen)) / scratchName;
    std::error_code error;
    fs::create_directories(scratch, error);
    // The prompt goes in on standard input (a memory prompt is too long for a command line).
    const fs::path input = scratch / (L"claude-" + std::to_wstring(GetCurrentThreadId()) + L".txt");
    {
        std::ofstream out(input, std::ios::binary | std::ios::trunc);
        out.write(prompt.data(), static_cast<std::streamsize>(prompt.size()));
        if (!out) {
            out.close();
            fs::remove(input, error);
            result.error = "не записался запрос";
            return result;
        }
    }
    // --no-session-persistence: nothing of the call shows among the chats. --tools "": no tools at all.
    const std::wstring command = QuoteArg(exe) +
                                 L" -p --model haiku --tools \"\" --strict-mcp-config --no-session-persistence "
                                 L"--output-format json --system-prompt " +
                                 QuoteArg(ToWide(systemPrompt));
    const CliResult run = RunCli(command, PickProxy(), timeoutSeconds, cancel, {}, {}, scratch.wstring(),
                                 input.wstring());
    fs::remove(input, error);
    if (!run.started || run.timedOut || run.cancelled) {
        result.error = run.timedOut ? "не ответил вовремя" : "не запустился";
        return result;
    }
    const ClaudeAskJson parsed = ParseClaudeAsk(run.output);
    if (run.exitCode == 0 && parsed.ok) {
        result.ok = true;
        result.text = parsed.text;
        return result;
    }
    result.error = !parsed.error.empty() && parsed.error != "no answer" ? parsed.error
                   : run.output.empty()                                  ? "не ответил"
                                                                         : Snip(run.output);
    return result;
}

}  // namespace

ClaudeAskJson ParseClaudeAsk(std::string_view output) {
    ClaudeAskJson result;
    // The object is one line; stderr may sit on lines of its own before or after it. The last result wins.
    Json chosen = nullptr;
    size_t at = 0;
    while (at < output.size()) {
        size_t end = output.find('\n', at);
        if (end == std::string_view::npos) {
            end = output.size();
        }
        std::string_view line = output.substr(at, end - at);
        at = end + 1;
        const size_t open = line.find('{');
        const size_t close = line.rfind('}');
        if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
            continue;
        }
        const Json object = Json::parse(line.substr(open, close - open + 1), nullptr, false);
        if (object.is_object() &&
            (object.contains("result") || object.contains("is_error") || JsonStr(object, "type") == "result")) {
            chosen = object;
        }
    }
    if (!chosen.is_object()) {
        result.error = "no answer";
        return result;
    }
    const Json& text = JsonAt(chosen, "result");
    const std::string words = text.is_string() ? text.get<std::string>() : std::string();
    const Json& failed = JsonAt(chosen, "is_error");
    const bool isError = failed.is_boolean() && failed.get<bool>();
    const std::string subtype = JsonStr(chosen, "subtype");
    if (!isError && (subtype.empty() || subtype == "success") && !Blank(words)) {
        result.ok = true;
        result.text = words;
        return result;
    }
    result.error = !Blank(words) ? Snip(words) : !subtype.empty() && subtype != "success" ? subtype : "пустой ответ";
    if (const Json& status = JsonAt(chosen, "api_error_status"); status.is_number_integer()) {
        result.error += " (" + std::to_string(status.get<int>()) + ")";
    }
    return result;
}

std::string GrokFailure(const std::string& error, int status) {
    switch (status) {
        case 401:
            return "не вошёл в аккаунт (401)";
        case 402:
            return "кончился баланс (402)";
        case 429:
            return "лимит запросов (429)";
        default:
            break;
    }
    std::string words;
    if (error == "grok.exe not found") {
        words = "grok.exe не найден";
    } else if (error == "timed out") {
        words = "не ответил вовремя";
    } else if (error == "did not run") {
        words = "не запустился";
    } else if (error.empty() || error == "no answer") {
        words = "не ответил";
    } else if (error == "empty answer") {
        words = "пустой ответ";
    } else {
        words = Snip(error);
    }
    if (status != 0) {
        words += " (" + std::to_string(status) + ")";
    }
    return words;
}

CheapAsk AskCheap(const std::string& prompt, std::string_view systemPrompt, int timeoutSeconds,
                  const std::atomic<bool>* cancel, std::wstring_view scratchName) {
    CheapAsk result;
    const auto cancelled = [cancel] { return cancel != nullptr && cancel->load(); };
    std::string grokWhy;
    if (GetTickCount64() < g_grokRestUntil.load()) {
        grokWhy = GrokFailure({}, g_grokRestStatus.load());
    } else {
        const GrokAsk grok = AskGrok(prompt, systemPrompt, timeoutSeconds, cancel, scratchName);
        if (grok.ok) {
            result.ok = true;
            result.text = grok.text;
            return result;
        }
        if (cancelled()) {
            result.error = grok.error;
            return result;
        }
        if (const int minutes = RestMinutes(grok.status); minutes > 0) {
            g_grokRestStatus.store(grok.status);
            g_grokRestUntil.store(GetTickCount64() + static_cast<unsigned long long>(minutes) * 60'000ULL);
        }
        grokWhy = GrokFailure(grok.error, grok.status);
        result.grokFail = grokWhy;
    }
    const ClaudeAsk claude = AskClaude(prompt, systemPrompt, timeoutSeconds, cancel, scratchName);
    if (claude.ok) {
        result.ok = true;
        result.text = claude.text;
        return result;
    }
    result.grokFail.clear();
    result.error = cancelled() ? claude.error : "Grok — " + grokWhy + "; Claude — " + claude.error;
    return result;
}

}  // namespace aic
