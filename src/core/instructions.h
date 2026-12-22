#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace aic {

// An instruction file claude.exe sends whole with every request of a chat (CLAUDE.md and its kin) that is too big
// for that. 22.12.2026: a friend's repository had a CLAUDE.md of 1.1 MB, about 310k tokens. A chat is summed up at
// 150k, and the file came back after each summary, so every call was summed up again: ~1.3M tokens of the plan in
// four minutes, and no answer. Such a file is left out (claudeMdExcludes) and Claude is told where it is.
struct HeavyInstruction {
    std::wstring path;
    std::uintmax_t bytes = 0;
};

// Above this a file is left out: about 35-45k tokens, a quarter of what a chat holds before it is summed up.
inline constexpr std::uintmax_t kInstructionLimit = 128 * 1024;

// The files the CLI would load at the start of a chat in `cwd` that are bigger than `limit`: CLAUDE.md,
// CLAUDE.local.md, .claude\CLAUDE.md and .claude\rules\**\*.md in `cwd` and in every folder above it, and the
// user's own in `home`\.claude. Biggest first, each once.
std::vector<HeavyInstruction> HeavyInstructions(const std::wstring& cwd, const std::wstring& home,
                                                std::uintmax_t limit = kInstructionLimit);

// The forms of a path to give claudeMdExcludes. The CLI compares them as written and case matters (22.12.2026,
// claude.exe 2.1.353: the path in lower case did not leave the file out; with \ or with / it did). So: as given,
// as it is on disk, and each with a capital drive letter.
std::vector<std::string> ExcludeForms(const std::wstring& path);

// Rough tokens in a file of this many bytes (1.1 MB of Russian and code was ~310k).
long long EstimateTokens(std::uintmax_t bytes);

}  // namespace aic
