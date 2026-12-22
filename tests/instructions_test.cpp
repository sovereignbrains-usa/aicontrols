// Which instruction files are too big to send with every request, and how their paths go to claudeMdExcludes.
// Exit code 0: all passed.
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <windows.h>

#include "core/claude_process.h"
#include "core/instructions.h"

namespace {

namespace fs = std::filesystem;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void Write(const fs::path& file, size_t bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << std::string(bytes, 'x');
}

bool Has(const std::vector<aic::HeavyInstruction>& found, const fs::path& file) {
    return std::ranges::any_of(found, [&](const aic::HeavyInstruction& h) {
        return fs::path(h.path).lexically_normal() == file.lexically_normal();
    });
}

}  // namespace

int main() {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const fs::path root = fs::path(temp) / (L"aic-instructions-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    fs::remove_all(root, error);
    const fs::path home = root / L"home";
    const fs::path repo = root / L"work" / L"repo";
    const fs::path cwd = repo / L"backend";
    constexpr size_t kBig = aic::kInstructionLimit + 1;

    Write(repo / L"CLAUDE.md", 1'105'662);                // the friend's file of 22.12.2026
    Write(cwd / L"CLAUDE.md", 2'000);                     // a normal one
    Write(cwd / L"CLAUDE.local.md", kBig);                // just over
    Write(repo / L".claude" / L"rules" / L"deep" / L"style.md", kBig);
    Write(repo / L".claude" / L"rules" / L"notes.txt", kBig);  // not a rule
    Write(root / L"work" / L".claude" / L"CLAUDE.md", aic::kInstructionLimit);  // exactly the limit: kept
    Write(home / L".claude" / L"CLAUDE.md", kBig);
    Write(home / L"CLAUDE.md", kBig);                     // not under ~\.claude, and cwd is not under home

    const std::vector<aic::HeavyInstruction> found = aic::HeavyInstructions(cwd.wstring(), home.wstring());
    Expect(found.size() == 4, "four files over the limit");
    Expect(!found.empty() && found.front().bytes == 1'105'662, "the biggest first");
    Expect(Has(found, repo / L"CLAUDE.md"), "a CLAUDE.md in a folder above cwd");
    Expect(Has(found, cwd / L"CLAUDE.local.md"), "CLAUDE.local.md in cwd");
    Expect(Has(found, repo / L".claude" / L"rules" / L"deep" / L"style.md"), "a rule in a subfolder of rules");
    Expect(Has(found, home / L".claude" / L"CLAUDE.md"), "the user's own");
    Expect(!Has(found, cwd / L"CLAUDE.md"), "a small CLAUDE.md is loaded as before");
    Expect(!Has(found, repo / L".claude" / L"rules" / L"notes.txt"), "only .md files are rules");
    Expect(!Has(found, root / L"work" / L".claude" / L"CLAUDE.md"), "a file of exactly the limit is kept");
    Expect(!Has(found, home / L"CLAUDE.md"), "~\\CLAUDE.md is not the user's file unless cwd is under ~");

    Expect(aic::HeavyInstructions((cwd / L"..").wstring(), L"").size() == 2, "a cwd with .. in it, no home");
    Expect(aic::HeavyInstructions(L"", L"").empty(), "nothing given, nothing found");

    {  // claudeMdExcludes compares as written: the form on disk must be among them whatever case cwd was typed in
        const fs::path file = repo / L"CLAUDE.md";
        std::wstring lower = file.wstring();
        for (wchar_t& c : lower) {
            c = static_cast<wchar_t>(std::towlower(c));
        }
        const std::vector<std::string> forms = aic::ExcludeForms(lower);
        Expect(std::ranges::find(forms, aic::ToUtf8(lower)) != forms.end(), "the path as given");
        std::wstring capital = fs::canonical(file).wstring();
        Expect(std::ranges::find(forms, aic::ToUtf8(capital)) != forms.end(), "the path as it is on disk");
        Expect(std::ranges::none_of(forms, [](const std::string& f) { return f.starts_with("\\\\?\\"); }),
               "no \\\\?\\ prefix");
        std::string drive = aic::ToUtf8(lower);
        drive[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(drive[0])));
        Expect(std::ranges::find(forms, drive) != forms.end(), "the given path with a capital drive letter");
        Expect(std::ranges::adjacent_find(forms) == forms.end() &&
                   std::ranges::count(forms, aic::ToUtf8(lower)) == 1,
               "each form once");
        const std::vector<std::string> missing = aic::ExcludeForms(L"C:\\no\\such\\CLAUDE.md");
        Expect(missing.size() == 1 && missing[0] == "C:\\no\\such\\CLAUDE.md", "a missing file: only as given");
    }

    Expect(aic::EstimateTokens(1'105'662) > 290'000 && aic::EstimateTokens(1'105'662) < 330'000,
           "1.1 MB is about 310k tokens");

    fs::remove_all(root, error);
    if (failures == 0) {
        std::cout << "instructions: all passed\n";
    }
    return failures == 0 ? 0 : 1;
}
