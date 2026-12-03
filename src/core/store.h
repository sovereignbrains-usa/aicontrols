#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace aic {

struct SessionPart {
    std::string id;
    bool grok = false;
};

// A chat as claude.exe keeps it: ~\.claude\projects\<workspace>\<id>.jsonl; or as grok.exe does:
// ~\.grok\sessions\<workspace, %-encoded>\<id>\chat_history.jsonl.
struct SessionInfo {
    std::string id;      // a chat in parts: its newest one, the session it goes on in
    std::wstring title;  // the CLI's own title (custom, else the generated one); may be empty
    // When it was last used: the last message sent from here (chats.json), else its file's time. grok.exe rewrites
    // a chat's files when it only opens it, so their time alone moved chats up nobody wrote in.
    FILETIME modified{};
    bool grok = false;  // Grok's: only grok.exe can go on with it
    // A switch between Claude and Grok goes on in a new session of the other CLI, and the two are one chat
    // (chats.json). parts: its sessions saved in this workspace, oldest first, this one last. linked: every session
    // of the chat, a new one nothing is saved in yet too.
    std::vector<SessionPart> parts;
    std::vector<std::string> linked;
};

inline bool SameChat(const SessionInfo& chat, const std::string& id) {
    return !id.empty() && (chat.id == id || std::ranges::find(chat.linked, id) != chat.linked.end());
}

// The id that stays when a chat goes on in another session: its first part.
inline std::string ChatOrderId(const SessionInfo& chat) {
    return chat.linked.empty() ? chat.id : chat.linked.front();
}

// Compacted: the CLI summed up what came before (its summary in text, if it was found).
enum class EntryKind { User, Assistant, Tool, Compacted };

struct TranscriptImage {
    std::string mediaType;
    std::string base64;
};

struct TranscriptEntry {
    EntryKind kind = EntryKind::User;
    std::wstring text;  // the tool's name for EntryKind::Tool
    std::vector<TranscriptImage> images;  // EntryKind::User: the pictures sent with it
    // EntryKind::Tool: the call as it was made (the input as JSON text) and what came back.
    std::string toolId;
    std::string toolInput;
    std::wstring toolOutput;
    bool toolFailed = false;
    bool toolAnswered = false;
};

// How the sidebar lists projects. Recent: by the last message sent in any of their chats. Name: A to Z. Added: the
// order they were put on the list.
enum class ProjectOrder { Recent, Name, Added };

struct ProjectPlace {
    std::wstring folder;
    std::wstring name;
    uint64_t activity = 0;  // newest chat, FILETIME ticks
};

// `general` stays last (its own section, not a project among the others). Recent: the newest activity first, ties
// in the order given; the open project is not pulled up (29.10.2026: the list jumped under the pointer, and a chat
// was "lost" in it). Name is the user's language, ignoring case.
std::vector<ProjectPlace> OrderProjects(std::vector<ProjectPlace> projects, const std::wstring& general,
                                        ProjectOrder order);
// `ids` is the order the user dragged the chats into, each by ChatOrderId. Chats not named keep the order they
// already have and stay in front: a new chat, until it is dragged. Empty: the list is left as it was given.
void OrderChats(std::vector<SessionInfo>& chats, const std::vector<std::string>& ids);
ProjectOrder ParseProjectOrder(const std::string& text);  // unknown, and empty: Recent
const char* ProjectOrderId(ProjectOrder order);

// One folder's chats, once the user has dragged them. Absent: newest first.
struct ChatOrder {
    std::wstring folder;
    std::vector<std::string> ids;
};

struct Settings {
    std::string model;   // a value from the CLI's model list; empty: its default
    std::string effort;  // low … max; empty: the model's default
    // Claude's Ultracode: big tasks go to a script of many agents in the background (the Workflow tool).
    bool ultracode = false;
    // Claude's model list as last reported (JSON), so a start on a Grok model still offers the way back.
    std::string claudeModels;
    // Grok's fast tier (its "…-build-fast" model, twice the price): what the Grok row picks.
    bool grokFast = false;
    // "Позже" on the accounts' screen: it no longer opens by itself while the chosen agent can answer.
    bool connectLater = false;
    // A Windows toast and a taskbar flash when a turn ends or a tool waits, and this window is not in front.
    // An older file has no key: still on.
    bool notifyAway = true;
    // The CLI's HTTPS skips the bridge and the local proxies. A process already running keeps its path.
    bool directTraffic = false;
    // What runs without a card: "" asks before anything that changes something, "edits" writes files on this
    // computer unasked (commands and servers still ask), "all" asks nothing.
    std::string permissions;
    // The same for Grok's chats, apart (28.10.2026, his: Claude may ask nothing, Grok is not known to be safe yet).
    std::string grokPermissions;
    // The claude.ai connectors (Notion, Drive, Calendar…) and other MCP servers in every chat: their tools'
    // descriptions ride in every request (~140k tokens against ~7k without them, measured 22.10.2026), so off.
    bool connectors = false;
    // The plan's limits as last reported (the CLI reports them only once a turn has run), so the ring
    // is not empty at start. Percent -1: never seen; resets are Unix seconds.
    int sessionPercent = -1;
    long long sessionResets = 0;
    int weekPercent = -1;
    long long weekResets = 0;
    // The side panels' widths as the user dragged them, in DIPs; 0: the default.
    float sidebarWidth = 0;
    float terminalWidth = 0;
    // The folder the chats work in (empty: DefaultWorkspace).
    std::wstring workspace;
    // The sidebar's projects: the folders chats work in, in the order they were added (the general one,
    // DefaultWorkspace, is always there and not among them), and the ones folded there.
    std::vector<std::wstring> projects;
    std::vector<std::wstring> closedProjects;
    // Which of those orders the sidebar shows. The list above stays the added order, so "added" can come back.
    ProjectOrder projectOrder = ProjectOrder::Recent;
    // A folder whose chats the user has dragged. Missing: that folder stays newest first.
    std::vector<ChatOrder> chatOrder;
    // The Claude model before the last move to Grok: a Claude chat opened from the history goes on in it.
    // Empty: the CLI's default.
    std::string claudeModel;
    // A chat to open again at the next start (set by an update, which restarts the client); cleared once opened.
    std::string reopen;
};

// The old SSH Client's workspace while both clients live side by side: Claude's memory and the
// chat history are keyed by this folder. Falls back to the profile folder.
std::wstring DefaultWorkspace();

// Claude's memory for a workspace: ~\.claude\projects\<workspace>\memory.
std::wstring MemoryFolder(const std::wstring& workspace);
// The one memory every project's chats share (the CLI is pointed at it with autoMemoryDirectory): the general
// workspace's, which is kept in its own repository.
std::wstring SharedMemoryFolder();

// Where grok.exe keeps a workspace's chats, a folder each: the one there, else the one it would make.
std::wstring GrokHistoryFolder(const std::wstring& workspace);

// Claude's chats and Grok's, newest first. A Grok session nothing was said in is left out: each start opens one.
std::vector<SessionInfo> ListSessions(const std::wstring& workspace);
std::wstring SessionTitle(const std::wstring& workspace, const std::string& id);
// Moves a chat to the Recycle Bin: its transcript and the folder the CLI keeps beside it (Grok's: its folder).
// False if it could not. A chat in parts loses its line in chats.json; each part is deleted by its own id.
bool DeleteSession(const std::wstring& workspace, const std::string& id);

// A chat kept to be read before it is gone: %APPDATA%\AIControls\archive\<id>\ (tests: SetArchiveRoot).
// The live files stay until something else removes them. The copy is every file DeleteSession would take
// (the transcript, the folder beside it, Grok's folder), for every part, plus manifest.json.
struct ArchivedChat {
    std::string id;  // the chat's newest session, and the archive folder's name
    std::wstring title;
    std::wstring folder;  // the project it was in
    uint64_t first = 0;   // FILETIME ticks: the earliest file, and the latest
    uint64_t last = 0;
    std::vector<SessionPart> parts;
};

// Tests: their own archive, not the user's. Empty: the real one again.
void SetArchiveRoot(const std::wstring& folder);
// Tests: the next ArchiveChat fails once this many parts have been copied. -1: do not fail.
void SetArchiveFailAfter(int copiedParts);
std::wstring ArchiveRoot();

// Copies the chat. False: the copy did not finish, nothing was left behind, and the live chat was not touched.
bool ArchiveChat(const std::wstring& workspace, const SessionInfo& session);
// The copy of a delete that was taken back: the archive folder goes, the live chat stays.
bool DiscardArchive(const std::string& id);
// The files go back into the project's history and the line into chats.json; the archive copy then goes.
// False: a live file was already there, or the copy could not be read. Nothing is overwritten.
bool RestoreArchivedChat(const std::string& id);
// Newest first. A folder that is not a finished copy is left out.
std::vector<ArchivedChat> ListArchivedChats();
// The ids in the ```archive fence of archive\digest.md. A missing file, or no fence: none.
std::vector<std::string> ChatsNamedInDigest();
// Gone from the archive (to the Recycle Bin). Refuses unless the chat is named in the digest, or `force`.
bool PurgeArchivedChat(const std::string& id, bool force);
// One part of an archived chat, as LoadTranscript reads a live one.
std::vector<TranscriptEntry> LoadArchivedPart(const std::string& archiveId, const std::string& partId, bool grok,
                                              size_t limit, bool& truncated);
// Moves a chat to another project: its transcript and its folder go to that workspace's history, where the CLI
// resumes it (checked 22.10.2026: the whole conversation comes back). False if it could not; nothing is lost then.
// Grok's chats are not moved (false): grok.exe keeps them by folder, and its resume elsewhere is not checked.
bool MoveSession(const std::wstring& from, const std::wstring& to, const std::string& id);
// Gives a chat its own title the way the CLI's /rename does: a custom-title entry appended to its file
// (the newest one wins, over the generated title too). Grok's: a file of ours in its folder, its own left as they are.
// A chat in parts takes it in chats.json too: its title is otherwise its first part's.
bool RenameSession(const std::wstring& workspace, const std::string& id, const std::wstring& title);
// Whether a chat is named other than by its first message: a rename, a generated title, a chat in parts.
bool HasOwnTitle(const std::wstring& workspace, const std::string& id);
// A title from what the chat is about (title_writer), kept as the CLI's generated one: below a rename, and not
// written if the chat has a title of its own by now.
bool SetGeneratedTitle(const std::wstring& workspace, const std::string& id, const std::wstring& title);

// The chats' own index, %APPDATA%\AIControls\chats.json: which sessions are one chat, and when each was last used.
// A message sent in chat `id` at `ticks` (FILETIME): it goes up the list, and stays put whatever the CLI does to its
// files after.
void NoteChatActive(const std::string& id, uint64_t ticks);
// Chat `id` is opened, last used at `ticks` as listed: its place is kept before grok.exe rewrites its files.
void NoteChatOpened(const std::string& id, uint64_t ticks);
// Chat `from` goes on in session `to`, of the other CLI: one chat from now on. Whatever followed `from` in the chat
// (a session left before anything was said in it) is dropped.
void LinkChats(const std::string& from, const std::string& to);
// Tests: an index of their own, not the user's.
void SetChatIndexFile(const std::wstring& file);
// The last `limit` entries of a chat, for showing it again before it is resumed.
std::vector<TranscriptEntry> LoadTranscript(const std::wstring& workspace, const std::string& id, size_t limit,
                                            bool& truncated);
// The chat so far, for the other CLI after a switch (its parts oldest first, each Grok's or not): the newest summary
// of a compaction (its text on the mark), which holds all before it, then the words said after it as they were, the
// oldest of them left out past `longest` characters (29.10.2026: not the last 80 000 characters whatever they were).
// Empty: nothing was said.
std::wstring ChatSoFar(const std::vector<std::pair<bool, std::vector<TranscriptEntry>>>& parts, size_t longest);

Settings LoadSettings();
void SaveSettings(const Settings& settings);
// A window that only shows samples (--gallery) must not write the settings of the real one.
void SetSettingsReadOnly(bool readOnly);
// Tests: a settings file of their own, not the user's. Empty: the real one again.
void SetSettingsFile(const std::wstring& file);

}  // namespace aic
