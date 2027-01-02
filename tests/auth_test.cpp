// The CLI runner and the status parser, without any UI. Exit code 0: all passed.
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

#include "core/auth.h"
#include "core/claude_process.h"
#include "core/oauth.h"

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
    {
        const aic::AuthStatus s = aic::ParseAuthStatus(
            "{\n  \"loggedIn\": true,\n  \"authMethod\": \"claude.ai\",\n  \"email\": \"a@b.c\",\n  \"subscriptionType\": \"pro\"\n}\n");
        Expect(s.known && s.loggedIn && s.email == "a@b.c" && s.plan == "pro" && s.method == "claude.ai", "status parsed");
    }
    {
        const aic::AuthStatus s = aic::ParseAuthStatus("{\"loggedIn\": false}");
        Expect(s.known && !s.loggedIn && s.email.empty(), "signed out");
    }
    {
        const aic::AuthStatus s = aic::ParseAuthStatus("some warning\n{\"loggedIn\": true, \"email\": \"x@y.z\"}");
        Expect(s.known && s.loggedIn && s.email == "x@y.z", "text before the JSON is skipped");
        Expect(!aic::ParseAuthStatus("not json at all").known, "garbage is not known");
        Expect(!aic::ParseAuthStatus("").known, "empty is not known");
    }
    Expect(aic::FindLoginUrl("Opening browser...\nVisit: https://claude.ai/oauth?x=1&y=2 to continue\n") ==
               "https://claude.ai/oauth?x=1&y=2",
           "login URL");
    Expect(aic::FindLoginUrl("no link here").empty(), "no URL");
    Expect(aic::FindLoginUrl("Open this URL:\n  https://auth.x.ai/oauth2/auth").empty(), "a link cut by the end of a piece");

    // Where a sign-in page sends the person back: only an address on this computer, and never one that just looks so.
    const auto returnTo = [](const std::string& redirect) {
        return aic::ReturnAddress("https://auth.x.ai/oauth2/authorize?client_id=1&redirect_uri=" + aic::UrlEncode(redirect) +
                                  "&state=2");
    };
    Expect(returnTo("http://127.0.0.1:56121/callback") == "http://127.0.0.1:56121/callback", "the way back to 127.0.0.1",
           returnTo("http://127.0.0.1:56121/callback"));
    Expect(returnTo("http://localhost:8123/callback?x=1") == "http://localhost:8123/callback", "the way back has no query",
           returnTo("http://localhost:8123/callback?x=1"));
    for (const char* elsewhere :
         {"https://platform.claude.com/oauth/code/callback", "http://example.com:80/callback", "http://localhost:80@example.com/",
          "http://localhost.example.com:80/", "http://127.0.0.1/callback", "http://127.0.0.1:/callback", "file:///C:/x"}) {
        Expect(returnTo(elsewhere).empty(), "no way back elsewhere", elsewhere);
    }
    Expect(aic::ReturnAddress("https://auth.x.ai/oauth2/authorize?client_id=1").empty(), "no redirect_uri, no way back");

    // Grok's auth.json.
    Expect(aic::GrokSignedInEmail(R"({"https://auth.x.ai::1f2e":{"key":"k","email":"g@x.ai","refresh_token":"r"}})") ==
               "g@x.ai",
           "Grok's account");
    Expect(aic::GrokSignedInEmail(R"({"https://auth.x.ai::1f2e":{"key":"k"}})") == "-", "Grok's account without an email");
    Expect(aic::GrokSignedInEmail(R"({"https://auth.x.ai::1f2e":{"email":"g@x.ai"}})").empty(), "no key, no account");
    Expect(aic::GrokSignedInEmail("{}").empty() && aic::GrokSignedInEmail("").empty() &&
               aic::GrokSignedInEmail("[1]").empty(),
           "no one signed in");

    // The runner.
    aic::CliResult r = aic::RunCli(L"cmd.exe /c echo hello-cli& echo to-stderr 1>&2& exit 3", L"", 20);
    Expect(r.started && r.exitCode == 3 && Has(r.output, "hello-cli") && Has(r.output, "to-stderr"),
           "output of both streams and the exit code", r.output);
    std::string streamed;
    r = aic::RunCli(L"cmd.exe /c echo one", L"", 20, nullptr, [&](const std::string& text) { streamed += text; });
    Expect(Has(streamed, "one"), "output is passed on as it comes", streamed);
    r = aic::RunCli(L"cmd.exe /c ping -n 20 127.0.0.1 >nul", L"", 1);
    Expect(r.timedOut, "timeout");
    {
        std::atomic<bool> stop = false;
        std::thread stopper([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            stop = true;
        });
        const auto started = std::chrono::steady_clock::now();
        r = aic::RunCli(L"cmd.exe /c ping -n 20 127.0.0.1 >nul", L"", 60, &stop);
        stopper.join();
        Expect(r.cancelled && std::chrono::steady_clock::now() - started < std::chrono::seconds(10), "cancel");
    }
    r = aic::RunCli(L"cmd.exe /c echo still-works& whoami.exe", L"", 20, nullptr, {}, {}, {}, {}, true);
    Expect(r.started && r.exitCode != 0 && Has(r.output, "still-works"), "a program kept from starting others", r.output);
    r = aic::RunCli(L"cmd.exe /c whoami.exe", L"", 20);
    Expect(r.exitCode == 0, "... and one that is not", r.output);
    r = aic::RunCli(L"definitely-not-a-program.exe", L"", 5);
    Expect(!r.started, "a missing program does not start");
    {  // reading stdin must not hang: it is empty
        r = aic::RunCli(L"cmd.exe /c set /p x=\"\" & echo done-reading", L"", 15);
        Expect(Has(r.output, "done-reading"), "stdin is empty, not the parent's", r.output);
    }

    // The real CLI, when it is installed.
    const std::wstring exe = aic::FindClaudeExe();
    if (!exe.empty()) {
        const aic::AuthStatus s = aic::QueryAuthStatus(exe, L"");
        Expect(s.known, "claude auth status answers", s.error);
    }
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
