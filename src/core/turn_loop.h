#pragma once

#include <set>
#include <string>

namespace aic {

// One user message's turn, watched for the read loop: the chat is summed up, the agent reads again what it had
// already read, the window fills, it is summed up again, and so on (30.11.2026: a Grok turn re-read the same file
// until the window filled, and the unwritten work was gone).
//
// Being summed up twice is not that by itself. A review, an audit or a search for a cause reads a lot and writes
// nothing (03.12.2026: a review of 16 diffs was stopped at its second summary while it read the next diff). So
// the turn is stopped only when, between the last two summaries, every call repeated one this turn had already
// made before them: nothing new was looked at. A call is its tool and its input, as given.
class TurnLoop {
public:
    // A new message: its own count.
    void Reset() {
        *this = TurnLoop();
    }

    // A tool call of this turn, as asked (before it ran).
    void Call(const std::string& tool, const std::string& input) {
        std::string key = tool;
        key += '\n';
        key += input;
        if (!before_.contains(key)) {
            ++fresh_;
        }
        since_.insert(std::move(key));
    }

    // A file was written: the turn got somewhere, a later summary does not stop it.
    void Wrote() {
        wrote_ = true;
    }

    // A summary. True when the turn should stop: the second or a later one of this message, nothing written, and
    // nothing new called since the one before it.
    [[nodiscard]] bool Compacted() {
        const bool loop = ++compacts_ >= 2 && !wrote_ && fresh_ == 0;
        before_.merge(since_);
        since_.clear();
        fresh_ = 0;
        return loop;
    }

    [[nodiscard]] int Compacts() const {
        return compacts_;
    }

private:
    int compacts_ = 0;
    bool wrote_ = false;
    std::set<std::string> before_;  // the calls made before the latest summary
    std::set<std::string> since_;   // the calls since it
    size_t fresh_ = 0;              // of those, how many were not in before_
};

}  // namespace aic
