// The reminders: their times, the file, what rings when, and the `remind` tool. Exit code 0: all passed.
#include <filesystem>
#include <iostream>
#include <string>

#include "core/reminders.h"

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
    using aic::ParseReminderTime;
    const fs::path dir = fs::temp_directory_path() / "aic-reminders-test";
    fs::remove_all(dir);
    aic::SetRemindersFolder(dir.wstring());

    // Times: Moscow unless an offset says otherwise.
    const long long deadline = ParseReminderTime("2026-12-25 10:59");
    Expect(deadline == 1798185540, "Moscow by default", std::to_string(deadline));
    Expect(ParseReminderTime("2026-12-25T07:59:00Z") == deadline && ParseReminderTime("2026-12-25T10:59:30.5+03:00") == deadline &&
               ParseReminderTime("2026-12-24 23:59-08:00") == deadline,
           "offsets");
    for (const char* bad : {"", "tomorrow", "10:59", "2026-02-30 10:00", "2026-12-25 24:00", "2026-12-25 10:59 PT", "2026-12-25"}) {
        Expect(ParseReminderTime(bad) == 0, "not a time", bad);
    }

    const long long hour = 3600;
    // The reset he slept through: seen two days ahead it rings the day before, that evening, at 7:59 and at 9:59.
    const std::vector<long long> rings = aic::DefaultRings(deadline, deadline - 48 * hour);
    Expect(rings == std::vector<long long>{deadline - 24 * hour, ParseReminderTime("2026-12-24 21:00"), deadline - 3 * hour,
                                           deadline - hour},
           "a morning deadline rings the evening before");
    Expect(aic::DefaultRings(ParseReminderTime("2026-12-25 20:00"), ParseReminderTime("2026-12-25 12:00")).size() == 2,
           "an evening's one does not, and past rings are left out");
    Expect(aic::DefaultRings(ParseReminderTime("2027-01-04 03:00"), deadline)[1] == ParseReminderTime("2027-01-03 21:00"),
           "a night's one rings before bed");
    Expect(aic::DefaultRings(deadline, deadline - 1200) == std::vector<long long>{deadline - 600}, "twenty minutes left");

    Expect(aic::ReminderTime(deadline, deadline - hour) == L"10:59" &&
               aic::ReminderTime(deadline, deadline - 12 * hour) == L"завтра 10:59" &&
               aic::ReminderTime(deadline, deadline - 72 * hour) == L"25 дек 10:59",
           "times as shown");

    Expect(aic::ReminderLine({"r1", "x", deadline, {}, 0}, deadline - hour) == L"До 10:59 мск · осталось 1 ч" &&
               aic::ReminderLine({"r1", "x", deadline, {}, 0}, deadline - 90 * 60) == L"До 10:59 мск · осталось 1 ч 30 мин" &&
               aic::ReminderLine({"r1", "x", 0, {}, 0}, deadline) == L"10:59 мск",
           "the line under a ring");

    // The tool.
    int told = 0;
    aic::OnRemindersChanged([&] { ++told; });
    const long long now = deadline - 48 * hour;
    aic::RemindAnswer r = aic::Remind({{"text", "Бесплатный сброс\nлимита"}, {"until", "2026-12-25 10:59"}}, now);
    Expect(!r.isError && Has(r.text, "r1: Бесплатный сброс лимита; deadline Fri 2026-12-25 10:59") &&
               Has(r.text, "Thu 2026-12-24 21:00") && Has(r.text, "Now: Wed 2026-12-23 10:59") && told == 1,
           "set by a deadline", r.text);
    r = aic::Remind({{"text", "чай"}, {"in_minutes", 20}}, now);
    Expect(!r.isError && aic::Reminders().size() == 2 && aic::Reminders()[0].text == "чай", "in minutes, soonest first", r.text);
    r = aic::Remind({{"text", "чай"}, {"in_minutes", 30}}, now);
    Expect(!r.isError && aic::Reminders().size() == 2 && aic::Reminders()[0].rings[0] == now + 1800, "the same text replaces");
    Expect(aic::Remind({{"text", "x"}, {"at", "2026-12-20 10:00"}}, now).isError &&
               aic::Remind({{"text", "x"}, {"until", "2026-12-20 10:00"}}, now).isError &&
               aic::Remind({{"text", "x"}}, now).isError && aic::Remind({{"in_minutes", 5}}, now).isError &&
               aic::Remind({{"text", "x"}, {"until", "2026-12-25 10:59"}, {"at", "2026-12-25 12:00"}}, now).isError &&
               aic::Remind({{"text", "x"}, {"in_minutes", 0}}, now).isError &&
               aic::Remind({{"action", "remove"}, {"id", "r9"}}, now).isError && aic::Reminders().size() == 2,
           "refused: the past, no time, no text, after the deadline");
    const std::string longText = aic::Remind({{"text", std::string(299, 'a') + "яяя"}, {"in_minutes", 5}}, now).text;
    Expect(Has(longText, std::string(299, 'a') + "…"), "a long text is cut on a character's edge", longText);
    for (const aic::Reminder& reminder : aic::Reminders()) {
        if (reminder.text.starts_with("aaa")) {
            Expect(aic::RemoveReminder(reminder.id), "removed");
        }
    }

    // Ringing, across a restart.
    aic::SetRemindersFolder(dir.wstring());
    Expect(aic::Reminders().size() == 2 && aic::Reminders()[1].rings.size() == 4, "the file is read back");
    Expect(aic::TakeRinging(now + 1799).empty(), "nothing before its time");
    std::vector<aic::Ringing> due = aic::TakeRinging(now + 1800);
    Expect(due.size() == 1 && due[0].reminder.text == "чай" && aic::TakeRinging(now + 1801).empty(), "rings once");
    const std::string tea = due.empty() ? "" : due[0].reminder.id;
    Expect(aic::PostponeReminder(tea, now + 1900) && aic::TakeRinging(now + 2500).size() == 1, "later: again in ten minutes");
    Expect(aic::Reminders().size() == 2 && aic::TakeRinging(now + 24 * hour + 2500).size() == 1 && aic::Reminders().size() == 1,
           "a plain one is forgotten a day after it rang");
    due = aic::TakeRinging(deadline - 2 * hour);  // the PC was off since the evening: two rings missed
    Expect(due.size() == 1 && due[0].at == deadline - 3 * hour && due[0].reminder.rings.size() == 1, "missed rings come as one");
    Expect(aic::PostponeReminder(due[0].reminder.id, deadline - 2 * hour) && aic::Reminders()[0].rings.size() == 1,
           "later leaves the rings ahead alone");
    due = aic::TakeRinging(deadline + hour);  // off again, past the deadline: said once, then gone
    Expect(due.size() == 1 && due[0].reminder.until < deadline + hour && aic::Reminders().empty(), "over");
    Expect(Has(aic::Remind({{"action", "list"}}, now).text, "No reminders."), "an empty list");

    aic::OnRemindersChanged({});
    fs::remove_all(dir);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
