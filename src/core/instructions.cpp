#include "core/instructions.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <system_error>

#include "core/claude_process.h"

namespace aic {

namespace {

namespace fs = std::filesystem;

std::wstring Folded(std::wstring text) {
    for (wchar_t& c : text) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return text;
}

void Consider(const fs::path& file, std::uintmax_t limit, std::vector<HeavyInstruction>& found) {
    std::error_code error;
    if (!fs::is_regular_file(file, error)) {
        return;
    }
    const std::uintmax_t bytes = fs::file_size(file, error);
    if (error || bytes <= limit) {
        return;
    }
    const std::wstring key = Folded(file.lexically_normal().wstring());
    if (std::ranges::any_of(found, [&](const HeavyInstruction& h) { return Folded(h.path) == key; })) {
        return;
    }
    found.push_back({file.lexically_normal().wstring(), bytes});
}

// One folder's own: its CLAUDE.md files and every rule under .claude\rules.
void Scan(const fs::path& folder, bool withRoot, std::uintmax_t limit, std::vector<HeavyInstruction>& found) {
    if (withRoot) {
        Consider(folder / L"CLAUDE.md", limit, found);
        Consider(folder / L"CLAUDE.local.md", limit, found);
    }
    Consider(folder / L".claude" / L"CLAUDE.md", limit, found);
    std::error_code error;
    const fs::path rules = folder / L".claude" / L"rules";
    if (!fs::is_directory(rules, error)) {
        return;
    }
    for (fs::recursive_directory_iterator it(rules, fs::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        if (Folded(it->path().extension().wstring()) == L".md") {
            Consider(it->path(), limit, found);
        }
    }
}

std::wstring CapitalDrive(std::wstring path) {
    if (path.size() >= 2 && path[1] == L':') {
        path[0] = static_cast<wchar_t>(std::towupper(path[0]));
    }
    return path;
}

}  // namespace

std::vector<HeavyInstruction> HeavyInstructions(const std::wstring& cwd, const std::wstring& home,
                                                std::uintmax_t limit) {
    std::vector<HeavyInstruction> found;
    if (!cwd.empty()) {
        for (fs::path folder = fs::path(cwd).lexically_normal();;) {
            Scan(folder, true, limit, found);
            fs::path up = folder.parent_path();
            if (up.empty() || up == folder) {
                break;
            }
            folder = std::move(up);
        }
    }
    if (!home.empty()) {  // ~\.claude\CLAUDE.md and ~\.claude\rules; ~\CLAUDE.md only as a folder above cwd
        Scan(fs::path(home).lexically_normal(), false, limit, found);
    }
    std::ranges::stable_sort(found, std::ranges::greater{}, &HeavyInstruction::bytes);
    return found;
}

std::vector<std::string> ExcludeForms(const std::wstring& path) {
    std::vector<std::wstring> forms{path};
    std::error_code error;
    if (const fs::path real = fs::canonical(path, error); !error && !real.empty()) {
        forms.push_back(real.wstring());
    }
    for (size_t i = 0, n = forms.size(); i < n; ++i) {
        forms.push_back(CapitalDrive(forms[i]));
    }
    std::vector<std::string> out;
    for (const std::wstring& form : forms) {
        std::string utf8 = ToUtf8(form);
        if (std::ranges::find(out, utf8) == out.end()) {
            out.push_back(std::move(utf8));
        }
    }
    return out;
}

long long EstimateTokens(std::uintmax_t bytes) {
    return static_cast<long long>(bytes * 10 / 36);
}

}  // namespace aic
