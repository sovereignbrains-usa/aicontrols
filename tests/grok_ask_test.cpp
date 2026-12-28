// ParseGrokAsk pulls the headless JSON object out of stdout mixed with stderr. It does not run grok.exe.
#include <iostream>
#include <string>

#include "core/cheap_ask.h"
#include "core/grok_process.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

}  // namespace

int main() {
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(
            R"({"text":"Sidebar scroll","stopReason":"end_turn","sessionId":"abc","cwd":"C:\\Temp\\aicontrols-title"})");
        Expect(parsed.ok && parsed.text == "Sidebar scroll" && parsed.sessionId == "abc" &&
                   parsed.cwd == "C:\\Temp\\aicontrols-title" && parsed.error.empty(),
               "a clean end_turn is the answer");
    }
    {
        const aic::GrokAskJson parsed =
            aic::ParseGrokAsk("warning: updater skipped\n" R"({"text":"Memory note","stopReason":"end_turn"})" "\n");
        Expect(parsed.ok && parsed.text == "Memory note", "stderr before the object is ignored");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(
            R"({"text":"{\"append\":[],\"new\":[{\"file\":\"a.md\",\"body\":\"x\"}]}","stopReason":"end_turn"})");
        Expect(parsed.ok && parsed.text == "{\"append\":[],\"new\":[{\"file\":\"a.md\",\"body\":\"x\"}]}",
               "braces and quotes inside the text stay part of the text");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(
            R"({"text":"first","stopReason":"end_turn"})" "\n"
            R"({"warning":"skipped"})" "\n"
            R"({"text":"second","stopReason":"end_turn","sessionId":"s2"})");
        Expect(parsed.ok && parsed.text == "second" && parsed.sessionId == "s2", "the last answer object wins");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"text":"","stopReason":"tool_use"})");
        Expect(!parsed.ok && parsed.error == "tool_use", "tool_use is not an answer");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"text":"partial","stopReason":"hook_blocked"})");
        Expect(!parsed.ok && parsed.error == "hook_blocked", "hook_blocked is not a success");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"text":"cut","stopReason":"length"})");
        Expect(!parsed.ok && parsed.error == "length", "an unknown stop reason is not a success");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk("no json here");
        Expect(!parsed.ok && parsed.text.empty() && parsed.error == "no answer", "no object is no answer");
    }
    {
        const aic::GrokAskJson empty = aic::ParseGrokAsk(R"({"text":"","stopReason":"end_turn"})");
        const aic::GrokAskJson spaces = aic::ParseGrokAsk(R"({"text":"  \n\t","stopReason":"end_turn"})");
        Expect(!empty.ok && empty.error == "empty answer", "an empty end_turn is an empty answer");
        Expect(!spaces.ok && spaces.error == "empty answer", "a blank end_turn is an empty answer");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"text":"orphan","sessionId":"x"})");
        Expect(!parsed.ok && parsed.error == "no answer" && parsed.sessionId == "x",
               "a missing stop reason is not a success");
    }
    {
        const aic::GrokAskJson parsed =
            aic::ParseGrokAsk(R"({"error":"model overloaded","stopReason":"error"})");
        Expect(!parsed.ok && parsed.error == "model overloaded", "an error string wins over the stop reason");
    }
    {
        // What grok.exe printed on 03.12.2026 with the balance spent.
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(
            R"({"type":"error","message":"Internal error: {\n  \"message\": \"API error (status 402 Payment Required): Grok Build usage balance exhausted\",\n  \"http_status\": 402\n}","cwd":"C:\\Users\\u\\AppData\\Local\\Temp\\aicontrols-title"})");
        Expect(!parsed.ok && parsed.status == 402 &&
                   parsed.error == "API error (status 402 Payment Required): Grok Build usage balance exhausted" &&
                   parsed.cwd == "C:\\Users\\u\\AppData\\Local\\Temp\\aicontrols-title",
               "a type:error object gives the API's message and status");
        Expect(aic::GrokFailure(parsed.error, parsed.status) == "кончился баланс (402)", "402 reads as the balance");
    }
    {
        const aic::GrokAskJson parsed =
            aic::ParseGrokAsk(R"({"type":"error","message":"API error (status 429 Too Many Requests): slow down"})");
        Expect(!parsed.ok && parsed.status == 429, "a status in plain words is found too");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"type":"error","message":"socket closed"})");
        Expect(!parsed.ok && parsed.status == 0 && parsed.error == "socket closed", "an error with no status");
        Expect(aic::GrokFailure(parsed.error, parsed.status) == "socket closed", "its own words else");
        Expect(aic::GrokFailure("grok.exe not found", 0) == "grok.exe не найден", "no grok.exe reads in Russian");
    }
    {
        const aic::GrokAskJson parsed = aic::ParseGrokAsk(R"({"type":"progress","message":"thinking"})");
        Expect(!parsed.ok && parsed.error == "no answer", "another type is no answer");
    }
    {
        const aic::ClaudeAskJson parsed = aic::ParseClaudeAsk(
            "warning: something\n"
            R"({"type":"result","subtype":"success","is_error":false,"api_error_status":null,"result":"Починка названий"})"
            "\n");
        Expect(parsed.ok && parsed.text == "Починка названий", "claude's success result is the answer");
    }
    {
        const aic::ClaudeAskJson parsed = aic::ParseClaudeAsk(
            R"({"type":"result","subtype":"success","is_error":true,"api_error_status":401,"result":"Invalid API key"})");
        Expect(!parsed.ok && parsed.error == "Invalid API key (401)", "claude's is_error is a failure");
    }
    {
        const aic::ClaudeAskJson parsed =
            aic::ParseClaudeAsk(R"({"type":"result","subtype":"error_max_turns","is_error":false})");
        Expect(!parsed.ok && parsed.error == "error_max_turns", "claude's error subtype is a failure");
    }
    {
        const aic::ClaudeAskJson parsed = aic::ParseClaudeAsk("not logged in");
        Expect(!parsed.ok && parsed.error == "no answer", "no object from claude is no answer");
    }
    {
        // _x.ai/models/update as grok 1.0.116 sends it, cut to one model and two efforts.
        const aic::Json models = aic::GrokModelList(aic::Json::parse(
            R"({"currentModelId":"grok-4.7","availableModels":[{"modelId":"grok-4.7","name":"Grok 4.7","description":"d","_meta":{"reasoningEfforts":[{"id":"xhigh","value":"xhigh"},{"id":"low","value":"low"}]}}]})"));
        Expect(models == aic::Json::parse(
                             R"([{"value":"grok-4.7","displayName":"Grok 4.7","description":"d","supportedEffortLevels":["xhigh","low"]}])"),
               "grok's models in the window's shape");
        Expect(aic::GrokModelList(aic::Json::object()).empty(), "no list is an empty one");
    }
    {
        const std::string busy = aic::GrokTurnFailure(
            "Rate limited: API error (status 429 Too Many Requests): resource-exhausted: The model is currently at capacity due to high demand.");
        Expect(busy.starts_with("Серверы Grok перегружены (429)"), "xAI at capacity reads in Russian");
        const std::string other = "Grok: API error (status 429 Too Many Requests): slow down";
        Expect(aic::GrokTurnFailure(other) == other, "another failure keeps its words");
    }
    return failures == 0 ? 0 : 1;
}
