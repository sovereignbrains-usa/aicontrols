#include "core/bookmarks.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/claude_process.h"

namespace aic {
namespace {

namespace fs = std::filesystem;

std::wstring g_folder;  // empty: %LOCALAPPDATA%\AIControls

fs::path File() {
    return fs::path(BookmarksFolder()) / L"bookmarks.json";
}

// The hosts of the starting set that have been offered to this list already: a default added to the client later comes
// once into a list kept from before, and one the person has removed does not come back.
fs::path OfferedFile() {
    return fs::path(BookmarksFolder()) / L"bookmarks-offered.json";
}

// What every list written before that file existed (clients up to 0.1.145) had been offered.
constexpr std::wstring_view kFirstOffered[] = {
    L"chatgpt.com",           L"claude.ai",     L"gemini.google.com", L"grok.com", L"chat.qwen.ai",
    L"chat.deepseek.com",     L"perplexity.ai", L"chat.mistral.ai",   L"kimi.com", L"chat.z.ai",
    L"copilot.microsoft.com", L"aistudio.google.com"};

// Written beside the old file and put in its place: a crash half way leaves the old one.
bool WriteJson(const fs::path& file, const Json& json) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    const fs::path temp = file.wstring() + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << json.dump(2, ' ', false, Json::error_handler_t::replace);
        if (!out) {
            return false;
        }
    }
    return MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

Json ReadJson(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return Json::parse(text.str(), nullptr, false);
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
    const size_t last = text.find_last_not_of(L" \t\r\n");
    return std::wstring(text.substr(first, last - first + 1));
}

// The comparable form: lower-case scheme and host, no fragment, no trailing "/".
std::wstring Normal(std::wstring_view url) {
    std::wstring text = Trim(url);
    if (const size_t hash = text.find(L'#'); hash != std::wstring::npos) {
        text.resize(hash);
    }
    const size_t scheme = text.find(L"://");
    if (scheme != std::wstring::npos) {
        const size_t pathStart = text.find(L'/', scheme + 3);
        const size_t hostEnd = pathStart == std::wstring::npos ? text.size() : pathStart;
        text = Lower(text.substr(0, hostEnd)) + text.substr(hostEnd);
    }
    while (!text.empty() && text.back() == L'/') {
        text.pop_back();
    }
    return text;
}

int HexDigit(wchar_t c) {
    if (c >= L'0' && c <= L'9') {
        return c - L'0';
    }
    c = static_cast<wchar_t>(c | 0x20);
    return c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
}

std::wstring Decoded(std::wstring_view text) {
    std::string bytes;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'%' && i + 2 < text.size() && HexDigit(text[i + 1]) >= 0 && HexDigit(text[i + 2]) >= 0) {
            bytes.push_back(static_cast<char>(HexDigit(text[i + 1]) * 16 + HexDigit(text[i + 2])));
            i += 2;
        } else {
            bytes += text[i] == L'+' ? std::string(" ") : ToUtf8(text.substr(i, 1));
        }
    }
    return ToWide(bytes);
}

// "https://host" of an http(s) address, as written (with "www." and the port).
std::wstring Origin(const std::wstring& url) {
    const size_t start = url.find(L"://");
    return start == std::wstring::npos ? std::wstring() : url.substr(0, url.find_first_of(L"/?#", start + 3));
}

// What is new in the starting set since the list was offered it: to its end, once.
bool OfferNewDefaults(std::vector<Bookmark>& bookmarks) {
    std::vector<std::wstring> offered(std::begin(kFirstOffered), std::end(kFirstOffered));
    std::error_code error;
    if (fs::exists(OfferedFile(), error)) {
        if (const Json kept = ReadJson(OfferedFile()); kept.is_array()) {
            offered.clear();
            for (const Json& host : kept) {
                if (host.is_string()) {
                    offered.push_back(ToWide(host.get<std::string>()));
                }
            }
        }
    }
    bool added = false;
    for (Bookmark& bookmark : DefaultBookmarks()) {
        const std::wstring host = BookmarkHost(bookmark.url);
        // The person may have added the site already: at another address of its, or under the same name.
        const bool present = std::ranges::any_of(bookmarks, [&](const Bookmark& b) {
            return BookmarkHost(b.url) == host || Lower(b.name) == Lower(bookmark.name);
        });
        if (!present && std::ranges::find(offered, host) == offered.end()) {
            bookmarks.push_back(std::move(bookmark));
            added = true;
        }
    }
    return added;
}

bool SaveOffered() {
    Json hosts = Json::array();
    for (const Bookmark& bookmark : DefaultBookmarks()) {
        hosts.push_back(ToUtf8(BookmarkHost(bookmark.url)));
    }
    return WriteJson(OfferedFile(), hosts);
}

}  // namespace

std::vector<Bookmark> DefaultBookmarks() {
    // The chats people use most, the order roughly by how often, then the services around them; all open in the tab
    // as they are.
    return {
        {L"ChatGPT", L"https://chatgpt.com/"},
        {L"Claude", L"https://claude.ai/"},
        {L"Gemini", L"https://gemini.google.com/"},
        {L"Grok", L"https://grok.com/"},
        {L"Qwen", L"https://chat.qwen.ai/"},
        {L"DeepSeek", L"https://chat.deepseek.com/"},
        {L"Perplexity", L"https://www.perplexity.ai/"},
        {L"Le Chat", L"https://chat.mistral.ai/"},
        {L"Kimi", L"https://www.kimi.com/"},
        {L"GLM", L"https://chat.z.ai/"},
        {L"Copilot", L"https://copilot.microsoft.com/"},
        {L"AI Studio", L"https://aistudio.google.com/"},
        {L"Cloudflare", L"https://dash.cloudflare.com/"},
        {L"GitHub", L"https://github.com/"},
        {L"Google Drive", L"https://drive.google.com/"},
    };
}

void SetBookmarksFolder(const std::wstring& folder) {
    g_folder = folder;
}

std::wstring BookmarksFolder() {
    if (!g_folder.empty()) {
        return g_folder;
    }
    wchar_t local[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return (fs::path(local) / L"AIControls").wstring();
}

std::vector<Bookmark> LoadBookmarks() {
    std::error_code error;
    if (!fs::exists(File(), error)) {
        return DefaultBookmarks();
    }
    const Json parsed = ReadJson(File());
    if (!parsed.is_array()) {
        return DefaultBookmarks();  // a broken file: the set to start again with, the file stays until a change
    }
    std::vector<Bookmark> bookmarks;
    bool changed = false;
    for (const Json& item : parsed) {
        if (!item.is_object()) {
            continue;
        }
        Bookmark bookmark{Trim(ToWide(JsonStr(item, "name"))), Trim(ToWide(JsonStr(item, "url")))};
        if (BookmarkHost(bookmark.url).empty()) {
            continue;
        }
        if (std::wstring site = BookmarkAddress(bookmark.url); site != bookmark.url) {
            bookmark.url = std::move(site);  // marked on its sign-in page, which is good once
            changed = true;
        }
        if (bookmark.name.empty()) {
            bookmark.name = BookmarkHost(bookmark.url);
        }
        bookmarks.push_back(std::move(bookmark));
    }
    if (OfferNewDefaults(bookmarks) || changed) {
        SaveBookmarks(bookmarks);
    }
    return bookmarks;
}

bool SaveBookmarks(const std::vector<Bookmark>& bookmarks) {
    Json list = Json::array();
    for (const Bookmark& bookmark : bookmarks) {
        list.push_back({{"name", ToUtf8(bookmark.name)}, {"url", ToUtf8(bookmark.url)}});
    }
    // A list on screen has been offered the whole starting set (LoadBookmarks): what it lacks of it was removed.
    return WriteJson(File(), list) && SaveOffered();
}

std::wstring AddressParam(std::wstring_view url, std::wstring_view key) {
    const size_t query = url.find(L'?');
    if (query == std::wstring_view::npos) {
        return {};
    }
    std::wstring_view rest = url.substr(query + 1);
    rest = rest.substr(0, rest.find(L'#'));
    while (!rest.empty()) {
        const size_t amp = rest.find(L'&');
        const std::wstring_view pair = rest.substr(0, amp);
        const size_t equals = pair.find(L'=');
        if (Lower(Decoded(pair.substr(0, equals))) == key) {
            return equals == std::wstring_view::npos ? std::wstring() : Decoded(pair.substr(equals + 1));
        }
        rest = amp == std::wstring_view::npos ? std::wstring_view() : rest.substr(amp + 1);
    }
    return {};
}

bool SignInAddress(std::wstring_view url) {
    const std::wstring host = BookmarkHost(url);
    if (host.empty()) {
        return false;
    }
    const std::wstring label = host.substr(0, host.find(L'.'));
    for (const std::wstring_view name : {L"login", L"accounts", L"auth", L"signin", L"sso", L"appleid"}) {
        if (label == name) {
            return true;
        }
    }
    const size_t path = url.find(L'/', url.find(L"://") + 3);
    if (path == std::wstring_view::npos) {
        return false;
    }
    const size_t end = url.find_first_of(L"?#", path);
    const std::wstring steps = Lower(url.substr(path, end == std::wstring_view::npos ? end : end - path)) + L"/";
    for (const std::wstring_view step :
         {L"/login/", L"/signin/", L"/sign-in/", L"/sign_in/", L"/log-in/", L"/oauth/", L"/oauth2/"}) {
        if (steps.find(step) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

std::wstring BookmarkAddress(std::wstring_view url) {
    const std::wstring address = Trim(url);
    if (!SignInAddress(address)) {
        return address;
    }
    const std::wstring host = BookmarkHost(address);
    for (const std::wstring_view key : {L"continue", L"return_to", L"returnto", L"redirect_uri", L"redirect_url",
                                        L"redirect", L"next", L"wreply"}) {
        std::wstring back = AddressParam(address, key);
        if (back.starts_with(L"/") && !back.starts_with(L"//")) {
            back = Origin(address) + back;  // a page of the same site
        }
        if (!back.starts_with(L"https://") || BookmarkHost(back).empty()) {
            continue;
        }
        if (BookmarkHost(back) != host) {
            return Origin(back) + L"/";
        }
        if (!SignInAddress(back)) {
            return back.substr(0, back.find_first_of(L"?#"));
        }
    }
    if (host == L"accounts.google.com") {  // some of its pages name the service only
        const std::wstring service = Lower(AddressParam(address, L"service"));
        for (const auto& [name, site] : {std::pair{L"writely", L"https://drive.google.com/"},
                                         std::pair{L"wise", L"https://drive.google.com/"},
                                         std::pair{L"mail", L"https://mail.google.com/"},
                                         std::pair{L"cl", L"https://calendar.google.com/"},
                                         std::pair{L"youtube", L"https://www.youtube.com/"}}) {
            if (service == name) {
                return site;
            }
        }
    }
    return address;
}

std::wstring BookmarkHost(std::wstring_view url) {
    const std::wstring text = Lower(Trim(url));
    size_t start = 0;
    if (text.starts_with(L"https://")) {
        start = 8;
    } else if (text.starts_with(L"http://")) {
        start = 7;
    } else {
        return {};
    }
    const size_t end = text.find_first_of(L"/?#:", start);
    std::wstring host = text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
    if (const size_t at = host.rfind(L'@'); at != std::wstring::npos) {
        host.erase(0, at + 1);
    }
    if (host.starts_with(L"www.")) {
        host.erase(0, 4);
    }
    return host;
}

bool SameAddress(std::wstring_view a, std::wstring_view b) {
    return Normal(a) == Normal(b);
}

std::wstring BookmarkName(std::wstring_view title, std::wstring_view url) {
    std::wstring name = Trim(title);
    for (const std::wstring_view separator : {L" - ", L" | ", L" — ", L" – ", L" · "}) {
        if (const size_t at = name.find(separator); at != std::wstring::npos && at > 0) {
            name.resize(at);
        }
    }
    name = Trim(name);
    constexpr size_t kMost = 24;
    if (name.size() > kMost) {
        size_t cut = name.rfind(L' ', kMost);
        if (cut == std::wstring::npos || cut < kMost / 2) {
            cut = kMost;
        }
        name = Trim(name.substr(0, cut)) + L"…";
    }
    if (name.empty()) {
        name = BookmarkHost(url);
    }
    return name;
}

size_t RestoreDefaultBookmarks(std::vector<Bookmark>& bookmarks) {
    size_t added = 0;
    for (Bookmark& bookmark : DefaultBookmarks()) {
        const std::wstring host = BookmarkHost(bookmark.url);
        const bool present = std::ranges::any_of(bookmarks, [&](const Bookmark& b) { return BookmarkHost(b.url) == host; });
        if (!present) {
            bookmarks.push_back(std::move(bookmark));
            ++added;
        }
    }
    return added;
}

}  // namespace aic
