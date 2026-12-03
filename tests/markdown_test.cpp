// The markdown subset, without any UI. Exit code 0: all passed.
#include <iostream>
#include <string>

#include "core/markdown.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what, const std::string& detail = {}) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << (detail.empty() ? "" : "\n  " + detail) << "\n";
    }
}

std::string Narrow(const std::wstring& text) {
    std::string out;
    for (const wchar_t c : text) {
        out += c < 128 ? static_cast<char>(c) : '?';
    }
    return out;
}

// The text a span covers.
std::wstring Cover(const aic::MdText& md, const aic::MdSpan& span) {
    return md.text.substr(span.start, span.length);
}

const aic::MdSpan* Find(const aic::MdText& md, unsigned flag) {
    for (const aic::MdSpan& span : md.spans) {
        if ((span.flags & flag) != 0) {
            return &span;
        }
    }
    return nullptr;
}

}  // namespace

int main() {
    using aic::ParseMarkdown;
    {
        const auto md = ParseMarkdown(L"plain **bold** and *it* and `code` end");
        Expect(md.text == L"plain bold and it and code end", "markup is removed", Narrow(md.text));
        const auto* bold = Find(md, aic::kMdBold);
        const auto* italic = Find(md, aic::kMdItalic);
        const auto* code = Find(md, aic::kMdCode);
        Expect(bold && Cover(md, *bold) == L"bold", "bold span");
        Expect(italic && Cover(md, *italic) == L"it", "italic span");
        Expect(code && Cover(md, *code) == L"code" && !code->block, "inline code span");
    }
    {
        const auto md = ParseMarkdown(L"**bold *and italic***");
        Expect(md.text == L"bold and italic", "nesting", Narrow(md.text));
        const auto* italic = Find(md, aic::kMdItalic);
        Expect(italic && Cover(md, *italic) == L"and italic", "italic inside bold");
    }
    {
        const auto md = ParseMarkdown(L"snake_case_name and 2*3*4 and a_b");
        Expect(Find(md, aic::kMdItalic) == nullptr || Cover(md, *Find(md, aic::kMdItalic)) != L"case",
               "underscores inside words are not italics", Narrow(md.text));
        Expect(md.text.find(L"snake_case_name") != std::wstring::npos, "snake_case stays");
    }
    {
        const auto md = ParseMarkdown(L"**not closed and `neither");
        Expect(md.text == L"**not closed and `neither" && md.spans.empty(), "unclosed markup stays as typed", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"# Title\ntext\n## Sub\n");
        Expect(md.text == L"Title\ntext\n\nSub", "headings", Narrow(md.text));
        const auto* heading = Find(md, aic::kMdHeading);
        Expect(heading && Cover(md, *heading) == L"Title" && heading->scale > 1.3f, "heading span and size");
    }
    {
        const auto md = ParseMarkdown(L"- one\n- two **b**\n  - nested\n1. first");
        Expect(md.text == L"• one\n• two b\n  • nested\n1. first", "lists", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"before\n```cpp\nint a = 1;\n  return *p;\n```\nafter");
        Expect(md.text == L"before\n\nint a = 1;\n  return *p;\n\nafter", "fenced block, markup inside kept", Narrow(md.text));
        const auto* code = Find(md, aic::kMdCode);
        Expect(code && code->block && Cover(md, *code) == L"int a = 1;\n  return *p;", "block span", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"```\nstreaming, never closed\nmore");
        const auto* code = Find(md, aic::kMdCode);
        Expect(code && code->block && Cover(md, *code) == L"streaming, never closed\nmore", "an open fence is a block");
    }
    {
        const auto md = ParseMarkdown(L"> quoted *text*\n\nsee [the docs](http://x.y) now");
        Expect(md.text == L"quoted text\n\nsee the docs now", "quote and link", Narrow(md.text));
        const auto* link = Find(md, aic::kMdLink);
        Expect(link && Cover(md, *link) == L"the docs", "link label");
        Expect(Find(md, aic::kMdQuote) != nullptr, "quote span");
    }
    {
        const auto md = ParseMarkdown(L"a\n\n\n\nb\n\n");
        Expect(md.text == L"a\n\nb", "blank lines collapse, the end is trimmed", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"\\*not italic\\* and \\`tick");
        Expect(md.text == L"*not italic* and `tick" && md.spans.empty(), "escapes", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"win\r\nlines\r\n");
        Expect(md.text == L"win\nlines", "CRLF", Narrow(md.text));
        Expect(ParseMarkdown(L"").text.empty(), "empty");
    }
    {
        const auto md = ParseMarkdown(L"```cpp\nint x;\n```");
        const auto* code = Find(md, aic::kMdCode);
        const auto* token = Find(md, aic::kMdToken);
        Expect(code && Cover(md, *code) == L"int x;", "fenced code, the language line is not shown", Narrow(md.text));
        Expect(token && token->token == aic::TokenKind::Keyword && Cover(md, *token) == L"int", "fence colored by language");
    }
    {
        const auto md = ParseMarkdown(L"```\nint x;\n```");
        Expect(Find(md, aic::kMdToken) == nullptr, "no language, no colors");
    }
    {
        const auto md = ParseMarkdown(L"see [docs](https://a.b/c \"t\") and https://x.y/z. Then (https://p.q/r_(s)).");
        std::vector<std::wstring> urls;
        for (const aic::MdSpan& span : md.spans) {
            if ((span.flags & aic::kMdLink) != 0) {
                urls.push_back(span.url);
            }
        }
        Expect(urls.size() == 3 && urls[0] == L"https://a.b/c" && urls[1] == L"https://x.y/z" &&
                   urls[2] == L"https://p.q/r_(s)",
               "link addresses, bare ones without the closing punctuation", std::to_string(urls.size()));
        Expect(md.text.starts_with(L"see docs and https://x.y/z."), "link text shown, address dropped", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"| Name | N |\n|:--|--:|\n| a | 10 |\n| **bb** | 2 |\n\nafter");
        Expect(md.text == L"Name │  N\n─────┼───\na    │ 10\nbb   │  2\n\nafter", "table aligned", Narrow(md.text));
        const auto* table = Find(md, aic::kMdTable);
        Expect(table && table->block && (table->flags & aic::kMdCode) != 0 && table->start == 0, "table is a code panel");
        Expect(Find(md, aic::kMdBold) != nullptr, "table header is bold");
    }
    {
        const auto md = ParseMarkdown(L"| Key | Value |\n|---|---|\n| a | one two three four |\n| b | x |\nend", 16);
        Expect(md.text == L"Key │ Value\n────┼───────────\na   │ one two\n    │ three four\n────┼───────────\nb   │ x\n────┴───────────\n\nend",
               "a wide table wraps inside its cells, rules part the rows", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"| k |\n|---|\n| abcdefghijklmnop |\nend", 8);
        Expect(md.text == L"k\n────────\nabcdefgh\nijklmnop\n────────\n\nend", "a long word is cut at the column", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"a | b\nno table here");
        Expect(md.text == L"a | b\nno table here" && Find(md, aic::kMdTable) == nullptr, "pipes alone are no table");
    }
    {
        const auto md = ParseMarkdown(L"| h |\r\n|---|\r\n| v |\r\nend");
        Expect(md.text == L"h\n─\nv\n\nend", "table with CRLF", Narrow(md.text));
    }
    {
        const auto md = ParseMarkdown(L"open `C:\\Users\\me\\page.html`, or D:\\work\\a.txt. Not `src\\a.cpp` nor ab:\\x");
        std::vector<std::wstring> urls;
        for (const aic::MdSpan& span : md.spans) {
            if ((span.flags & aic::kMdLink) != 0) {
                urls.push_back(span.url);
            }
        }
        Expect(urls.size() == 3 && urls[0] == L"C:\\Users\\me\\page.html" && urls[1] == L"D:\\work\\a.txt" &&
                   urls[2] == L"src\\a.cpp",
               "paths become links (a drive-less one in code only as a guess), words with a colon do not",
               std::to_string(urls.size()));
        Expect(Find(md, aic::kMdCode) != nullptr, "a path in code stays code too");
        Expect(aic::IsLocalPath(L"\\\\nas\\share") && aic::IsLocalPath(L"c:/x") && !aic::IsLocalPath(L"http://x"),
               "what a local path is");
    }
    {
        using aic::IsRelativePath;
        Expect(IsRelativePath(L"Desktop\\vpn-подписка.txt") && IsRelativePath(L"src/app/a.cpp:12:5") &&
                   IsRelativePath(L"~\\x") && IsRelativePath(L".\\run.bat") && IsRelativePath(L"%APPDATA%\\AIControls") &&
                   IsRelativePath(L"Desktop\\my file.txt") && IsRelativePath(L"Рабочий стол\\заметка"),
               "relative paths");
        Expect(!IsRelativePath(L"git add src/a.cpp") && !IsRelativePath(L"a.txt") && !IsRelativePath(L"/etc/hosts") &&
                   !IsRelativePath(L"https://x.y/z.html") && !IsRelativePath(L"and/or") && !IsRelativePath(L"C:\\a\\b.txt") &&
                   !IsRelativePath(L"--flag=a/b.c"),
               "not paths: commands, bare names, unix roots, addresses, words");
        const auto md = ParseMarkdown(L"in `Desktop\\a.txt` and `git add src/a.cpp`");
        size_t relative = 0;
        for (const aic::MdSpan& span : md.spans) {
            relative += (span.flags & aic::kMdRelative) != 0 && span.url == L"Desktop\\a.txt";
        }
        Expect(relative == 1, "a relative path in code is marked a guess", std::to_string(relative));
        const auto bare = ParseMarkdown(L"see Desktop\\a.txt, then ~/x/b.md. Also and/or, 3.5 and v1.2/readme here (src\\c.cpp:7).");
        std::vector<std::wstring> guesses;
        for (const aic::MdSpan& span : bare.spans) {
            if ((span.flags & aic::kMdRelative) != 0) {
                guesses.push_back(span.url);
            }
        }
        Expect(guesses.size() == 3 && guesses[0] == L"Desktop\\a.txt" && guesses[1] == L"~/x/b.md" &&
                   guesses[2] == L"src\\c.cpp:7",
               "bare relative paths are guesses too", std::to_string(guesses.size()));
        using aic::IsFileName;
        Expect(IsFileName(L"Pochta.exe") && IsFileName(L"my notes.txt") && IsFileName(L"AIControls-Setup-0.1.115.exe"),
               "file names");
        Expect(!IsFileName(L"0.1.115") && !IsFileName(L".gitignore") && !IsFileName(L"a.size()") &&
                   !IsFileName(L"std::x.y") && !IsFileName(L"--out=a.txt") && !IsFileName(L"exe"),
               "not file names: versions, dot files, calls, scopes, flags");
        const auto named = ParseMarkdown(L"run `Pochta.exe`, not Pochta.exe");
        size_t links = 0;
        for (const aic::MdSpan& span : named.spans) {
            links += (span.flags & aic::kMdRelative) != 0 && span.url == L"Pochta.exe";
        }
        Expect(links == 1, "a file name in code is a guess, bare text is not", std::to_string(links));
    }
    {  // a bare file name found among the full paths a chat has shown
        aic::PathRuns older;
        aic::PathRuns newer;
        aic::CollectPaths(L"dir C:\\Old\\Pochta.exe\nA:\\src\\app\\chat_window.cpp:5443: void x() {}", older);
        aic::CollectPaths(L"{\"path\":\"D:\\\\New Folder\\\\Pochta.exe\"} D:/x/Pochta.exe.bak", newer);
        Expect(older.size() == 2 && older[1].first == L"A:\\src\\app\\chat_window.cpp", "a run ends at the next colon",
               older.size() > 1 ? Narrow(older[1].first) : std::to_string(older.size()));
        Expect(newer.size() == 2 && newer[0].first == L"D:\\New Folder\\Pochta.exe" &&
                   newer[0].second == L"d:\\new folder\\pochta.exe" && newer[1].first == L"D:\\x\\Pochta.exe.bak",
               "JSON's doubled backslashes and forward slashes are one backslash",
               newer.empty() ? "none" : Narrow(newer[0].first));
        const std::vector<const aic::PathRuns*> runs{&older, &newer};
        std::vector<std::wstring> asked;
        const auto onDisk = [&](const std::wstring& path) {
            asked.push_back(path);
            return path != L"D:\\New Folder\\Pochta.exe";  // that one was deleted since
        };
        Expect(aic::FindNamedIn(runs, L"pochta.exe", onDisk) == L"C:\\Old\\Pochta.exe",
               "the newest mention that is still there; .bak is another file");
        Expect(asked.size() == 2, "each path asked once", std::to_string(asked.size()));
        Expect(aic::FindNamedIn(runs, L"chat_window.cpp", onDisk) == L"A:\\src\\app\\chat_window.cpp",
               "a path in grep output");
        aic::PathRuns many;
        std::wstring output;
        for (int i = 0; i < 20000; ++i) {
            output += L"E:\\gone\\" + std::to_wstring(i) + L"\\x.txt\n";
        }
        output += std::wstring(4'000'000, L'a');  // a long tail with no drive in it
        aic::CollectPaths(output, many);
        size_t calls = 0;
        const std::vector<const aic::PathRuns*> big{&many};
        Expect(aic::FindNamedIn(big, L"x.txt", [&](const std::wstring&) {
                   ++calls;
                   return false;
               }).empty() &&
                   calls == 32,
               "a name that is nowhere asks the disk a bounded number of times", std::to_string(calls));
        Expect(many.size() == 8192, "runs per text are bounded", std::to_string(many.size()));
    }
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
