#pragma once

#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/claude_process.h"
#include "core/secrets.h"

namespace aic {

inline constexpr const char* kToolServer = "aic";  // the MCP server name: tools reach the model as mcp__aic__<name>

struct ToolResult {
    std::string text;
    bool isError = false;
    std::string imageBase64;  // a picture sent along as an MCP image block (screenshot); empty if none
    std::string imageType;    // image/png or image/jpeg
};

// What the approval card shows for a call.
struct ToolSummary {
    std::wstring title;   // "Выполнить команду", "Записать файл" …
    std::wstring detail;  // the command, the path and the text — what the user is agreeing to
};

// A tool's name as the model sees it (mcp__aic__run_command) → ours (run_command); empty if it is not ours.
std::string OwnToolName(const std::string& fullName);
// Grok's own tools that its agent profile lets through: the web and Imagine (web_search, web_fetch, image_gen,
// image_edit, image_to_video, reference_to_video). GrokProcess hands them on as grok__<name>.
inline constexpr const char* kGrokToolPrefix = "grok__";
bool GrokOwnTool(const std::string& name);
// grok__image_gen → image_gen. Also Grok's own file and shell tools (search_replace, write,
// run_terminal_command). Empty for anything else. A permission for one of those used to be refused at once
// as "not an AIControls tool", and that refusal is reject_once, which cancels every other call of the step.
std::string GrokToolName(const std::string& fullName);
bool GrokClientTool(const std::string& name);
// read_file and grep run inside grok.exe and ask nobody. The feed shows a line. Not GrokOwnTool: that path is
// the web and Imagine, which become cards.
bool GrokNativeRead(const std::string& name);
// The tools that change nothing: reading and listing files, and this client's chats.
bool ReadOnlyTool(const std::string& name);
// Reads and lists inside the chat's folder do not ask. A path outside that folder, another project's chats,
// Google Drive, commands and writes wait. Anything aimed at a server (`on`) waits too. An empty workspace asks.
bool ToolNeedsApproval(const std::string& name, const Json& input = Json::object(),
                       std::wstring_view workspace = {});
// The "Auto" permission mode: edits inside the chat's folder, Grok's pictures, and commands that look harmless
// and stay in that folder go without asking. Deleting, installing, the network, secrets, the system, videos,
// a path outside the folder and anything aimed at a server still wait.
bool AutoAllows(const std::string& name, const Json& input, std::wstring_view workspace = {});
// True when a write names at least one path and every one of them stays inside the chat's folder. `on` is not.
bool WriteStaysInside(const Json& input, std::wstring_view workspace);
ToolSummary SummarizeTool(const std::string& name, const Json& input);
// The name of the secret that holds a server's password, "ssh user@host[:port]", for what the user typed as a
// secret's name ("ssh root@1.2.3.4", or "root@1.2.3.4" alone); empty when it names no server. `on` with that
// server logs in with the password when no key works.
std::string ServerSecretName(std::string_view text);
// The memory index as Grok receives it: each line kept, a long one cut to a short hook on a UTF-8 boundary.
std::string ShortMemoryIndex(const std::string& index);

// Ultracode (Claude's Workflow tool). What a run is about: the description in the script's `meta`, else its name,
// else the script file it repeats; empty when none of them is there.
std::wstring WorkflowDescription(const Json& input);
// "агентов: 2 · вызовов: 4 · токенов: 4,4 тыс. · 3 с"; a part that is zero or unknown (negative) is left out.
std::wstring WorkflowTally(long long agents, long long toolUses, long long tokens, long long ms);
// The run so far, from the CLI's task_progress: phases with their agents under them (✓ done, ✗ failed, ● running
// with its last tool), then `tally`. `progress` holds workflow_phase / workflow_agent entries.
std::wstring WorkflowProgressText(const Json& progress, const std::wstring& tally);
// One task_progress folded into what came before: an entry replaces the one of its type and index, a
// workflow_agent_tool_calls count goes onto its agent.
void MergeWorkflowProgress(Json& progress, const Json& update);
// The user message the CLI writes to the chat when a background run ends ("<task-notification>…"): the call it
// ends, and what its card says. Nothing when the text is not one.
struct WorkflowEnd {
    std::string toolUseId;
    std::wstring output;
    bool failed = false;
};
std::optional<WorkflowEnd> ParseTaskNotification(std::string_view text);
// The card's last words on a run: "Остановлено" / the CLI's summary when it did not complete, then the tally.
std::wstring WorkflowEndText(const std::string& status, const std::string& summary, const std::wstring& tally);

// The tools: run_command, read_file, write_file, edit_file, list_directory (the five work on a server too), and
// list_chats and read_chat for the client's own chats.
class Tools {
public:
    Tools(SecretStore& secrets, std::wstring cwd);

    Json Definitions() const;  // the MCP tools/list payload; run_command names the stored secrets
    // What the model is told about this client, appended to the CLI's system prompt.
    static std::string SystemPrompt();
    // The same for Grok. Native file reads and web search are off; those go through search_tool then use_tool,
    // or through run_terminal_command. MCP is how reads, Drive and chats reach this client.
    static std::string GrokSystemPrompt();
    // Blocks until done; `cancel` stops a running command. Output is scrubbed of secret values.
    ToolResult Execute(const std::string& name, const Json& input, const std::atomic<bool>& cancel) const;

    // The chat's folder changes on the window's thread while tool calls read it on theirs.
    void SetCwd(std::wstring cwd) {
        std::lock_guard lock(cwdMutex_);
        cwd_ = std::move(cwd);
    }
    std::wstring Cwd() const {
        std::lock_guard lock(cwdMutex_);
        return cwd_;
    }

private:
    ToolResult RunCommand(const Json& input, const std::atomic<bool>& cancel) const;
    // Any of the five on a server, through the system ssh.exe (by key or by its stored password, no prompts).
    ToolResult ExecuteOn(const std::string& on, const std::string& name, const Json& input,
                         const std::atomic<bool>& cancel) const;
    ToolResult ReadFile(const Json& input) const;
    ToolResult WriteFile(const Json& input) const;
    ToolResult EditFile(const Json& input) const;
    ToolResult ListDirectory(const Json& input) const;
    ToolResult Screenshot(const Json& input) const;
    ToolResult Browser(const Json& input, const std::atomic<bool>& cancel) const;  // Edge with its own profile
    ToolResult ListChats(const Json& input) const;
    ToolResult ReadChat(const Json& input) const;
    std::vector<std::wstring> Projects(const std::string& project) const;  // the given one, else this chat's folder
    std::wstring Resolve(const std::string& path) const;

    SecretStore& secrets_;
    mutable std::mutex cwdMutex_;
    std::wstring cwd_;  // guarded by cwdMutex_: use Cwd()
};

// Answers the CLI's mcp_message requests (initialize, tools/list, tools/call) for our server. A call runs
// on its own thread; `reply` is called from there with the request id and the control_response payload.
class ToolHost {
public:
    using Reply = std::function<void(const std::string& requestId, Json response)>;
    // After a call's reply went out, with the CLI's tool_use id for it (params._meta "claudecode/toolUseId"):
    // a subagent's calls come back to the CLI only, never as a tool_result in the stream, so their cards learn
    // they are done from here. Runs on the call's thread.
    using Done = std::function<void(const std::string& toolUseId, const ToolResult& result)>;

    ToolHost(Tools& tools, Reply reply, Done done = {});
    ~ToolHost();
    ToolHost(const ToolHost&) = delete;
    ToolHost& operator=(const ToolHost&) = delete;

    void HandleMcp(const std::string& requestId, const Json& request);
    // Stops running commands; their replies still go out (as errors), the CLI is waiting for them.
    void CancelAll();
    // Stops the one running call of this tool with this input (the card's "Прервать"): its reply goes out as an
    // error and the model's turn goes on. False when no such call is running.
    bool CancelOne(const std::string& name, const Json& input);

private:
    void Reap();

    struct Job {
        std::thread thread;
        std::atomic<bool> done = false;
        std::atomic<bool> cancel = false;
        std::string name;  // what it runs, to find it from its card
        Json arguments;
    };

    Tools& tools_;
    Reply reply_;
    Done done_;
    std::mutex mutex_;
    std::list<Job> jobs_;  // guarded by mutex_
};

}  // namespace aic
