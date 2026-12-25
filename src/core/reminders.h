#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/claude_process.h"

namespace aic {

// Reminders (25.12.2026, his ask, after a free reset of the limits ran out while he slept): something with a deadline
// rings several times before it, a plain one rings once. Kept in %LOCALAPPDATA%\AIControls\reminders.json. The model
// sets them with the `remind` tool, on its own thread: everything here takes a lock.
struct Reminder {
    std::string id;                // "r1"
    std::string text;              // UTF-8, one line
    long long until = 0;           // the deadline, Unix seconds; 0: none
    std::vector<long long> rings;  // still ahead, soonest first
    long long rang = 0;            // the last one that rang; 0: none yet
};

// One that is due now. Several rings missed at once (the PC was off) come as one, the latest of them.
struct Ringing {
    Reminder reminder;
    long long at = 0;
};

// A day before, 21:00 the evening before when the deadline is before 14:00, three hours and an hour before (Moscow's
// clock), those still ahead. With none left: halfway to the deadline.
std::vector<long long> DefaultRings(long long until, long long now);

// "2026-12-25 10:59", with a "T", seconds and "Z" or "+03:00" if there: without an offset it is Moscow time.
// 0 when it is not a real date and time.
long long ParseReminderTime(const std::string& text);

// "10:59" today, "завтра 10:59", "26 дек 10:59": Moscow's clock.
std::wstring ReminderTime(long long at, long long now);

// Under a ring at `at`: "До 10:59 мск · осталось 1 ч"; a plain one: "21:00 мск".
std::wstring ReminderLine(const Reminder& reminder, long long at);

std::vector<Reminder> Reminders();  // soonest first
// Saved and given an id; the same text again replaces the older one. Empty when the file cannot be written.
std::string AddReminder(Reminder reminder);
bool RemoveReminder(const std::string& id);
// "Позже": its other rings stay as they are; with none ahead it rings again in ten minutes, but not past the deadline.
bool PostponeReminder(const std::string& id, long long now);
// Takes the rings that are due, forgets what is over (past its deadline, or a day after a plain one rang).
std::vector<Ringing> TakeRinging(long long now);

void SetRemindersFolder(const std::wstring& folder);  // tests and the gallery; what was loaded is dropped
void OnRemindersChanged(std::function<void()> changed);  // called on the thread that changed them

// The `remind` tool.
struct RemindAnswer {
    std::string text;
    bool isError = false;
};
RemindAnswer Remind(const Json& input, long long now);

}  // namespace aic
