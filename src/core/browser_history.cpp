#include "core/browser_history.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "core/browser.h"
#include "core/claude_process.h"

namespace aic {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMostVisits = 500;
constexpr size_t kLongestAddress = 2000;

fs::path File() {
    return fs::path(BookmarksFolder()) / L"browser-history.json";
}

std::wstring Lower(std::wstring_view text) {
    std::wstring lower(text);
    std::ranges::transform(lower, lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return lower;
}

std::wstring Trim(std::wstring_view text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos) {
        return {};
    }
    return std::wstring(text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1));
}

// Parameters that open something by themselves: an address with one is not written down.
bool Secret(const std::wstring& key) {
    for (const std::wstring_view word : {L"token", L"secret", L"password", L"passwd", L"signature", L"session", L"ticket",
                                         L"credential", L"apikey", L"api_key", L"api-key", L"otp"}) {
        if (key.find(word) != std::wstring::npos) {
            return true;
        }
    }
    for (const std::wstring_view word : {L"code", L"state", L"key", L"sig", L"sid", L"auth", L"jwt", L"hash", L"pwd", L"nonce",
                                         L"invite", L"confirmation"}) {
        if (key == word) {
            return true;
        }
    }
    return false;
}

std::vector<std::wstring> Words(const std::wstring& text) {
    std::vector<std::wstring> words;
    std::wistringstream in(text);
    for (std::wstring word; in >> word;) {
        words.push_back(word);
    }
    return words;
}

// "github.com/orgs/a" from "https://www.github.com/orgs/a": what a typed text is compared with.
std::wstring Bare(std::wstring_view url) {
    std::wstring text = Lower(url);
    if (const size_t scheme = text.find(L"://"); scheme != std::wstring::npos) {
        text.erase(0, scheme + 3);
    }
    if (text.starts_with(L"www.")) {
        text.erase(0, 4);
    }
    return text;
}

int HexDigit(wchar_t c) {
    return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
}

// "%D0%B3%D0%B4" as "гд", and only whole letters: a sign, a space or a broken sequence stays as it is written, so an
// address cannot be made to look like another one.
std::wstring ReadableLetters(const std::wstring& text) {
    std::wstring out;
    for (size_t i = 0; i < text.size();) {
        std::string bytes;
        size_t at = i;
        while (at + 2 < text.size() && text[at] == L'%' && HexDigit(text[at + 1]) >= 0 && HexDigit(text[at + 2]) >= 0) {
            const int byte = HexDigit(text[at + 1]) * 16 + HexDigit(text[at + 2]);
            const bool follows = (byte & 0xC0) == 0x80;
            if (byte < 0x80 || (bytes.empty() == follows) || bytes.size() == 4) {
                break;  // ASCII keeps its escape; a letter starts with a lead byte and goes on with the others
            }
            bytes.push_back(static_cast<char>(byte));
            at += 3;
        }
        if (bytes.empty()) {
            out.push_back(text[i++]);
            continue;
        }
        wchar_t letter[4]{};
        const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), letter, 4);
        if (size == 1 && std::iswalpha(letter[0]) != 0) {
            out.push_back(letter[0]);
        } else {
            out.append(text, i, at - i);
        }
        i = at;
    }
    return out;
}

}  // namespace

std::wstring HistoryAddress(std::wstring_view url) {
    std::wstring address = Trim(url);
    if (const size_t hash = address.find(L'#'); hash != std::wstring::npos) {
        address.resize(hash);
    }
    const std::wstring host = BookmarkHost(address);
    if (host.empty() || address.size() > kLongestAddress || LocalBrowserAddress(ToUtf8(address)) || SignInAddress(address) ||
        host == L"startpage.com") {
        return {};
    }
    const size_t authority = address.find(L"://") + 3;
    if (address.substr(authority, address.find_first_of(L"/?", authority) - authority).find(L'@') != std::wstring::npos) {
        return {};  // a name and a password before the host
    }
    if (const size_t query = address.find(L'?'); query != std::wstring::npos) {
        std::wstring_view rest = std::wstring_view(address).substr(query + 1);
        while (!rest.empty()) {
            const size_t amp = rest.find(L'&');
            const std::wstring_view pair = rest.substr(0, amp);
            if (Secret(Lower(pair.substr(0, pair.find(L'='))))) {
                return {};
            }
            rest = amp == std::wstring_view::npos ? std::wstring_view() : rest.substr(amp + 1);
        }
    }
    return address;
}

std::vector<Visit> LoadHistory() {
    std::ifstream in(File(), std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    const Json parsed = Json::parse(text.str(), nullptr, false);
    std::vector<Visit> visits;
    if (!parsed.is_array()) {
        return visits;
    }
    for (const Json& item : parsed) {
        if (!item.is_object() || visits.size() >= kMostVisits) {
            continue;
        }
        Visit visit{HistoryAddress(ToWide(JsonStr(item, "url"))), ToWide(JsonStr(item, "title"))};
        if (visit.url.empty()) {
            continue;
        }
        if (const auto count = item.find("count"); count != item.end() && count->is_number_integer()) {
            visit.count = std::clamp(count->get<int>(), 1, 1'000'000);
        }
        if (const auto last = item.find("last"); last != item.end() && last->is_number_integer()) {
            visit.last = last->get<int64_t>();
        }
        visits.push_back(std::move(visit));
    }
    return visits;
}

bool SaveHistory(const std::vector<Visit>& visits) {
    std::error_code error;
    if (visits.empty()) {
        fs::remove(File(), error);
        return !error;
    }
    Json list = Json::array();
    for (const Visit& visit : visits) {
        list.push_back({{"url", ToUtf8(visit.url)}, {"title", ToUtf8(visit.title)}, {"count", visit.count}, {"last", visit.last}});
    }
    fs::create_directories(File().parent_path(), error);
    const fs::path temp = File().wstring() + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << list.dump(1, ' ', false, Json::error_handler_t::replace);
        if (!out) {
            return false;
        }
    }
    return MoveFileExW(temp.c_str(), File().c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

bool NoteVisit(std::vector<Visit>& visits, std::wstring_view url, int64_t now) {
    Visit visit{HistoryAddress(url), {}, 1, now};
    if (visit.url.empty()) {
        return false;
    }
    if (const auto found = std::ranges::find_if(visits, [&](const Visit& v) { return SameAddress(v.url, visit.url); });
        found != visits.end()) {
        visit.title = std::move(found->title);
        visit.count = found->count + 1;
        visits.erase(found);
    }
    visits.insert(visits.begin(), std::move(visit));
    if (visits.size() > kMostVisits) {
        visits.resize(kMostVisits);
    }
    return true;
}

bool NameVisit(std::vector<Visit>& visits, std::wstring_view url, std::wstring_view title) {
    const std::wstring name = Trim(title).substr(0, 300);
    const std::wstring address = HistoryAddress(url);
    if (name.empty() || address.empty()) {
        return false;
    }
    const auto found = std::ranges::find_if(visits, [&](const Visit& v) { return SameAddress(v.url, address); });
    if (found == visits.end() || found->title == name) {
        return false;
    }
    found->title = name;
    return true;
}

bool LooksLikeAddress(std::wstring_view typed) {
    const std::wstring text = Trim(typed);
    if (text.find(L"://") != std::wstring::npos) {
        return true;
    }
    if (text.find(L' ') != std::wstring::npos) {
        return false;
    }
    std::wstring host = text.substr(0, text.find_first_of(L"/?#"));
    if (host.find(L'@') != std::wstring::npos) {
        return false;  // a mail address
    }
    host = host.substr(0, host.find(L':'));
    const size_t dot = host.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0) {
        return false;
    }
    const std::wstring last = host.substr(dot + 1);  // "3.14" is a number to look up; "1.1.1.1" is an address
    const bool letters = last.size() >= 2 && std::ranges::any_of(last, [](wchar_t c) { return std::iswalpha(c) != 0; });
    return letters || std::ranges::count(host, L'.') == 3;
}

std::wstring ResolveAddress(std::wstring_view typed) {
    const std::wstring text = Trim(typed);
    if (LooksLikeAddress(text)) {
        return text.find(L"://") == std::wstring::npos ? L"https://" + text : text;
    }
    std::wstring query;
    for (const unsigned char byte : ToUtf8(text)) {
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '-' ||
            byte == '_' || byte == '.' || byte == '~') {
            query.push_back(static_cast<wchar_t>(byte));
        } else {
            query += std::format(L"%{:02X}", byte);
        }
    }
    return L"https://www.startpage.com/sp/search?query=" + query;  // his choice (03.11.2026): Startpage, not Yandex
}

std::vector<Suggestion> Suggest(std::wstring_view typed, const std::vector<Bookmark>& bookmarks,
                                const std::vector<Visit>& visits, size_t most) {
    const std::wstring text = Trim(typed);
    if (text.empty()) {
        return {};
    }
    std::vector<Suggestion> offered;
    offered.push_back({LooksLikeAddress(text) ? Suggestion::Kind::Address : Suggestion::Kind::Search, text, ResolveAddress(text)});
    const std::wstring whole = Bare(text);
    const std::vector<std::wstring> words = Words(whole);
    struct Scored {
        int score = 0;
        Suggestion suggestion;
    };
    std::vector<Scored> found;
    const auto consider = [&](Suggestion::Kind kind, const std::wstring& name, const std::wstring& url, int weight) {
        const std::wstring address = Bare(url);
        const std::wstring title = Lower(name);
        if (words.empty() || SameAddress(url, offered.front().url) || !std::ranges::all_of(words, [&](const std::wstring& word) {
                return address.find(word) != std::wstring::npos || title.find(word) != std::wstring::npos;
            })) {
            return;
        }
        if (const auto same = std::ranges::find_if(found, [&](const Scored& s) { return SameAddress(s.suggestion.url, url); });
            same != found.end()) {
            same->score += weight;  // a bookmark that is visited too
            return;
        }
        const int place = address.starts_with(whole)                          ? 60
                          : title.starts_with(whole)                          ? 50
                          : (L" " + title).find(L" " + whole) != std::wstring::npos ? 35
                          : address.find(L"." + whole) != std::wstring::npos  ? 30
                                                                              : 10;
        found.push_back({place + weight, {kind, name.empty() ? BookmarkHost(url) : name, url}});
    };
    for (const Bookmark& bookmark : bookmarks) {
        consider(Suggestion::Kind::Bookmark, bookmark.name, bookmark.url, 15);
    }
    for (const Visit& visit : visits) {
        consider(Suggestion::Kind::Visit, visit.title, visit.url, std::min(visit.count, 20));
    }
    std::ranges::stable_sort(found, std::ranges::greater{}, &Scored::score);
    for (Scored& scored : found) {
        if (offered.size() > most) {
            break;
        }
        offered.push_back(std::move(scored.suggestion));
    }
    return offered;
}

std::wstring CompleteHost(std::wstring_view typed, const std::vector<Bookmark>& bookmarks, const std::vector<Visit>& visits) {
    const std::wstring text = Lower(typed);
    if (text.size() < 2 || text.find_first_of(L" /:?#\t") != std::wstring::npos) {
        return {};
    }
    const auto goesOn = [&](const std::wstring& host) { return host.size() > text.size() && host.starts_with(text); };
    for (const Bookmark& bookmark : bookmarks) {
        if (const std::wstring host = BookmarkHost(bookmark.url); goesOn(host)) {
            return std::wstring(typed) + host.substr(text.size());
        }
    }
    const Visit* best = nullptr;
    for (const Visit& visit : visits) {
        if (goesOn(BookmarkHost(visit.url)) && (best == nullptr || visit.count > best->count)) {
            best = &visit;
        }
    }
    return best == nullptr ? std::wstring() : std::wstring(typed) + BookmarkHost(best->url).substr(text.size());
}

ShownAddress ShowAddress(std::wstring_view url) {
    std::wstring text(url);
    const size_t scheme = text.find(L"://");
    if (scheme == std::wstring::npos) {
        return {text, {}};
    }
    text.erase(0, scheme + 3);
    const size_t end = text.find_first_of(L"/?#");
    std::wstring host = text.substr(0, end);
    std::wstring rest = end == std::wstring::npos ? std::wstring() : text.substr(end);
    if (const size_t at = host.rfind(L'@'); at != std::wstring::npos) {
        host.erase(0, at + 1);  // "https://bank.com@other.com" is other.com
    }
    if (host.starts_with(L"www.")) {
        host.erase(0, 4);
    }
    if (rest == L"/") {
        rest.clear();
    }
    return {host, ReadableLetters(rest)};
}

}  // namespace aic
