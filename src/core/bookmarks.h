#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace aic {

// The browser tab's bookmarks: a row under the address, the cloud AIs to start with (his ask, 03.11.2026:
// "все облачные ии добавить в закладки"), then Cloudflare, GitHub and Google Drive (02.01.2027: "они базовые
// считаются"). Kept in %LOCALAPPDATA%\AIControls\bookmarks.json as
// [{"name":..,"url":..}]; no file means the starting set, an empty list stays empty. A site added to the starting set
// later comes once into a list kept from before (bookmarks-offered.json), unless the person has it or removed it.
struct Bookmark {
    std::wstring name;
    std::wstring url;
};

// Each has its icon in the exe: assets/favicons/<BookmarkHost>.png and a line in aicontrols.rc (store_test checks).
std::vector<Bookmark> DefaultBookmarks();
std::vector<Bookmark> LoadBookmarks();
bool SaveBookmarks(const std::vector<Bookmark>& bookmarks);
void SetBookmarksFolder(const std::wstring& folder);  // tests and the gallery: somewhere else
std::wstring BookmarksFolder();

// "chat.qwen.ai" from "https://chat.qwen.ai/c/123"; "www." dropped. Empty when it is not http(s).
std::wstring BookmarkHost(std::wstring_view url);
// One address written two ways is the same bookmark: the scheme's case, a trailing "/" and a "#..." do not count.
bool SameAddress(std::wstring_view a, std::wstring_view b);
// A short name for a page: its title cut at a separator (" - ", " | ", " — ") and on a word at 24, else the host.
std::wstring BookmarkName(std::wstring_view title, std::wstring_view url);
// A query parameter's value, percent-decoded; `key` in lower case. Empty when there is none.
std::wstring AddressParam(std::wstring_view url, std::wstring_view key);
// A page where one signs in, by its host's first word (accounts., login., auth. ...) or its path (/login, /oauth ...).
bool SignInAddress(std::wstring_view url);
// What to keep when a page is marked: for a sign-in page that names where it leads, that site's front page (a sign-in
// page is good once: a bookmark made on Google Drive's did not open Drive, 02.01.2027); else the address itself.
std::wstring BookmarkAddress(std::wstring_view url);
// The defaults that are not in the list (by host), appended; how many came back.
size_t RestoreDefaultBookmarks(std::vector<Bookmark>& bookmarks);

}  // namespace aic
