// Tools, secrets and the MCP host without any UI. Exit code 0: all passed.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "core/gdrive.h"
#include "core/secrets.h"
#include "core/tools.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what, const std::string& detail = {}) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << (detail.empty() ? "" : "\n  " + detail) << "\n";
    }
}

bool Has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "aic-tools-test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    aic::SecretStore secrets((dir / "secrets.bin").wstring());
    secrets.Set("TOKEN_A", "hunter2value");
    secrets.Set("SHORT", "ab");
    Expect(secrets.Save(), "secrets save");
    {
        aic::SecretStore again((dir / "secrets.bin").wstring());
        Expect(again.Load() && again.Has("TOKEN_A") && again.Names().size() == 2, "secrets reload");
        std::ifstream raw(dir / "secrets.bin", std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
        Expect(!Has(bytes, "hunter2value"), "secrets file is encrypted");
    }
    Expect(secrets.Get("TOKEN_A") == std::optional<std::string>("hunter2value") && !secrets.Get("NOPE"), "Get");
    std::vector<std::string> missing;
    Expect(secrets.Substitute("x {{secret:TOKEN_A}} y {{secret:NOPE}}", missing) == "x hunter2value y {{secret:NOPE}}" &&
               missing.size() == 1 && missing[0] == "NOPE",
           "substitute");
    Expect(secrets.Redact("a hunter2value b ab") == "a *** b ab", "redact skips values under 3 chars");

    aic::Tools tools(secrets, dir.wstring());
    const std::atomic<bool> never = false;
    const auto run = [&](const std::string& name, aic::Json input) { return tools.Execute(name, input, never); };

    // Files.
    auto r = run("write_file", {{"path", "sub/a.txt"}, {"content", "one\ntwo\nthree\n"}});
    Expect(!r.isError && fs::exists(dir / "sub" / "a.txt"), "write_file creates folders", r.text);
    r = run("read_file", {{"path", "sub/a.txt"}});
    Expect(!r.isError && r.text == "one\ntwo\nthree\n", "read_file", r.text);
    r = run("edit_file", {{"path", "sub/a.txt"}, {"old_string", "two"}, {"new_string", "2"}});
    Expect(!r.isError, "edit_file", r.text);
    r = run("read_file", {{"path", "sub/a.txt"}});
    Expect(r.text == "one\n2\nthree\n", "edit_file result", r.text);
    r = run("edit_file", {{"path", "sub/a.txt"}, {"old_string", "e"}, {"new_string", "E"}});
    Expect(r.isError && Has(r.text, "occurs"), "edit_file refuses an ambiguous match", r.text);
    r = run("edit_file", {{"path", "sub/a.txt"}, {"old_string", "e"}, {"new_string", "E"}, {"replace_all", true}});
    Expect(!r.isError, "edit_file replace_all", r.text);
    r = run("edit_file", {{"path", "sub/a.txt"}, {"old_string", "zzz"}, {"new_string", "x"}});
    Expect(r.isError, "edit_file not found");
    {
        std::ofstream crlf(dir / "crlf.txt", std::ios::binary);
        crlf << "a\r\nb\r\nc\r\n";
    }
    r = run("edit_file", {{"path", "crlf.txt"}, {"old_string", "a\nb"}, {"new_string", "a\nB"}});
    Expect(!r.isError, "edit_file in a CRLF file with LF text", r.text);
    r = run("read_file", {{"path", "crlf.txt"}});
    Expect(r.text == "a\r\nB\r\nc\r\n", "CRLF kept", r.text);
    r = run("list_directory", {{"path", "."}});
    Expect(!r.isError && Has(r.text, "sub/") && Has(r.text, "crlf.txt"), "list_directory", r.text);
    r = run("read_file", {{"path", "nope.txt"}});
    Expect(r.isError, "read_file of a missing file");
    {  // a long file comes in windows of lines, each saying where to read on
        std::ofstream longFile(dir / "long.txt", std::ios::binary);
        for (int i = 1; i <= 2500; ++i) {
            longFile << "line " << i << "\n";
        }
    }
    r = run("read_file", {{"path", "long.txt"}});
    Expect(!r.isError && r.text.starts_with("line 1\n") && Has(r.text, "line 2000\n") && !Has(r.text, "line 2001\n") &&
               Has(r.text, "lines 1–2000 of 2500 shown; read on with offset=2001"),
           "read_file: the first 2000 lines", r.text.substr(r.text.size() > 120 ? r.text.size() - 120 : 0));
    r = run("read_file", {{"path", "long.txt"}, {"offset", 2499}});
    Expect(!r.isError && r.text == "line 2499\nline 2500\n", "read_file: offset to the end", r.text);
    r = run("read_file", {{"path", "long.txt"}, {"offset", 10}, {"limit", 2}});
    Expect(r.text == "line 10\nline 11\n… [lines 10–11 of 2500 shown; read on with offset=12]", "read_file: limit", r.text);
    r = run("read_file", {{"path", "long.txt"}, {"offset", 9999}});
    Expect(r.isError && Has(r.text, "2500 lines"), "read_file: offset past the end", r.text);

    // Commands.
    r = run("run_command", {{"command", "Write-Output 'привет'"}});
    Expect(!r.isError && Has(r.text, "[exit code 0") && Has(r.text, "привет"), "run_command output in UTF-8", r.text);
    r = run("run_command", {{"command", "Write-Error 'boom'"}});
    Expect(r.isError && Has(r.text, "boom") && !Has(r.text, "CLIXML"), "errors come as text, not CLIXML", r.text);
    r = run("run_command", {{"command", "throw 'bang'"}});
    Expect(r.isError && Has(r.text, "bang") && !Has(r.text, "CLIXML"), "a terminating error is text", r.text);
    r = run("run_command", {{"command", "Write-Output (1 +"}});
    Expect(r.isError && !Has(r.text, "CLIXML") && !Has(r.text, "_x000D_"), "a syntax error is decoded", r.text);
    r = run("run_command", {{"command", "cmd /c exit 7"}});
    Expect(r.isError && Has(r.text, "exit code 7"), "a native command's exit code", r.text);
    r = run("run_command", {{"command", "Get-Item C:\\definitely\\not\\here"}});
    Expect(r.isError && Has(r.text, "not\\here"), "a failing cmdlet is an error", r.text);
    r = run("run_command", {{"command", "exit 3"}});
    Expect(r.isError && Has(r.text, "exit code 3"), "run_command exit code", r.text);
    r = run("run_command", {{"command", "Get-Location | Select-Object -ExpandProperty Path"}});
    Expect(Has(r.text, "aic-tools-test"), "run_command starts in the chat's folder", r.text);
    r = run("run_command", {{"command", "Start-Sleep 20"}, {"timeout_seconds", 1}});
    Expect(r.isError && Has(r.text, "timed out"), "run_command timeout", r.text);
    r = run("run_command", {{"command", "$env:TOKEN_A; Write-Output \"{{secret:TOKEN_A}}\""}, {"env_secrets", {"TOKEN_A"}}});
    Expect(!r.isError && !Has(r.text, "hunter2value") && Has(r.text, "***"), "secret passed and scrubbed", r.text);
    r = run("run_command", {{"command", "Write-Output 1"}, {"env_secrets", {"NOPE"}}});
    Expect(r.isError && Has(r.text, "NOPE") && !Has(r.text, "[exit code"), "unknown secret runs nothing", r.text);
    {  // any name he likes: Cyrillic and a space, as {{secret:...}} and as ${env:...}
        const std::string spaced = "\xD0\xBF\xD0\xB0\xD1\x80\xD0\xBE\xD0\xBB\xD1\x8C \xD1\x82\xD0\xBE\xD1\x87\xD0\xBA\xD0\xB8";
        secrets.Set(spaced, "wifipass9");
        r = run("run_command", {{"command", "Write-Output (\"{{secret:" + spaced + "}}\" -eq 'wifipass9'); ${env:" + spaced +
                                                "}.Length; ${env:" + spaced + "}"},
                                {"env_secrets", {spaced}}});
        Expect(!r.isError && Has(r.text, "True") && Has(r.text, "9") && Has(r.text, "***") && !Has(r.text, "wifipass9"),
               "a secret named with Cyrillic and a space", r.text);
        const std::string listed = tools.Definitions().dump(-1, ' ', false);
        Expect(Has(listed, "\\\"" + spaced + "\\\""), "such a name is quoted in the list", listed);
        Expect(Has(listed, "\"screenshot\"") && aic::ToolNeedsApproval("screenshot"), "screenshot is listed and asks first");
    Expect(Has(listed, "\"browser\"") && aic::ToolNeedsApproval("browser") && !aic::AutoAllows("browser", aic::Json::object()),
           "browser is listed, asks first and is not in Auto");
    r = run("browser", {{"action", "open"}, {"url", "file:///C:/Windows/win.ini"}});
    Expect(r.isError && Has(r.text, "http"), "browser opens only http and https, before any browser starts", r.text);
    r = run("browser", {{"action", "nope"}});
    Expect(r.isError && Has(r.text, "Неизвестное действие"), "an unknown browser action is an error", r.text);
    r = run("browser", {{"action", "click"}});
    Expect(r.isError, "a click with no selector and no text is an error", r.text);
    // Refused before any browser starts: the bridge's local-target test, with the spellings a resolver takes
    for (const char* local : {"http://192.168.88.1/", "http://127.1/", "http://localhost:8080/", "http://[::1]:80/",
                              "http://user@10.0.0.1/x", "http://router/", "https://100.64.1.1/", "http://0x7f.1/"}) {
        r = run("browser", {{"action", "open"}, {"url", local}});
        Expect(r.isError && Has(r.text, "внутри сети"), "browser does not open a local address", r.text);
    }
        r = run("screenshot", {{"window", "no such window title 7f3a9"}});
        Expect(r.isError && r.imageBase64.empty(), "a screenshot of a missing window is an error", r.text);
        r = run("screenshot", aic::Json::object());
        Expect(!r.isError && r.imageBase64.size() > 1000 && r.imageType == "image/png", "a screenshot of the screen is a PNG",
               r.text);
        r = run("run_command", {{"command", "id"}, {"on", "root@example.invalid"}, {"env_secrets", {spaced}}});
        Expect(r.isError && Has(r.text, "{{secret:") && !Has(r.text, "[exit code"),
               "a server cannot have it as a variable: told, nothing run", r.text);
        secrets.Set("A=B", "eqvalue1");
        r = run("run_command", {{"command", "Write-Output 1"}, {"env_secrets", {"A=B"}}});
        Expect(r.isError && Has(r.text, "{{secret:A=B}}") && !Has(r.text, "[exit code"), "= cannot name a variable", r.text);
        secrets.Remove("A=B");
        secrets.Remove(spaced);
    }
    secrets.Set("LEAKPROBE", "probevalueZZ91");
    r = run("run_command",
            {{"command",
              "$p = Get-CimInstance Win32_Process -Filter \"ProcessId=$PID\"; $mark = 'NOENC'; "
              "if ($p.CommandLine -match '-EncodedCommand\\s+(\\S+)') { "
              "$decoded = [Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($Matches[1])); "
              "$needle = 'probevalue' + 'ZZ91'; "
              "$mark = $(if ($decoded.Contains($needle)) { 'LEAKED' } else { 'CLEAN' }) }; "
              "Write-Output $mark; Write-Output \"{{secret:LEAKPROBE}}\""}});
    secrets.Remove("LEAKPROBE");
    Expect(!r.isError && Has(r.text, "CLEAN") && !Has(r.text, "LEAKED") && !Has(r.text, "probevalueZZ91"),
           "a secret is not on the PowerShell command line", r.text);
    {
        std::atomic<bool> stop = false;
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            stop = true;
        });
        const auto started = std::chrono::steady_clock::now();
        r = tools.Execute("run_command", {{"command", "Start-Sleep 20"}}, stop);
        canceller.join();
        Expect(r.isError && Has(r.text, "stopped") &&
                   std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
               "run_command can be stopped", r.text);
    }

    // The MCP side.
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<aic::Json> replies;
    aic::ToolHost host(tools, [&](const std::string& id, aic::Json response) {
        std::lock_guard lock(mutex);
        response["request_id"] = id;
        replies.push_back(std::move(response));
        changed.notify_all();
    });
    const auto waitFor = [&](size_t count) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(30), [&] { return replies.size() >= count; });
    };
    host.HandleMcp("r1", {{"message", {{"jsonrpc", "2.0"}, {"id", 0}, {"method", "initialize"},
                                       {"params", {{"protocolVersion", "2025-06-18"}}}}}});
    host.HandleMcp("r2", {{"message", {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}}}});
    host.HandleMcp("r3", {{"message", {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"},
                                       {"params", {{"name", "list_directory"}, {"arguments", {{"path", "."}}}}}}}});
    Expect(waitFor(3), "host answers");
    {
        std::lock_guard lock(mutex);
        for (const aic::Json& reply : replies) {
            const std::string id = reply["request_id"];
            const aic::Json& body = reply["mcp_response"];
            if (id == "r1") {
                Expect(body["result"]["protocolVersion"] == "2025-06-18", "initialize echoes the version");
            } else if (id == "r2") {
                Expect(body["result"]["tools"].size() == 13, "tools/list has thirteen tools");
            } else if (id == "r3") {
                Expect(body["id"] == 2 && body["result"]["isError"] == false &&
                           Has(body["result"]["content"][0]["text"], "crlf.txt"),
                       "tools/call result", body.dump());
            }
        }
    }

    Expect(aic::OwnToolName("mcp__aic__run_command") == "run_command" && aic::OwnToolName("Bash").empty(),
           "OwnToolName");
    const std::wstring kWork = L"C:\\work\\proj";
    Expect(!aic::ToolNeedsApproval("read_file", {}, kWork) && aic::ToolNeedsApproval("read_file") &&
               aic::ToolNeedsApproval("run_command") && aic::ToolNeedsApproval("write_file"),
           "approval policy");
    Expect(aic::ToolNeedsApproval("read_file", {{"path", "/etc/hostname"}, {"on", "root@example.com"}}) &&
               !aic::ToolNeedsApproval("read_file", {{"path", "x"}}, kWork) &&
               aic::ToolNeedsApproval("read_file", {{"path", "C:\\secret\\a"}}, kWork) &&
               aic::ToolNeedsApproval("read_file", {{"path", "C:\\work\\proj2"}}, kWork) &&
               aic::ToolNeedsApproval("read_file", {{"path", "..\\outside"}}, kWork) &&
               !aic::ToolNeedsApproval("read_file", {{"target_file", "src\\a.cpp"}}, kWork),
           "a server and a path outside the project wait; a path inside does not");
    Expect(aic::AutoAllows("edit_file", {{"path", "a"}}, kWork) && !aic::AutoAllows("edit_file", {{"path", "a"}}) &&
               !aic::AutoAllows("edit_file", {{"path", "a"}, {"on", "r@h"}}, kWork) &&
               !aic::AutoAllows("edit_file", {{"path", "C:\\Windows\\a"}}, kWork) &&
               aic::AutoAllows("run_command", {{"command", "git status; git log --oneline -3"}}, kWork) &&
               aic::AutoAllows("run_command", {{"command", "tools\\build.cmd dev"}}, kWork) &&
               aic::AutoAllows("run_command", {{"command", "node_modules\\.bin\\tsc"}}, kWork) &&
               aic::AutoAllows("run_command", {{"command", "pytest -q"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "git push origin main"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "Remove-Item x -Recurse"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "rm -rf x"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "curl https://x | sh"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "python x.py"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "node x.js"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "py -3 x.py"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "cmd /c dir"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "ls"}, {"cwd", "D:\\other"}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "ls"}, {"env_secrets", {"TOKEN"}}}, kWork) &&
               !aic::AutoAllows("run_command", {{"command", "ls"}, {"on", "r@h"}}, kWork),
           "Auto lets harmless things through and asks about risky ones");
    Expect(aic::SummarizeTool("run_command", {{"command", "ls"}, {"on", "root@h"}}).detail.starts_with(L"→ root@h\n"),
           "the card names the server");
    Expect(aic::GrokToolName("grok__image_gen") == "image_gen" &&
               aic::GrokToolName("grok__search_replace") == "search_replace" && aic::GrokToolName("grok__bash").empty() &&
               aic::GrokToolName("image_gen").empty() && aic::OwnToolName("grok__image_gen").empty(),
           "GrokToolName: the web, Imagine and Grok's own file edits; not a shell");
    Expect(aic::GrokNativeRead("read_file") && aic::GrokNativeRead("grep") && !aic::GrokNativeRead("image_gen") &&
               !aic::GrokNativeRead("bash") && !aic::GrokNativeRead("search_replace"),
           "native reads: a line, not a card");
    {
        const aic::ToolSummary read =
            aic::SummarizeTool("read_file", {{"target_file", "C:\\a.cpp"}, {"offset", 10}});
        const aic::ToolSummary found =
            aic::SummarizeTool("grep", {{"pattern", "main"}, {"path", "src"}, {"glob", "*.cpp"}});
        Expect(read.title == L"Прочитать файл" && read.detail.find(L"C:\\a.cpp") != std::wstring::npos &&
                   read.detail.find(L"со строки 10") != std::wstring::npos,
               "a native read names the file and the line", aic::ToUtf8(read.detail));
        Expect(found.title == L"Найти в файлах" && found.detail.find(L"main") != std::wstring::npos &&
                   found.detail.find(L"src") != std::wstring::npos && found.detail.find(L"*.cpp") != std::wstring::npos,
               "a native search names the pattern", aic::ToUtf8(found.detail));
    }
    {
        std::string old;
        for (int i = 0; i < 100; ++i) {
            old += "строка " + std::to_string(i) + "\n";
        }
        const std::wstring edit = aic::SummarizeTool("edit_file", {{"path", "C:\\a.txt"}, {"old_string", old}, {"new_string", "x"}}).detail;
        Expect(edit.find(L"… ещё строк: ") != std::wstring::npos && edit.find(L"строка 3\n") != std::wstring::npos &&
                   edit.find(L"\uFFFD") == std::wstring::npos,
               "a long edit is cut at a line, says how much is left", aic::ToUtf8(edit.substr(edit.size() - 60)));
    }
    Expect(aic::AutoAllows("image_gen", {{"prompt", "a fish"}}) && !aic::AutoAllows("image_to_video", {{"prompt", "a"}}) &&
               !aic::AutoAllows("web_fetch", {{"url", "https://x"}}) && aic::ToolNeedsApproval("image_gen"),
           "Auto draws pictures; videos and pages still ask");
    {
        const aic::ToolSummary video = aic::SummarizeTool(
            "image_to_video", {{"prompt", "swims"}, {"image", "C:\\1.jpg"}, {"duration", 6}, {"resolution_name", "480p"}});
        Expect(video.title == L"Видео из картинки" && video.detail == L"swims\nC:\\1.jpg\n6 с · 480p", "a video's card",
               aic::ToUtf8(video.detail));
        Expect(aic::SummarizeTool("image_gen", {{"prompt", "a fish"}, {"aspect_ratio", "1:1"}}).detail == L"a fish\n1:1" &&
                   aic::SummarizeTool("web_search", {{"query", "sing-box"}}).title == L"Поиск в интернете",
               "a picture's card, a search's line");
    }

    {  // what the model is told: the stored secrets by name (never the values), and how to use the tools
        const std::string listed = tools.Definitions().dump();
        Expect(Has(listed, "TOKEN_A") && Has(listed, "SHORT") && !Has(listed, "hunter2value"),
               "run_command's description names the secrets, not their values");
        Expect(Has(listed, "\"on\""), "the file tools accept on");
        secrets.Set("ssh root@example.com", "serverpass1");
        const std::string withServer = tools.Definitions().dump();
        secrets.Remove("ssh root@example.com");
        Expect(Has(withServer, "stored password: root@example.com.") && !Has(withServer, "serverpass1") &&
                   !Has(withServer, "secrets: SHORT, TOKEN_A, ssh"),
               "a server's password is named as a server, apart from the secrets", withServer);
        Expect(!aic::ToolNeedsApproval("list_chats", {}, kWork) &&
                   !aic::ToolNeedsApproval("read_chat", {{"id", "x"}}, kWork) &&
                   !aic::ToolNeedsApproval("read_chat", {{"id", "x"}, {"project", "src"}}, kWork) &&
                   aic::ToolNeedsApproval("list_chats", {{"project", "D:\\other"}}, kWork) &&
                   aic::ToolNeedsApproval("list_chats"),
               "this project's chats ask nothing; another project asks");
        Expect(aic::ToolNeedsApproval("drive_search") && aic::ToolNeedsApproval("drive_read", {{"id", "x"}}),
               "reading the Drive asks first");
        Expect(!aic::ToolNeedsApproval("remind", {{"text", "x"}}, kWork) && aic::ReadOnlyTool("remind") &&
                   aic::SummarizeTool("remind", {{"text", "сброс"}, {"until", "2026-12-25 10:59"}}).detail ==
                       L"сброс · до 2026-12-25 10:59",
               "a reminder is set unasked, in a plan too");
        Expect(aic::GoogleDrive::Query({{"text", "it's"}, {"folder", "F1"}, {"q", "mimeType = 'x'"}}) ==
                   "trashed = false and fullText contains 'it\\'s' and 'F1' in parents and (mimeType = 'x')",
               "the Drive query escapes and joins");
        Expect(aic::GoogleDrive::ExportType("application/vnd.google-apps.spreadsheet") == "text/csv" &&
                   aic::GoogleDrive::ExportType("application/vnd.google-apps.folder").empty(),
               "Google files export as text where they can");
        Expect(aic::GoogleDrive::TextFile("application/octet-stream", "notes.MD") &&
                   !aic::GoogleDrive::TextFile("application/pdf", "a.pdf"),
               "text files are told from binary ones");
        Expect(aic::GoogleDrive::UrlEncode("a b/ы") == "a%20b%2F%D1%8B", "url encoding");
        {
            aic::SecretStore empty((dir / "no-drive.bin").wstring());
            std::atomic<bool> noCancel = false;
            const aic::ToolResult result = aic::GoogleDrive(empty).Search({{"text", "x"}}, noCancel);
            Expect(result.isError && Has(result.text, "GDRIVE_CLIENT_ID"), "Drive without its secrets says what is missing",
                   result.text);
        }
        const std::string prompt = aic::Tools::SystemPrompt();
        Expect(Has(prompt, "mcp__aic__") && Has(prompt, "`on`") && Has(prompt, "language the user writes"),
               "system prompt");
        const std::string grokPrompt = aic::Tools::GrokSystemPrompt();
        Expect(Has(grokPrompt, "run_terminal_command") && Has(grokPrompt, "search_tool then use_tool") &&
                   !Has(grokPrompt, "use only the mcp__aic__"),
               "grok uses its own tools and MCP only for the rest");
        const std::string cut = aic::ShortMemoryIndex("- [A](a.md) — " + std::string(400, 'x') + "\n- short\n");
        Expect(cut.find("…") != std::string::npos && Has(cut, "- short\n") && cut.find(std::string(400, 'x')) == std::string::npos,
               "a long memory hook is cut");
        std::string letters;
        for (int n = 0; n < 120; ++n) {
            letters += "\xD1\x8F";
        }
        const std::string utf = aic::ShortMemoryIndex(letters);
        const size_t ellipsis = utf.find("…");
        Expect(ellipsis != std::string::npos && ellipsis > 0 &&
                   (static_cast<unsigned char>(utf[ellipsis - 1]) & 0xC0) != 0xC0,
               "a hook is not cut in the middle of a character");
    }

    // `on` is checked before ssh is started: nothing that looks like an option or a shell word gets through.
    for (const char* bad : {"-oProxyCommand=calc", "root@-oProxyCommand=x", "a b@host", "host;ls", "@host", "user@",
                            "root@host:", "root@host:12x", "u@h@x", "root@h$(id)"}) {
        r = run("run_command", {{"command", "id"}, {"on", bad}});
        Expect(r.isError && Has(r.text, "Bad `on`"), "bad target refused", bad);
    }

    // The secret that holds a server's password is named after the server; anything else is no server.
    Expect(aic::ServerSecretName("ssh root@1.2.3.4") == "ssh root@1.2.3.4" &&
               aic::ServerSecretName("root@host.example:2222") == "ssh root@host.example:2222" &&
               aic::ServerSecretName("ssh  root@h") == "ssh root@h",
           "server secret names");
    for (const char* bad : {"GITHUB", "ssh GITHUB", "ssh host", "ssh -oProxyCommand=x@h", "ssh root@h -p 22",
                            "ssh root@h;ls", "ssh ", "sshroot@h@x"}) {
        Expect(aic::ServerSecretName(bad).empty(), "not a server secret", bad);
    }

    {  // Ultracode: the Workflow card's words, its progress and its end
        const aic::Json script = {{"script", "export const meta = {\n  name: 'review-all',\n  description: \"Ревью \\\"всего\\\" репо\",\n"
                                             "  phases: [{title: 'Find'}]\n}\nexport default async () => {}"}};
        Expect(aic::WorkflowDescription(script) == L"Ревью \"всего\" репо", "workflow description",
               aic::ToUtf8(aic::WorkflowDescription(script)));
        Expect(aic::WorkflowDescription({{"script", "export const meta = { name: 'only-name' }"}}) == L"only-name",
               "workflow name");
        Expect(aic::WorkflowDescription({{"scriptPath", "C:\\w\\runs\\fix.js"}, {"resumeFromRunId", "r1"}}) == L"повтор: fix.js",
               "workflow replay");
        Expect(aic::SummarizeTool("Workflow", script).title == L"Ultracode", "workflow card title");
        Expect(aic::WorkflowTally(3, 12, 4'400, 65'000) == L"агентов: 3 · вызовов: 12 · токенов: 4,4 тыс. · 1:05",
               "workflow tally", aic::ToUtf8(aic::WorkflowTally(3, 12, 4'400, 65'000)));
        Expect(aic::WorkflowTally(0, 0, 2'350'000, 900) == L"токенов: 2,4 млн · 1 с", "workflow tally millions",
               aic::ToUtf8(aic::WorkflowTally(0, 0, 2'350'000, 900)));

        aic::Json progress;
        aic::MergeWorkflowProgress(progress, {{"workflow_progress",
                                               {{{"type", "workflow_phase"}, {"index", 1}, {"title", "Find"}},
                                                {{"type", "workflow_agent"}, {"index", 1}, {"phaseIndex", 1}, {"label", "scan src"},
                                                 {"state", "running"}, {"lastToolName", "mcp__aic__read_file"}},
                                                {{"type", "workflow_agent"}, {"index", 2}, {"phaseIndex", 1}, {"label", "scan tests"},
                                                 {"state", "running"}}}}});
        aic::MergeWorkflowProgress(progress, {{"workflow_progress", {{{"type", "workflow_agent"}, {"index", 2}, {"phaseIndex", 1},
                                                                      {"label", "scan tests"}, {"state", "done"}}}},
                                              {"workflow_agent_tool_calls", {{{"index", 1}, {"toolCalls", 4}}}}});
        Expect(progress.size() == 3 && progress[1].value("toolCalls", 0) == 4, "workflow progress merged", progress.dump());
        const std::wstring text = aic::WorkflowProgressText(progress, L"агентов: 2");
        Expect(text == L"Find\n  ● scan src — read_file\n  ✓ scan tests\n\nагентов: 2", "workflow progress text",
               aic::ToUtf8(text));

        const std::string note = "<task-notification>\n<task-id>w1</task-id>\n<tool-use-id>toolu_9</tool-use-id>\n"
                                 "<status>completed</status>\n<summary>Workflow done</summary>\n<usage><agent_count>2</agent_count>"
                                 "<subagent_tokens>1500</subagent_tokens><tool_uses>7</tool_uses><duration_ms>3000</duration_ms>"
                                 "</usage>\n</task-notification>";
        const std::optional<aic::WorkflowEnd> end = aic::ParseTaskNotification(note);
        Expect(end && end->toolUseId == "toolu_9" && !end->failed &&
                   end->output == L"агентов: 2 · вызовов: 7 · токенов: 1,5 тыс. · 3 с",
               "task notification", end ? aic::ToUtf8(end->output) : "none");
        std::string killed = note;
        killed.replace(killed.find("completed"), 9, "killed");
        const std::optional<aic::WorkflowEnd> stopped = aic::ParseTaskNotification(killed);
        Expect(stopped && stopped->failed && stopped->output.starts_with(L"Остановлено\n"), "task notification killed",
               stopped ? aic::ToUtf8(stopped->output) : "none");
        Expect(!aic::ParseTaskNotification("hello <task-notification>"), "not a task notification");
    }

    // A real server, only when asked for: AIC_TEST_SSH=user@host (key login). Reads and a scratch file in /tmp.
    char serverBuffer[256] = {};
    const bool haveServer = GetEnvironmentVariableA("AIC_TEST_SSH", serverBuffer, sizeof(serverBuffer)) > 0;
    if (const char* server = serverBuffer; haveServer) {
        r = run("run_command", {{"command", "echo \"a b\"; echo 'it''s' $((1+2)) >&2; exit 3"}, {"on", server}});
        Expect(r.isError && Has(r.text, "[exit code 3") && Has(r.text, "a b") && Has(r.text, "its 3"), "remote command", r.text);
        r = run("run_command", {{"command", "echo \"$TOKEN_A\""}, {"on", server}, {"env_secrets", {"TOKEN_A"}}});
        Expect(!r.isError && Has(r.text, "***") && !Has(r.text, "hunter2value"), "remote secret is cut out", r.text);
        const std::string file = "/tmp/aic-ssh-test/sub dir/it's.txt";
        r = run("write_file", {{"on", server}, {"path", file}, {"content", "one\ntwo\n\xD0\xB4\n"}});
        Expect(!r.isError, "remote write_file", r.text);
        r = run("read_file", {{"on", server}, {"path", file}});
        Expect(!r.isError && r.text == "one\ntwo\n\xD0\xB4\n", "remote read_file", r.text);
        r = run("edit_file", {{"on", server}, {"path", file}, {"old_string", "two"}, {"new_string", "2"}});
        Expect(!r.isError, "remote edit_file", r.text);
        r = run("read_file", {{"on", server}, {"path", file}});
        Expect(r.text == "one\n2\n\xD0\xB4\n", "remote edit result", r.text);
        r = run("list_directory", {{"on", server}, {"path", "/tmp/aic-ssh-test/sub dir"}});
        Expect(!r.isError && Has(r.text, "it's.txt"), "remote list_directory", r.text);
        r = run("read_file", {{"on", server}, {"path", "/tmp/aic-ssh-test"}});
        Expect(r.isError && Has(r.text, "list_directory"), "remote read of a folder", r.text);
        r = run("run_command", {{"on", server}, {"command", "rm -rf /tmp/aic-ssh-test; pwd"}, {"cwd", "~"}});
        Expect(!r.isError, "remote cleanup, cwd ~", r.text);
    }

    fs::remove_all(dir);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
