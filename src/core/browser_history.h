#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/bookmarks.h"

namespace aic {

// Where the person has been in the browser's own tabs (never the agent's pages), for the start page's "Недавние" and
// for the address field's suggestions. Newest first, in browser-history.json beside the bookmarks.
struct Visit {
    std::wstring url;
    std::wstring title;
    int count = 1;
    int64_t last = 0;  // Unix seconds
};

// The address as the history keeps it: without "#...". Empty for what it does not keep: pages on this computer or in
// the home network, sign-ins, anything with a code, a token or a key in the address, a search's results.
std::wstring HistoryAddress(std::wstring_view url);
std::vector<Visit> LoadHistory();
bool SaveHistory(const std::vector<Visit>& visits);
// The page is the newest now (once more, if it was there). False when the history does not keep such an address.
bool NoteVisit(std::vector<Visit>& visits, std::wstring_view url, int64_t now);
// A page's title, known later than its address. False when nothing changed.
bool NameVisit(std::vector<Visit>& visits, std::wstring_view url, std::wstring_view title);

// What was typed, as the address to go to: an address, or a search.
bool LooksLikeAddress(std::wstring_view typed);
std::wstring ResolveAddress(std::wstring_view typed);

struct Suggestion {
    enum class Kind { Search, Address, Bookmark, Visit };
    Kind kind = Kind::Search;
    std::wstring name;
    std::wstring url;
};
// What the address field offers under it: first what Enter does with the text as it is, then the bookmarks and the
// pages that match every word of it, `most` of them at the most.
std::vector<Suggestion> Suggest(std::wstring_view typed, const std::vector<Bookmark>& bookmarks,
                                const std::vector<Visit>& visits, size_t most);
// "gith" -> "github.com": the first host among the bookmarks, then the most visited, that goes on from what is typed
// (kept as typed). Empty when there is none.
std::wstring CompleteHost(std::wstring_view typed, const std::vector<Bookmark>& bookmarks, const std::vector<Visit>& visits);

// An address as the field shows it while nobody edits it: no "https://" and "www.", the host apart from the rest (it is
// painted brighter), the rest's letters readable ("%D0%B3" -> "г").
struct ShownAddress {
    std::wstring host;
    std::wstring rest;
};
ShownAddress ShowAddress(std::wstring_view url);

}  // namespace aic
