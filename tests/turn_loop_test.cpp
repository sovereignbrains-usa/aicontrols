// When a turn that was summed up again is a read loop. Exit code 0: all passed.
#include <iostream>
#include <string>

#include "core/turn_loop.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

}  // namespace

int main() {
    {  // the loop: after the first summary it only reads the same file again
        aic::TurnLoop turn;
        turn.Call("read_file", R"({"path":"src/a.cpp"})");
        Expect(!turn.Compacted(), "the first summary never stops a turn");
        turn.Call("read_file", R"({"path":"src/a.cpp"})");
        turn.Call("read_file", R"({"path":"src/a.cpp"})");
        Expect(turn.Compacted(), "the same file read again between two summaries is the loop");
    }
    {  // the review of 03.12.2026: each part reads something it had not read yet
        aic::TurnLoop turn;
        turn.Call("run_command", R"({"command":"git show 1"})");
        turn.Call("read_file", R"({"path":"01.diff"})");
        Expect(!turn.Compacted(), "first summary");
        turn.Call("read_file", R"({"path":"01.diff"})");  // looks back once
        turn.Call("read_file", R"({"path":"11.diff","offset":1})");
        Expect(!turn.Compacted(), "a new file between two summaries is progress, not a loop");
        turn.Call("read_file", R"({"path":"11.diff","offset":700})");
        Expect(!turn.Compacted(), "the next part of a file is new too");
        turn.Call("read_file", R"({"path":"11.diff","offset":700})");
        Expect(turn.Compacted(), "but only repeats after a later summary are a loop again");
    }
    {  // a write keeps the turn going
        aic::TurnLoop turn;
        turn.Call("read_file", R"({"path":"a"})");
        turn.Wrote();
        Expect(!turn.Compacted(), "first");
        turn.Call("read_file", R"({"path":"a"})");
        Expect(!turn.Compacted(), "a turn that wrote a file is not stopped");
    }
    {  // summed up twice with nothing done between: the summary itself fills the window
        aic::TurnLoop turn;
        turn.Call("read_file", R"({"path":"a"})");
        Expect(!turn.Compacted(), "first");
        Expect(turn.Compacted(), "two summaries with no call between stop");
    }
    {  // a new message starts clean
        aic::TurnLoop turn;
        turn.Call("read_file", R"({"path":"a"})");
        Expect(!turn.Compacted(), "first");
        turn.Reset();
        turn.Call("read_file", R"({"path":"a"})");
        Expect(!turn.Compacted() && turn.Compacts() == 1, "Reset forgets the count and the calls");
        turn.Call("read_file", R"({"path":"b"})");
        Expect(!turn.Compacted(), "a new call after Reset is fresh");
    }
    {  // the same tool with other input is another call
        aic::TurnLoop turn;
        turn.Call("run_command", R"({"command":"git log"})");
        Expect(!turn.Compacted(), "first");
        turn.Call("run_command", R"({"command":"git log -5"})");
        Expect(!turn.Compacted(), "other input is new");
    }
    if (failures == 0) {
        std::cout << "turn_loop: all passed\n";
    }
    return failures == 0 ? 0 : 1;
}
