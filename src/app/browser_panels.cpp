// The browser tab's address while it is typed and what it offers, the history, and the downloads under the bar.
// The bar itself is in browser_chrome.cpp, the engine and its pages are in browser_view.cpp.
#include "app/browser_view.h"

#include "app/browser_paint.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>
#include <wrl/event.h>

#include <wil/resource.h>

#include <array>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>

#include "core/claude_process.h"
#include "core/journal.h"

namespace aic {
namespace {

using namespace bar;

constexpr size_t kOffered = 6;      // the bookmarks and the pages under the first row
constexpr size_t kMostQuestions = 3;  // a page that asks to save more at once is refused the rest
constexpr size_t kMostRows = 5;

std::wstring WindowText(HWND window) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(window)) + 1, L'\0');
    GetWindowTextW(window, text.data(), static_cast<int>(text.size()));
    text.resize(wcslen(text.c_str()));
    return text;
}

int TextWide(HDC dc, HFONT font, const std::wstring& text) {
    const HGDIOBJ old = SelectObject(dc, font);
    SIZE size{};
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
    SelectObject(dc, old);
    return static_cast<int>(size.cx);
}

void DrawLine(HDC dc, HFONT font, uint32_t color, const std::wstring& text, RECT box, UINT align = DT_LEFT) {
    const HGDIOBJ old = SelectObject(dc, font);
    SetTextColor(dc, Ref(color));
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &box,
              align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
}

std::wstring SizeText(int64_t bytes) {
    constexpr std::array kUnits{L"Б", L"КБ", L"МБ", L"ГБ", L"ТБ"};
    double size = static_cast<double>(std::max<int64_t>(bytes, 0));
    size_t unit = 0;
    while (size >= 1000 && unit + 1 < kUnits.size()) {
        size /= 1024;
        ++unit;
    }
    std::wstring text = unit == 0 || size >= 100 ? std::format(L"{:.0f}", size) : std::format(L"{:.1f}", size);
    std::ranges::replace(text, L'.', L',');
    return text + L" " + kUnits[unit];
}

// What Windows would run, or mount, or take settings from, rather than show: it is not opened with one click here.
bool Runs(const std::filesystem::path& file) {
    std::wstring kind = file.extension().wstring();
    std::ranges::transform(kind, kind.begin(), [](wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; });
    constexpr std::array kKinds{
        L".exe", L".msi",  L".msix", L".msixbundle", L".appx", L".appxbundle", L".appinstaller", L".application",
        L".bat", L".cmd",  L".com",  L".scr",        L".pif",  L".ps1",        L".psm1",         L".psd1",
        L".vbs", L".vbe",  L".js",   L".jse",        L".wsf",  L".wsh",        L".hta",          L".cpl",
        L".jar", L".reg",  L".lnk",  L".url",        L".scf",  L".inf",        L".msc",          L".dll",
        L".msp", L".mst",  L".iso",  L".img",        L".vhd",  L".vhdx",       L".chm",          L".gadget",
        L".py",  L".pyw",  L".ahk",  L".library-ms", L".settingcontent-ms",    L".xll",          L".rdp",
    };
    return kind.empty() || std::ranges::any_of(kKinds, [&](const wchar_t* other) { return kind == other; });
}

}  // namespace

// ---------------------------------------------------------------------------------------------- the address

std::wstring BrowserView::AddressText() const {
    if (edit_ == nullptr) {
        return {};
    }
    const std::wstring text = WindowText(edit_);
    const size_t first = text.find_first_not_of(L" \t");
    const size_t last = text.find_last_not_of(L" \t");
    return first == std::wstring::npos ? std::wstring() : text.substr(first, last - first + 1);
}

void BrowserView::SetAddressText(const std::wstring& text, bool typed) {
    if (edit_ == nullptr) {
        return;
    }
    if (WindowText(edit_) != text) {
        quiet_ = true;
        SetWindowTextW(edit_, text.c_str());
        quiet_ = false;
    }
    SendMessageW(edit_, EM_SETMODIFY, typed ? TRUE : FALSE, 0);
    typed_ = typed ? text : std::wstring();
}

void BrowserView::SyncAddress() {
    if (edit_ == nullptr) {
        return;
    }
    const std::wstring shown = ShownUrl();
    if (!editing_) {
        SetAddressText(shown, false);
    }
    const bool needed = editing_ || shown.empty();
    const bool there = (GetWindowLongPtrW(edit_, GWL_STYLE) & WS_VISIBLE) != 0;
    if (needed == there) {
        return;
    }
    if (!needed && GetFocus() == edit_) {
        SetFocus(host_);  // a hidden window would keep the keys
    }
    ShowWindow(edit_, needed ? SW_SHOWNA : SW_HIDE);
}

void BrowserView::EnterAddress() {
    EnsureHost();
    if (edit_ == nullptr) {
        return;
    }
    EndRename(true);
    focusPage_ = false;
    if (!editing_) {
        editing_ = true;
        erased_ = false;
        SetAddressText(ShownUrl(), false);
        SyncAddress();
    }
    SetFocus(edit_);
    // From the end to the start: a long address shows its beginning, not its tail.
    SendMessageW(edit_, EM_SETSEL, static_cast<WPARAM>(GetWindowTextLengthW(edit_)), 0);
    InvalidateBar();
}

void BrowserView::LeaveAddress() {
    CloseSuggestions();
    editing_ = false;
    SyncAddress();
    InvalidateBar();
}

void BrowserView::SettleAddress() {
    if (edit_ == nullptr || GetFocus() == edit_) {
        return;
    }
    CloseSuggestions();
    if (editing_ && (SendMessageW(edit_, EM_GETMODIFY, 0, 0) == 0 || AddressText().empty())) {
        LeaveAddress();
    }
}

void BrowserView::OnTyped() {
    if (quiet_ || edit_ == nullptr) {
        return;
    }
    editing_ = true;
    row_ = 0;
    typed_ = WindowText(edit_);
    if (AddressText().empty()) {
        CloseSuggestions();
        return;
    }
    rows_ = Suggest(typed_, marks_, visits_, kOffered);
    DWORD from = 0;
    DWORD to = 0;
    SendMessageW(edit_, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
    if (!erased_ && from == to && to == typed_.size()) {
        // "gith" goes on as "github.com", the added part selected: the next letter replaces it, Enter takes it.
        if (const std::wstring whole = CompleteHost(typed_, marks_, visits_); whole.size() > typed_.size()) {
            quiet_ = true;
            SetWindowTextW(edit_, whole.c_str());
            quiet_ = false;
            SendMessageW(edit_, EM_SETMODIFY, TRUE, 0);
            SendMessageW(edit_, EM_SETSEL, static_cast<WPARAM>(whole.size()), static_cast<LPARAM>(typed_.size()));
            const Suggestion first{Suggestion::Kind::Address, whole, ResolveAddress(whole)};
            if (!rows_.empty() && rows_[0].kind != Suggestion::Kind::Search) {
                rows_[0] = first;
            } else {
                rows_.insert(rows_.begin(), first);  // the search for what was typed stays, one key down
            }
            for (size_t i = rows_.size(); i-- > 1;) {
                if (SameAddress(rows_[i].url, first.url)) {
                    rows_.erase(rows_.begin() + static_cast<std::ptrdiff_t>(i));
                }
            }
        }
    }
    ShowSuggestions();
}

void BrowserView::SubmitAddress() {
    const std::wstring text = AddressText();
    if (text.empty()) {
        return;
    }
    const std::wstring url =
        row_ > 0 && static_cast<size_t>(row_) < rows_.size() ? rows_[static_cast<size_t>(row_)].url : ResolveAddress(text);
    if ((GetKeyState(VK_MENU) & 0x8000) != 0 && newTab_) {  // Alt+Enter: in a tab of its own
        LeaveAddress();
        OpenUrl(url, true);
        return;
    }
    Go(url);
}

bool BrowserView::AddressKey(WPARAM key) {
    const auto down = [](int code) { return (GetKeyState(code) & 0x8000) != 0; };
    const bool listed = suggest_ != nullptr && IsWindowVisible(suggest_);
    switch (key) {
    case VK_RETURN:
        SubmitAddress();
        return true;
    case VK_ESCAPE:
        if (listed) {  // one step back at a time: the list, the address as it was, then out of the field
            const std::wstring typed = typed_;
            CloseSuggestions();
            SetAddressText(typed, true);
            SendMessageW(edit_, EM_SETSEL, static_cast<WPARAM>(typed.size()), static_cast<LPARAM>(typed.size()));
        } else if (SendMessageW(edit_, EM_GETMODIFY, 0, 0) != 0 && AddressText() != ShownUrl()) {
            SetAddressText(ShownUrl(), false);
            SendMessageW(edit_, EM_SETSEL, static_cast<WPARAM>(GetWindowTextLengthW(edit_)), 0);
        } else {
            LeaveAddress();
            if (StartShown()) {
                SetFocus(window_);
            } else {
                FocusPage();
            }
        }
        return true;
    case VK_UP:
    case VK_DOWN:
        MoveSuggestion(key == VK_UP ? -1 : 1);
        return true;
    case VK_TAB:
        if (!down(VK_CONTROL)) {
            LeaveAddress();
            SetFocus(host_);
            FocusPage();
            return true;
        }
        break;
    default:
        break;
    }
    return Shortcut(static_cast<UINT>(key), down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU), false);
}

// The field's own right-click menu, in the client's look; the system's is white and in Windows' language.
void BrowserView::EditMenu(POINT screen) {
    if (!menu_ || edit_ == nullptr) {
        return;
    }
    DWORD from = 0;
    DWORD to = 0;
    SendMessageW(edit_, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
    const std::wstring text = WindowText(edit_);
    const bool modified = SendMessageW(edit_, EM_GETMODIFY, 0, 0) != 0;
    constexpr UINT kCut = 1, kCopy = 2, kPaste = 3, kPasteGo = 4, kAll = 5;
    const UINT chosen = from == to ? MF_GRAYED : 0u;
    const UINT paste = IsClipboardFormatAvailable(CF_UNICODETEXT) ? 0u : MF_GRAYED;
    wil::unique_hmenu menu(CreatePopupMenu());
    AppendMenuW(menu.get(), MF_STRING | chosen, kCut, L"Вырезать\tCtrl+X");
    AppendMenuW(menu.get(), MF_STRING | chosen, kCopy, L"Копировать\tCtrl+C");
    AppendMenuW(menu.get(), MF_STRING | paste, kPaste, L"Вставить\tCtrl+V");
    AppendMenuW(menu.get(), MF_STRING | paste, kPasteGo, L"Вставить и перейти");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING | (text.empty() ? MF_GRAYED : 0), kAll, L"Выделить всё\tCtrl+A");
    const int answer = menu_(menu.get(), screen);
    if (answer == 0 || edit_ == nullptr) {
        return;
    }
    // The menu took the keys, and the field may have been put away: it is as it was again.
    EnterAddress();
    SetAddressText(text, modified);
    SendMessageW(edit_, EM_SETSEL, from, static_cast<LPARAM>(to));
    switch (static_cast<UINT>(answer)) {
    case kCut:
        erased_ = true;
        SendMessageW(edit_, WM_CUT, 0, 0);
        break;
    case kCopy:
        SendMessageW(edit_, WM_COPY, 0, 0);
        break;
    case kPasteGo:
        SendMessageW(edit_, EM_SETSEL, 0, -1);
        [[fallthrough]];
    case kPaste:
        erased_ = true;
        SendMessageW(edit_, WM_PASTE, 0, 0);
        if (answer == static_cast<int>(kPasteGo)) {
            SubmitAddress();
        }
        break;
    case kAll:
        SendMessageW(edit_, EM_SETSEL, 0, -1);
        break;
    default:
        break;
    }
}

LRESULT CALLBACK BrowserView::EditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR self) {
    auto* view = reinterpret_cast<BrowserView*>(self);
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (wParam == VK_BACK || wParam == VK_DELETE) {
            view->erased_ = true;
        }
        if (view->AddressKey(wParam)) {
            return 0;
        }
        break;
    case WM_SYSCHAR:
        return 0;  // Alt+D and the like are done; the beep is for a menu that is not there
    case WM_CHAR:
        if (wParam == 1) {  // Ctrl+A
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (wParam == 0x7f) {  // Ctrl+Backspace: the word before the caret
            DWORD from = 0;
            DWORD to = 0;
            SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
            if (from == to) {
                const std::wstring text = WindowText(hwnd);
                const auto edge = [](wchar_t c) { return std::wstring_view(L" /.?&=-_:#").find(c) != std::wstring_view::npos; };
                size_t at = std::min<size_t>(from, text.size());
                while (at > 0 && edge(text[at - 1])) {
                    --at;
                }
                while (at > 0 && !edge(text[at - 1])) {
                    --at;
                }
                SendMessageW(hwnd, EM_SETSEL, at, static_cast<LPARAM>(to));
            }
            view->erased_ = true;
            SendMessageW(hwnd, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
            return 0;
        }
        if (wParam < 0x20 && wParam != 3 && wParam != 8 && wParam != 22 && wParam != 24 && wParam != 26) {
            return 0;  // no beep for Enter, Esc and the browser's own keys
        }
        if (wParam >= 0x20) {
            view->erased_ = false;
        }
        break;
    case WM_PASTE:
        view->erased_ = true;  // what is pasted is whole
        break;
    case WM_LBUTTONDOWN:
        if (GetFocus() != hwnd) {  // the first click takes all of it, the next ones place the caret
            view->EnterAddress();
            return 0;
        }
        break;
    case WM_CONTEXTMENU:
        if (GetFocus() == hwnd) {
            POINT at{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (lParam == -1) {  // the keyboard's menu key
                at = {0, 0};
                ClientToScreen(hwnd, &at);
            }
            view->EditMenu(at);
            return 0;
        }
        break;
    case WM_SETFOCUS:
        view->editing_ = true;
        view->InvalidateBar();
        break;
    case WM_KILLFOCUS:
        view->InvalidateBar();
        view->Post([view] { view->SettleAddress(); });
        break;
    default:
        break;
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------------------------- what it offers

void BrowserView::ShowSuggestions() {
    if (host_ == nullptr || rows_.empty() || !IsWindowVisible(host_) || GetFocus() != edit_) {
        CloseSuggestions();
        return;
    }
    if (suggest_ == nullptr) {
        static bool registered = false;
        if (!registered) {
            WNDCLASSW windowClass{};
            windowClass.lpfnWndProc = SuggestProc;
            windowClass.hInstance = GetModuleHandleW(nullptr);
            windowClass.hCursor = LoadCursorW(nullptr, IDC_HAND);
            windowClass.lpszClassName = L"AIControlsBrowserSuggest";
            registered = RegisterClassW(&windowClass) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }
        // A window of its own: the page is a window too, and would cover anything drawn on host_.
        suggest_ = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"AIControlsBrowserSuggest", L"", WS_POPUP, 0, 0, 0, 0,
                                   host_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (suggest_ == nullptr) {
            return;
        }
        SetWindowLongPtrW(suggest_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    RECT client{};
    GetClientRect(host_, &client);
    const RECT field = FieldRect(client);
    POINT at{field.left, field.bottom + Dip(4)};
    ClientToScreen(host_, &at);
    const int width = WidthOf(field);
    const int height = static_cast<int>(rows_.size()) * Dip(34) + Dip(12);
    RECT now{};
    GetWindowRect(suggest_, &now);
    if (WidthOf(now) != width || HeightOf(now) != height) {
        SetWindowRgn(suggest_, CreateRoundRectRgn(0, 0, width + 1, height + 1, Dip(20), Dip(20)), FALSE);
    }
    rowHot_ = -1;
    SetWindowPos(suggest_, HWND_TOP, at.x, at.y, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(suggest_, nullptr, FALSE);
}

void BrowserView::CloseSuggestions() {
    if (suggest_ != nullptr && IsWindowVisible(suggest_)) {
        ShowWindow(suggest_, SW_HIDE);
    }
    rows_.clear();
    row_ = 0;
    rowHot_ = -1;
}

void BrowserView::MoveSuggestion(int by) {
    if (rows_.empty()) {  // put away, or not typed yet: the arrow brings it
        typed_ = AddressText();
        rows_ = Suggest(typed_, marks_, visits_, kOffered);
        row_ = 0;
        ShowSuggestions();
        return;
    }
    const int count = static_cast<int>(rows_.size());
    row_ = (row_ + by + count) % count;
    const Suggestion& row = rows_[static_cast<size_t>(row_)];
    const std::wstring text = row_ == 0 || row.kind == Suggestion::Kind::Search ? row.name : row.url;
    quiet_ = true;
    SetWindowTextW(edit_, text.c_str());
    quiet_ = false;
    SendMessageW(edit_, EM_SETMODIFY, TRUE, 0);
    SendMessageW(edit_, EM_SETSEL, static_cast<WPARAM>(text.size()), static_cast<LPARAM>(text.size()));
    InvalidateRect(suggest_, nullptr, FALSE);
}

void BrowserView::PaintSuggestions(HDC dc, const RECT& client) {
    if (gdip_ != 0) {
        Gdiplus::Graphics canvas(dc);
        Smooth(canvas);
        Gdiplus::GraphicsPath edge;
        Round(edge, 0.5f, 0.5f, static_cast<float>(client.right) - 0.5f, static_cast<float>(client.bottom) - 0.5f, DipF(10.f));
        const Gdiplus::SolidBrush fill(Ink(0x1c1c20));
        canvas.FillPath(&fill, &edge);
        const Gdiplus::Pen pen(Ink(0x3a3a40), 1.f);
        canvas.DrawPath(&pen, &edge);
    }
    for (size_t i = 0; i < rows_.size(); ++i) {
        const Suggestion& row = rows_[i];
        const int top = Dip(6) + static_cast<int>(i) * Dip(34);
        const RECT box{Dip(6), top, client.right - Dip(6), top + Dip(34)};
        const bool chosen = static_cast<int>(i) == row_;
        if ((chosen || static_cast<int>(i) == rowHot_) && gdip_ != 0) {
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            FillRound(canvas, box, DipF(7.f), Ink(chosen ? 0x313137 : 0x26262b));
        }
        const int size = Dip(16);
        const int iconTop = top + (Dip(34) - size) / 2;
        const RECT icon{box.left + Dip(8), iconTop, box.left + Dip(8) + size, iconTop + size};
        if (row.kind == Suggestion::Kind::Search) {
            if (gdip_ != 0) {
                Gdiplus::Graphics canvas(dc);
                Smooth(canvas);
                Gdiplus::Pen pen(Ink(kMuted), std::max(1.f, DipF(1.4f)));
                Soften(pen);
                const float unit = static_cast<float>(size) / 24.f;
                const auto x = static_cast<float>(icon.left);
                const auto y = static_cast<float>(icon.top);
                canvas.DrawEllipse(&pen, x + 3 * unit, y + 3 * unit, 15 * unit, 15 * unit);
                canvas.DrawLine(&pen, x + 16 * unit, y + 16 * unit, x + 21 * unit, y + 21 * unit);
            }
        } else {
            const std::wstring host = BookmarkHost(row.url);
            PaintSite(dc, icon, host, row.kind == Suggestion::Kind::Bookmark ? row.name : host, monoFont_);
        }
        // What it is, then where it leads, muted, in what is left.
        RECT text{icon.right + Dip(10), box.top, box.right - Dip(10), box.bottom};
        std::wstring aside;
        if (row.kind == Suggestion::Kind::Search) {
            aside = L"искать в Startpage";
        } else if (row.kind == Suggestion::Kind::Address) {
            aside = L"открыть";
        } else {
            const ShownAddress address = ShowAddress(row.url);
            aside = address.host + (address.rest == L"/" ? L"" : address.rest);
        }
        const int nameWidth = std::min(TextWide(dc, font_, row.name) + Dip(2), WidthOf(text));
        RECT name = text;
        const int asideLeast = std::min(TextWide(dc, chipFont_, aside), WidthOf(text) / 3);
        name.right = std::min(name.left + nameWidth, text.right - asideLeast - Dip(12));
        DrawLine(dc, font_, kBright, row.name, name);
        text.left = name.right + Dip(12);
        DrawLine(dc, chipFont_, row.kind == Suggestion::Kind::Bookmark || row.kind == Suggestion::Kind::Visit ? 0x7fa9ee : 0x85878d,
                 aside, text);
    }
}

LRESULT CALLBACK BrowserView::SuggestProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<BrowserView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    const auto rowAt = [&]() {
        const int y = GET_Y_LPARAM(lParam) - self->Dip(6);
        const int row = y < 0 ? -1 : y / self->Dip(34);
        return row < static_cast<int>(self->rows_.size()) ? row : -1;
    };
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // the caret stays in the field
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        const wil::unique_hbrush ground(CreateSolidBrush(Ref(0x1c1c20)));
        const Aside aside(dc, client.right, client.bottom, ground.get());
        if (const HDC to = aside.Dc(); to != nullptr) {
            self->PaintSuggestions(to, client);
            aside.Put();
        }
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (const int row = rowAt(); row != self->rowHot_) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            self->rowHot_ = row;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        self->rowHot_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
        if (const int row = rowAt(); row >= 0) {
            const std::wstring url = self->rows_[static_cast<size_t>(row)].url;
            const bool newTab = message == WM_MBUTTONUP || (wParam & MK_CONTROL) != 0;
            self->LeaveAddress();
            self->OpenUrl(url, newTab);
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

// ---------------------------------------------------------------------------------------------- the history

void BrowserView::RecordVisit(int slot) {
    const auto live = live_.find(slot);
    // The agent's pages are the agent's: only where the person went is kept.
    if (live == live_.end() || (slot == 0 ? toolDrives_ : !live->second.personal)) {
        return;
    }
    const std::wstring url = PageAddress(slot);
    if (url.empty() || !NoteVisit(visits_, url, static_cast<int64_t>(std::time(nullptr)))) {
        return;
    }
    NameVisit(visits_, url, PageTitle(slot));
    HistoryChanged();
}

void BrowserView::HistoryChanged() {
    visitsChanged_ = true;
    if (host_ == nullptr) {
        return;
    }
    SetTimer(host_, kBrowserHistoryTimer, 3000, nullptr);  // pages come several at a time: written once
    if (StartShown()) {
        LayoutStart();
        // The rows have moved under the pointer: what was pressed or lit is another page now.
        for (Hit* hit : {&hot_, &pressed_}) {
            if (hit->part == Part::Visit || hit->part == Part::VisitRemove) {
                *hit = {};
            }
        }
        InvalidateRect(host_, nullptr, FALSE);
    }
}

void BrowserView::SaveHistoryNow() {
    if (host_ != nullptr) {
        KillTimer(host_, kBrowserHistoryTimer);
    }
    if (!std::exchange(visitsChanged_, false)) {
        return;
    }
    if (!SaveHistory(visits_)) {
        JournalWrite("браузер", L"История не сохранилась в " + BookmarksFolder() + L"\\browser-history.json");
    }
    if (visits_.empty()) {
        PruneIcons();
    }
}

// ---------------------------------------------------------------------------------------------- the downloads

BrowserView::Download* BrowserView::FindDownload(size_t id) {
    const auto found = std::ranges::find(downloads_, id, &Download::id);
    return found == downloads_.end() ? nullptr : &*found;
}

// A file lands in Downloads only after the person says yes (the agent's page too): the engine waits for the answer.
void BrowserView::OnDownload(ICoreWebView2* sender, ICoreWebView2DownloadStartingEventArgs* args) {
    args->put_Handled(TRUE);  // not the engine's own list of downloads: the rows under the bar are it
    Download made;
    made.id = ++nextDownload_;
    made.slot = std::max(0, SlotOf(sender));
    made.name = L"(без имени)";
    wil::unique_cotaskmem_string path;
    if (SUCCEEDED(args->get_ResultFilePath(&path)) && path) {
        made.path = path.get();
        made.name = std::filesystem::path(made.path).filename().wstring();
    }
    made.runs = Runs(made.path);
    wil::unique_cotaskmem_string uri;
    if (SUCCEEDED(args->get_DownloadOperation(made.operation.put())) && made.operation) {
        if (SUCCEEDED(made.operation->get_Uri(&uri)) && uri) {
            made.from = BookmarkHost(uri.get());
        }
        INT64 total = -1;
        made.operation->get_TotalBytesToReceive(&total);
        made.total = total;
    }
    const auto questions = std::ranges::count(downloads_, Download::State::Ask, &Download::state);
    if (shutdown_ || host_ == nullptr || !made.operation || static_cast<size_t>(questions) >= kMostQuestions ||
        FAILED(args->GetDeferral(made.deferral.put()))) {
        args->put_Cancel(TRUE);
        return;
    }
    made.args = args;
    const size_t id = made.id;
    while (downloads_.size() >= kMostRows) {  // the oldest one that is over makes room
        const auto over = std::ranges::find_if(downloads_, [](const Download& other) {
            return other.state != Download::State::Ask && other.state != Download::State::Busy;
        });
        if (over == downloads_.end()) {
            break;
        }
        downloads_.erase(over);
    }
    downloads_.push_back(std::move(made));
    ShelfChanged();
    if (IsWindowVisible(host_)) {
        return;
    }
    Post([this, id] {  // the column shows something else: the question comes to the person
        const Download* asked = FindDownload(id);
        if (asked == nullptr || asked->state != Download::State::Ask) {
            return;
        }
        const std::wstring text = L"Сохранить файл в Загрузки?\n\n" + asked->name +
                                  (asked->from.empty() ? L"" : L"\nс " + asked->from);
        const bool yes = MessageBoxW(window_, text.c_str(), L"Загрузка из браузера",
                                     MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES;
        AnswerDownload(id, yes);
    });
}

void BrowserView::AnswerDownload(size_t id, bool yes) {
    Download* asked = FindDownload(id);
    if (asked == nullptr || asked->state != Download::State::Ask) {
        return;
    }
    const auto args = std::exchange(asked->args, {});
    const auto deferral = std::exchange(asked->deferral, {});
    if (!yes) {
        args->put_Cancel(TRUE);
        deferral->Complete();
        DropDownload(id);
        return;
    }
    asked->state = Download::State::Busy;
    WatchDownload(id);
    deferral->Complete();
    ReadDownload(id);  // a small file may be all here already
    ShelfChanged();
}

void BrowserView::WatchDownload(size_t id) {
    Download* busy = FindDownload(id);
    if (busy == nullptr || !busy->operation) {
        return;
    }
    EventRegistrationToken token{};
    busy->operation->add_BytesReceivedChanged(
        Microsoft::WRL::Callback<ICoreWebView2BytesReceivedChangedEventHandler>(
            [this, id](ICoreWebView2DownloadOperation*, IUnknown*) {
                ReadDownload(id);
                return S_OK;
            })
            .Get(),
        &token);
    busy->operation->add_StateChanged(Microsoft::WRL::Callback<ICoreWebView2StateChangedEventHandler>(
                                          [this, id](ICoreWebView2DownloadOperation*, IUnknown*) {
                                              ReadDownload(id);
                                              return S_OK;
                                          })
                                          .Get(),
                                      &token);
}

void BrowserView::ReadDownload(size_t id) {
    Download* busy = shutdown_ ? nullptr : FindDownload(id);
    if (busy == nullptr || busy->state != Download::State::Busy || !busy->operation) {
        return;
    }
    const wil::com_ptr<ICoreWebView2DownloadOperation> operation = busy->operation;
    INT64 got = busy->got;
    INT64 total = busy->total;
    operation->get_BytesReceived(&got);
    operation->get_TotalBytesToReceive(&total);
    busy->got = got;
    busy->total = total;
    COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    operation->get_State(&state);
    if (state == COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS) {
        InvalidateBar();
        return;
    }
    wil::unique_cotaskmem_string path;
    if (SUCCEEDED(operation->get_ResultFilePath(&path)) && path) {
        busy->path = path.get();
        busy->name = std::filesystem::path(busy->path).filename().wstring();
        busy->runs = Runs(busy->path);
    }
    busy->state = state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED ? Download::State::Done : Download::State::Failed;
    busy->operation.reset();
    ShelfChanged();
}

void BrowserView::DropDownload(size_t id) {
    std::erase_if(downloads_, [&](const Download& other) { return other.id == id; });
    ShelfChanged();
}

void BrowserView::DropQuestions(int slot) {
    bool dropped = false;
    for (size_t i = downloads_.size(); i-- > 0;) {
        Download& asked = downloads_[i];
        if (asked.state != Download::State::Ask || (slot >= 0 && asked.slot != slot)) {
            continue;
        }
        const auto args = std::exchange(asked.args, {});
        const auto deferral = std::exchange(asked.deferral, {});
        downloads_.erase(downloads_.begin() + static_cast<std::ptrdiff_t>(i));
        args->put_Cancel(TRUE);
        deferral->Complete();
        dropped = true;
    }
    if (dropped && !shutdown_) {
        ShelfChanged();
    }
}

// A line of the client's own among the downloads; it goes by itself.
void BrowserView::ShelfNote(const std::wstring& text) {
    if (host_ == nullptr || shutdown_) {
        return;
    }
    std::erase_if(downloads_, [](const Download& other) { return other.state == Download::State::Note; });
    Download note;
    note.id = ++nextDownload_;
    note.state = Download::State::Note;
    note.name = text;
    downloads_.push_back(std::move(note));
    SetTimer(host_, kBrowserNoteTimer, 7000, nullptr);
    ShelfChanged();
}

void BrowserView::ShelfChanged() {
    if (host_ == nullptr) {
        return;
    }
    Changed();
}

void BrowserView::ShelfAct(Hit hit) {
    Download* item = FindDownload(hit.index);
    if (item == nullptr) {
        return;
    }
    const size_t id = item->id;
    switch (hit.part) {
    case Part::ShelfYes:
        AnswerDownload(id, true);
        return;
    case Part::ShelfNo:
        if (item->state == Download::State::Ask) {
            AnswerDownload(id, false);
        } else if (const auto operation = std::exchange(item->operation, {}); operation) {
            operation->Cancel();
            DropDownload(id);
        }
        return;
    case Part::ShelfOpen:
        if (item->state == Download::State::Done && !item->runs) {
            const std::wstring path = item->path;
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(window_, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                ShelfNote(L"Файл не открылся: нет программы для него, или его уже нет в папке.");
            }
        }
        return;
    case Part::ShelfFolder:
        if (item->state == Download::State::Done) {
            if (PIDLIST_ABSOLUTE file = ILCreateFromPathW(item->path.c_str()); file != nullptr) {
                SHOpenFolderAndSelectItems(file, 0, nullptr, 0);
                ILFree(file);
            } else {
                ShelfNote(L"Этого файла в папке уже нет.");
            }
        }
        return;
    case Part::ShelfClose:
        DropDownload(id);
        return;
    default:
        return;
    }
}

void BrowserView::LayoutShelf() {
    shelf_.clear();
    if (downloads_.empty() || host_ == nullptr) {
        return;
    }
    const HDC dc = GetDC(host_);
    if (dc == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(host_, &client);
    int top = TopHeight() + Dip(2);
    for (const Download& item : downloads_) {
        int right = static_cast<int>(client.right) - Dip(16);
        const auto add = [&](Part part, std::wstring label, bool main) {  // from the right end leftwards
            const int width = label.empty() ? Dip(26) : TextWide(dc, boldFont_, label) + Dip(20);
            shelf_.push_back({RECT{right - width, top + Dip(6), right, top + Dip(32)}, {part, item.id}, std::move(label), main});
            right -= width + Dip(4);
        };
        switch (item.state) {
        case Download::State::Ask:
            add(Part::ShelfNo, L"Отмена", false);
            add(Part::ShelfYes, L"Сохранить", true);
            break;
        case Download::State::Busy:
            add(Part::ShelfNo, L"", false);
            break;
        case Download::State::Done:
            add(Part::ShelfClose, L"", false);
            add(Part::ShelfFolder, L"В папке", item.runs);
            if (!item.runs) {
                add(Part::ShelfOpen, L"Открыть", true);
            }
            break;
        default:
            add(Part::ShelfClose, L"", false);
            break;
        }
        top += Dip(40);
    }
    ReleaseDC(host_, dc);
}

void BrowserView::PaintShelf(HDC dc, const RECT& client) {
    if (downloads_.empty() || gdip_ == 0) {
        return;
    }
    int top = TopHeight() + Dip(2);
    for (const Download& item : downloads_) {
        const RECT row{Dip(8), top, client.right - Dip(8), top + Dip(38)};
        top += Dip(40);
        int end = static_cast<int>(row.right) - Dip(8);
        {
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            FillRound(canvas, row, DipF(9.f), Ink(0x1c1c20));
            if (item.state == Download::State::Busy && item.total > 0) {
                const double part = std::clamp(static_cast<double>(item.got) / static_cast<double>(item.total), 0.0, 1.0);
                const int from = static_cast<int>(row.left) + Dip(10);
                const int length = WidthOf(row) - Dip(20);
                FillRound(canvas, RECT{from, row.bottom - Dip(4), from + length, row.bottom - Dip(2)}, DipF(1.f), Ink(0x33333a));
                FillRound(canvas, RECT{from, row.bottom - Dip(4), from + static_cast<LONG>(length * part), row.bottom - Dip(2)},
                          DipF(1.f), Ink(kAccent));
            }
            // At the left: an arrow down to a tray, a tick, a cross or an "i".
            const float unit = DipF(16.f) / 24.f;
            const float x = static_cast<float>(row.left + Dip(10));
            const float y = static_cast<float>(row.top + row.bottom) / 2.f - 12.f * unit;
            const auto line = [&](const Gdiplus::Pen& pen, std::initializer_list<bar::Spot> points) {
                std::vector<Gdiplus::PointF> at;
                for (const auto& [px, py] : points) {
                    at.emplace_back(x + px * unit, y + py * unit);
                }
                canvas.DrawLines(&pen, at.data(), static_cast<INT>(at.size()));
            };
            const uint32_t color = item.state == Download::State::Done     ? 0x5fc48a
                                   : item.state == Download::State::Failed ? kError
                                   : item.state == Download::State::Note   ? kMuted
                                                                           : kAccent;
            Gdiplus::Pen pen(Ink(color), std::max(1.2f, DipF(1.6f)));
            Soften(pen);
            if (item.state == Download::State::Done) {
                line(pen, {{4, 12.5f}, {9.5f, 18}, {20, 6.5f}});
            } else if (item.state == Download::State::Failed) {
                line(pen, {{6, 6}, {18, 18}});
                line(pen, {{18, 6}, {6, 18}});
            } else if (item.state == Download::State::Note) {
                canvas.DrawEllipse(&pen, x + 3 * unit, y + 3 * unit, 18 * unit, 18 * unit);
                line(pen, {{12, 11.5f}, {12, 16.5f}});
                line(pen, {{12, 7.6f}, {12, 7.8f}});
            } else {
                line(pen, {{12, 3}, {12, 15}});
                line(pen, {{7, 10}, {12, 15}, {17, 10}});
                line(pen, {{4, 16}, {4, 20.5f}, {20, 20.5f}, {20, 16}});
            }
            for (const ShelfButton& button : shelf_) {
                if (button.hit.index != item.id) {
                    continue;
                }
                end = std::min(end, static_cast<int>(button.rect.left) - Dip(8));
                const bool hot = hot_ == button.hit;
                if (!button.label.empty()) {
                    FillRound(canvas, button.rect, DipF(7.f),
                              Ink(button.main ? (hot ? 0x5f9fff : 0x3a7be8) : (hot ? 0x3a3a41 : 0x2c2c32)));
                    continue;
                }
                if (hot) {
                    FillRound(canvas, button.rect, DipF(6.f), Ink(0x33333a));
                }
                Gdiplus::Pen cross(Ink(hot ? kBright : kMuted), std::max(1.f, DipF(1.3f)));
                Soften(cross);
                const float cx = static_cast<float>(button.rect.left + button.rect.right) / 2.f;
                const float cy = static_cast<float>(button.rect.top + button.rect.bottom) / 2.f;
                const float arm = DipF(3.8f);
                canvas.DrawLine(&cross, cx - arm, cy - arm, cx + arm, cy + arm);
                canvas.DrawLine(&cross, cx + arm, cy - arm, cx - arm, cy + arm);
            }
            canvas.Flush(Gdiplus::FlushIntentionSync);
        }
        for (const ShelfButton& button : shelf_) {
            if (button.hit.index == item.id && !button.label.empty()) {
                DrawLine(dc, boldFont_, button.main ? 0xffffff : kBright, button.label, button.rect, DT_CENTER);
            }
        }
        const int left = static_cast<int>(row.left) + Dip(36);
        if (item.state == Download::State::Note) {
            DrawLine(dc, font_, kBright, item.name, RECT{left, row.top, end, row.bottom});
            continue;
        }
        std::wstring detail;
        switch (item.state) {
        case Download::State::Ask:
            detail = item.slot == 0 && toolDrives_ ? L"Просит страница агента" : L"Сохранить в Загрузки?";
            if (item.total > 0) {
                detail += L" · " + SizeText(item.total);
            }
            if (!item.from.empty()) {
                detail += L" · " + item.from;
            }
            break;
        case Download::State::Busy:
            detail = item.total > 0 ? SizeText(item.got) + L" из " + SizeText(item.total) : SizeText(item.got);
            break;
        case Download::State::Done:
            detail = item.runs ? L"Сохранено. Это программа: запускайте, только если доверяете источнику"
                               : L"Сохранено · " + SizeText(std::max(item.got, item.total));
            break;
        default:
            detail = L"Не скачалось";
            break;
        }
        const int middle = static_cast<int>(row.top + row.bottom) / 2;
        const int lift = item.state == Download::State::Busy ? Dip(2) : 0;
        DrawLine(dc, boldFont_, kBright, item.name, RECT{left, row.top + Dip(2) - lift, end, middle + Dip(1) - lift});
        DrawLine(dc, chipFont_, item.state == Download::State::Failed ? kError : kMuted, detail,
                 RECT{left, middle - lift, end, row.bottom - Dip(2) - lift});
    }
}

}  // namespace aic
