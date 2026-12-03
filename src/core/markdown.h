#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/highlight.h"

namespace aic {

// What a run of text looks like. Spans may overlap (bold inside a link); each flag is its own property.
enum MdFlag : unsigned {
    kMdBold = 1,
    kMdItalic = 2,
    kMdCode = 4,
    kMdLink = 8,
    kMdQuote = 16,   // quotes and rules: toned down
    kMdHeading = 32,
    kMdToken = 64,   // a colored part of a fenced block (see MdSpan::token)
    kMdTable = 128,  // with kMdCode and block: a table, aligned in the code font
    kMdRelative = 256,  // with kMdLink: a path without a drive, a guess until the app finds the file (see IsRelativePath)
};

struct MdSpan {
    size_t start = 0;  // in UTF-16 units of MdText::text
    size_t length = 0;
    unsigned flags = 0;
    float scale = 1.f;   // headings: the size relative to the body
    bool block = false;  // kMdCode only: a fenced block (the lines get a panel), not inline code
    TokenKind token = TokenKind::None;  // kMdToken only
    std::wstring url;                   // kMdLink only: where it goes (also for bare http(s):// addresses)
};

// A path on this computer: C:\..., C:/... or \\server\share. Such `code` and bare ones become links to the file.
bool IsLocalPath(std::wstring_view text);

// `code` that may name a file without a drive: Desktop\a.txt, src/a.cpp:12, ~\x, .\x, %APPDATA%\x. Only a guess:
// the parser marks such code kMdRelative, and the app drops the link unless a file is found by that name.
bool IsRelativePath(std::wstring_view text);

// `code` that is only a file's name: Pochta.exe, my notes.txt (an extension with a letter, no separators). Also a
// guess, marked kMdRelative: the app links it if the file is in the project or its full path was in the chat.
bool IsFileName(std::wstring_view text);

// A text's full paths (X:\... or X:/...), each flat (JSON's \\ and / as one \) beside its lowercase: what a bare
// file name is looked up in. A run ends where no file name goes on: a quote, a bracket, a line end, another colon
// (C:\src\a.cpp:12: stops before the 12). At most 8192 runs per call, 1024 characters each.
using PathRuns = std::vector<std::pair<std::wstring, std::wstring>>;
void CollectPaths(std::wstring_view text, PathRuns& runs);

// The newest full path to `name` (lowercase, no separators) in `runs`, given newest last, that `isFile` accepts.
// Each path is asked once, and at most `mostTried` are asked: this runs while the feed is drawn. Empty if none.
std::wstring FindNamedIn(const std::vector<const PathRuns*>& runs, std::wstring_view name,
                         const std::function<bool(const std::wstring&)>& isFile, size_t mostTried = 32);

// The text to show, without the markup, and how its runs are styled.
struct MdText {
    std::wstring text;
    std::vector<MdSpan> spans;
};

// A forgiving subset: # headings, **bold**, *italic*, `code`, ``` fences (colored by their language), - lists,
// > quotes, [links](url) and bare http(s):// addresses, | tables |, --- rules. Markup that is not closed (a message still streaming) stays as typed.
// `tableWidth`: how many characters of the code font a line holds; wider tables wrap inside their cells (0: no limit).
MdText ParseMarkdown(std::wstring_view source, size_t tableWidth = 0);

}  // namespace aic
