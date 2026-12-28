#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <wil/resource.h>

#include "core/agent_process.h"
#include "core/claude_process.h"
#include "core/loopback_server.h"

namespace aic {

// grok.exe (Grok Build) as an ACP agent over stdio: `grok agent stdio`, JSON-RPC 2.0 one message per line.
// The chat window knows Claude's stream-json; this class translates ACP into it:
//   agent_message_chunk       -> stream_event (text_delta)
//   session/request_permission -> control_request can_use_tool   (answered through Respond)
//   tool_call_update          -> user / tool_result, or aic_tool for a web search (it asks nobody)
//   session/prompt's answer   -> result
// Our five tools reach Grok as an MCP server over HTTP on the loopback (LoopbackServer), and each request
// of it goes out as Claude's control_request mcp_message, so ToolHost serves both CLIs alike.
// Grok's own tools are cut down by the agent profile, a YAML list (a comma-separated line is ignored and every
// built-in tool is sent). What stays: read, search, list, edit, shell, the web, pictures, the MCP bridge and one
// helper. The web and Imagine are asked about as grok__<name> (GrokOwnTool). Empty effort is sent as low: with
// no flag grok.exe uses high.
// ClaudeOptions is reused: exe (grok.exe), cwd, proxy, model, effort, resume, appendSystemPrompt (the rules).
// The process gets GROK_AUTO_COMPACT_THRESHOLD_PERCENT=65, so a chat is summed up near 166k tokens instead of ~205k.
class GrokProcess : public AgentProcess {
public:
    GrokProcess() = default;
    ~GrokProcess() override;
    GrokProcess(const GrokProcess&) = delete;
    GrokProcess& operator=(const GrokProcess&) = delete;

    // Stops a running process first. Throws std::runtime_error when grok.exe cannot start.
    void Start(const ClaudeOptions& options, MessageHandler onMessage, ExitHandler onExit);
    void Stop() override;

    void SendUserText(std::string_view text) override;
    void SendUserContent(Json content) override;
    void Interrupt() override;
    void SetModel(const std::string& model) override;
    void Respond(const std::string& requestId, Json response) override;
    void RespondError(const std::string& requestId, std::string_view error) override;

    // Asks what the plan has left (ACP _x.ai/billing, what Grok's /usage shows); the answer comes as an aic_usage
    // message with the result under "billing". Nothing before the session is open.
    void RequestUsage();

private:
    using Callback = std::function<void(const Json& result, const Json& error)>;

    // JSON-RPC out.
    void Call(const char* method, Json params, Callback done);
    void Notify(const char* method, Json params);
    void Reply(const Json& id, Json result);
    void WriteLine(const Json& message);

    // In.
    void ReadLoop();
    void ReadErrors();
    void HandleLine(std::string_view line);
    void OnResponse(const Json& message);
    void OnNotification(const std::string& method, const Json& params);
    void OnRequest(const Json& id, const std::string& method, const Json& params);
    void OnUpdate(const Json& update);

    // The handshake and the turns.
    void OpenSession(const Json& initResult);
    void MarkReady();
    void Pump();
    void FinishTurn(const Json& result, const Json& error);
    void Emit(Json message);
    void EmitText(const std::string& text);
    void EmitToolResult(const Json& update);
    void EmitState(const char* state);
    std::string HandleMcpRequest(const std::string& body);
    void Watchdog();

    wil::unique_handle process_;
    wil::unique_handle job_;
    wil::unique_handle stdoutRead_;
    wil::unique_handle stderrRead_;
    std::thread reader_;
    std::thread errorReader_;  // joined by reader_
    std::thread watchdog_;
    std::atomic<bool> stopping_ = false;

    std::mutex writeMutex_;
    wil::unique_handle stdinWrite_;  // guarded by writeMutex_

    std::mutex stderrMutex_;
    std::string stderrTail_;  // guarded by stderrMutex_

    LoopbackServer server_;
    std::string token_;
    uint16_t serverPort_ = 0;
    std::wstring profilePath_;

    ClaudeOptions options_;
    MessageHandler onMessage_;
    ExitHandler onExit_;

    // Everything below: guarded by stateMutex_.
    std::mutex stateMutex_;
    std::condition_variable stateChanged_;
    int64_t nextId_ = 0;
    std::map<int64_t, Callback> calls_;
    std::string sessionId_;
    bool sessionOpen_ = false;   // session/new answered
    bool mcpReady_ = false;      // Grok has connected to our tools (or we stopped waiting for it)
    bool turnActive_ = false;
    std::string apiError_;       // the turn's real failure (retry_state failed), for the bare "Internal error"
    std::deque<Json> queue_;     // prompts (ACP content blocks) waiting for the session or the turn
    std::string pendingModel_;   // SetModel before the session was open
    bool textOpen_ = false;      // a streamed text block is running
    unsigned messageCounter_ = 0;
    std::string messageId_;
    unsigned permissionCounter_ = 0;
    std::map<std::string, Json> permissions_;  // our request id -> {id (the agent's), options, tool, input}
    std::vector<std::string> nativeReads_;    // toolCallId of a native read or grep: a line, not a card
    struct Refusal {  // a call of ours the user said no to: let through by ACP, refused by our MCP server
        std::string tool;     // our name: run_command
        Json input;
        std::string message;  // what Grok reads as the call's result
    };
    std::vector<Refusal> refusals_;
    unsigned mcpCounter_ = 0;
    struct McpWait {
        bool done = false;
        std::string reply;
    };
    std::map<std::string, McpWait> mcp_;
};

// grok.exe's model state (initialize's _meta.modelState, the params of _x.ai/models/update) in the shape the window
// reads Claude's models: value, displayName, description, supportedEffortLevels.
Json GrokModelList(const Json& modelState);

// What a failed turn says. xAI's "at capacity" 429 reads as a limit of the account and is not one; any other text
// stays as it is.
std::string GrokTurnFailure(std::string text);

// %USERPROFILE%\.grok\bin\grok.exe (the installer's place), else PATH; empty if none.
std::wstring FindGrokExe();

// One headless turn of grok.exe, for a title or a memory note. No tools, no memory, low effort, the fast model.
// `scratchName` is a single folder under %TEMP%: the call runs there, so it is not a chat of the project, and the
// session grok.exe writes for that folder is removed. grok.exe missing is "grok.exe not found". The fall back to
// claude.exe is AskCheap's (core/cheap_ask.h), not this.
struct GrokAsk {
    bool ok = false;
    std::string text;
    std::string error;
    int status = 0;  // the API's HTTP status when grok.exe reported one (402: the balance is spent)
};
GrokAsk AskGrok(const std::string& prompt, std::string_view systemPrompt, int timeoutSeconds,
                const std::atomic<bool>* cancel, std::wstring_view scratchName);

// The object of `--output-format json` taken out of a blob that also holds stderr (RunCli joins the two).
// ok only when stopReason is end_turn and text is not blank. Any other stop reason is a failure, one this client
// has not seen included: a new reason is not a success. A failed call prints {"type":"error","message":...}
// instead, its message often "Internal error: " and the API's own JSON; error is then that inner message and
// status its http_status.
struct GrokAskJson {
    bool ok = false;
    std::string text;
    std::string sessionId;
    std::string cwd;
    std::string error;
    int status = 0;
};
GrokAskJson ParseGrokAsk(std::string_view output);

}  // namespace aic
