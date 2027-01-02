#include "core/tools.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <wil/resource.h>

#include "core/ask.h"
#include "core/attachment.h"
#include "core/browser.h"
#include "core/chat_export.h"
#include "core/gdrive.h"
#include "core/reminders.h"
#include "core/store.h"

namespace aic {
namespace {

namespace fs = std::filesystem;

// What a call hands the model stays in the chat and is read again by every later turn: kept small, the
// rest reachable (a file read on with offset; 22.10.2026, the limits).
constexpr size_t kReadLimit = 400'000;      // bytes fetched from a server at most
constexpr size_t kReadLines = 2'000;        // lines of a file per read ...
constexpr size_t kReadBytes = 60'000;       // ... and bytes
constexpr size_t kOutputKeepHead = 6'000;   // a long command output keeps its start ...
constexpr size_t kOutputKeepTail = 24'000;  // ... and, more of it, its end
constexpr size_t kOutputHardCap = 16u << 20;
constexpr size_t kListLimit = 500;
constexpr int kDefaultTimeout = 120;
constexpr int kMaxTimeout = 900;

ToolResult Error(std::string text) {
    return ToolResult{std::move(text), true};
}

std::string StringArg(const Json& input, const char* key) {
    return JsonStr(input, key);
}

bool BoolArg(const Json& input, const char* key) {
    const Json& value = JsonAt(input, key);
    return value.is_boolean() && value.get<bool>();
}

std::string Base64Bytes(std::string_view bytes) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
    const size_t size = bytes.size();
    std::string out;
    for (size_t i = 0; i < size; i += 3) {
        const unsigned chunk = (static_cast<unsigned>(data[i]) << 16) |
                               (i + 1 < size ? static_cast<unsigned>(data[i + 1]) << 8 : 0u) |
                               (i + 2 < size ? static_cast<unsigned>(data[i + 2]) : 0u);
        out += alphabet[(chunk >> 18) & 63];
        out += alphabet[(chunk >> 12) & 63];
        out += i + 1 < size ? alphabet[(chunk >> 6) & 63] : '=';
        out += i + 2 < size ? alphabet[chunk & 63] : '=';
    }
    return out;
}

// PowerShell's -EncodedCommand wants the script as UTF-16LE.
std::string Base64(const std::wstring& text) {
    return Base64Bytes(std::string_view(reinterpret_cast<const char*>(text.data()), text.size() * sizeof(wchar_t)));
}

bool ReadWhole(const fs::path& path, std::string& bytes) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

bool WriteWhole(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return file.good();
}

std::string WithCrLf(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) {
            out += '\r';
        }
        out += text[i];
    }
    return out;
}

size_t CountOccurrences(const std::string& text, const std::string& part) {
    size_t count = 0;
    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) {
        ++count;
    }
    return count;
}

std::string ReplaceAll(std::string text, const std::string& from, const std::string& to) {
    std::string out;
    size_t pos = 0;
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, pos)) {
        out.append(text, pos, at - pos);
        out += to;
        pos = at + from.size();
    }
    out.append(text, pos, std::string::npos);
    return out;
}

// PowerShell's "#< CLIXML" error stream (<S S="Error">text</S> pieces with _x000D_ escapes) as plain text.
std::string DecodeClixml(const std::string& output) {
    const size_t marker = output.find("#< CLIXML");
    if (marker == std::string::npos) {
        return output;
    }
    std::string text = output.substr(0, marker);
    constexpr std::string_view open = "<S S=\"Error\">";
    for (size_t at = output.find(open, marker); at != std::string::npos; at = output.find(open, at)) {
        const size_t start = at + open.size();
        const size_t end = output.find("</S>", start);
        if (end == std::string::npos) {
            break;
        }
        std::string piece = output.substr(start, end - start);
        for (const auto& [from, to] : {std::pair<const char*, const char*>{"_x000D__x000A_", "\n"},
                                       {"_x000D_", ""}, {"_x000A_", "\n"}, {"&lt;", "<"}, {"&gt;", ">"},
                                       {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}}) {
            piece = ReplaceAll(std::move(piece), from, to);
        }
        text += piece;
        at = end + 4;
    }
    return text;
}

// A long output without its middle.
std::string Shorten(std::string text) {
    if (text.size() <= kOutputKeepHead + kOutputKeepTail) {
        return text;
    }
    const size_t cut = text.size() - kOutputKeepHead - kOutputKeepTail;
    return text.substr(0, kOutputKeepHead) + std::format("\n… [{} bytes cut from the middle] …\n", cut) +
           text.substr(text.size() - kOutputKeepTail);
}

// offset (the first line, from 1) and limit (lines) of a read; 0: not given.
size_t LineArg(const Json& input, const char* key) {
    const Json& value = JsonAt(input, key);
    return value.is_number_integer() && value.get<long long>() > 0 ? static_cast<size_t>(value.get<long long>()) : 0;
}

// Lines of a file from `first` (1-based; `text` starts there), at most `limit` of them and kReadBytes; a note
// says where to read on when something is left. `total`: the file's lines, 0 when unknown.
std::string LineWindow(std::string_view text, size_t first, size_t limit, size_t total) {
    limit = limit == 0 ? kReadLines : limit;
    size_t end = 0;
    size_t lines = 0;
    while (end < text.size() && lines < limit) {
        const size_t newline = text.find('\n', end);
        const size_t next = newline == std::string_view::npos ? text.size() : newline + 1;
        if (next > kReadBytes) {
            if (lines == 0) {  // one line longer than the whole budget: its start
                end = kReadBytes;
                lines = 1;
            }
            break;
        }
        end = next;
        ++lines;
    }
    std::string out(text.substr(0, end));
    if (end < text.size()) {
        const size_t last = first + lines - 1;
        if (!out.ends_with('\n')) {
            out += '\n';
        }
        out += total > 0 ? std::format("… [lines {}–{} of {} shown; read on with offset={}]", first, last, total, last + 1)
                         : std::format("… [lines {}–{} shown; read on with offset={}]", first, last, last + 1);
    }
    return out;
}

size_t LineCount(std::string_view text) {
    const size_t count = static_cast<size_t>(std::ranges::count(text, '\n'));
    return text.empty() || text.ends_with('\n') ? count : count + 1;
}

// A read's window (offset, limit) of a text: a file's or a chat's (`what`).
ToolResult ReadWindow(std::string_view bytes, const Json& input, const char* what) {
    const size_t first = std::max<size_t>(LineArg(input, "offset"), 1);
    size_t start = 0;
    for (size_t line = 1; line < first && start < bytes.size(); ++line) {
        const size_t newline = bytes.find('\n', start);
        start = newline == std::string_view::npos ? bytes.size() : newline + 1;
    }
    const size_t total = LineCount(bytes);
    if (start >= bytes.size() && first > 1) {
        return ToolResult{std::format("The {} has {} lines; offset {} is past its end", what, total, first), true};
    }
    return ToolResult{LineWindow(bytes.substr(start), first, LineArg(input, "limit"), total), false};
}

// The start of a text for a card: whole lines when a line ends in the last quarter, never half a UTF-8 letter
// (a cut one showed as garbage), and how many lines are left out, so a long edit does not look cut by mistake.
std::string Truncated(const std::string& text, size_t limit) {
    if (text.size() <= limit) {
        return text;
    }
    size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    if (const size_t newline = text.rfind('\n', cut); newline != std::string::npos && newline >= limit * 3 / 4) {
        cut = newline;
    }
    const size_t rest = static_cast<size_t>(std::count(text.begin() + static_cast<std::ptrdiff_t>(cut), text.end(), '\n'));
    return text.substr(0, cut) + (rest > 1 ? std::format("\n… ещё строк: {}", rest) : std::string("…"));
}

Json Schema(Json properties, Json required) {
    return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)}};
}

// user@host[:port] as ssh takes it. Anything that could be read as an option or a shell word is refused.
struct Target {
    std::string host;    // user@host
    std::string port;    // empty: ssh's default
    std::string secret;  // "ssh user@host" when the user stored its password; empty: keys only
};

std::optional<Target> ParseTarget(std::string_view on) {
    if (on.empty() || on.size() > 255 || on.front() == '-') {
        return std::nullopt;
    }
    Target target;
    std::string_view host = on;
    if (const size_t colon = on.rfind(':'); colon != std::string_view::npos && on.find(':') == colon) {
        const std::string_view port = on.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string_view::npos) {
            return std::nullopt;
        }
        target.port = port;
        host = on.substr(0, colon);
    }
    const size_t at = host.find('@');
    if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-@") !=
                            std::string_view::npos ||
        (at != std::string_view::npos && (at == 0 || at + 1 == host.size() || host.find('@', at + 1) != std::string_view::npos ||
                                          host[at + 1] == '-'))) {
        return std::nullopt;
    }
    target.host = host;
    return target;
}

// A POSIX shell word for `text`: single-quoted, so nothing in it is interpreted.
std::string ShQuote(std::string_view text) {
    std::string out = "'";
    for (const char c : text) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    return out + "'";
}

// The same for a path; a leading ~ still means the home folder.
std::string ShPath(std::string_view path) {
    if (path == "~") {
        return "\"$HOME\"";
    }
    if (path.starts_with("~/")) {
        return "\"$HOME\"" + ShQuote(path.substr(1));
    }
    return ShQuote(path);
}

enum class End { Exited, TimedOut, Stopped };

struct ProcessResult {
    std::string error;   // set when the process could not be started
    std::string output;  // stdout and stderr together, without a BOM
    DWORD code = 1;
    End end = End::Exited;
    long long ms = 0;
};

// Runs a command line to its end, to the timeout or to `cancel`, with `input` on its stdin (NUL when empty:
// a command that waits for input ends instead of hanging). Whatever it leaves running dies with it.
ProcessResult RunProcess(std::wstring commandLine, std::vector<wchar_t> environment, const std::wstring& dir,
                         int timeout, const std::string& input, const std::atomic<bool>& cancel) {
    ProcessResult result;
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    wil::unique_handle outRead, outWrite;
    if (!CreatePipe(outRead.put(), outWrite.put(), &inheritable, 1 << 16)) {
        result.error = "CreatePipe failed";
        return result;
    }
    SetHandleInformation(outRead.get(), HANDLE_FLAG_INHERIT, 0);
    wil::unique_handle inRead, inWrite;
    if (input.empty()) {
        inRead.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!inRead) {
            result.error = "Cannot open NUL";
            return result;
        }
    } else {
        if (!CreatePipe(inRead.put(), inWrite.put(), &inheritable, 1 << 16)) {
            result.error = "CreatePipe failed";
            return result;
        }
        SetHandleInformation(inWrite.get(), HANDLE_FLAG_INHERIT, 0);
    }

    SIZE_T attributesSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributesSize);
    std::vector<std::byte> attributesBuffer(attributesSize);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributesBuffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributesSize)) {
        result.error = "InitializeProcThreadAttributeList failed";
        return result;
    }
    auto deleteAttributes = wil::scope_exit([&] { DeleteProcThreadAttributeList(attributes); });
    std::array<HANDLE, 2> inherited{inRead.get(), outWrite.get()};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                   sizeof(inherited), nullptr, nullptr)) {
        result.error = "UpdateProcThreadAttribute failed";
        return result;
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = inRead.get();
    startup.StartupInfo.hStdOutput = outWrite.get();
    startup.StartupInfo.hStdError = outWrite.get();
    startup.lpAttributeList = attributes;

    wil::unique_handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) {
        result.error = "CreateJobObject failed";
        return result;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits));

    const auto started = std::chrono::steady_clock::now();
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                            EXTENDED_STARTUPINFO_PRESENT,
                        environment.data(), dir.empty() ? nullptr : dir.c_str(), &startup.StartupInfo, &info)) {
        result.error = std::format("Cannot start the process (error {}); cwd: {}", GetLastError(), ToUtf8(dir));
        return result;
    }
    wil::unique_handle process(info.hProcess);
    const wil::unique_handle thread(info.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get())) {
        TerminateProcess(process.get(), 1);
        result.error = "AssignProcessToJobObject failed";
        return result;
    }
    ResumeThread(thread.get());
    outWrite.reset();  // ours; without closing it the reader never sees the end
    inRead.reset();

    std::string& output = result.output;
    std::thread reader([&] {
        std::array<char, 8192> chunk{};
        DWORD got = 0;
        while (::ReadFile(outRead.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr) && got > 0) {
            if (output.size() < kOutputHardCap) {
                output.append(chunk.data(), got);
            }
        }
    });
    std::thread writer([&] {
        size_t sent = 0;
        while (inWrite && sent < input.size()) {  // ends with an error once the process is gone
            DWORD put = 0;
            if (!::WriteFile(inWrite.get(), input.data() + sent, static_cast<DWORD>(std::min<size_t>(input.size() - sent, 1 << 16)),
                             &put, nullptr) ||
                put == 0) {
                break;
            }
            sent += put;
        }
        inWrite.reset();  // the end of the input
    });

    const auto deadline = started + std::chrono::seconds(timeout);
    for (;;) {
        if (WaitForSingleObject(process.get(), 100) == WAIT_OBJECT_0) {
            break;
        }
        if (cancel.load()) {
            result.end = End::Stopped;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            result.end = End::TimedOut;
            break;
        }
    }
    GetExitCodeProcess(process.get(), &result.code);
    TerminateJobObject(job.get(), 1);
    reader.join();
    writer.join();

    result.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (output.starts_with("\xEF\xBB\xBF")) {
        output.erase(0, 3);
    }
    return result;
}

// The text a command's result is reported as: how it ended, then its output.
ToolResult Describe(const ProcessResult& run, int timeout, bool clixml) {
    if (!run.error.empty()) {
        return Error(run.error);
    }
    std::string header;
    switch (run.end) {
        case End::Exited:
            header = std::format("[exit code {}, {} ms]", static_cast<int>(run.code), run.ms);
            break;
        case End::TimedOut:
            header = std::format("[timed out after {} s, killed]", timeout);
            break;
        case End::Stopped:
            header = "[stopped by the user, killed]";
            break;
    }
    return ToolResult{header + "\n" + Shorten(clixml ? DecodeClixml(run.output) : run.output),
                      run.end != End::Exited || run.code != 0};
}

// Runs `script` on a server through the system ssh.exe, with no prompts: by key, or by the password stored
// for it (target.secret). ssh gets that password through SSH_ASKPASS. AIC_ASKPASS is a one-shot ticket, not
// the secret's name. A new host's key is remembered. When scriptOnStdin is set, the script is ssh's stdin, so
// a command's values never sit on ssh's command line. Otherwise the script travels as base64 in the remote
// command and stdin is `input` (a file's bytes).
ProcessResult RunSsh(const Target& target, const std::string& script, const std::string& input, int timeout,
                     const std::atomic<bool>& cancel, bool scriptOnStdin = false) {
    const std::string remote =
        scriptOnStdin ? "B=$(command -v bash || echo sh); exec $B -s"
                      : "B=$(command -v bash || echo sh); $B -c \"$(printf %s " + Base64Bytes(script) + " | base64 -d)\"";
    std::wstring line = L"ssh.exe -T -o ConnectTimeout=15 -o ServerAliveInterval=15 -o StrictHostKeyChecking=accept-new";
    std::vector<std::pair<std::wstring, std::wstring>> environment;
    if (target.secret.empty()) {
        line += L" -o BatchMode=yes";
    } else {  // keys first, then the password once: a wrong one must not use up the server's tries
        line += L" -o NumberOfPasswordPrompts=1";
        environment = {{L"SSH_ASKPASS", OwnExe()}, {L"SSH_ASKPASS_REQUIRE", L"force"}};
        if (const std::wstring ticket = ArmAskPass(target.secret); !ticket.empty()) {
            environment.emplace_back(L"AIC_ASKPASS", ticket);
        }
    }
    if (!target.port.empty()) {
        line += L" -p " + ToWide(target.port);
    }
    line += L" " + ToWide(target.host) + L" \"";
    for (const char c : remote) {
        if (c == '"') {
            line += L'\\';
        }
        line += static_cast<wchar_t>(c);
    }
    line += L'"';
    if (line.size() > 30000) {
        ProcessResult too;
        too.error = "The command is too long for ssh's command line; put it in a file with write_file and run that";
        return too;
    }
    return RunProcess(std::move(line), MakeEnvironmentBlock(environment), L"", timeout, scriptOnStdin ? script : input,
                      cancel);
}

// What an edit_file call does to `text`; false with `error` when it cannot be done.
bool ApplyEdit(std::string& text, const Json& input, const std::string& where, size_t& count, std::string& error) {
    std::string from = StringArg(input, "old_string");
    std::string to = StringArg(input, "new_string");
    if (from.empty()) {
        error = "path and a non-empty old_string are required";
        return false;
    }
    count = CountOccurrences(text, from);
    // A CRLF file edited with LF text: the same edit in the file's own line endings.
    if (count == 0 && text.find("\r\n") != std::string::npos && from.find('\n') != std::string::npos) {
        from = WithCrLf(from);
        to = WithCrLf(to);
        count = CountOccurrences(text, from);
    }
    if (count == 0) {
        error = "old_string not found in " + where;
        return false;
    }
    if (count > 1 && !BoolArg(input, "replace_all")) {
        error = std::format("old_string occurs {} times; add context or set replace_all", count);
        return false;
    }
    text = ReplaceAll(std::move(text), from, to);
    return true;
}

// A name that is a variable everywhere, $NAME in bash and $env:NAME in PowerShell; any other is a secret's name still.
bool PlainName(std::string_view name) {
    return !name.empty() && !(name[0] >= '0' && name[0] <= '9') &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string_view::npos;
}

// {{secret:NAME}} becomes $env:AIC_Sn (PowerShell) or $AIC_Sn (a remote shell). The value goes into `overrides`
// and never into the script. The same name reuses its slot. An unknown name is listed and left in place.
void BindSecretSlots(const SecretStore& secrets, bool powershell, std::string& command,
                     std::vector<std::pair<std::wstring, std::wstring>>& overrides, std::vector<std::string>& missing) {
    constexpr std::string_view open = "{{secret:";
    std::vector<std::string> slots;
    std::string out;
    out.reserve(command.size());
    size_t pos = 0;
    while (pos < command.size()) {
        const size_t start = command.find(open, pos);
        const size_t end = start == std::string::npos ? start : command.find("}}", start + open.size());
        if (end == std::string::npos) {
            out.append(command, pos);
            break;
        }
        out.append(command, pos, start - pos);
        const std::string name = command.substr(start + open.size(), end - start - open.size());
        const auto found = std::ranges::find(slots, name);
        if (found != slots.end()) {
            const size_t index = static_cast<size_t>(found - slots.begin());
            out += powershell ? "$env:AIC_S" : "$AIC_S";
            out += std::to_string(index);
        } else if (const std::optional<std::string> value = secrets.Get(name)) {
            const size_t index = slots.size();
            slots.push_back(name);
            overrides.emplace_back(ToWide("AIC_S" + std::to_string(index)), ToWide(*value));
            out += powershell ? "$env:AIC_S" : "$AIC_S";
            out += std::to_string(index);
        } else {
            missing.push_back(name);
            out.append(command, start, end + 2 - start);
        }
        pos = end + 2;
    }
    command = std::move(out);
}

// The command, the secrets and the timeout of a run_command call; false with `error` when it cannot run.
// `powershell` binds placeholders to $env:AIC_Sn; a remote shell binds them to $AIC_Sn.
bool PrepareCommand(const SecretStore& secrets, const Json& input, std::string& command,
                    std::vector<std::pair<std::wstring, std::wstring>>& overrides, int& timeout, bool powershell,
                    ToolResult& error) {
    command = StringArg(input, "command");
    if (command.empty()) {
        error = Error("command is required");
        return false;
    }
    std::vector<std::string> names;
    if (const Json& list = JsonAt(input, "env_secrets"); list.is_array()) {
        for (const Json& item : list) {
            if (item.is_string()) {
                names.push_back(item.get<std::string>());
            }
        }
    }
    for (const std::string& name : names) {
        if (name.find('=') != std::string::npos) {  // Windows cannot name a variable so; {{secret:NAME}} can
            error = Error("The secret \"" + name + "\" cannot be an environment variable: write {{secret:" + name +
                          "}} in the command instead. Nothing was run.");
            return false;
        }
    }
    std::vector<std::string> missing;
    overrides = secrets.Environment(names, missing);
    BindSecretSlots(secrets, powershell, command, overrides, missing);
    if (!missing.empty()) {
        std::string text = "Unknown secret(s):";
        for (const std::string& name : missing) {
            text += " " + name;
        }
        error = Error(text + ". Nothing was run.");
        return false;
    }
    timeout = kDefaultTimeout;
    if (const Json& value = JsonAt(input, "timeout_seconds"); value.is_number_integer()) {
        timeout = std::clamp(value.get<int>(), 1, kMaxTimeout);
    }
    return true;
}

// \\?\ and \\?\UNC\ come off, slashes become backslashes, and a trailing separator stays only on a drive root.
std::wstring StripExtended(std::wstring path) {
    if (path.starts_with(L"\\\\?\\UNC\\")) {
        path.replace(0, 8, L"\\\\");
    } else if (path.starts_with(L"\\\\?\\")) {
        path.erase(0, 4);
    }
    for (wchar_t& c : path) {
        if (c == L'/') {
            c = L'\\';
        }
    }
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

// `root` contains `full`: the same path, or a longer one that continues with a separator. C:\work\proj does not
// contain C:\work\proj2. A drive root (C:\) does contain C:\work.
bool SamePrefix(std::wstring full, std::wstring root) {
    full = StripExtended(std::move(full));
    root = StripExtended(std::move(root));
    if (root.empty() || full.size() < root.size()) {
        return false;
    }
    if (CompareStringOrdinal(full.c_str(), static_cast<int>(root.size()), root.c_str(), static_cast<int>(root.size()),
                             TRUE) != CSTR_EQUAL) {
        return false;
    }
    if (full.size() == root.size() || root.back() == L'\\' || root.back() == L'/') {
        return true;
    }
    const wchar_t next = full[root.size()];
    return next == L'\\' || next == L'/';
}

// The path with an existing symlink in an ancestor followed. A file that is not there yet still resolves: walk
// up to an ancestor that exists, canonicalise that, and put the missing tail back.
std::wstring Canonical(const fs::path& input) {
    std::vector<fs::path> tail;
    fs::path cursor = input.lexically_normal();
    std::error_code error;
    while (!cursor.empty()) {
        error.clear();
        if (fs::exists(cursor, error) && !error) {
            break;
        }
        const fs::path name = cursor.filename();
        if (!name.empty() && name != L"." && name != L"..") {
            tail.push_back(name);
        }
        const fs::path parent = cursor.parent_path();
        if (parent.empty() || parent == cursor) {
            break;
        }
        cursor = parent;
    }
    fs::path base = cursor;
    error.clear();
    if (!cursor.empty() && fs::exists(cursor, error) && !error) {
        error.clear();
        const fs::path canon = fs::weakly_canonical(cursor, error);
        if (!error) {
            base = canon;
        }
    }
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        base /= *it;
    }
    return base.lexically_normal().wstring();
}

// A path stays in the chat's folder. Empty inputs do not. A drive-relative path (C:foo) does not. `..` that
// leaves the folder does not. A symlink that points out does not. A relative path is resolved against `workspace`.
bool PathInsideWorkspace(std::wstring_view raw, std::wstring_view workspace) {
    if (workspace.empty() || raw.empty()) {
        return false;
    }
    const fs::path path{std::wstring(raw)};
    if (path.has_root_name() && !path.is_absolute()) {
        return false;
    }
    fs::path joined = path.is_absolute() ? path : fs::path(workspace) / path;
    joined = joined.lexically_normal();
    for (const fs::path& part : joined) {
        if (part == L"..") {
            return false;
        }
    }
    return SamePrefix(Canonical(joined), Canonical(fs::path(workspace)));
}

// Every path the call names stays in the folder. An empty field is this folder. An empty workspace does not.
bool ReadStaysInside(const Json& input, std::wstring_view workspace) {
    if (workspace.empty()) {
        return false;
    }
    for (const char* key : {"path", "file_path", "target_file", "directory", "target_directory"}) {
        const std::string value = StringArg(input, key);
        if (!value.empty() && !PathInsideWorkspace(ToWide(value), workspace)) {
            return false;
        }
    }
    return true;
}

// A command's cwd, when it names one, stays in the folder. No cwd means the folder itself.
bool CommandStaysInside(const Json& input, std::wstring_view workspace) {
    if (workspace.empty()) {
        return false;
    }
    const std::string cwd = StringArg(input, "cwd");
    return cwd.empty() || PathInsideWorkspace(ToWide(cwd), workspace);
}

}  // namespace

std::string ServerSecretName(std::string_view text) {
    if (text.starts_with("ssh ")) {
        text.remove_prefix(4);
        text.remove_prefix(std::min(text.find_first_not_of(' '), text.size()));
    }
    // A user is required: a bare host would take GITHUB for a server.
    if (text.find('@') == std::string_view::npos || !ParseTarget(text)) {
        return {};
    }
    return "ssh " + std::string(text);
}

std::string OwnToolName(const std::string& fullName) {
    const std::string prefix = std::string("mcp__") + kToolServer + "__";
    return fullName.starts_with(prefix) ? fullName.substr(prefix.size()) : std::string();
}

bool GrokOwnTool(const std::string& name) {
    return name == "web_search" || name == "web_fetch" || name == "image_gen" || name == "image_edit" ||
           name == "image_to_video" || name == "reference_to_video";
}

bool GrokNativeRead(const std::string& name) {
    return name == "read_file" || name == "grep";
}

bool GrokClientTool(const std::string& name) {
    return GrokOwnTool(name) || GrokNativeRead(name) || name == "search_replace" || name == "write" ||
           name == "run_terminal_command" || name == "list_dir" || name == "todo_write";
}

std::string GrokToolName(const std::string& fullName) {
    if (!fullName.starts_with(kGrokToolPrefix)) {
        return {};
    }
    std::string name = fullName.substr(std::string_view(kGrokToolPrefix).size());
    return GrokClientTool(name) ? name : std::string();
}

bool ReadOnlyTool(const std::string& name) {
    return name == "read_file" || name == "grep" || name == "list_directory" || name == "list_dir" ||
           name == "list_chats" || name == "read_chat" || name == "drive_search" || name == "drive_read" ||
           name == "remind";  // the client's own list: nothing of the project changes
}

bool ToolNeedsApproval(const std::string& name, const Json& input, std::wstring_view workspace) {
    if (!StringArg(input, "on").empty()) {  // a server is not ours to look around in unasked
        return true;
    }
    if (name == "drive_search" || name == "drive_read") {
        return true;
    }
    if (name == "remind") {  // asked about, it would be missed: the panel of the limits shows and removes them
        return false;
    }
    if (name == "list_chats" || name == "read_chat") {
        if (workspace.empty()) {
            return true;
        }
        const std::string project = StringArg(input, "project");
        return !project.empty() && !PathInsideWorkspace(ToWide(project), workspace);
    }
    if (name == "read_file" || name == "grep" || name == "list_directory" || name == "list_dir") {
        return !ReadStaysInside(input, workspace);
    }
    return true;
}

namespace {

bool IsWordChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool HasWord(const std::string& text, const std::string& word) {
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
        const bool before = at == 0 || !IsWordChar(text[at - 1]);
        const bool after = at + word.size() >= text.size() || !IsWordChar(text[at + word.size()]);
        if (before && after) {
            return true;
        }
    }
    return false;
}

// A command that deletes, installs, reaches the network, another machine or the system: Auto asks about it.
bool RiskyCommand(std::string command) {
    std::ranges::transform(command, command.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::array kWords = {
        "rm", "rmdir", "rd", "del", "erase", "ri", "remove-item", "format", "diskpart", "shutdown", "restart-computer",
        "stop-process", "kill", "taskkill", "curl", "wget", "iwr", "irm", "invoke-webrequest", "invoke-restmethod",
        "iex", "invoke-expression", "ssh", "scp", "sftp", "reg", "sc", "net", "schtasks", "setx", "winget", "choco",
        "msiexec", "set-executionpolicy", "set-itemproperty", "new-itemproperty", "remove-itemproperty",
        "start-process", "runas", "cipher", "icacls", "takeown", "bcdedit", "sudo", "--force", "-force", "-recurse",
        "/s", "/f", "python", "python3", "py", "node", "nodejs", "pwsh", "powershell", "certutil", "bitsadmin",
        "copy-item", "mshta", "rundll32", "wscript", "cscript", "wsl", "bash", "invoke-command", "add-type",
        "start-bitstransfer"};
    static constexpr std::array kPhrases = {"git push", "git reset", "git clean", "git rebase", "git checkout --",
                                            "git branch -d", "git stash drop", "npm publish", "npm install", "npm i ",
                                            "pip install", "pip uninstall", "cargo install", "vcpkg install", "cmd /c",
                                            "cmd.exe", "secrets.bin", ".claude\\.credentials.json", ".grok\\auth.json",
                                            "\\startup\\", ".claude/.credentials.json", ".grok/auth.json", "/startup/"};
    for (const char* word : kWords) {
        if (HasWord(command, word)) {
            return true;
        }
    }
    return std::ranges::any_of(kPhrases, [&](const char* phrase) { return command.find(phrase) != std::string::npos; });
}

}  // namespace

bool WriteStaysInside(const Json& input, std::wstring_view workspace) {
    if (!StringArg(input, "on").empty() || workspace.empty()) {
        return false;
    }
    bool named = false;
    for (const char* key : {"path", "file_path", "target_file"}) {
        const std::string value = StringArg(input, key);
        if (value.empty()) {
            continue;
        }
        named = true;
        if (!PathInsideWorkspace(ToWide(value), workspace)) {
            return false;
        }
    }
    return named;
}

bool AutoAllows(const std::string& name, const Json& input, std::wstring_view workspace) {
    if (!StringArg(input, "on").empty()) {
        return false;
    }
    if (name == "image_gen" || name == "image_edit") {
        return true;
    }
    if (name == "write_file" || name == "edit_file" || name == "search_replace" || name == "write") {
        return WriteStaysInside(input, workspace);
    }
    if (name == "run_terminal_command") {
        const std::string command = StringArg(input, "command");
        return CommandStaysInside(input, workspace) && command.find("{{") == std::string::npos && !RiskyCommand(command);
    }
    if (name != "run_command") {
        return false;
    }
    const Json& secrets = JsonAt(input, "env_secrets");
    const std::string command = StringArg(input, "command");
    return CommandStaysInside(input, workspace) && !(secrets.is_array() && !secrets.empty()) &&
           command.find("{{secret:") == std::string::npos && !RiskyCommand(command);
}

namespace {

// The pictures one of Grok's calls starts from, a line each: what it draws over or brings to life.
std::wstring SourcePictures(const Json& input) {
    std::wstring lines;
    const auto add = [&](const Json& value) {
        if (value.is_string()) {
            lines += L"\n" + ToWide(value.get<std::string>());
        }
    };
    for (const char* key : {"image", "first_frame", "last_frame"}) {
        add(JsonAt(input, key));
    }
    for (const Json& image : JsonAt(input, "images")) {
        add(image);
    }
    return lines;
}

// What Grok is asked to make, beyond the prompt: "6 с · 480p · 16:9".
std::wstring Shape(const Json& input) {
    std::wstring shape;
    const auto add = [&](const std::wstring& part) {
        if (!part.empty()) {
            shape += (shape.empty() ? L"" : L" · ") + part;
        }
    };
    if (const Json& duration = JsonAt(input, "duration"); duration.is_number()) {
        add(std::format(L"{:g} с", duration.get<double>()));
    }
    add(ToWide(StringArg(input, "resolution_name")));
    add(ToWide(StringArg(input, "aspect_ratio")));
    return shape.empty() ? shape : L"\n" + shape;
}

ToolSummary SummarizeHere(const std::string& name, const Json& input) {
    const std::wstring path = ToWide(StringArg(input, "path"));
    if (name == "run_command") {
        std::wstring detail = ToWide(StringArg(input, "command"));
        if (const std::string dir = StringArg(input, "cwd"); !dir.empty()) {
            detail = L"[" + ToWide(dir) + L"]\n" + detail;
        }
        const Json& secrets = JsonAt(input, "env_secrets");
        if (secrets.is_array() && !secrets.empty()) {
            std::wstring names;
            for (const Json& item : secrets) {
                names += (names.empty() ? L"" : L", ") + ToWide(item.is_string() ? item.get<std::string>() : "?");
            }
            detail += L"\n\nСекреты: " + names;
        }
        return {L"Выполнить команду", std::move(detail)};
    }
    if (name == "write_file") {
        const std::string content = StringArg(input, "content");
        return {L"Записать файл", path + L"\n" + ToWide(Truncated(content, 800))};
    }
    if (name == "edit_file") {
        return {L"Изменить файл", path + L"\n− " + ToWide(Truncated(StringArg(input, "old_string"), 1200)) + L"\n+ " +
                                      ToWide(Truncated(StringArg(input, "new_string"), 1200))};
    }
    if (name == "read_file") {
        std::wstring where = path.empty() ? ToWide(StringArg(input, "target_file")) : path;
        if (const Json& offset = JsonAt(input, "offset"); offset.is_number_integer() && offset.get<long long>() > 1) {
            where += std::format(L" · со строки {}", offset.get<long long>());
        }
        return {L"Прочитать файл", std::move(where)};
    }
    if (name == "grep") {
        std::wstring detail = ToWide(StringArg(input, "pattern"));
        std::wstring where = path;
        if (const std::string glob = StringArg(input, "glob"); !glob.empty()) {
            where += (where.empty() ? L"" : L" ") + ToWide(glob);
        }
        if (!where.empty()) {
            detail += L"\n" + where;
        }
        return {L"Найти в файлах", std::move(detail)};
    }
    if (name == "list_directory") {
        return {L"Показать папку", path.empty() ? L"." : path};
    }
    const std::wstring project = ToWide(StringArg(input, "project"));
    if (name == "browser") {
        std::string detail = StringArg(input, "action");
        for (const char* field : {"url", "selector", "text", "key"}) {
            if (const std::string value = StringArg(input, field); !value.empty()) {
                detail += std::string("\n") + field + ": " + value;
            }
        }
        return {L"Браузер", ToWide(detail)};
    }
    if (name == "ask") {
        const std::string provider = StringArg(input, "provider");
        const std::string model = StringArg(input, "model");
        std::string detail = provider + (model.empty() ? "" : " · " + model);
        if (StringArg(input, "action") == "models") {
            return {L"Список моделей", ToWide(detail)};
        }
        detail += "\n\n" + StringArg(input, "prompt");
        return {L"Спросить другую модель", ToWide(detail)};
    }
    if (name == "screenshot") {
        const std::wstring window = ToWide(StringArg(input, "window"));
        return {L"Снимок экрана", window.empty() ? L"весь экран" : L"окно «" + window + L"»"};
    }
    if (name == "list_chats") {
        return {L"Список чатов", project.empty() ? L"этот проект" : project};
    }
    if (name == "drive_search") {
        return {L"Поиск на Google Диске", ToWide(StringArg(input, "text") + " " + StringArg(input, "q"))};
    }
    if (name == "drive_read") {
        return {L"Прочитать с Google Диска", ToWide(StringArg(input, "id"))};
    }
    if (name == "remind") {
        const std::string action = StringArg(input, "action");
        if (action == "list") {
            return {L"Напоминания", L"список"};
        }
        if (action == "remove") {
            return {L"Убрать напоминание", ToWide(StringArg(input, "id"))};
        }
        const std::string until = StringArg(input, "until");
        const std::string at = StringArg(input, "at");
        return {L"Напоминание", ToWide(StringArg(input, "text")) + (until.empty() ? L"" : L" · до " + ToWide(until)) +
                                    (at.empty() ? L"" : L" · в " + ToWide(at))};
    }
    if (name == "read_chat") {
        return {L"Прочитать чат", ToWide(StringArg(input, "id")) + (project.empty() ? L"" : L"\n" + project)};
    }
    // Grok's own: the web and Imagine.
    const std::wstring prompt = ToWide(StringArg(input, "prompt"));
    if (name == "spawn_subagent") {
        std::string label = StringArg(input, "description");
        if (label.empty()) {
            label = StringArg(input, "prompt");
        }
        return {L"Субагент", ToWide(Truncated(label, 160))};
    }
    if (name == "kill_command_or_subagent") {
        return {L"Остановить субагента", ToWide(StringArg(input, "task_id"))};
    }
    if (name == "web_search") {
        return {L"Поиск в интернете", ToWide(StringArg(input, "query"))};
    }
    if (name == "web_fetch") {
        return {L"Открыть страницу", ToWide(StringArg(input, "url"))};
    }
    if (name == "image_gen") {
        return {L"Картинка", prompt + Shape(input)};
    }
    if (name == "image_edit") {
        return {L"Изменить картинку", prompt + SourcePictures(input) + Shape(input)};
    }
    if (name == "image_to_video" || name == "reference_to_video") {
        return {name == "image_to_video" ? L"Видео из картинки" : L"Видео по образцам",
                prompt + SourcePictures(input) + Shape(input)};
    }
    if (name == "Workflow") {
        std::wstring about = WorkflowDescription(input);
        if (about.empty()) {
            about = ToWide(Truncated(StringArg(input, "script"), 600));
        }
        return {L"Ultracode", std::move(about)};
    }
    return {ToWide(name), ToWide(Truncated(input.dump(-1, ' ', false, Json::error_handler_t::replace), 800))};
}

// The string value after `key:` in a JS object literal ('…', "…" or `…`), its escapes undone; empty if none.
std::string ScriptString(std::string_view script, std::string_view key) {
    for (size_t at = script.find(key); at != std::string_view::npos; at = script.find(key, at + 1)) {
        const bool own = at == 0 || !(std::isalnum(static_cast<unsigned char>(script[at - 1])) || script[at - 1] == '_');
        size_t i = at + key.size();
        while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) {
            ++i;
        }
        if (!own || i >= script.size() || script[i] != ':') {
            continue;
        }
        ++i;
        while (i < script.size() && (script[i] == ' ' || script[i] == '\t' || script[i] == '\n' || script[i] == '\r')) {
            ++i;
        }
        if (i >= script.size() || (script[i] != '\'' && script[i] != '"' && script[i] != '`')) {
            continue;
        }
        const char quote = script[i++];
        std::string value;
        for (; i < script.size() && script[i] != quote; ++i) {
            if (script[i] == '\\' && i + 1 < script.size()) {
                const char next = script[++i];
                value += next == 'n' ? '\n' : next == 't' ? '\t' : next;
            } else {
                value += script[i];
            }
        }
        return value;
    }
    return {};
}

}  // namespace

std::wstring WorkflowDescription(const Json& input) {
    const std::string script = StringArg(input, "script");
    const size_t meta = script.find("meta");
    if (meta != std::string::npos) {
        const std::string_view rest = std::string_view(script).substr(meta);
        if (std::string about = ScriptString(rest, "description"); !about.empty()) {
            return ToWide(Truncated(about, 400));
        }
        if (std::string name = ScriptString(rest, "name"); !name.empty()) {
            return ToWide(name);
        }
    }
    if (const std::string path = StringArg(input, "scriptPath"); !path.empty()) {
        return L"повтор: " + std::filesystem::path(ToWide(path)).filename().wstring();
    }
    return {};
}

std::wstring WorkflowTally(long long agents, long long toolUses, long long tokens, long long ms) {
    std::wstring tally;
    const auto add = [&](std::wstring part) { tally += (tally.empty() ? L"" : L" · ") + part; };
    if (agents > 0) {
        add(std::format(L"агентов: {}", agents));
    }
    if (toolUses > 0) {
        add(std::format(L"вызовов: {}", toolUses));
    }
    if (tokens > 0) {
        if (tokens < 1000) {
            add(std::format(L"токенов: {}", tokens));
        } else {
            const bool million = tokens >= 1'000'000;
            const long long tenths = (tokens + (million ? 50'000 : 50)) / (million ? 100'000 : 100);
            add(std::format(L"токенов: {},{} {}", tenths / 10, tenths % 10, million ? L"млн" : L"тыс."));
        }
    }
    if (ms > 0) {
        const long long seconds = std::max(1LL, (ms + 500) / 1000);
        add(seconds < 60 ? std::format(L"{} с", seconds) : std::format(L"{}:{:02}", seconds / 60, seconds % 60));
    }
    return tally;
}

std::wstring WorkflowProgressText(const Json& progress, const std::wstring& tally) {
    std::vector<const Json*> phases;
    std::vector<const Json*> agents;
    if (progress.is_array()) {
        for (const Json& entry : progress) {
            const std::string type = JsonStr(entry, "type");
            if (type == "workflow_phase") {
                phases.push_back(&entry);
            } else if (type == "workflow_agent") {
                agents.push_back(&entry);
            }
        }
    }
    const auto number = [](const Json& entry, const char* key) {
        const Json& value = JsonAt(entry, key);
        return value.is_number_integer() ? value.get<long long>() : 0LL;
    };
    const auto byIndex = [&](const Json* a, const Json* b) { return number(*a, "index") < number(*b, "index"); };
    std::ranges::stable_sort(phases, byIndex);
    std::ranges::stable_sort(agents, byIndex);
    std::wstring text;
    const auto line = [&](const std::wstring& part) { text += (text.empty() ? L"" : L"\n") + part; };
    const auto agentLine = [&](const Json& agent, const wchar_t* indent) {
        const std::string state = JsonStr(agent, "state");
        std::wstring label = ToWide(JsonStr(agent, "label"));
        if (label.empty()) {
            label = std::format(L"агент {}", number(agent, "index"));
        }
        if (state == "done") {
            line(indent + std::wstring(L"✓ ") + label);
        } else if (state == "error" || state == "failed") {
            line(indent + std::wstring(L"✗ ") + label);
        } else {
            std::string tool = JsonStr(agent, "lastToolName");
            if (const std::string own = OwnToolName(tool); !own.empty()) {
                tool = own;
            }
            line(indent + std::wstring(L"● ") + label + (tool.empty() ? L"" : L" — " + ToWide(tool)));
        }
    };
    for (const Json* agent : agents) {  // outside any phase
        if (number(*agent, "phaseIndex") == 0) {
            agentLine(*agent, L"");
        }
    }
    for (const Json* phase : phases) {
        line(ToWide(JsonStr(*phase, "title")));
        for (const Json* agent : agents) {
            if (number(*agent, "phaseIndex") == number(*phase, "index") && number(*agent, "phaseIndex") != 0) {
                agentLine(*agent, L"  ");
            }
        }
    }
    for (const Json* agent : agents) {  // a phase not announced (yet)
        const long long at = number(*agent, "phaseIndex");
        if (at != 0 && std::ranges::none_of(phases, [&](const Json* p) { return number(*p, "index") == at; })) {
            agentLine(*agent, L"");
        }
    }
    if (!tally.empty()) {
        line((text.empty() ? L"" : L"\n") + tally);
    }
    return text;
}

void MergeWorkflowProgress(Json& progress, const Json& update) {
    if (!progress.is_array()) {
        progress = Json::array();
    }
    const auto find = [&](const std::string& type, const Json& index) -> Json* {
        for (Json& entry : progress) {
            if (JsonStr(entry, "type") == type && JsonAt(entry, "index") == index) {
                return &entry;
            }
        }
        return nullptr;
    };
    for (const Json& entry : JsonAt(update, "workflow_progress")) {
        if (!entry.is_object()) {
            continue;
        }
        if (Json* known = find(JsonStr(entry, "type"), JsonAt(entry, "index"))) {
            *known = entry;
        } else {
            progress.push_back(entry);
        }
    }
    for (const Json& count : JsonAt(update, "workflow_agent_tool_calls")) {
        if (Json* agent = find("workflow_agent", JsonAt(count, "index")); agent && JsonAt(count, "toolCalls").is_number()) {
            (*agent)["toolCalls"] = JsonAt(count, "toolCalls");
        }
    }
}

std::wstring WorkflowEndText(const std::string& status, const std::string& summary, const std::wstring& tally) {
    std::wstring head;
    if (status == "killed" || status == "stopped" || status == "cancelled") {
        head = L"Остановлено";
    } else if (status != "completed") {
        head = summary.empty() ? L"Не завершилось: " + ToWide(status) : ToWide(summary);
    }
    if (head.empty()) {
        return tally;
    }
    return tally.empty() ? head : head + L"\n" + tally;
}

std::optional<WorkflowEnd> ParseTaskNotification(std::string_view text) {
    if (!text.starts_with("<task-notification>")) {
        return std::nullopt;
    }
    const auto tag = [&](std::string_view name, std::string_view within) -> std::string {
        const std::string open = "<" + std::string(name) + ">";
        const std::string close = "</" + std::string(name) + ">";
        const size_t start = within.find(open);
        if (start == std::string_view::npos) {
            return {};
        }
        const size_t from = start + open.size();
        const size_t end = within.find(close, from);
        return end == std::string_view::npos ? std::string() : std::string(within.substr(from, end - from));
    };
    WorkflowEnd end;
    end.toolUseId = tag("tool-use-id", text);
    if (end.toolUseId.empty()) {
        return std::nullopt;
    }
    const std::string status = tag("status", text);
    const std::string usage = tag("usage", text);
    const auto count = [&](std::string_view name) {
        const std::string value = tag(name, usage);
        long long number = -1;
        std::from_chars(value.data(), value.data() + value.size(), number);
        return number;
    };
    end.failed = status != "completed";
    end.output = WorkflowEndText(status, tag("summary", text),
                                 WorkflowTally(count("agent_count"), count("tool_uses"), count("subagent_tokens"),
                                               count("duration_ms")));
    return end;
}

ToolSummary SummarizeTool(const std::string& name, const Json& input) {
    ToolSummary summary = SummarizeHere(name, input);
    if (const std::string on = StringArg(input, "on"); !on.empty()) {
        summary.detail = L"→ " + ToWide(on) + L"\n" + summary.detail;
    }
    return summary;
}

Tools::Tools(SecretStore& secrets, std::wstring cwd) : secrets_(secrets), cwd_(std::move(cwd)) {}

std::string ShortMemoryIndex(const std::string& index) {
    constexpr size_t kMax = 200;
    std::string out;
    out.reserve(std::min(index.size(), size_t{12000}));
    size_t i = 0;
    while (i < index.size()) {
        size_t end = index.find('\n', i);
        if (end == std::string::npos) {
            end = index.size();
        }
        std::string_view line(index.data() + i, end - i);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.size() <= kMax) {
            out.append(line);
        } else {
            size_t cut = kMax;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) {
                --cut;
            }
            const size_t space = line.rfind(' ', cut);
            if (space != std::string_view::npos && space >= 80) {
                cut = space;
            }
            out.append(line.substr(0, cut));
            out += "…";
        }
        out.push_back('\n');
        i = end < index.size() ? end + 1 : end;
    }
    return out;
}

std::string Tools::SystemPrompt() {
    return "You are running inside AIControls, a native Windows chat client, on the user's computer. Claude Code's "
           "own local tools are off: use only the mcp__aic__* tools run_command, read_file, list_directory, "
           "write_file and edit_file. list_chats and read_chat read this chat's project. Another project's folder "
           "asks first; when the user points to a chat there, read it after they allow it. drive_search and drive_read "
           "read the user's Google Drive and ask first: when they speak of a file there, search it rather than ask for a path. "
           "On this computer run_command is PowerShell 5.1 (non-interactive). Paths are "
           "paths on this computer; relative ones resolve against the chat's working directory. Reading and listing "
           "inside that folder runs at once. A path outside it, Google Drive, another project's chats, every run_command, "
           "write_file and edit_file call, and anything aimed at a server, is shown to the user for approval, so "
           "keep commands focused and say briefly why you run them. "
           "Every tool accepts `on`: user@host[:port] makes it act on that server instead, through ssh by key, or "
           "by the password the user stored as the secret `ssh user@host` (you never see it, ssh gets it "
           "straight from the client): run_command runs bash or sh there, the file tools read and write the "
           "server's files (remote paths are absolute or ~/...). This is the only chat: a task that spans this "
           "computer and any number of servers stays in one conversation. Each call is a fresh shell: cd, export "
           "and set -e do not carry over, so use cwd or chain with &&. "
           "Stored secrets are passed with env_secrets or written as {{secret:NAME}}; their values are cut out of "
           "every output, so you never see them. Do not ask the user to paste a value whose name is already stored. "
           "WARP is the WARP account key, a name ending in _SUB a subscription link, id_ed25519 the SSH private key. "
           "An HTML or SVG file you write or edit on this computer opens in the client's live preview beside the "
           "chat, and it reloads whenever the file or a CSS/JS file beside it changes: for an interface mockup, write "
           "one self-contained HTML file and refine it in place with edit_file. Paths you mention as C:\\... are "
           "clickable for the user. "
           "Prefer non-interactive commands (no pagers, no editors; -y only when the user asked for changes). "
           "browser drives a page in a tab of the user's own window (its own profile, not the user's): open an http or https "
           "address, read the page (text), picture it (screenshot), click (selector or the visible text of a link "
           "or button) or type into a field (selector, text, key Enter). Each action asks the user first. "
           "ask hands a question to another model through its free API (gemini, groq, ...) when that is cheaper than doing it yourself: "
           "a long text to sum up, a draft, a translation. Its answer is a guess: check it. "
           "remind sets an alarm on this computer and asks nothing. When the user says to remind them, or shows (a screenshot, "
           "a text) something of theirs that runs out, such as a bonus, a free reset of the limits or a trial, set it at once "
           "with its deadline and say in one line when it rings. "
           "You may hand a self-contained task to one helper with spawn_subagent. The only type is aicontrols:hand. "
           "It has the same MCP tools, the web and Imagine, and no shell of its own; its calls ask the user the same "
           "way. It cannot message the user or spawn its own helper. Wait for it and use its result. "
           "Reply in the language the user writes in.";
}

std::string Tools::GrokSystemPrompt() {
    return "You are running inside AIControls, a native Windows chat client, on the user's computer. "
           "Your own tools are on: write and run_terminal_command (PowerShell 5.1, "
           "non-interactive; a fresh shell each call, so use cwd or chain with &&). "
           "Native read_file, grep, list_dir, web_search and search_replace are off. "
           "To read or list files, search_tool then use_tool for mcp__aic__read_file and mcp__aic__list_directory; "
           "to change part of a file, the same way for mcp__aic__edit_file. "
           "A read inside this chat's folder runs at once. A path outside it asks. "
           "search_tool then use_tool is also how you reach browser, ask, screenshot, drive_search, "
           "drive_read, list_chats and read_chat, and run_command when the command needs a stored secret or `on` "
           "(a server). One search_tool is enough for a tool you already saw. "
           "web_fetch asks before it opens a page. Drive asks. "
           "list_chats and read_chat are this chat's project only. Another folder asks first. "
           "`on` is user@host[:port]. It acts on that server through ssh, by key or by the password stored as "
           "the secret `ssh user@host` (you never see it). Remote paths are the server's; its shell is bash or "
           "sh. Secrets go in env_secrets or as {{secret:NAME}}; their values are cut out of every output. "
           "Do not ask the user to paste a value whose name is already stored. WARP is the WARP account key, "
           "a name ending in _SUB a subscription link, id_ed25519 the SSH private key. "
           "The client's permission mode already decides what runs. In «Без вопросов» nothing waits. Do not "
           "announce a call or ask the user to allow it. "
           "An HTML or SVG file you write on this computer opens in the live preview beside the chat and reloads "
           "when it or a CSS or JS file beside it changes. Paths you mention as C:\\... are clickable. "
           "Prefer non-interactive commands. "
           "browser is a tab in the user's window (its own profile): open an http or https address, read the "
           "text, picture it, click or type. Each action asks first. "
           "ask hands a question to another model through its free API when that is cheaper; its answer is a "
           "guess, check it. "
           "remind (search_tool then use_tool) sets an alarm on this computer and asks nothing: when the user says to remind "
           "them, or shows something of theirs that runs out (a bonus, a free reset, a trial), set it at once with its "
           "deadline and say in one line when it rings. "
           "You may hand one self-contained task to a helper, type aicontrols:hand. It reaches files through "
           "search_tool then use_tool, has no shell, cannot spawn, and cannot message the user. Wait for it. "
           "Reply in the language the user writes in.";
}

Json Tools::Definitions() const {
    std::string secretList;
    std::string serverList;  // the servers whose password is stored: `on` uses it, nothing else needs it
    for (const std::string& name : secrets_.Names()) {
        if (name.starts_with("ssh ")) {
            serverList += (serverList.empty() ? "" : ", ") + name.substr(4);
        } else {  // a name with spaces or commas in quotes, so the list shows where it ends
            secretList += (secretList.empty() ? "" : ", ") +
                          (PlainName(name) ? name : Json(name).dump(-1, ' ', false, Json::error_handler_t::replace));
        }
    }
    std::string known = secretList.empty() ? std::string(" No secrets are stored yet.") : " Stored secrets: " + secretList + ".";
    if (!serverList.empty()) {
        known += " Servers `on` logs in to by their stored password: " + serverList + ".";
    }
    const Json str{{"type", "string"}};
    const Json on{{"type", "string"},
                  {"description",
                   "Do it on this server instead of this computer: user@host or user@host:port (the system ssh, by "
                   "key or by the server's stored password). Paths and commands are then the server's; its shell is "
                   "bash or sh, not PowerShell."}};
    const Json project{{"type", "string"},
                       {"description",
                        "A project's folder. Empty means this chat's project; another folder asks first."}};
    return Json::array({
        Json{{"name", "run_command"},
             {"description",
              "Run a PowerShell command on this computer (non-interactive; with `on`, a bash/sh command on that "
              "server) and return its combined output and exit "
              "code. Secrets: list names in env_secrets (they arrive as environment variables; a name that is not "
              "a plain identifier is ${env:NAME} in PowerShell and cannot be one on a server) or write "
              "{{secret:NAME}} in the command; their values are cut out of the output, so you never see them." + known},
             {"inputSchema",
              Schema({{"on", on},
                      {"command", {{"type", "string"}, {"description", "PowerShell command (bash/sh with `on`)"}}},
                      {"cwd", {{"type", "string"}, {"description", "Working directory (default: the chat's)"}}},
                      {"timeout_seconds",
                       {{"type", "integer"}, {"minimum", 1}, {"maximum", kMaxTimeout},
                        {"description", "Kill after this many seconds (default 120)"}}},
                      {"env_secrets",
                       {{"type", "array"}, {"items", str},
                        {"description", "Names of stored secrets to pass as environment variables"}}}},
                     Json::array({"command"}))}},
        Json{{"name", "read_file"},
             {"description",
              "Read a text file on this computer: up to 2000 lines or 60 KB at a time; read on with offset. "
              "For a big file, read the part you need (offset/limit), not all of it."},
             {"inputSchema",
              Schema({{"on", on},
                      {"path", str},
                      {"offset", {{"type", "integer"}, {"minimum", 1}, {"description", "First line to read, from 1"}}},
                      {"limit", {{"type", "integer"}, {"minimum", 1}, {"description", "How many lines (default 2000)"}}}},
                     Json::array({"path"}))}},
        Json{{"name", "write_file"},
             {"description", "Create or overwrite a text file (UTF-8). Missing folders are created."},
             {"inputSchema",
              Schema({{"on", on}, {"path", str}, {"content", str}}, Json::array({"path", "content"}))}},
        Json{{"name", "edit_file"},
             {"description",
              "Replace an exact text fragment in a file. old_string must occur exactly once unless replace_all."},
             {"inputSchema",
              Schema({{"on", on}, {"path", str}, {"old_string", str}, {"new_string", str},
                      {"replace_all", {{"type", "boolean"}}}},
                     Json::array({"path", "old_string", "new_string"}))}},
        Json{{"name", "list_directory"},
             {"description", "List a folder on this computer (default: the chat's working directory)."},
             {"inputSchema", Schema({{"on", on}, {"path", str}}, Json::array())}},
        Json{{"name", "screenshot"},
             {"description",
              "A screenshot of this computer, returned as a picture: the window whose title contains `window` "
              "(case-insensitive), else the whole screen. Use it to see what the user sees, e.g. to check the "
              "client's own window or a page you built. The user is asked first."},
             {"inputSchema",
              Schema({{"window",
                       {{"type", "string"},
                        {"description", "Part of the window's title; empty or absent: the whole screen"}}}},
                     Json::array())}},
        Json{{"name", "browser"},
             {"description",
              "A browser tab in the user's window (its own profile, not the user's; it stays open "
              "between calls): `open` loads an http or https address and returns the page's title, address and text; "
              "`text` reads the current page again; `screenshot` returns a picture of it; `click` clicks a link or "
              "button by `selector` or by its visible `text`; `type` puts `text` into the field `selector` and presses "
              "`key` (Enter) after it; `close` shuts the tab. The user is asked before each action."},
             {"inputSchema",
              Schema({{"action",
                       {{"type", "string"},
                        {"enum", Json::array({"open", "text", "screenshot", "click", "type", "close"})},
                        {"description", "What to do"}}},
                      {"url", {{"type", "string"}, {"description", "open: the address, http:// or https://"}}},
                      {"selector", {{"type", "string"}, {"description", "click, type: a CSS selector"}}},
                      {"text", {{"type", "string"}, {"description", "click: the visible text of the link or button; type: what to type"}}},
                      {"key", {{"type", "string"}, {"enum", Json::array({"Enter"})}, {"description", "type: a key to press after the text"}}}},
                     Json::array({"action"}))}},
        Json{{"name", "ask"},
             {"description",
              "A question to another model through its own API (free tiers): gemini, groq, openrouter, mistral, "
              "cerebras, deepseek, qwen. Use it to hand over work that is cheaper to give away than to do: sum up a long "
              "text, a draft, a translation, a second opinion. It returns only the answer, with the model and the token "
              "count on the first line. What it says is a guess, not a fact: check it before you rely on it. The key is "
              "a stored secret (GEMINI_API_KEY, GROQ_API_KEY, OPENROUTER_API_KEY, MISTRAL_API_KEY, CEREBRAS_API_KEY, "
              "DEEPSEEK_API_KEY, DASHSCOPE_API_KEY); without it the call says where a key is had. The prompt leaves the "
              "computer: the user is asked, and nothing private goes in it that the answer does not need. action "
              "\"models\" lists the models a provider has."},
             {"inputSchema",
              Schema({{"provider", {{"type", "string"}, {"description", "gemini, groq, openrouter, mistral, cerebras, deepseek or qwen"}}},
                      {"prompt", {{"type", "string"}, {"description", "The question, with everything the model needs: it sees nothing else"}}},
                      {"model", {{"type", "string"}, {"description", "Default: the provider's own; openrouter and cerebras need one"}}},
                      {"system", {{"type", "string"}, {"description", "Optional instruction for the model"}}},
                      {"max_tokens", {{"type", "integer"}, {"description", "Answer length cap, 1-16000, default 4096"}}},
                      {"action", {{"type", "string"}, {"enum", Json::array({"ask", "models"})}, {"description", "ask (default) or models"}}}},
                     Json::array({"provider"}))}},
        Json{{"name", "list_chats"},
             {"description",
              "List this client's chats in this chat's project, Claude's and Grok's, newest first: id, who answers, "
              "last change, title. Up to 200. Another folder asks first."},
             {"inputSchema", Schema({{"project", project}}, Json::array())}},
        Json{{"name", "read_chat"},
             {"description",
              "Read one of this client's chats (Claude's or Grok's) as Markdown: the messages, and each tool call "
              "with the start of its output. Up to 2000 lines or 60 KB at a time; read on with offset."},
             {"inputSchema",
              Schema({{"id", {{"type", "string"}, {"description", "The chat's id, from list_chats"}}},
                      {"project", project},
                      {"offset", {{"type", "integer"}, {"minimum", 1}, {"description", "First line to read, from 1"}}},
                      {"limit", {{"type", "integer"}, {"minimum", 1}, {"description", "How many lines (default 2000)"}}}},
                     Json::array({"id"}))}},
        Json{{"name", "drive_search"},
             {"description",
              "Search the user's Google Drive (read only), newest first: name, id, type, modified, bytes. `text` finds "
              "words in names and contents; `folder` lists one folder by id; `q` is Drive's own query syntax "
              "(e.g. mimeType = 'application/pdf'). The first call opens the user's Google sign-in in a tab of the client's browser."},
             {"inputSchema",
              Schema({{"text", str},
                      {"folder", {{"type", "string"}, {"description", "A folder's id: only what is in it"}}},
                      {"q", {{"type", "string"}, {"description", "Drive query syntax, added with `and`"}}},
                      {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100}, {"description", "Default 20"}}}},
                     Json::array())}},
        Json{{"name", "drive_read"},
             {"description",
              "Read a file from the user's Google Drive as text: Docs, Sheets (first sheet, CSV) and Slides, and text "
              "files; up to 60 KB at a time, read on with offset (bytes). The id is from drive_search."},
             {"inputSchema",
              Schema({{"id", {{"type", "string"}, {"description", "The file's id, from drive_search"}}},
                      {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "First byte to read"}}},
                      {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 60000}, {"description", "How many bytes"}}}},
                     Json::array({"id"}))}},
        Json{{"name", "remind"},
             {"description",
              "An alarm on the user's computer, with a sound and a notification that stays until it is answered. With a "
              "deadline (`until`) it rings a day, three hours and an hour before, and the evening before a morning's one; "
              "`at` or `in_minutes` rings once at that time instead. Times are Moscow's unless they carry an offset: convert "
              "what a screenshot shows (GMT+3 is Moscow). The answer says when it rings and what time it is now. It does not "
              "ring while the computer is off. The same text again replaces the older one."},
             {"inputSchema",
              Schema({{"action", {{"type", "string"}, {"enum", {"add", "list", "remove"}}, {"description", "Default add"}}},
                      {"text", {{"type", "string"}, {"description", "add: what to remind of, short, in the user's language"}}},
                      {"until", {{"type", "string"}, {"description", "add: when it runs out, 2026-12-25 10:59"}}},
                      {"at", {{"type", "string"}, {"description", "add: when to ring, 2026-12-25 10:59"}}},
                      {"in_minutes", {{"type", "integer"}, {"minimum", 1}, {"description", "add: ring this many minutes from now"}}},
                      {"id", {{"type", "string"}, {"description", "remove: the reminder's id, from list"}}}},
                     Json::array())}},
    });
}

ToolResult Tools::Execute(const std::string& name, const Json& input, const std::atomic<bool>& cancel) const {
    try {
        ToolResult result;
        if (const std::string on = StringArg(input, "on"); !on.empty()) {
            result = ExecuteOn(on, name, input, cancel);
        } else if (name == "run_command") {
            result = RunCommand(input, cancel);
        } else if (name == "read_file") {
            result = ReadFile(input);
        } else if (name == "write_file") {
            result = WriteFile(input);
        } else if (name == "edit_file") {
            result = EditFile(input);
        } else if (name == "list_directory") {
            result = ListDirectory(input);
        } else if (name == "screenshot") {
            result = Screenshot(input);
        } else if (name == "browser") {
            result = Browser(input, cancel);
        } else if (name == "ask") {
            result = AskModels(secrets_).Ask(input, cancel);
        } else if (name == "list_chats") {
            result = ListChats(input);
        } else if (name == "read_chat") {
            result = ReadChat(input);
        } else if (name == "drive_search") {
            result = GoogleDrive(secrets_).Search(input, cancel);
        } else if (name == "drive_read") {
            result = GoogleDrive(secrets_).Read(input, cancel);
        } else if (name == "remind") {
            const RemindAnswer answer = Remind(input, static_cast<long long>(std::time(nullptr)));
            result.text = answer.text;
            result.isError = answer.isError;
        } else {
            return Error("Unknown tool: " + name);
        }
        result.text = secrets_.Redact(result.text);
        return result;
    } catch (const std::exception& e) {
        return Error(secrets_.Redact(std::string("Tool failed: ") + e.what()));
    }
}

std::wstring Tools::Resolve(const std::string& path) const {
    fs::path p(ToWide(path));
    const std::wstring cwd = Cwd();
    if (p.empty()) {
        return cwd;
    }
    return p.is_relative() ? (fs::path(cwd) / p).wstring() : p.wstring();
}

ToolResult Tools::RunCommand(const Json& input, const std::atomic<bool>& cancel) const {
    std::string command;
    std::vector<std::pair<std::wstring, std::wstring>> overrides;
    int timeout = 0;
    ToolResult error;
    if (!PrepareCommand(secrets_, input, command, overrides, timeout, true, error)) {
        return error;
    }
    const std::wstring dir = Resolve(StringArg(input, "cwd"));

    // The script: UTF-8 in and out, and the exit code of the last command (or 1 if it failed without one).
    // Errors go to the output as plain text (ErrorRecord.ToString: the message, no script excerpts); with
    // -EncodedCommand the host would wrap them in CLIXML on stderr. What cannot be caught here, a syntax
    // error, still arrives as CLIXML and is decoded below.
    const std::wstring script =
        L"$ProgressPreference='SilentlyContinue';[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false);"
        L"$OutputEncoding=[Console]::OutputEncoding;$global:AicOk=$true;$global:AicCode=0;"
        // Windows PowerShell 5.1 reads a file without a BOM as ANSI: Cyrillic in UTF-8 sources came out as 'Ð¿Ñ€…'.
        // A BOM still wins over this; writing is left as the command asks.
        L"$PSDefaultParameterValues['Get-Content:Encoding']='UTF8';"
        L"$PSDefaultParameterValues['Select-String:Encoding']='UTF8';"
        L"$PSDefaultParameterValues['Import-Csv:Encoding']='UTF8';"
        L"try{& {\n" +
        ToWide(command) +
        L"\n$global:AicOk=$?;$global:AicCode=$LASTEXITCODE} 2>&1 | ForEach-Object{"
        L"if($_ -is [Management.Automation.ErrorRecord]){$_.ToString()}else{$_}}}"
        L"catch{[Console]::Out.WriteLine($_.ToString());$global:AicOk=$false}\n"
        L"exit $(if($global:AicCode){$global:AicCode}elseif($global:AicOk){0}else{1})";
    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass "
                       L"-OutputFormat Text -EncodedCommand " +
                       ToWide(Base64(script));
    return Describe(RunProcess(std::move(cmd), MakeEnvironmentBlock(overrides), dir, timeout, {}, cancel), timeout,
                    true);
}

// The same five tools on a server (`on`): the shell there is bash or sh, files go through cat and ls.
ToolResult Tools::ExecuteOn(const std::string& on, const std::string& name, const Json& input,
                            const std::atomic<bool>& cancel) const {
    std::optional<Target> target = ParseTarget(on);
    if (!target) {
        return Error("Bad `on`: expected user@host or user@host:port, got: " + on);
    }
    if (const std::string secret = "ssh " + on; secrets_.Get(secret).value_or("").size() > 0) {  // no password: keys only
        target->secret = secret;
    }
    const std::string path = StringArg(input, "path");
    // A file operation ends here: the output is the result when it worked, the reason when it did not.
    const auto report = [&](const ProcessResult& run, std::string success) {
        if (!run.error.empty()) {
            return Error(run.error);
        }
        if (run.end != End::Exited || run.code != 0) {
            return Describe(run, 30, false);
        }
        return ToolResult{std::move(success), false};
    };
    const auto write = [&](const std::string& file, const std::string& content) {
        const std::string script = "p=" + ShPath(file) + "\nmkdir -p -- \"$(dirname -- \"$p\")\" && cat > \"$p\"\n";
        return report(RunSsh(*target, script, content, 60, cancel),
                      std::format("Wrote {} bytes to {}:{}", content.size(), on, file));
    };

    if (name == "run_command") {
        std::string command;
        std::vector<std::pair<std::wstring, std::wstring>> overrides;
        int timeout = 0;
        ToolResult error;
        if (!PrepareCommand(secrets_, input, command, overrides, timeout, false, error)) {
            return error;
        }
        std::string script;
        for (const auto& [variable, value] : overrides) {
            const std::string key = ToUtf8(variable);
            if (!PlainName(key)) {  // bash has no such variable: said, not skipped without a word
                return Error("The secret \"" + key + "\" cannot be an environment variable on a server: write {{secret:" +
                             key + "}} in the command instead. Nothing was run.");
            }
            script += "export " + key + "=" + ShQuote(ToUtf8(value)) + "\n";
        }
        if (const std::string dir = StringArg(input, "cwd"); !dir.empty()) {
            script += "cd " + ShPath(dir) + " || exit 1\n";
        }
        script += command + "\n";
        return Describe(RunSsh(*target, script, {}, timeout, cancel, true), timeout, false);
    }
    if (name == "read_file") {
        if (path.empty()) {
            return Error("path is required");
        }
        // The file's line count first, then the window from offset: the rest never crosses the wire.
        const size_t first = std::max<size_t>(LineArg(input, "offset"), 1);
        const size_t limit = LineArg(input, "limit");
        const ProcessResult run = RunSsh(
            *target,
            "f=" + ShPath(path) +
                "\nif [ -d \"$f\" ]; then echo \"Is a folder; use list_directory: $f\"; exit 2; fi\n"
                "[ -r \"$f\" ] || { echo \"Cannot read: $f\"; exit 1; }\n"
                "awk 'END { print NR }' \"$f\"\n"
                "tail -n +" + std::to_string(first) + " -- \"$f\" | head -n " +
                std::to_string((limit == 0 ? kReadLines : limit) + 1) + " | head -c " + std::to_string(kReadLimit) + "\n",
            {}, 60, cancel);
        if (run.end != End::Exited || run.code != 0) {
            return report(run, run.output);
        }
        const size_t newline = run.output.find('\n');
        size_t total = 0;
        if (newline != std::string::npos) {
            std::from_chars(run.output.data(), run.output.data() + newline, total);
        }
        const std::string_view body =
            newline == std::string::npos ? std::string_view() : std::string_view(run.output).substr(newline + 1);
        return report(run, LineWindow(body, first, limit, total));
    }
    if (name == "write_file") {
        if (path.empty() || !JsonAt(input, "content").is_string()) {
            return Error("path and content are required");
        }
        return write(path, StringArg(input, "content"));
    }
    if (name == "edit_file") {
        if (path.empty()) {
            return Error("path and a non-empty old_string are required");
        }
        const ProcessResult read = RunSsh(*target, "cat -- " + ShPath(path) + "\n", {}, 60, cancel);
        if (!read.error.empty() || read.end != End::Exited || read.code != 0) {
            return report(read, {});
        }
        std::string text = read.output;
        size_t count = 0;
        std::string reason;
        if (!ApplyEdit(text, input, on + ":" + path, count, reason)) {
            return Error(reason);
        }
        const ToolResult written = write(path, text);
        return written.isError ? written
                               : ToolResult{std::format("Replaced {} occurrence(s) in {}:{}", count, on, path), false};
    }
    if (name == "list_directory") {
        const std::string dir = ShPath(path.empty() ? "." : path);
        const std::string script = "d=" + dir +
                                   "\nout=$(ls -lA -- \"$d\" 2>&1) || { printf '%s\\n' \"$out\"; exit 1; }\n"
                                   "(cd \"$d\" 2>/dev/null && pwd) || echo \"$d\"\n"
                                   "printf '%s\\n' \"$out\" | head -n " + std::to_string(kListLimit + 1) + "\n";
        const ProcessResult run = RunSsh(*target, script, {}, 60, cancel);
        return report(run, run.output);
    }
    return Error("Unknown tool: " + name);
}

ToolResult Tools::ReadFile(const Json& input) const {
    const std::string path = StringArg(input, "path");
    if (path.empty()) {
        return Error("path is required");
    }
    const fs::path file = Resolve(path);
    std::error_code ec;
    if (fs::is_directory(file, ec)) {
        return Error("Is a folder; use list_directory: " + ToUtf8(file.wstring()));
    }
    std::string bytes;
    if (!ReadWhole(file, bytes)) {
        return Error("Cannot read: " + ToUtf8(file.wstring()));
    }
    if (bytes.starts_with("\xFF\xFE")) {  // UTF-16 LE with BOM (PowerShell's favourite)
        const std::wstring wide(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / 2);
        bytes = ToUtf8(wide);
    } else if (bytes.starts_with("\xEF\xBB\xBF")) {
        bytes.erase(0, 3);
    }
    return ReadWindow(bytes, input, "file");
}

// This chat's folder when no project is named. A named folder is that folder (approval already happened).
std::vector<std::wstring> Tools::Projects(const std::string& project) const {
    if (!project.empty()) {
        return {Resolve(project)};
    }
    const std::wstring cwd = Cwd();
    return cwd.empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{cwd};
}

ToolResult Tools::Screenshot(const Json& input) const {
    std::wstring error;
    const std::string data = CaptureScreenBase64(ToWide(StringArg(input, "window")), error);
    if (data.empty()) {
        return Error(ToUtf8(error.empty() ? L"Снимок не удался" : error));
    }
    ToolResult result;
    result.text = StringArg(input, "window").empty() ? "Screenshot of the whole screen." : "Screenshot of the window.";
    result.imageBase64 = data;
    result.imageType = data.starts_with("iVBOR") ? "image/png" : "image/jpeg";
    return result;
}

ToolResult Tools::Browser(const Json& input, const std::atomic<bool>& cancel) const {
    BrowserRequest request;
    request.action = StringArg(input, "action");
    request.url = StringArg(input, "url");
    request.selector = StringArg(input, "selector");
    request.text = StringArg(input, "text");
    request.key = StringArg(input, "key");
    BrowserResult run = RunBrowserAction(request, cancel);
    if (!run.error.empty()) {
        return Error(run.error);
    }
    ToolResult result;
    result.text = run.text.empty() ? "Готово." : run.text;
    result.imageBase64 = run.imageBase64;
    result.imageType = run.imageType;
    return result;
}

ToolResult Tools::ListChats(const Json& input) const {
    const std::string project = StringArg(input, "project");
    const size_t most = 200;
    std::string out;
    const std::wstring cwd = Cwd();
    for (const std::wstring& folder : Projects(project)) {
        const std::vector<SessionInfo> sessions = ListSessions(folder);
        out += ToUtf8(folder) + (folder == cwd ? "  (this chat's project)" : "") + "\n";
        if (sessions.empty()) {
            out += "  no chats\n";
        }
        for (size_t i = 0; i < sessions.size() && i < most; ++i) {
            const SessionInfo& session = sessions[i];
            out += std::format("  {}  {:<6}  {}  {}\n", session.id, session.grok ? "Grok" : "Claude",
                               ChatTime(session.modified), ToUtf8(session.title));
        }
        if (sessions.size() > most) {
            out += std::format("  … and {} older: list_chats with this project lists up to 200\n", sessions.size() - most);
        }
    }
    return ToolResult{std::move(out), false};
}

ToolResult Tools::ReadChat(const Json& input) const {
    const std::string id = StringArg(input, "id");
    if (id.empty()) {
        return Error("id is required (list_chats lists them)");
    }
    const std::string project = StringArg(input, "project");
    for (const std::wstring& folder : Projects(project)) {
        if (const std::optional<std::string> markdown = ChatMarkdown(folder, id)) {
            return ReadWindow(*markdown, input, "chat");
        }
    }
    return Error("No chat " + id + (project.empty() ? " in this project" : " in " + project) +
                 "; list_chats lists them");
}

ToolResult Tools::WriteFile(const Json& input) const {
    const std::string path = StringArg(input, "path");
    if (path.empty() || !JsonAt(input, "content").is_string()) {
        return Error("path and content are required");
    }
    const fs::path file = Resolve(path);
    std::error_code ec;
    if (file.has_parent_path()) {
        fs::create_directories(file.parent_path(), ec);
    }
    const std::string content = StringArg(input, "content");
    if (!WriteWhole(file, content)) {
        return Error("Cannot write: " + ToUtf8(file.wstring()));
    }
    return ToolResult{std::format("Wrote {} bytes to {}", content.size(), ToUtf8(file.wstring())), false};
}

ToolResult Tools::EditFile(const Json& input) const {
    const std::string path = StringArg(input, "path");
    if (path.empty()) {
        return Error("path and a non-empty old_string are required");
    }
    const fs::path file = Resolve(path);
    std::string text;
    if (!ReadWhole(file, text)) {
        return Error("Cannot read: " + ToUtf8(file.wstring()));
    }
    size_t count = 0;
    std::string reason;
    if (!ApplyEdit(text, input, ToUtf8(file.wstring()), count, reason)) {
        return Error(reason);
    }
    if (!WriteWhole(file, text)) {
        return Error("Cannot write: " + ToUtf8(file.wstring()));
    }
    return ToolResult{std::format("Replaced {} occurrence(s) in {}", count, ToUtf8(file.wstring())), false};
}

ToolResult Tools::ListDirectory(const Json& input) const {
    const fs::path dir = Resolve(StringArg(input, "path"));
    std::error_code ec;
    std::vector<std::pair<std::string, std::string>> dirs, files;
    for (fs::directory_iterator it(dir, ec), last; !ec && it != last; it.increment(ec)) {
        std::error_code entryError;
        const std::string name = ToUtf8(it->path().filename().wstring());
        if (it->is_directory(entryError)) {
            dirs.emplace_back(name + "/", std::string());
        } else {
            const auto size = it->file_size(entryError);
            files.emplace_back(name, entryError ? std::string() : std::format("  ({} bytes)", size));
        }
    }
    if (ec && dirs.empty() && files.empty()) {
        return Error("Cannot list: " + ToUtf8(dir.wstring()));
    }
    std::ranges::sort(dirs);
    std::ranges::sort(files);
    std::string text = ToUtf8(dir.wstring()) + "\n";
    size_t shown = 0;
    for (const auto* group : {&dirs, &files}) {
        for (const auto& [name, extra] : *group) {
            if (shown++ == kListLimit) {
                text += std::format("… and {} more\n", dirs.size() + files.size() - kListLimit);
                return ToolResult{std::move(text), false};
            }
            text += name + extra + "\n";
        }
    }
    return ToolResult{std::move(text), false};
}

ToolHost::ToolHost(Tools& tools, Reply reply, Done done)
    : tools_(tools), reply_(std::move(reply)), done_(std::move(done)) {}

ToolHost::~ToolHost() {
    CancelAll();
    std::lock_guard lock(mutex_);
    for (Job& job : jobs_) {
        if (job.thread.joinable()) {
            job.thread.join();
        }
    }
}

void ToolHost::CancelAll() {
    std::lock_guard lock(mutex_);
    for (Job& job : jobs_) {
        job.cancel = true;
    }
}

bool ToolHost::CancelOne(const std::string& name, const Json& input) {
    std::lock_guard lock(mutex_);
    bool found = false;
    for (Job& job : jobs_) {
        if (!job.done && !job.cancel && job.name == name && job.arguments == input) {
            job.cancel = true;
            found = true;
        }
    }
    if (!found) {  // the input came back changed (a default filled in): a single call of that tool is it
        Job* only = nullptr;
        int running = 0;
        for (Job& job : jobs_) {
            if (!job.done && !job.cancel && job.name == name) {
                only = &job;
                ++running;
            }
        }
        if (running == 1) {
            only->cancel = true;
            found = true;
        }
    }
    return found;
}

void ToolHost::Reap() {
    std::lock_guard lock(mutex_);
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if (it->done) {
            it->thread.join();
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }
}

void ToolHost::HandleMcp(const std::string& requestId, const Json& request) {
    Reap();
    const Json& message = JsonAt(request, "message");
    const std::string method = JsonStr(message, "method");
    const Json& params = JsonAt(message, "params");
    Json id = nullptr;
    if (const auto it = message.find("id"); message.is_object() && it != message.end()) {
        id = *it;
    }
    const auto answer = [&](Json result) {
        reply_(requestId, Json{{"mcp_response", {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}}});
    };

    if (method == "initialize") {
        answer(Json{{"protocolVersion", JsonStr(params, "protocolVersion")},
                    {"capabilities", {{"tools", Json::object()}}},
                    {"serverInfo", {{"name", kToolServer}, {"version", "0.1.0"}}}});
    } else if (method == "tools/list") {
        answer(Json{{"tools", tools_.Definitions()}});
    } else if (method == "tools/call") {
        std::lock_guard lock(mutex_);
        Job& job = jobs_.emplace_back();
        const std::string name = JsonStr(params, "name");
        Json arguments = JsonAt(params, "arguments");
        job.name = name;
        job.arguments = arguments;
        const std::string toolUseId = JsonStr(JsonAt(params, "_meta"), "claudecode/toolUseId");
        job.thread = std::thread([this, &job, requestId, id, name, toolUseId, arguments = std::move(arguments)] {
            const ToolResult result = tools_.Execute(name, arguments, job.cancel);
            Json content = Json::array({Json{{"type", "text"}, {"text", result.text}}});
            if (!result.imageBase64.empty()) {
                content.push_back(Json{{"type", "image"}, {"data", result.imageBase64}, {"mimeType", result.imageType}});
            }
            reply_(requestId,
                   Json{{"mcp_response",
                         {{"jsonrpc", "2.0"},
                          {"id", id},
                          {"result", {{"content", std::move(content)}, {"isError", result.isError}}}}}});
            if (done_ && !toolUseId.empty()) {
                done_(toolUseId, result);
            }
            job.done = true;
        });
    } else {
        answer(Json::object());  // notifications/initialized, ping …
    }
}

}  // namespace aic
