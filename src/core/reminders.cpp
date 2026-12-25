#include "core/reminders.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>

#include "core/usage.h"

namespace aic {
namespace {

namespace fs = std::filesystem;

constexpr long long kMinute = 60;
constexpr long long kHour = 3600;
constexpr long long kDay = 86400;
constexpr long long kMoscow = 3 * kHour;
constexpr size_t kMost = 50;
constexpr size_t kLongest = 300;  // bytes of a reminder's text

std::mutex g_mutex;
std::wstring g_folder;  // empty: %LOCALAPPDATA%\AIControls
bool g_loaded = false;
std::vector<Reminder> g_reminders;
std::function<void()> g_changed;

fs::path File() {
    if (!g_folder.empty()) {
        return fs::path(g_folder) / L"reminders.json";
    }
    wchar_t local[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return fs::path(local) / L"AIControls" / L"reminders.json";
}

long long Number(const Json& value) {
    return value.is_number_integer() ? value.get<long long>() : 0;
}

// Next ring, else the deadline, else when it rang: what the list is ordered by.
long long Next(const Reminder& reminder) {
    return !reminder.rings.empty() ? reminder.rings.front() : reminder.until > 0 ? reminder.until : reminder.rang;
}

void Load() {  // under the lock
    if (g_loaded) {
        return;
    }
    g_loaded = true;
    g_reminders.clear();
    std::ifstream in(File(), std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    const Json parsed = Json::parse(text.str(), nullptr, false);
    if (!parsed.is_array()) {
        return;
    }
    for (const Json& item : parsed) {
        Reminder reminder{JsonStr(item, "id"), JsonStr(item, "text"), Number(JsonAt(item, "until")), {},
                          Number(JsonAt(item, "rang"))};
        if (reminder.id.empty() || reminder.text.empty()) {
            continue;
        }
        if (const Json& rings = JsonAt(item, "rings"); rings.is_array()) {
            for (const Json& ring : rings) {
                if (const long long at = Number(ring); at > 0) {
                    reminder.rings.push_back(at);
                }
            }
        }
        std::ranges::sort(reminder.rings);
        g_reminders.push_back(std::move(reminder));
    }
}

bool Save() {  // under the lock
    std::ranges::stable_sort(g_reminders, {}, Next);
    Json list = Json::array();
    for (const Reminder& reminder : g_reminders) {
        list.push_back({{"id", reminder.id},
                        {"text", reminder.text},
                        {"until", reminder.until},
                        {"rings", reminder.rings},
                        {"rang", reminder.rang}});
    }
    std::error_code error;
    fs::create_directories(File().parent_path(), error);
    const fs::path temp = File().wstring() + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << list.dump(2, ' ', false, Json::error_handler_t::replace);
        out.flush();
        if (!out) {
            return false;
        }
    }
    return MoveFileExW(temp.c_str(), File().c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

void Tell() {  // after the lock is let go: the listener may read the list
    std::function<void()> changed;
    {
        const std::lock_guard lock(g_mutex);
        changed = g_changed;
    }
    if (changed) {
        changed();
    }
}

std::string FreeId() {
    for (int n = 1;; ++n) {
        std::string id = std::format("r{}", n);
        if (std::ranges::none_of(g_reminders, [&](const Reminder& r) { return r.id == id; })) {
            return id;
        }
    }
}

// One line, trimmed, cut on a character's edge.
std::string Line(std::string text) {
    std::ranges::replace_if(text, [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
    const size_t first = text.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    text = text.substr(first, text.find_last_not_of(' ') - first + 1);
    if (text.size() > kLongest) {
        size_t cut = kLongest;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        text.resize(cut);
        text += "…";
    }
    return text;
}

// "Fri 2026-12-25 10:59", for the model.
std::string Stamp(long long at) {
    static constexpr const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    const std::chrono::sys_days day{std::chrono::days{(at + kMoscow) / kDay}};
    const std::chrono::year_month_day date{day};
    const MoscowClock clock = MoscowTime(at);
    return std::format("{} {:04}-{:02}-{:02} {:02}:{:02}", days[clock.weekday % 7], static_cast<int>(date.year()),
                       clock.month, clock.day, clock.hour, clock.minute);
}

std::string Describe(const Reminder& reminder) {
    std::string out = reminder.id + ": " + reminder.text;
    if (reminder.until > 0) {
        out += "; deadline " + Stamp(reminder.until);
    }
    out += "; rings";
    if (reminder.rings.empty()) {
        out += ": none left";
    }
    for (size_t i = 0; i < reminder.rings.size(); ++i) {
        out += (i == 0 ? " " : ", ") + Stamp(reminder.rings[i]);
    }
    return out;
}

}  // namespace

std::vector<long long> DefaultRings(long long until, long long now) {
    std::vector<long long> rings = {until - kDay, until - 3 * kHour, until - kHour};
    if (MoscowTime(until).hour < 14) {  // a morning's deadline is slept through: the evening before rings too
        rings.push_back((until + kMoscow) / kDay * kDay - kMoscow - 3 * kHour);
    }
    std::erase_if(rings, [&](long long at) { return at < now + kMinute; });
    if (rings.empty() && until > now) {
        rings.push_back(now + (until - now) / 2);
    }
    std::ranges::sort(rings);
    rings.erase(std::ranges::unique(rings).begin(), rings.end());
    return rings;
}

long long ParseReminderTime(const std::string& text) {
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    char between = 0;
    int read = 0;
    if (sscanf_s(text.c_str(), "%4d-%2d-%2d%c%2d:%2d%n", &year, &month, &day, &between, 1u, &hour, &minute, &read) != 6 ||
        (between != ' ' && between != 'T')) {
        return 0;
    }
    std::string rest = text.substr(static_cast<size_t>(read));
    if (int seconds = 0, used = 0; sscanf_s(rest.c_str(), ":%2d%n", &seconds, &used) == 1) {
        rest.erase(0, static_cast<size_t>(used));
        if (rest.starts_with('.')) {  // fractions
            rest.erase(0, std::min(rest.find_first_not_of("0123456789", 1), rest.size()));
        }
    }
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok() || year < 2020 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return 0;
    }
    long long offset = kMoscow;
    if (rest == "Z") {
        offset = 0;
    } else if (!rest.empty()) {
        char sign = 0;
        int hours = 0;
        int minutes = 0;
        const int got = sscanf_s(rest.c_str(), "%c%2d:%2d", &sign, 1u, &hours, &minutes);
        if (got < 2 || (sign != '+' && sign != '-') || hours < 0 || hours > 14 || minutes < 0 || minutes > 59) {
            return 0;
        }
        offset = (hours * kHour + minutes * kMinute) * (sign == '+' ? 1 : -1);
    }
    const long long days = std::chrono::sys_days{date}.time_since_epoch().count();
    return days * kDay + hour * kHour + minute * kMinute - offset;
}

std::wstring ReminderTime(long long at, long long now) {
    static constexpr const wchar_t* months[] = {L"янв", L"фев", L"мар", L"апр", L"мая", L"июн",
                                                L"июл", L"авг", L"сен", L"окт", L"ноя", L"дек"};
    const MoscowClock clock = MoscowTime(at);
    const long long days = (at + kMoscow) / kDay - (now + kMoscow) / kDay;
    const std::wstring time = std::format(L"{:02}:{:02}", clock.hour, clock.minute);
    if (days == 0) {
        return time;
    }
    if (days == 1) {
        return L"завтра " + time;
    }
    return std::format(L"{} {} {}", clock.day, months[(clock.month - 1) % 12], time);
}

std::wstring ReminderLine(const Reminder& reminder, long long at) {
    if (reminder.until <= 0) {
        return ReminderTime(at, at) + L" мск";
    }
    const std::wstring line = L"До " + ReminderTime(reminder.until, at) + L" мск";
    const long long minutes = (reminder.until - at + 59) / kMinute;
    if (minutes <= 0) {
        return line;
    }
    if (minutes >= 48 * 60) {
        return line + std::format(L" · осталось {} дн", minutes / (24 * 60));
    }
    if (minutes >= 60 && minutes % 60 == 0) {
        return line + std::format(L" · осталось {} ч", minutes / 60);
    }
    return line + (minutes >= 60 ? std::format(L" · осталось {} ч {} мин", minutes / 60, minutes % 60)
                                 : std::format(L" · осталось {} мин", minutes));
}

std::vector<Reminder> Reminders() {
    const std::lock_guard lock(g_mutex);
    Load();
    return g_reminders;
}

std::string AddReminder(Reminder reminder) {
    std::string id;
    {
        const std::lock_guard lock(g_mutex);
        Load();
        const std::vector<Reminder> before = g_reminders;
        std::erase_if(g_reminders, [&](const Reminder& r) { return r.text == reminder.text; });
        id = reminder.id = FreeId();
        std::ranges::sort(reminder.rings);
        g_reminders.push_back(std::move(reminder));
        if (!Save()) {
            g_reminders = before;
            return {};
        }
    }
    Tell();
    return id;
}

bool RemoveReminder(const std::string& id) {
    {
        const std::lock_guard lock(g_mutex);
        Load();
        if (std::erase_if(g_reminders, [&](const Reminder& r) { return r.id == id; }) == 0) {
            return false;
        }
        Save();
    }
    Tell();
    return true;
}

bool PostponeReminder(const std::string& id, long long now) {
    {
        const std::lock_guard lock(g_mutex);
        Load();
        const auto found = std::ranges::find(g_reminders, id, &Reminder::id);
        if (found == g_reminders.end()) {
            return false;
        }
        const long long again = now + 10 * kMinute;
        if (!found->rings.empty() || (found->until > 0 && again >= found->until)) {
            return true;
        }
        found->rings.push_back(again);
        Save();
    }
    Tell();
    return true;
}

std::vector<Ringing> TakeRinging(long long now) {
    std::vector<Ringing> due;
    bool changed = false;
    {
        const std::lock_guard lock(g_mutex);
        Load();
        for (Reminder& reminder : g_reminders) {
            const auto ahead = std::ranges::upper_bound(reminder.rings, now);
            if (ahead == reminder.rings.begin()) {
                continue;
            }
            const long long at = *std::prev(ahead);
            reminder.rings.erase(reminder.rings.begin(), ahead);
            reminder.rang = at;
            due.push_back({reminder, at});
            changed = true;
        }
        changed |= std::erase_if(g_reminders, [&](const Reminder& r) {
                       return r.until > 0 ? r.until <= now : r.rings.empty() && r.rang + kDay <= now;
                   }) > 0;
        if (changed) {
            Save();
        }
    }
    if (changed) {
        Tell();
    }
    return due;
}

void SetRemindersFolder(const std::wstring& folder) {
    const std::lock_guard lock(g_mutex);
    g_folder = folder;
    g_loaded = false;
    g_reminders.clear();
}

void OnRemindersChanged(std::function<void()> changed) {
    const std::lock_guard lock(g_mutex);
    g_changed = std::move(changed);
}

RemindAnswer Remind(const Json& input, long long now) {
    const std::string clock = "\nNow: " + Stamp(now) + " (Moscow; so are the times above).";
    const std::string action = JsonStr(input, "action");
    if (action == "list") {
        std::string out;
        for (const Reminder& reminder : Reminders()) {
            out += (out.empty() ? "" : "\n") + Describe(reminder);
        }
        return {(out.empty() ? "No reminders." : out) + clock};
    }
    if (action == "remove") {
        const std::string id = JsonStr(input, "id");
        return RemoveReminder(id) ? RemindAnswer{"Removed " + id + "."}
                                  : RemindAnswer{"No reminder \"" + id + "\": action \"list\" shows the ids.", true};
    }
    if (!action.empty() && action != "add") {
        return {"Unknown action: add, list or remove.", true};
    }
    Reminder reminder;
    reminder.text = Line(JsonStr(input, "text"));
    if (reminder.text.empty()) {
        return {"`text` is required: what to remind of.", true};
    }
    const std::string until = JsonStr(input, "until");
    const std::string at = JsonStr(input, "at");
    if (!until.empty()) {
        reminder.until = ParseReminderTime(until);
        if (reminder.until <= now) {
            return {(reminder.until == 0 ? "`until` is not a time like 2026-12-25 10:59." : "`until` has already passed.") +
                        clock,
                    true};
        }
    }
    if (const Json& minutes = JsonAt(input, "in_minutes"); minutes.is_number()) {
        const double value = minutes.get<double>();
        if (!(value >= 1 && value <= 525'600)) {
            return {"`in_minutes` is 1 to 525600.", true};
        }
        reminder.rings.push_back(now + static_cast<long long>(value * 60));
    } else if (!at.empty()) {
        const long long ring = ParseReminderTime(at);
        if (ring <= now) {
            return {(ring == 0 ? "`at` is not a time like 2026-12-25 10:59." : "`at` has already passed.") + clock, true};
        }
        reminder.rings.push_back(ring);
    } else if (reminder.until > 0) {
        reminder.rings = DefaultRings(reminder.until, now);
    } else {
        return {"When? Give `until` (a deadline), `at` or `in_minutes`." + clock, true};
    }
    if (reminder.until > 0 && reminder.rings.front() >= reminder.until) {
        return {"It would ring after the deadline." + clock, true};
    }
    if (Reminders().size() >= kMost) {
        return {"There are 50 reminders already: remove some first.", true};
    }
    reminder.id = AddReminder(reminder);
    if (reminder.id.empty()) {
        return {"The reminder could not be saved to disk.", true};
    }
    return {"Set. " + Describe(reminder) + clock};
}

}  // namespace aic
