// The browser tab's bar (the buttons, the address, the bookmarks), its start page and its menus. The engine and its
// pages are in browser_view.cpp; the address being typed, the history and the downloads are in browser_panels.cpp.
#include "app/browser_view.h"

#include "app/browser_paint.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wrl/event.h>

#include <wil/resource.h>

#include <array>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "core/claude_process.h"
#include "core/journal.h"

namespace aic {
namespace {

using namespace bar;

constexpr size_t kRecentShown = 8;

// A site's icon (PNG, ICO, whatever GDI+ reads) as a square of its own, at its own size up to 64 pixels; nothing if it
// does not decode.
std::shared_ptr<Gdiplus::Bitmap> DecodeIcon(const std::string& bytes) {
    if (bytes.empty() || bytes.size() > (1u << 20)) {
        return {};
    }
    wil::com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size())));
    if (!stream) {
        return {};
    }
    std::unique_ptr<Gdiplus::Bitmap> source(Gdiplus::Bitmap::FromStream(stream.get()));
    if (!source || source->GetLastStatus() != Gdiplus::Ok || source->GetWidth() == 0 || source->GetHeight() == 0) {
        return {};
    }
    const int size = static_cast<int>(std::clamp<UINT>(std::max(source->GetWidth(), source->GetHeight()), 16u, 64u));
    auto icon = std::make_shared<Gdiplus::Bitmap>(size, size, PixelFormat32bppPARGB);
    if (icon->GetLastStatus() != Gdiplus::Ok) {
        return {};
    }
    Gdiplus::Graphics canvas(icon.get());
    canvas.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    canvas.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    canvas.Clear(Gdiplus::Color(0, 0, 0, 0));
    canvas.DrawImage(source.get(), 0, 0, size, size);
    return icon;
}

// A black mark on nothing (a site's icon made for a light browser): lost on the dark ground.
bool LostOnDark(Gdiplus::Bitmap& icon) {
    const int size = static_cast<int>(icon.GetWidth());
    int solid = 0;
    int light = 0;
    double sum = 0;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            Gdiplus::Color color;
            if (icon.GetPixel(x, y, &color) != Gdiplus::Ok || color.GetA() < 96) {
                continue;
            }
            const double shade = 0.299 * color.GetR() + 0.587 * color.GetG() + 0.114 * color.GetB();
            ++solid;
            light += shade > 130 ? 1 : 0;
            sum += shade;
        }
    }
    return solid > 0 && sum / solid < 60 && light * 20 < solid;
}

// The icon built in for a bookmark of the starting set (aicontrols.rc, by host); empty for any other site.
std::string BuiltInIcon(const std::wstring& host) {
    HRSRC found = host.empty() ? nullptr : FindResourceW(nullptr, host.c_str(), L"FAVICON");
    HGLOBAL loaded = found == nullptr ? nullptr : LoadResource(nullptr, found);
    const void* data = loaded == nullptr ? nullptr : LockResource(loaded);
    return data == nullptr ? std::string{} : std::string(static_cast<const char*>(data), SizeofResource(nullptr, found));
}

std::filesystem::path IconFolder() {
    return std::filesystem::path(BookmarksFolder()) / L"favicons";
}

// A host makes a file's name only when it cannot be anything else ("[::1]:8080" cannot).
bool PlainHost(const std::wstring& host) {
    return !host.empty() && host.size() < 200 && host.front() != L'.' && std::ranges::all_of(host, [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'.' || c == L'-' || c == L'_';
    });
}

constexpr std::array kZooms{0.5, 0.67, 0.75, 0.8, 0.9, 1.0, 1.1, 1.25, 1.5, 1.75, 2.0, 2.5, 3.0};

// Drawings on a 24 by 24 grid, `size` pixels wide, in the middle of `box`.
struct Grid {
    float left, top, unit;
    Grid(const RECT& box, float size)
        : left((box.left + box.right) / 2.f - size / 2.f), top((box.top + box.bottom) / 2.f - size / 2.f), unit(size / 24.f) {}
    Gdiplus::PointF operator()(float x, float y) const { return {left + x * unit, top + y * unit}; }
};

void DrawLines(Gdiplus::Graphics& canvas, const Gdiplus::Pen& pen, const Grid& at,
               std::initializer_list<bar::Spot> points, bool closed = false) {
    std::vector<Gdiplus::PointF> line;
    for (const auto& [x, y] : points) {
        line.push_back(at(x, y));
    }
    if (closed) {
        canvas.DrawPolygon(&pen, line.data(), static_cast<INT>(line.size()));
    } else {
        canvas.DrawLines(&pen, line.data(), static_cast<INT>(line.size()));
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------- sizes and fonts

int BrowserView::Dip(int dip) const {
    const HWND dpiWindow = host_ != nullptr ? host_ : window_;
    const UINT dpi = dpiWindow != nullptr ? GetDpiForWindow(dpiWindow) : 96;
    return MulDiv(dip, static_cast<int>(dpi), 96);
}

float BrowserView::DipF(float dip) const {
    const HWND dpiWindow = host_ != nullptr ? host_ : window_;
    const UINT dpi = dpiWindow != nullptr ? GetDpiForWindow(dpiWindow) : 96;
    return dip * static_cast<float>(dpi) / 96.f;
}

int BrowserView::TopHeight() const {
    return Dip(48) + (MarksShown() ? Dip(28) : 0);  // the bookmarks row, while there is one
}

int BrowserView::BarHeight() const {
    return TopHeight() + static_cast<int>(downloads_.size()) * Dip(40) + (downloads_.empty() ? 0 : Dip(4));
}

RECT BrowserView::FieldRect(const RECT& client) const {
    const int top = Dip(8);  // the address row only: the bookmarks row hangs under it
    const int width = static_cast<int>(client.right);
    // Back and reload always; forward and home while the column is wide enough to leave the address its place.
    const int buttons = 2 + (width >= Dip(340) ? 1 : 0) + (width >= Dip(420) ? 1 : 0);
    const int left = Dip(8) + buttons * Dip(32) + Dip(6);
    return RECT{left, top, std::max(left + Dip(64), width - Dip(8) - Dip(32) - Dip(4)), top + Dip(32)};
}

RECT BrowserView::StripRect(const RECT& client) const {
    const int bottom = TopHeight();
    return RECT{0, bottom - std::max(2, Dip(2)), client.right, bottom};
}

void BrowserView::ApplyFont() {
    const auto make = [&](HFONT& font, int size, int weight) {
        if (font != nullptr) {
            DeleteObject(font);
        }
        font = CreateFontW(-Dip(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Geist");
    };
    make(font_, 13, FW_NORMAL);
    make(boldFont_, 13, FW_MEDIUM);
    make(chipFont_, 12, FW_NORMAL);
    make(monoFont_, 9, FW_SEMIBOLD);
    make(tileFont_, 16, FW_SEMIBOLD);
    if (edit_ != nullptr && font_ != nullptr) {
        SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    }
}

// ---------------------------------------------------------------------------------------------- bookmarks

void BrowserView::SetHooks(std::function<int(HMENU, POINT)> menu, std::function<void()> newTab) {
    menu_ = std::move(menu);
    newTab_ = std::move(newTab);
}

void BrowserView::SetTabHooks(std::function<void(int)> close, std::function<void(int)> step,
                              std::function<bool(const std::wstring&, const std::wstring&)> confirm) {
    closeTab_ = std::move(close);
    stepTab_ = std::move(step);
    confirm_ = std::move(confirm);
}

void BrowserView::LoadMarks() {
    if (marksLoaded_) {
        return;
    }
    marksLoaded_ = true;
    marks_ = LoadBookmarks();
    visits_ = LoadHistory();
}

void BrowserView::SaveMarks() {
    if (!SaveBookmarks(marks_)) {
        JournalWrite("браузер", L"Закладки не сохранились в " + BookmarksFolder() + L"\\bookmarks.json");
    }
    Changed();  // the row may have come or gone: the page moves with it
}

bool BrowserView::Marked(const std::wstring& source) const {
    if (source.empty()) {
        return false;
    }
    const std::wstring kept = BookmarkAddress(source);
    return std::ranges::any_of(
        marks_, [&](const Bookmark& mark) { return SameAddress(mark.url, source) || SameAddress(mark.url, kept); });
}

void BrowserView::ToggleStar() {
    const std::wstring source = ActiveSource();
    if (BookmarkHost(source).empty()) {
        return;
    }
    const std::wstring kept = BookmarkAddress(source);  // a sign-in page is good once: the site it leads to is kept
    const auto found = std::ranges::find_if(
        marks_, [&](const Bookmark& mark) { return SameAddress(mark.url, source) || SameAddress(mark.url, kept); });
    if (found != marks_.end()) {
        marks_.erase(found);
    } else {
        std::wstring title;
        if (ICoreWebView2* view = ActiveView(); view != nullptr && SameAddress(kept, source)) {
            wil::unique_cotaskmem_string text;
            if (SUCCEEDED(view->get_DocumentTitle(&text)) && text != nullptr) {
                title = text.get();
            }
        }
        marks_.push_back({BookmarkName(title, kept), kept});
        markScroll_ = INT_MAX / 2;  // the new one is at the row's end: it is brought into view
    }
    SaveMarks();
    FetchIcon(ActiveView());
}

void BrowserView::OpenUrl(const std::wstring& url, bool newTab) {
    if (url.empty()) {
        return;
    }
    const std::wstring address = url;  // what it came from may be laid out again under it
    if (newTab && newTab_) {
        newTab_();  // the new tab is on show now; its page comes up with this address
        focusBar_ = false;
    }
    Go(address);
}

void BrowserView::ScrollMarks(int pixels) {
    const int moved = std::clamp(markScroll_ + pixels, 0, markMax_);
    if (moved == markScroll_) {
        return;
    }
    markScroll_ = moved;
    LayoutBar();
    InvalidateBar();
}

// ---------------------------------------------------------------------------------------------- layout

bool BrowserView::StartShown() const {
    if (page_ == 0 && toolDrives_) {
        return false;
    }
    if (const auto live = live_.find(page_);
        live != live_.end() && (live->second.popup || (live->second.bare && !live->second.target.empty()))) {
        return false;
    }
    return PageAddress(page_).empty();
}

void BrowserView::LayoutBar() {
    chips_.clear();
    markView_ = {};
    markMax_ = 0;
    back_ = forward_ = reload_ = home_ = more_ = star_ = zoom_ = rest_ = {};
    if (host_ == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(host_, &client);
    const RECT field = FieldRect(client);
    int x = Dip(8);
    const auto button = [&](RECT& rect) {
        rect = RECT{x, field.top, x + Dip(32), field.bottom};
        x += Dip(32);
    };
    button(back_);
    if (client.right >= Dip(340)) {
        button(forward_);
    }
    button(reload_);
    if (client.right >= Dip(420)) {
        button(home_);
    }
    more_ = RECT{field.right + Dip(4), field.top, field.right + Dip(36), field.bottom};
    int inner = static_cast<int>(field.right) - Dip(6);
    if (!BookmarkHost(ActiveSource()).empty()) {  // only while a page is open
        star_ = RECT{inner - Dip(24), field.top + Dip(4), inner, field.bottom - Dip(4)};
        inner = static_cast<int>(star_.left) - Dip(2);
        if (std::abs(ZoomNow() - 1.0) > 0.005) {
            zoom_ = RECT{inner - Dip(44), star_.top, inner, star_.bottom};
        }
    }
    LayoutShelf();
    if (!MarksShown()) {
        return;
    }
    const HDC dc = GetDC(host_);
    if (dc == nullptr) {
        return;
    }
    const HGDIOBJ old = SelectObject(dc, chipFont_ != nullptr ? static_cast<HGDIOBJ>(chipFont_) : GetStockObject(DEFAULT_GUI_FONT));
    std::vector<int> widths;
    int total = 0;
    const int gap = Dip(2);
    for (const Bookmark& mark : marks_) {
        SIZE size{};
        GetTextExtentPoint32W(dc, mark.name.c_str(), static_cast<int>(mark.name.size()), &size);
        // Padding 6, the icon 16, 6 to the name, the name (at most 160), padding 8.
        const int width = Dip(6) + Dip(16) + Dip(6) + std::min(static_cast<int>(size.cx), Dip(160)) + Dip(8);
        widths.push_back(width);
        total += width + gap;
    }
    SelectObject(dc, old);
    ReleaseDC(host_, dc);
    const int first = Dip(10);
    const int top = Dip(46);
    const int bottom = top + Dip(24);
    int limit = static_cast<int>(client.right) - Dip(10);
    // Too many to fit: a button at the end lists the rest, the row scrolls under the wheel, and what sticks out at an
    // edge fades there.
    if (total - gap > limit - first) {
        rest_ = RECT{static_cast<int>(more_.left), top, static_cast<int>(more_.right), bottom};
        limit = static_cast<int>(rest_.left) - Dip(4);
    }
    markView_ = RECT{first, top, limit, bottom};
    markMax_ = std::max(0, total - gap - (limit - first));
    markScroll_ = std::clamp(markScroll_, 0, markMax_);
    x = first - markScroll_;
    for (size_t i = 0; i < marks_.size(); ++i) {
        if (x + widths[i] > first && x < limit) {
            chips_.push_back({RECT{x, top, x + widths[i], bottom}, i});
        }
        x += widths[i] + gap;
    }
}

void BrowserView::LayoutStart() {
    tiles_.clear();
    recent_.clear();
    recentTitle_ = {};
    startMax_ = 0;
    if (host_ == nullptr || !StartShown() || !State().failure.empty()) {
        startScroll_ = 0;
        return;
    }
    RECT client{};
    GetClientRect(host_, &client);
    const int width = static_cast<int>(client.right);
    const int room = static_cast<int>(client.bottom) - BarHeight();
    const int content = std::min(width - Dip(32), Dip(660));
    const int cell = Dip(88);
    const int cellHeight = Dip(84);
    const int gap = Dip(6);
    if (content < cell || room <= 0) {
        return;
    }
    const int columns = std::max(1, std::min((content + gap) / (cell + gap), static_cast<int>(marks_.size())));
    const int lines = (static_cast<int>(marks_.size()) + columns - 1) / columns;
    std::vector<size_t> recent;  // not what stands above as a bookmark already
    for (size_t i = 0; i < visits_.size() && recent.size() < kRecentShown; ++i) {
        if (std::ranges::none_of(marks_, [&](const Bookmark& mark) { return SameAddress(mark.url, visits_[i].url); })) {
            recent.push_back(i);
        }
    }
    const int row = Dip(36);
    const int total = Dip(20) + lines * (cellHeight + gap) +
                      (recent.empty() ? 0 : Dip(18) + Dip(28) + static_cast<int>(recent.size()) * row) + Dip(20);
    startMax_ = std::max(0, total - room);
    startScroll_ = std::clamp(startScroll_, 0, startMax_);
    int y = BarHeight() + Dip(20) - startScroll_;
    const int used = columns * cell + (columns - 1) * gap;
    const int left = (width - used) / 2;
    for (size_t i = 0; i < marks_.size(); ++i) {
        const int column = static_cast<int>(i) % columns;
        const int line = static_cast<int>(i) / columns;
        const int x = left + column * (cell + gap);
        const int top = y + line * (cellHeight + gap);
        tiles_.push_back({RECT{x, top, x + cell, top + cellHeight}, {}, i});
    }
    y += lines * (cellHeight + gap);
    if (recent.empty()) {
        return;
    }
    const int rowLeft = (width - content) / 2;
    y += Dip(18);
    recentTitle_ = RECT{rowLeft + Dip(10), y, rowLeft + content, y + Dip(28)};
    y += Dip(28);
    for (const size_t index : recent) {
        const RECT rect{rowLeft, y, rowLeft + content, y + row};
        recent_.push_back({rect, RECT{rect.right - Dip(34), y + Dip(4), rect.right - Dip(6), y + row - Dip(4)}, index});
        y += row;
    }
}

void BrowserView::Changed() {
    if (host_ == nullptr) {
        return;
    }
    LayoutPage();
    hot_ = {};
    UpdateTip();
    InvalidateRect(host_, nullptr, FALSE);
}

// ---------------------------------------------------------------------------------------------- the pointer and the keys

BrowserView::Hit BrowserView::HitAt(POINT point) const {
    const auto in = [&](const RECT& rect) { return PtInRect(&rect, point) != FALSE; };
    for (const auto& [rect, part] : {std::pair{back_, Part::Back}, std::pair{forward_, Part::Forward},
                                     std::pair{reload_, Part::Reload}, std::pair{home_, Part::Home},
                                     std::pair{more_, Part::More}, std::pair{star_, Part::Star},
                                     std::pair{zoom_, Part::Zoom}, std::pair{rest_, Part::Rest}}) {
        if (in(rect)) {
            return {part};
        }
    }
    RECT client{};
    GetClientRect(host_, &client);
    if (in(FieldRect(client))) {
        return {Part::Field};
    }
    for (const Chip& chip : chips_) {
        if (in(chip.rect) && in(markView_)) {  // not the cut-off part
            return {Part::Mark, chip.index};
        }
    }
    for (const ShelfButton& button : shelf_) {
        if (in(button.rect)) {
            return button.hit;
        }
    }
    if (point.y < BarHeight()) {
        return {};
    }
    for (const Cell& tile : tiles_) {
        if (in(tile.rect)) {
            return {Part::Tile, tile.index};
        }
    }
    for (const Cell& visit : recent_) {
        if (in(visit.rect)) {
            return {in(visit.aside) ? Part::VisitRemove : Part::Visit, visit.index};
        }
    }
    return {};
}

RECT BrowserView::RectOf(Hit hit) const {
    const auto cell = [&](const std::vector<Cell>& cells) {
        const auto found = std::ranges::find(cells, hit.index, &Cell::index);
        return found == cells.end() ? RECT{} : hit.part == Part::VisitRemove ? found->aside : found->rect;
    };
    switch (hit.part) {
    case Part::Back:
        return back_;
    case Part::Forward:
        return forward_;
    case Part::Reload:
        return reload_;
    case Part::Home:
        return home_;
    case Part::Zoom:
        return zoom_;
    case Part::Star:
        return star_;
    case Part::More:
        return more_;
    case Part::Rest:
        return rest_;
    case Part::Field: {
        RECT client{};
        GetClientRect(host_, &client);
        return FieldRect(client);
    }
    case Part::Mark: {
        const auto found = std::ranges::find(chips_, hit.index, &Chip::index);
        return found == chips_.end() ? RECT{} : found->rect;
    }
    case Part::Tile:
        return cell(tiles_);
    case Part::Visit:
    case Part::VisitRemove:
        return cell(recent_);
    default: {
        const auto found = std::ranges::find(shelf_, hit, &ShelfButton::hit);
        return found == shelf_.end() ? RECT{} : found->rect;
    }
    }
}

void BrowserView::SetHot(Hit hot) {
    if (hot.part != Part::None && !tracking_ && host_ != nullptr) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, host_, 0};
        tracking_ = TrackMouseEvent(&track) != FALSE;
    }
    if (hot == hot_) {
        return;
    }
    const auto onPage = [](Part part) { return part == Part::Tile || part == Part::Visit || part == Part::VisitRemove; };
    const bool page = onPage(hot.part) || onPage(hot_.part);
    hot_ = hot;
    UpdateTip();
    if (page) {
        InvalidateRect(host_, nullptr, FALSE);
    } else {
        InvalidateBar();
    }
}

void BrowserView::InvalidateBar() {
    if (host_ == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(host_, &client);
    const RECT bar{0, 0, client.right, BarHeight()};
    InvalidateRect(host_, &bar, FALSE);
}

void BrowserView::OnPress(POINT point, bool middle) {
    EndRename(true);
    pressed_ = HitAt(point);
    pressAt_ = point;
    dragging_ = dragged_ = false;
    if (pressed_.part == Part::Field) {
        pressed_ = {};
        if (!middle) {
            EnterAddress();
        }
        return;
    }
    if (pressed_.part != Part::None) {
        SetCapture(host_);
    }
}

void BrowserView::OnMove(POINT point, bool held) {
    if (held && (pressed_.part == Part::Mark || pressed_.part == Part::Tile)) {
        if (!dragging_ && std::max(std::abs(point.x - pressAt_.x), std::abs(point.y - pressAt_.y)) > Dip(6)) {
            dragging_ = true;
            tipText_.clear();
            if (tip_ != nullptr) {
                SendMessageW(tip_, TTM_POP, 0, 0);
            }
        }
        if (dragging_) {
            DragMark(point);
            return;
        }
    }
    SetHot(HitAt(point));
}

// The bookmark under the pointer's press goes where the pointer is, the others make way.
void BrowserView::DragMark(POINT point) {
    size_t to = pressed_.index;
    if (pressed_.part == Part::Tile) {
        for (const Cell& tile : tiles_) {
            if (PtInRect(&tile.rect, point)) {
                to = tile.index;
            }
        }
    } else {
        if (point.x < markView_.left + Dip(16)) {
            ScrollMarks(-Dip(12));
        } else if (point.x > markView_.right - Dip(16)) {
            ScrollMarks(Dip(12));
        }
        for (const Chip& chip : chips_) {
            const LONG middle = (chip.rect.left + chip.rect.right) / 2;
            // Past the neighbour's middle: two of different widths do not change places back and forth.
            if ((chip.index > pressed_.index && point.x > middle) ||
                (chip.index < pressed_.index && point.x < middle && to >= pressed_.index)) {
                to = chip.index;
            }
        }
    }
    if (to != pressed_.index && to < marks_.size()) {
        const auto at = [&](size_t i) { return marks_.begin() + static_cast<std::ptrdiff_t>(i); };
        if (to > pressed_.index) {
            std::rotate(at(pressed_.index), at(pressed_.index + 1), at(to + 1));
        } else {
            std::rotate(at(to), at(pressed_.index), at(pressed_.index + 1));
        }
        pressed_.index = to;
        dragged_ = true;
        LayoutBar();
        LayoutStart();
    }
    hot_ = pressed_;
    InvalidateRect(host_, nullptr, FALSE);
}

void BrowserView::OnRelease(POINT point, bool middle) {
    const Hit pressed = std::exchange(pressed_, {});
    const bool dragged = std::exchange(dragged_, false);
    const bool dragging = std::exchange(dragging_, false);
    if (GetCapture() == host_) {
        ReleaseCapture();
    }
    if (dragging) {
        if (dragged) {
            SaveMarks();
        }
        SetHot(HitAt(point));
        return;
    }
    const Hit hit = HitAt(point);
    if (hit.part == Part::None || hit != pressed) {
        return;
    }
    const bool newTab = middle || (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (hit.part) {
    case Part::Mark:
    case Part::Tile:
        if (hit.index < marks_.size()) {
            OpenUrl(marks_[hit.index].url, newTab);
        }
        break;
    case Part::Visit:
        if (hit.index < visits_.size()) {
            OpenUrl(visits_[hit.index].url, newTab);
        }
        break;
    case Part::VisitRemove:
        if (!middle && hit.index < visits_.size()) {
            visits_.erase(visits_.begin() + static_cast<std::ptrdiff_t>(hit.index));
            HistoryChanged();
            Changed();
        }
        break;
    case Part::ShelfYes:
    case Part::ShelfNo:
    case Part::ShelfOpen:
    case Part::ShelfFolder:
    case Part::ShelfClose:
        if (!middle) {
            ShelfAct(hit);
        }
        break;
    default:
        if (!middle) {
            Act(hit.part);
        }
        break;
    }
}

void BrowserView::OnWheel(POINT point, int delta, bool sideways) {
    if (point.y >= BarHeight()) {
        const int moved = std::clamp(startScroll_ - MulDiv(delta, Dip(90), WHEEL_DELTA), 0, startMax_);
        if (moved != startScroll_ && StartShown()) {
            startScroll_ = moved;
            LayoutStart();
            hot_ = {};
            SetHot(HitAt(point));
            InvalidateRect(host_, nullptr, FALSE);
        }
        return;
    }
    if (markMax_ > 0) {  // the bookmarks row scrolls sideways, the wheel up goes back
        const int step = MulDiv(delta, Dip(80), WHEEL_DELTA);
        ScrollMarks(sideways ? step : -step);
        SetHot(HitAt(point));
    }
}

// The bar or the start page has the keys: the browser's own ones work, and letters go into the address.
bool BrowserView::OnHostKey(UINT message, WPARAM key) {
    if (message == WM_CHAR) {
        if (key < 0x20 || key == 0x7f || edit_ == nullptr || !StartShown()) {
            return false;
        }
        EnterAddress();
        SendMessageW(edit_, WM_CHAR, key, 1);
        return true;
    }
    const auto down = [](int code) { return (GetKeyState(code) & 0x8000) != 0; };
    return Shortcut(static_cast<UINT>(key), down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU), false);
}

bool BrowserView::Shortcut(UINT key, bool control, bool shift, bool alt, bool fromPage) {
    std::function<void()> act;
    // The tabs give the keys to the window: the next of these would go past the browser.
    const auto follow = [this] {
        if (host_ != nullptr && IsWindowVisible(host_)) {
            SetFocus(host_);
            FocusPage();
        }
    };
    if (control && !alt) {
        switch (key) {
        case 'L':
            act = [this] { EnterAddress(); };
            break;
        case 'T':
            act = [this, shift] {
                if (shift) {
                    Reopen();
                } else if (newTab_) {
                    newTab_();
                }
            };
            break;
        case 'W':
        case VK_F4:
            act = [this, follow, slot = page_] {
                if (closeTab_) {
                    closeTab_(slot);
                    follow();
                }
            };
            break;
        case VK_TAB:
            act = [this, follow, shift] {
                if (stepTab_) {
                    stepTab_(shift ? -1 : 1);
                    follow();
                }
            };
            break;
        case 'D':
            act = [this] { ToggleStar(); };
            break;
        default:
            break;
        }
    } else if (alt && !control && key == 'D') {
        act = [this] { EnterAddress(); };
    } else if (alt && !control && key == VK_HOME) {
        act = [this] { GoHome(); };
    }
    if (!act && !fromPage) {  // the engine has these itself while the page has the keys
        if (control && !alt) {
            switch (key) {
            case 'R':
                act = [this] { Act(Part::Reload); };
                break;
            case 'F':
                act = [this] { FindOnPage(); };
                break;
            case VK_OEM_PLUS:
            case VK_ADD:
                act = [this] { Zoom(1); };
                break;
            case VK_OEM_MINUS:
            case VK_SUBTRACT:
                act = [this] { Zoom(-1); };
                break;
            case '0':
            case VK_NUMPAD0:
                act = [this] { Zoom(0); };
                break;
            default:
                break;
            }
        } else if (alt && !control && (key == VK_LEFT || key == VK_RIGHT)) {
            act = [this, key] { Act(key == VK_LEFT ? Part::Back : Part::Forward); };
        } else if (!alt && !control && key == VK_F5) {
            act = [this] { Act(Part::Reload); };
        }
    }
    // Posted: a page may not be closed or given the keys inside its own event.
    return act && Post(std::move(act));
}

void BrowserView::Act(Part part) {
    ICoreWebView2* view = ActiveView();
    switch (part) {
    case Part::Back:
    case Part::Forward: {
        BOOL can = FALSE;
        if (view == nullptr) {
            return;
        }
        if (part == Part::Back ? SUCCEEDED(view->get_CanGoBack(&can)) && can : SUCCEEDED(view->get_CanGoForward(&can)) && can) {
            LeaveAddress();
            focusPage_ = true;
            part == Part::Back ? view->GoBack() : view->GoForward();
        }
        return;
    }
    case Part::Reload:
        if (view == nullptr) {
            return;
        }
        if (live_[page_].loading) {
            view->Stop();
        } else if (!ActiveSource().empty()) {
            LeaveAddress();
            view->Reload();
            FocusPage();
        }
        return;
    case Part::Home:
        GoHome();
        return;
    case Part::Zoom:
        Zoom(0);
        return;
    case Part::Star:
        ToggleStar();
        return;
    case Part::More:
        MoreMenu();
        return;
    case Part::Rest:
        RestMenu();
        return;
    default:
        return;
    }
}

void BrowserView::GoHome() {
    if (page_ == 0) {
        toolDrives_ = false;
    }
    LeaveAddress();
    Pending().clear();
    live_[page_].target.clear();
    startScroll_ = 0;
    if (ICoreWebView2* view = ActiveView(); view != nullptr && !ActiveSource().empty()) {
        view->Navigate(L"about:blank");
    }
    if (host_ != nullptr) {
        SetFocus(host_);  // letters go into the address from here
    }
    Changed();
}

void BrowserView::Reopen() {
    if (closed_.empty() || !newTab_) {
        return;
    }
    const std::wstring url = closed_.back();
    closed_.pop_back();
    OpenUrl(url, true);
}

double BrowserView::ZoomNow() const {
    double zoom = 1.0;
    if (ICoreWebView2Controller* controller = ActiveController()) {
        controller->get_ZoomFactor(&zoom);
    }
    return zoom;
}

void BrowserView::Zoom(int step) {
    ICoreWebView2Controller* controller = ActiveController();
    if (controller == nullptr || StartShown()) {
        return;
    }
    double zoom = 1.0;
    if (step != 0) {
        const double now = ZoomNow();
        zoom = now;
        if (step > 0) {
            const auto next = std::ranges::find_if(kZooms, [&](double z) { return z > now + 0.005; });
            zoom = next == kZooms.end() ? now : *next;
        } else {
            for (const double z : kZooms) {
                if (z < now - 0.005) {
                    zoom = z;
                }
            }
        }
    }
    controller->put_ZoomFactor(zoom);
    LayoutPage();
    InvalidateBar();
}

// The engine's own search strip over the page (the one Ctrl+F brings there).
void BrowserView::FindOnPage() {
    ICoreWebView2* view = ActiveView();
    ICoreWebView2Controller* controller = ActiveController();
    if (view == nullptr || controller == nullptr || StartShown()) {
        return;
    }
    controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    wil::com_ptr<ICoreWebView2_28> finds;
    wil::com_ptr<ICoreWebView2Environment> environment;
    wil::com_ptr<ICoreWebView2Environment15> makes;
    wil::com_ptr<ICoreWebView2FindOptions> options;
    wil::com_ptr<ICoreWebView2Find> find;
    if (FAILED(view->QueryInterface(IID_PPV_ARGS(finds.put()))) || FAILED(finds->get_Environment(environment.put())) ||
        FAILED(environment->QueryInterface(IID_PPV_ARGS(makes.put()))) ||
        FAILED(makes->CreateFindOptions(options.put())) || FAILED(finds->get_Find(find.put()))) {
        ShelfNote(L"Поиск по странице: нажмите на страницу, затем Ctrl+F.");  // an older engine
        return;
    }
    options->put_ShouldHighlightAllMatches(TRUE);
    find->Start(options.get(), Microsoft::WRL::Callback<ICoreWebView2FindStartCompletedHandler>([](HRESULT) {
                                   return S_OK;
                               }).Get());
}

void BrowserView::CopyAddress() {
    const std::wstring url = ShownUrl();
    if (url.empty() || !OpenClipboard(host_)) {
        return;
    }
    EmptyClipboard();
    const size_t bytes = (url.size() + 1) * sizeof(wchar_t);
    if (const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes); memory != nullptr) {
        if (void* to = GlobalLock(memory); to != nullptr) {
            memcpy(to, url.c_str(), bytes);
            GlobalUnlock(memory);
            if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
                GlobalFree(memory);
            }
        } else {
            GlobalFree(memory);
        }
    }
    CloseClipboard();
}

// ---------------------------------------------------------------------------------------------- menus

void BrowserView::OnMenu(POINT point) {
    if (!menu_ || host_ == nullptr) {
        return;
    }
    EndRename(true);
    const Hit hit = HitAt(point);
    POINT at = point;
    ClientToScreen(host_, &at);
    if (hit.part == Part::Mark || hit.part == Part::Tile) {
        RECT box = RectOf(hit);
        if (hit.part == Part::Mark) {
            box.left += Dip(26);
            box.right = std::max(box.right, box.left + Dip(110));
        } else {
            box.top += Dip(56);
            box.bottom = box.top + Dip(22);
        }
        MarkMenu(hit.index, at, box);
        return;
    }
    if (hit.part == Part::Visit || hit.part == Part::VisitRemove) {
        VisitMenu(hit.index, at);
        return;
    }
    if (hit.part != Part::None && hit.part != Part::Field) {
        return;
    }
    constexpr UINT kCopy = 1, kPaste = 2, kRestore = 3;
    wil::unique_hmenu menu(CreatePopupMenu());
    if (hit.part == Part::Field) {
        AppendMenuW(menu.get(), MF_STRING | (ShownUrl().empty() ? MF_GRAYED : 0), kCopy, L"Скопировать адрес");
        AppendMenuW(menu.get(), MF_STRING | (IsClipboardFormatAvailable(CF_UNICODETEXT) ? 0 : MF_GRAYED), kPaste,
                    L"Вставить и перейти");
    } else if (std::vector<Bookmark> probe = marks_; RestoreDefaultBookmarks(probe) > 0) {
        AppendMenuW(menu.get(), MF_STRING, kRestore, L"Вернуть начальные закладки");
    } else {
        return;
    }
    switch (menu_(menu.get(), at)) {
    case kCopy:
        CopyAddress();
        break;
    case kPaste:
        EnterAddress();
        SendMessageW(edit_, EM_SETSEL, 0, -1);
        SendMessageW(edit_, WM_PASTE, 0, 0);
        SubmitAddress();
        break;
    case kRestore:
        RestoreDefaultBookmarks(marks_);
        SaveMarks();
        break;
    default:
        break;
    }
}

void BrowserView::MarkMenu(size_t index, POINT screen, RECT nameBox) {
    if (index >= marks_.size()) {
        return;
    }
    constexpr UINT kOpen = 1, kNewTab = 2, kLeft = 3, kRight = 4, kRemove = 5, kRestore = 6, kRename = 7;
    wil::unique_hmenu menu(CreatePopupMenu());
    AppendMenuW(menu.get(), MF_STRING, kOpen, L"Открыть");
    if (newTab_) {
        AppendMenuW(menu.get(), MF_STRING, kNewTab, L"Открыть в новой вкладке\tСр. кнопка");
    }
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kRename, L"Переименовать");
    AppendMenuW(menu.get(), MF_STRING | (index == 0 ? MF_GRAYED : 0), kLeft, L"Левее");
    AppendMenuW(menu.get(), MF_STRING | (index + 1 >= marks_.size() ? MF_GRAYED : 0), kRight, L"Правее");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kRemove, L"Удалить");
    if (std::vector<Bookmark> probe = marks_; RestoreDefaultBookmarks(probe) > 0) {
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu.get(), MF_STRING, kRestore, L"Вернуть начальные закладки");
    }
    const int chosen = menu_(menu.get(), screen);
    if (index >= marks_.size()) {  // the menu is modal, the list is not
        return;
    }
    switch (chosen) {
    case kOpen:
        OpenUrl(marks_[index].url, false);
        break;
    case kNewTab:
        OpenUrl(marks_[index].url, true);
        break;
    case kRename:
        BeginRename(index, nameBox);
        break;
    case kLeft:
        if (index > 0) {
            std::swap(marks_[index], marks_[index - 1]);
            SaveMarks();
        }
        break;
    case kRight:
        if (index + 1 < marks_.size()) {
            std::swap(marks_[index], marks_[index + 1]);
            SaveMarks();
        }
        break;
    case kRemove:
        marks_.erase(marks_.begin() + static_cast<std::ptrdiff_t>(index));
        SaveMarks();
        break;
    case kRestore:
        RestoreDefaultBookmarks(marks_);
        SaveMarks();
        break;
    default:
        break;
    }
}

void BrowserView::VisitMenu(size_t index, POINT screen) {
    if (index >= visits_.size()) {
        return;
    }
    const Visit visit = visits_[index];
    constexpr UINT kOpen = 1, kNewTab = 2, kKeep = 3, kRemove = 4;
    wil::unique_hmenu menu(CreatePopupMenu());
    AppendMenuW(menu.get(), MF_STRING, kOpen, L"Открыть");
    AppendMenuW(menu.get(), MF_STRING, kNewTab, L"Открыть в новой вкладке\tСр. кнопка");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kKeep, L"В закладки");
    AppendMenuW(menu.get(), MF_STRING, kRemove, L"Убрать из недавних");
    switch (menu_(menu.get(), screen)) {
    case kOpen:
        OpenUrl(visit.url, false);
        break;
    case kNewTab:
        OpenUrl(visit.url, true);
        break;
    case kKeep:
        marks_.push_back({BookmarkName(visit.title, visit.url), visit.url});
        SaveMarks();
        break;
    case kRemove:
        std::erase_if(visits_, [&](const Visit& other) { return other.url == visit.url; });
        HistoryChanged();
        Changed();
        break;
    default:
        break;
    }
}

// The bookmarks the row has no room for.
void BrowserView::RestMenu() {
    if (!menu_ || host_ == nullptr) {
        return;
    }
    wil::unique_hmenu menu(CreatePopupMenu());
    std::vector<std::wstring> urls;
    for (size_t i = 0; i < marks_.size(); ++i) {
        const auto chip = std::ranges::find(chips_, i, &Chip::index);
        if (chip != chips_.end() && chip->rect.left >= markView_.left && chip->rect.right <= markView_.right) {
            continue;
        }
        urls.push_back(marks_[i].url);
        const std::wstring& name = marks_[i].name;
        AppendMenuW(menu.get(), MF_STRING, static_cast<UINT_PTR>(urls.size()),
                    (name.size() > 48 ? name.substr(0, 47) + L"…" : name).c_str());
    }
    POINT at{rest_.left, rest_.bottom + Dip(4)};
    ClientToScreen(host_, &at);
    if (const int chosen = menu_(menu.get(), at); chosen > 0 && static_cast<size_t>(chosen) <= urls.size()) {
        OpenUrl(urls[static_cast<size_t>(chosen) - 1], (GetKeyState(VK_CONTROL) & 0x8000) != 0);
    }
}

void BrowserView::MoreMenu() {
    if (!menu_ || host_ == nullptr) {
        return;
    }
    constexpr UINT kNew = 1, kReopen = 2, kHome = 3, kFind = 4, kLarger = 5, kSmaller = 6, kPlain = 7, kCopy = 8,
                   kOutside = 9, kDownloads = 10, kForget = 11, kErase = 12;
    const std::wstring source = ActiveSource();
    const UINT onPage = source.empty() ? MF_GRAYED : 0u;
    const int percent = static_cast<int>(std::lround(ZoomNow() * 100));
    wil::unique_hmenu menu(CreatePopupMenu());
    AppendMenuW(menu.get(), MF_STRING, kNew, L"Новая вкладка\tCtrl+T");
    AppendMenuW(menu.get(), MF_STRING | (closed_.empty() ? MF_GRAYED : 0), kReopen, L"Вернуть закрытую вкладку\tCtrl+Shift+T");
    AppendMenuW(menu.get(), MF_STRING | (StartShown() ? MF_GRAYED : 0), kHome, L"Начальная страница\tAlt+Home");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING | onPage, kFind, L"Найти на странице\tCtrl+F");
    AppendMenuW(menu.get(), MF_STRING | onPage, kLarger, L"Крупнее\tCtrl++");
    AppendMenuW(menu.get(), MF_STRING | onPage, kSmaller, L"Мельче\tCtrl+−");
    AppendMenuW(menu.get(), MF_STRING | (source.empty() || percent == 100 ? MF_GRAYED : 0), kPlain,
                percent == 100 || source.empty() ? L"Обычный размер\tCtrl+0"
                                                 : std::format(L"Обычный размер (сейчас {} %)\tCtrl+0", percent).c_str());
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING | onPage, kCopy, L"Скопировать адрес");
    AppendMenuW(menu.get(), MF_STRING | onPage, kOutside, L"Открыть в системном браузере");
    AppendMenuW(menu.get(), MF_STRING, kDownloads, L"Папка загрузок");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING | (visits_.empty() ? MF_GRAYED : 0), kForget, L"Очистить историю");
    AppendMenuW(menu.get(), MF_STRING | (environment_ || view_ ? 0 : MF_GRAYED), kErase, L"Выйти со всех сайтов…");
    POINT at{more_.left, more_.bottom + Dip(4)};
    ClientToScreen(host_, &at);
    switch (menu_(menu.get(), at)) {
    case kNew:
        if (newTab_) {
            newTab_();
        }
        break;
    case kReopen:
        Reopen();
        break;
    case kHome:
        GoHome();
        break;
    case kFind:
        FindOnPage();
        break;
    case kLarger:
        Zoom(1);
        break;
    case kSmaller:
        Zoom(-1);
        break;
    case kPlain:
        Zoom(0);
        break;
    case kCopy:
        CopyAddress();
        break;
    case kOutside:
        if (source.starts_with(L"https://") || source.starts_with(L"http://")) {
            ShellExecuteW(window_, L"open", source.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        break;
    case kDownloads: {
        wil::unique_cotaskmem_string folder;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &folder))) {
            ShellExecuteW(window_, L"open", folder.get(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        break;
    }
    case kForget:
        visits_.clear();
        HistoryChanged();
        Changed();
        break;
    case kErase:
        ClearEverything();
        break;
    default:
        break;
    }
}

// Everything the sites have left here goes, on both profiles: for a computer that is not one's own.
void BrowserView::ClearEverything() {
    if (!confirm_ || !confirm_(L"Выйти со всех сайтов?",
                               L"Сотрутся входы, куки, кэш и история этого браузера, открытые страницы закроются. Закладки и вход "
                               L"в сам клиент останутся.")) {
        return;
    }
    // The pages go first: one left open would write its cookies and its visit again.
    LeaveAddress();
    toolDrives_ = false;
    pending_.clear();
    if (view_ && !PageAddress(0).empty()) {
        view_->Navigate(L"about:blank");
    }
    for (size_t i = 0; i < extras_.size(); ++i) {
        extras_[i].pending.clear();
        if (extras_[i].view) {
            live_[static_cast<int>(i) + 1].target.clear();
            extras_[i].view->Navigate(L"about:blank");
        }
    }
    live_[0].target.clear();
    visits_.clear();
    closed_.clear();
    HistoryChanged();
    Changed();
    const auto clear = [this](ICoreWebView2* view, std::function<void(HRESULT)> then) {
        wil::com_ptr<ICoreWebView2_13> holder;
        wil::com_ptr<ICoreWebView2Profile> profile;
        wil::com_ptr<ICoreWebView2Profile2> cleared;
        HRESULT result = view->QueryInterface(IID_PPV_ARGS(holder.put()));
        if (SUCCEEDED(result)) {
            result = holder->get_Profile(profile.put());
        }
        if (SUCCEEDED(result)) {
            result = profile->QueryInterface(IID_PPV_ARGS(cleared.put()));
        }
        if (SUCCEEDED(result)) {
            result = cleared->ClearBrowsingDataAll(
                Microsoft::WRL::Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([this, then](HRESULT done) {
                    Post([then, done] { then(done); });
                    return S_OK;
                }).Get());
        }
        if (FAILED(result)) {
            then(result);
        }
    };
    const auto report = [this](HRESULT result) {
        if (FAILED(result)) {
            const std::wstring text = std::format(L"Данные сайтов не стёрлись (0x{:08X})", static_cast<unsigned>(result));
            JournalWrite("браузер", text);
            ShelfNote(text);
        } else {
            ShelfNote(L"Готово: входы, куки, кэш и история стёрты.");
        }
    };
    if (view_) {
        clear(view_.get(), [report](HRESULT result) {
            if (FAILED(result)) {
                report(result);
            }
        });
    }
    for (size_t i = 0; i < extras_.size(); ++i) {
        if (extras_[i].view && live_[static_cast<int>(i) + 1].personal) {
            clear(extras_[i].view.get(), report);
            return;
        }
    }
    if (!environment_) {
        report(E_NOT_VALID_STATE);
        return;
    }
    // No page of the person's is open: one is made for this alone, never shown.
    environment_->CreateCoreWebView2Controller(
        host_, Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                   [this, clear, report](HRESULT created, ICoreWebView2Controller* made) -> HRESULT {
                       wil::com_ptr<ICoreWebView2Controller> controller(made);
                       wil::com_ptr<ICoreWebView2> view;
                       if (controller) {
                           controller->put_IsVisible(FALSE);
                           controller->get_CoreWebView2(view.put());
                       }
                       if (shutdown_ || FAILED(created) || !view) {
                           if (controller) {
                               controller->Close();
                           }
                           if (!shutdown_) {
                               report(FAILED(created) ? created : E_FAIL);
                           }
                           return S_OK;
                       }
                       clear(view.get(), [controller, report](HRESULT result) {
                           controller->Close();
                           report(result);
                       });
                       return S_OK;
                   })
                   .Get());
}

// ---------------------------------------------------------------------------------------------- a bookmark's name

void BrowserView::BeginRename(size_t index, RECT box) {
    EndRename(true);
    if (index >= marks_.size() || host_ == nullptr) {
        return;
    }
    renameIndex_ = index;
    RECT client{};
    GetClientRect(host_, &client);
    box.right = std::min(box.right, client.right - Dip(4));
    rename_ = CreateWindowExW(0, L"EDIT", marks_[index].name.c_str(), WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, box.left,
                              box.top + Dip(3), box.right - box.left, box.bottom - box.top - Dip(6), host_,
                              reinterpret_cast<HMENU>(2), GetModuleHandleW(nullptr), nullptr);
    if (rename_ == nullptr) {
        return;
    }
    SetWindowTheme(rename_, L"", L"");
    SendMessageW(rename_, WM_SETFONT, reinterpret_cast<WPARAM>(chipFont_), TRUE);
    SendMessageW(rename_, EM_SETLIMITTEXT, 80, 0);
    SetWindowSubclass(rename_, RenameProc, 2, reinterpret_cast<DWORD_PTR>(this));
    SetFocus(rename_);
    SendMessageW(rename_, EM_SETSEL, 0, -1);
}

void BrowserView::EndRename(bool keep) {
    if (rename_ == nullptr) {
        return;
    }
    const HWND edit = std::exchange(rename_, nullptr);  // first: destroying it takes the focus away, which ends here too
    wchar_t text[128]{};
    GetWindowTextW(edit, text, 128);
    const bool focused = GetFocus() == edit;
    RemoveWindowSubclass(edit, RenameProc, 2);
    DestroyWindow(edit);
    if (focused && host_ != nullptr) {
        SetFocus(host_);
    }
    std::wstring name = text;
    name.erase(0, std::min(name.find_first_not_of(L" \t"), name.size()));
    name.erase(name.find_last_not_of(L" \t") + 1);
    if (keep && !name.empty() && renameIndex_ < marks_.size() && marks_[renameIndex_].name != name) {
        marks_[renameIndex_].name = name;
        SaveMarks();
    }
}

LRESULT CALLBACK BrowserView::RenameProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR self) {
    auto* view = reinterpret_cast<BrowserView*>(self);
    if (message == WM_KEYDOWN && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
        view->Post([view, keep = wParam == VK_RETURN] { view->EndRename(keep); });
        return 0;
    }
    if (message == WM_CHAR && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
        return 0;  // no beep
    }
    if (message == WM_KILLFOCUS) {
        view->Post([view] { view->EndRename(true); });
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------------------------- hints

std::wstring BrowserView::TipFor(Hit hit) const {
    switch (hit.part) {
    case Part::Back:
        return L"Назад (Alt+←)";
    case Part::Forward:
        return L"Вперёд (Alt+→)";
    case Part::Reload: {
        const auto live = live_.find(page_);
        return live != live_.end() && live->second.loading ? L"Остановить" : L"Обновить (F5)";
    }
    case Part::Home:
        return L"Начальная страница (Alt+Home)";
    case Part::Zoom:
        return L"Вернуть обычный размер";
    case Part::Star:
        return Marked(ActiveSource()) ? L"Убрать из закладок (Ctrl+D)" : L"В закладки (Ctrl+D)";
    case Part::More:
        return L"Ещё";
    case Part::Rest:
        return L"Остальные закладки";
    case Part::Mark:
    case Part::Tile:
        return hit.index < marks_.size() ? marks_[hit.index].name + L"\n" + marks_[hit.index].url.substr(0, 120) : L"";
    case Part::Visit:
        return hit.index < visits_.size() ? visits_[hit.index].url.substr(0, 160) : L"";
    case Part::VisitRemove:
        return L"Убрать из недавних";
    default:
        return {};
    }
}

void BrowserView::UpdateTip() {
    if (host_ == nullptr) {
        return;
    }
    if (tip_ == nullptr) {
        const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_WIN95_CLASSES};
        InitCommonControlsEx(&controls);
        tip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, host_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (tip_ == nullptr) {
            return;
        }
        SetWindowTheme(tip_, L"DarkMode_Explorer", nullptr);
        SendMessageW(tip_, TTM_SETMAXTIPWIDTH, 0, Dip(420));
        TTTOOLINFOW tool{sizeof(tool)};
        tool.uFlags = TTF_SUBCLASS;
        tool.hwnd = host_;
        tool.uId = 1;
        tool.lpszText = const_cast<wchar_t*>(L"");
        SendMessageW(tip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
    SendMessageW(tip_, TTM_POP, 0, 0);
    tipText_ = dragging_ ? std::wstring() : TipFor(hot_);
    TTTOOLINFOW tool{sizeof(tool)};
    tool.hwnd = host_;
    tool.uId = 1;
    tool.rect = tipText_.empty() ? RECT{} : RectOf(hot_);
    tool.lpszText = tipText_.data();
    SendMessageW(tip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&tool));
    SendMessageW(tip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
}

// ---------------------------------------------------------------------------------------------- painting

void BrowserView::PaintHost(HDC dc, const RECT& client, const RECT& dirty) {
    const int bar = BarHeight();
    const RECT strip = StripRect(client);
    if (dirty.top >= strip.top && dirty.bottom <= strip.bottom) {  // a step of the loading line, many times a second
        PaintStrip(dc, client);
        return;
    }
    if (dirty.top < bar && client.right > 0) {
        const Aside aside(dc, client.right, bar, ground_);
        if (const HDC to = aside.Dc(); to != nullptr) {
            PaintChrome(to, client);
            PaintMarks(to);
            PaintStrip(to, client);
            PaintShelf(to, client);
            aside.Put();
        }
    }
    if (dirty.bottom <= bar || client.bottom <= bar) {
        return;
    }
    const Status status = State();
    if (StartShown() && status.failure.empty()) {
        startSeen_ = page_;
        const Aside aside(dc, client.right, client.bottom, ground_);
        if (const HDC to = aside.Dc(); to != nullptr) {
            PaintStart(to, client);
            aside.Put(bar);
        }
        return;
    }
    const RECT below{0, bar, client.right, client.bottom};
    FillRect(dc, &below, ground_);
    if (!status.ready || !status.failure.empty()) {
        RECT note{Dip(16), bar + Dip(16), client.right - Dip(16), client.bottom};
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, Ref(status.failure.empty() ? kMuted : kError));
        const HGDIOBJ old = font_ != nullptr ? SelectObject(dc, font_) : nullptr;
        const std::wstring text = status.failure.empty() ? L"Запускаю браузер…" : ToWide(status.failure);
        DrawTextW(dc, text.c_str(), -1, &note, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        if (old != nullptr) {
            SelectObject(dc, old);
        }
    }
}

void BrowserView::PaintChrome(HDC dc, const RECT& client) {
    const RECT field = FieldRect(client);
    if (gdip_ == 0 || WidthOf(field) < Dip(16)) {
        return;
    }
    const auto found = live_.find(page_);
    const Live live = found == live_.end() ? Live{} : found->second;
    const std::wstring source = ActiveSource();
    const std::wstring shown = ShownUrl();
    BOOL canBack = FALSE;
    BOOL canForward = FALSE;
    if (ICoreWebView2* view = ActiveView()) {
        view->get_CanGoBack(&canBack);
        view->get_CanGoForward(&canForward);
    }
    Gdiplus::Graphics canvas(dc);
    Smooth(canvas);
    // A button: its circle under the pointer, and the pen its picture is drawn with.
    const auto button = [&](const RECT& rect, Part part, bool enabled, const auto& draw) {
        if (Empty(rect)) {
            return;
        }
        const bool hot = enabled && hot_.part == part;
        if (hot) {
            FillRound(canvas, rect, DipF(8.f), Ink(pressed_.part == part ? 0x3a3a40 : kHover));
        }
        Gdiplus::Pen pen(Ink(!enabled ? kDim : hot ? kBright : 0xb8babf), std::max(1.3f, DipF(1.5f)));
        Soften(pen);
        draw(Grid(rect, DipF(17.f)), pen);
    };
    button(back_, Part::Back, canBack != FALSE, [&](const Grid& at, const Gdiplus::Pen& pen) {
        DrawLines(canvas, pen, at, {{20, 12}, {4, 12}});
        DrawLines(canvas, pen, at, {{11, 5}, {4, 12}, {11, 19}});
    });
    button(forward_, Part::Forward, canForward != FALSE, [&](const Grid& at, const Gdiplus::Pen& pen) {
        DrawLines(canvas, pen, at, {{4, 12}, {20, 12}});
        DrawLines(canvas, pen, at, {{13, 5}, {20, 12}, {13, 19}});
    });
    button(reload_, Part::Reload, live.loading || !source.empty(), [&](const Grid& at, const Gdiplus::Pen& pen) {
        if (live.loading) {
            DrawLines(canvas, pen, at, {{5.5f, 5.5f}, {18.5f, 18.5f}});
            DrawLines(canvas, pen, at, {{18.5f, 5.5f}, {5.5f, 18.5f}});
            return;
        }
        const Gdiplus::PointF corner = at(4.f, 4.f);
        const float size = 16.f * at.unit;
        canvas.DrawArc(&pen, corner.X, corner.Y, size, size, 20.f, 293.f);
        DrawLines(canvas, pen, at, {{17.5f, 6.2f}, {21, 9.5f}});
        DrawLines(canvas, pen, at, {{21, 4}, {21, 9.5f}, {15.5f, 9.5f}});
    });
    button(home_, Part::Home, !StartShown(), [&](const Grid& at, const Gdiplus::Pen& pen) {
        DrawLines(canvas, pen, at, {{3.5f, 10}, {12, 3}, {20.5f, 10}, {20.5f, 20.5f}, {3.5f, 20.5f}}, true);
        DrawLines(canvas, pen, at, {{9.5f, 20.5f}, {9.5f, 13.5f}, {14.5f, 13.5f}, {14.5f, 20.5f}});
    });
    button(more_, Part::More, true, [&](const Grid& at, const Gdiplus::Pen& pen) {
        Gdiplus::Color color;
        pen.GetColor(&color);
        const Gdiplus::SolidBrush brush(color);
        const float r = DipF(1.5f);
        for (const float y : {5.f, 12.f, 19.f}) {
            const Gdiplus::PointF c = at(12, y);
            canvas.FillEllipse(&brush, c.X - r, c.Y - r, r * 2, r * 2);
        }
    });

    // The field.
    Gdiplus::GraphicsPath pill;
    Round(pill, static_cast<float>(field.left), static_cast<float>(field.top), static_cast<float>(field.right),
          static_cast<float>(field.bottom), DipF(10.f));
    const bool focused = edit_ != nullptr && GetFocus() == edit_;
    const Gdiplus::SolidBrush fill(Ink(kField));
    canvas.FillPath(&fill, &pill);
    if (focused) {
        const Gdiplus::Pen ring(Ink(kAccent, 190), std::max(1.f, DipF(1.f)));
        canvas.DrawPath(&ring, &pill);
    }
    // At its left: a lock on a page that came encrypted, a warning on one that did not, a magnifier while typing.
    const RECT sign{field.left + Dip(8), field.top, field.left + Dip(26), field.bottom};
    const Grid at(sign, DipF(15.f));
    const bool settled = !editing_ && !source.empty() && shown == source && !live.failed;
    if (settled && source.starts_with(L"https://")) {
        Gdiplus::Pen pen(Ink(kMuted), std::max(1.f, DipF(1.3f)));
        Soften(pen);
        Gdiplus::GraphicsPath body;
        const Gdiplus::PointF from = at(5, 11);
        const Gdiplus::PointF to = at(19, 21);
        Round(body, from.X, from.Y, to.X, to.Y, 2.f * at.unit);
        canvas.DrawPath(&pen, &body);
        const Gdiplus::PointF arch = at(8, 3);
        canvas.DrawArc(&pen, arch.X, arch.Y, 8.f * at.unit, 8.f * at.unit, 180.f, 180.f);
        DrawLines(canvas, pen, at, {{8, 7}, {8, 11}});
        DrawLines(canvas, pen, at, {{16, 7}, {16, 11}});
    } else if (settled && source.starts_with(L"http://")) {
        Gdiplus::Pen pen(Ink(kAmber), std::max(1.f, DipF(1.4f)));
        Soften(pen);
        DrawLines(canvas, pen, at, {{12, 3}, {22, 20.5f}, {2, 20.5f}}, true);
        DrawLines(canvas, pen, at, {{12, 9.5f}, {12, 13.5f}});
        DrawLines(canvas, pen, at, {{12, 16.8f}, {12, 17.f}});
    } else {
        Gdiplus::Pen pen(Ink(kMuted), std::max(1.f, DipF(1.3f)));
        Soften(pen);
        const Gdiplus::PointF glass = at(3, 3);
        canvas.DrawEllipse(&pen, glass.X, glass.Y, 15.f * at.unit, 15.f * at.unit);
        DrawLines(canvas, pen, at, {{16, 16}, {21, 21}});
    }
    if (!Empty(star_)) {  // this page in the bookmarks (lit) or not
        if (hot_.part == Part::Star) {
            FillRound(canvas, star_, DipF(6.f), Ink(0x38383e));
        }
        const float sx = (star_.left + star_.right) / 2.f;
        const float sy = (star_.top + star_.bottom) / 2.f + DipF(0.5f);
        Gdiplus::PointF points[10];
        for (int i = 0; i < 10; ++i) {
            const float angle = -1.5707963f + static_cast<float>(i) * 0.6283185f;
            const float r = DipF(7.f) * (i % 2 == 0 ? 1.f : 0.45f);
            points[i] = Gdiplus::PointF(sx + r * std::cos(angle), sy + r * std::sin(angle));
        }
        if (Marked(source)) {
            const Gdiplus::SolidBrush lit(Ink(kAccent));
            canvas.FillPolygon(&lit, points, 10);
        } else {
            Gdiplus::Pen outline(Ink(hot_.part == Part::Star ? kBright : kMuted), std::max(1.f, DipF(1.2f)));
            outline.SetLineJoin(Gdiplus::LineJoinRound);
            canvas.DrawPolygon(&outline, points, 10);
        }
    }
    if (!Empty(zoom_)) {
        FillRound(canvas, zoom_, DipF(6.f), Ink(hot_.part == Part::Zoom ? 0x38383e : kHover));
    }
    button(rest_, Part::Rest, true, [&](const Grid& at, const Gdiplus::Pen& pen) {
        DrawLines(canvas, pen, at, {{5, 6}, {11, 12}, {5, 18}});
        DrawLines(canvas, pen, at, {{13, 6}, {19, 12}, {13, 18}});
    });
    canvas.Flush(Gdiplus::FlushIntentionSync);

    const HGDIOBJ old = SelectObject(dc, chipFont_);
    if (!Empty(zoom_)) {
        RECT box = zoom_;
        SetTextColor(dc, Ref(kBright));
        const std::wstring percent = std::format(L"{} %", std::lround(ZoomNow() * 100));
        DrawTextW(dc, percent.c_str(), -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    if (edit_ != nullptr && !IsWindowVisible(edit_) && !shown.empty()) {  // the address while nobody edits it
        SelectObject(dc, font_);
        const ShownAddress address = ShowAddress(shown);
        const LONG end = !Empty(zoom_) ? zoom_.left : !Empty(star_) ? star_.left : field.right - Dip(6);
        RECT box{field.left + Dip(32), field.top, end - Dip(6), field.bottom};
        SetTextColor(dc, Ref(kBright));
        DrawTextW(dc, address.host.c_str(), -1, &box, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SIZE size{};
        GetTextExtentPoint32W(dc, address.host.c_str(), static_cast<int>(address.host.size()), &size);
        box.left += size.cx;
        if (box.left < box.right - Dip(12)) {
            SetTextColor(dc, Ref(kMuted));
            DrawTextW(dc, address.rest.c_str(), -1, &box, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
    }
    SelectObject(dc, old);
}

// A site's icon in `box`; until it has one, its letter on a tint of its own.
void BrowserView::PaintSite(HDC dc, const RECT& box, const std::wstring& host, const std::wstring& name, HFONT letter) {
    if (gdip_ == 0) {
        return;
    }
    const SiteIcon& icon = Icon(host);
    Gdiplus::Graphics canvas(dc);
    Smooth(canvas);
    if (icon.image) {
        RECT at = box;
        if (icon.dark) {
            FillRound(canvas, box, static_cast<float>(WidthOf(box)) * 0.22f, Ink(0xe4e6ea));
            InflateRect(&at, -std::max(1, WidthOf(box) / 8), -std::max(1, WidthOf(box) / 8));
        }
        // A small one is not blown up: it would only blur.
        if (const int most = static_cast<int>(icon.image->GetWidth()) * 3 / 2; WidthOf(at) > most) {
            InflateRect(&at, -(WidthOf(at) - most) / 2, -(WidthOf(at) - most) / 2);
        }
        canvas.DrawImage(icon.image.get(), Gdiplus::RectF(static_cast<float>(at.left), static_cast<float>(at.top),
                                                          static_cast<float>(WidthOf(at)), static_cast<float>(HeightOf(at))));
        return;
    }
    unsigned hash = 2166136261u;
    for (const wchar_t ch : host) {
        hash = (hash ^ static_cast<unsigned>(ch)) * 16777619u;
    }
    const float hue = static_cast<float>(hash % 360u);
    const auto channel = [&](float n) {
        const float k = std::fmod(n + hue / 30.f, 12.f);
        return static_cast<uint32_t>(255.f * (0.32f - 0.1f * std::max(-1.f, std::min({k - 3.f, 9.f - k, 1.f}))));
    };
    FillRound(canvas, box, static_cast<float>(WidthOf(box)) * 0.25f,
              Ink(channel(0.f) << 16 | channel(8.f) << 8 | channel(4.f)));
    canvas.Flush(Gdiplus::FlushIntentionSync);
    const std::wstring& word = name.empty() ? host : name;
    if (word.empty() || letter == nullptr) {
        return;
    }
    const HGDIOBJ old = SelectObject(dc, letter);
    SetTextColor(dc, RGB(0xe6, 0xe8, 0xec));
    RECT letterBox = box;
    const wchar_t first = static_cast<wchar_t>(std::towupper(word[0]));
    DrawTextW(dc, &first, 1, &letterBox, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);
}

void BrowserView::PaintMarks(HDC dc) {
    if (chips_.empty()) {
        return;
    }
    const std::wstring current = BookmarkHost(ActiveSource());
    // A row that scrolls is cut at its edges: the icons, the names and the hover all stay inside.
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, markView_.left, markView_.top, markView_.right, markView_.bottom);
    for (const Chip& chip : chips_) {
        const Bookmark& mark = marks_[chip.index];
        const std::wstring host = BookmarkHost(mark.url);
        const bool hot = hot_ == Hit{Part::Mark, chip.index};
        if (hot && gdip_ != 0) {
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            FillRound(canvas, chip.rect, DipF(6.f), Ink(dragging_ ? kHover : kField));
        }
        const int size = Dip(16);
        const int top = static_cast<int>(chip.rect.top + chip.rect.bottom) / 2 - size / 2;
        const RECT box{chip.rect.left + Dip(6), top, chip.rect.left + Dip(6) + size, top + size};
        PaintSite(dc, box, host, mark.name, monoFont_);
        if (host == current && !host.empty() && gdip_ != 0) {  // the site on show: a short line under its icon
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            const int mid = static_cast<int>(box.left + box.right) / 2;
            FillRound(canvas, RECT{mid - Dip(5), chip.rect.bottom - std::max(2, Dip(2)), mid + Dip(5), chip.rect.bottom},
                      DipF(1.f), Ink(kAccent));
        }
        const HGDIOBJ old = SelectObject(dc, chipFont_);
        SetTextColor(dc, Ref(hot || host == current ? kBright : 0xb0b2b8));
        RECT text{box.right + Dip(6), chip.rect.top, chip.rect.right - Dip(8), chip.rect.bottom};
        DrawTextW(dc, mark.name.c_str(), static_cast<int>(mark.name.size()), &text,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, old);
    }
    if (gdip_ != 0) {
        Gdiplus::Graphics canvas(dc);
        const int width = Dip(22);
        const auto fade = [&](int left, bool toRight) {
            const Gdiplus::Rect box(left, markView_.top, width, HeightOf(markView_));
            const Gdiplus::Color clear = Ink(kGround, 0);
            const Gdiplus::Color solid = Ink(kGround);
            // A pixel wider than what is filled: the brush starts over at its very edge.
            Gdiplus::LinearGradientBrush brush(Gdiplus::Rect(left - 1, box.Y, width + 2, box.Height), toRight ? clear : solid,
                                               toRight ? solid : clear, Gdiplus::LinearGradientModeHorizontal);
            canvas.FillRectangle(&brush, box);
        };
        if (markScroll_ > 0) {
            fade(markView_.left, false);
        }
        if (markScroll_ < markMax_) {
            fade(markView_.right - width, true);
        }
    }
    RestoreDC(dc, saved);
}

void BrowserView::PaintStart(HDC dc, const RECT& client) {
    const int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, BarHeight(), client.right, client.bottom);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, chipFont_);
    for (const Cell& tile : tiles_) {
        const Bookmark& mark = marks_[tile.index];
        const bool hot = hot_ == Hit{Part::Tile, tile.index};
        const int plate = Dip(46);
        const int left = static_cast<int>(tile.rect.left + tile.rect.right) / 2 - plate / 2;
        const RECT box{left, tile.rect.top + Dip(6), left + plate, tile.rect.top + Dip(6) + plate};
        if (gdip_ != 0) {
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            if (hot) {
                FillRound(canvas, tile.rect, DipF(10.f), Ink(0x1c1c1f));
            }
            FillRound(canvas, box, DipF(12.f), Ink(hot ? kHover : kField));
        }
        RECT icon = box;
        InflateRect(&icon, -Dip(10), -Dip(10));
        PaintSite(dc, icon, BookmarkHost(mark.url), mark.name, tileFont_);
        SetTextColor(dc, Ref(hot ? kBright : 0xc4c6cb));
        RECT name{tile.rect.left + Dip(3), box.bottom + Dip(6), tile.rect.right - Dip(3), tile.rect.bottom};
        DrawTextW(dc, mark.name.c_str(), static_cast<int>(mark.name.size()), &name,
                  DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    if (!recent_.empty()) {
        SetTextColor(dc, Ref(kMuted));
        RECT title = recentTitle_;
        DrawTextW(dc, L"Недавние", -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    for (const Cell& cell : recent_) {
        const Visit& visit = visits_[cell.index];
        const bool hot = hot_ == Hit{Part::Visit, cell.index} || hot_ == Hit{Part::VisitRemove, cell.index};
        if (hot && gdip_ != 0) {
            Gdiplus::Graphics canvas(dc);
            Smooth(canvas);
            FillRound(canvas, cell.rect, DipF(8.f), Ink(0x1c1c1f));
            const bool cross = hot_.part == Part::VisitRemove;
            if (cross) {
                FillRound(canvas, cell.aside, DipF(6.f), Ink(kHover));
            }
            Gdiplus::Pen pen(Ink(cross ? kBright : kMuted), std::max(1.f, DipF(1.3f)));
            Soften(pen);
            const Grid at(cell.aside, DipF(13.f));
            DrawLines(canvas, pen, at, {{5, 5}, {19, 19}});
            DrawLines(canvas, pen, at, {{19, 5}, {5, 19}});
        }
        const std::wstring host = BookmarkHost(visit.url);
        const int size = Dip(16);
        const int top = static_cast<int>(cell.rect.top + cell.rect.bottom) / 2 - size / 2;
        const RECT box{cell.rect.left + Dip(10), top, cell.rect.left + Dip(10) + size, top + size};
        PaintSite(dc, box, host, host, monoFont_);
        // The title, then the site it is on, muted, in what is left of the row.
        SelectObject(dc, font_);
        const std::wstring& title = visit.title.empty() ? visit.url : visit.title;
        SIZE siteSize{};
        GetTextExtentPoint32W(dc, host.c_str(), static_cast<int>(host.size()), &siteSize);
        RECT text{box.right + Dip(10), cell.rect.top, cell.aside.left - Dip(6), cell.rect.bottom};
        RECT site = text;
        const int siteWidth = std::min(static_cast<int>(siteSize.cx), WidthOf(text) / 3);
        text.right -= siteWidth + Dip(12);
        site.left = site.right - siteWidth;
        SetTextColor(dc, Ref(hot ? kBright : 0xd4d6db));
        DrawTextW(dc, title.c_str(), static_cast<int>(title.size()), &text,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, chipFont_);
        SetTextColor(dc, Ref(0x77797f));
        DrawTextW(dc, host.c_str(), static_cast<int>(host.size()), &site,
                  DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    RestoreDC(dc, saved);
}

// The loading line: quick at first, slower the longer it takes, whole when the page has come, then it fades.
void BrowserView::PaintStrip(HDC dc, const RECT& client) {
    const RECT strip = StripRect(client);
    FillRect(dc, &strip, ground_);
    const auto found = live_.find(page_);
    if (found == live_.end()) {
        return;
    }
    const Live& live = found->second;
    const ULONGLONG now = GetTickCount64();
    double part = 1.0;
    double strength = 1.0;
    if (live.loading) {
        part = 0.08 + 0.84 * (1.0 - std::exp(-static_cast<double>(now - live.since) / 2200.0));
    } else if (live.until != 0 && now - live.until < 260) {
        strength = 1.0 - static_cast<double>(now - live.until) / 260.0;
    } else {
        return;
    }
    const auto blend = [&](int shift) {
        const double from = (kGround >> shift) & 0xff;
        const double to = (kAccent >> shift) & 0xff;
        return static_cast<int>(from + (to - from) * strength);
    };
    const wil::unique_hbrush brush(CreateSolidBrush(RGB(blend(16), blend(8), blend(0))));
    const RECT filled{0, strip.top, static_cast<LONG>(client.right * part), strip.bottom};
    FillRect(dc, &filled, brush.get());
}

void BrowserView::TickLoading() {
    const Live& live = live_[page_];
    if (host_ == nullptr) {
        return;
    }
    RECT client{};
    GetClientRect(host_, &client);
    const RECT strip = StripRect(client);
    InvalidateRect(host_, &strip, FALSE);
    if (!live.loading && (live.until == 0 || GetTickCount64() - live.until >= 260)) {
        KillTimer(host_, kBrowserLoadTimer);
    }
}

// ---------------------------------------------------------------------------------------------- icons

void BrowserView::WatchIcon(ICoreWebView2* view) {
    wil::com_ptr<ICoreWebView2_15> fifteen;
    if (view == nullptr || FAILED(view->QueryInterface(IID_PPV_ARGS(fifteen.put())))) {
        return;  // an older WebView2: the letters stay
    }
    EventRegistrationToken token{};
    fifteen->add_FaviconChanged(Microsoft::WRL::Callback<ICoreWebView2FaviconChangedEventHandler>(
                                    [this](ICoreWebView2* sender, IUnknown*) {
                                        FetchIcon(sender);
                                        return S_OK;
                                    })
                                    .Get(),
                                &token);
}

bool BrowserView::KeepsIcon(const std::wstring& host) const {
    return PlainHost(host) &&
           (std::ranges::any_of(marks_, [&](const Bookmark& mark) { return BookmarkHost(mark.url) == host; }) ||
            std::ranges::any_of(visits_, [&](const Visit& visit) { return BookmarkHost(visit.url) == host; }));
}

// For a computer that is not one's own: with the history go the files that tell which sites it held.
void BrowserView::PruneIcons() {
    std::error_code error;
    std::vector<std::filesystem::path> gone;
    for (const auto& entry : std::filesystem::directory_iterator(IconFolder(), error)) {
        if (entry.path().extension() == L".png" && !KeepsIcon(entry.path().stem().wstring())) {
            gone.push_back(entry.path());
        }
    }
    for (const auto& path : gone) {
        std::filesystem::remove(path, error);
    }
}

// The icon of the site that is open, for its tab. A bookmarked or a recent site's stays as favicons\<host>.png beside
// bookmarks.json. Not for one with a built-in icon: WebView2 gives 16 pixels, and on a light Windows GitHub's is black.
void BrowserView::FetchIcon(ICoreWebView2* view) {
    wil::com_ptr<ICoreWebView2_15> fifteen;
    if (view == nullptr || FAILED(view->QueryInterface(IID_PPV_ARGS(fifteen.put())))) {
        return;
    }
    wil::unique_cotaskmem_string source;
    if (FAILED(view->get_Source(&source)) || source == nullptr) {
        return;
    }
    const std::wstring host = BookmarkHost(source.get());
    if (host.empty() || !BuiltInIcon(host).empty()) {
        return;
    }
    fifteen->GetFavicon(COREWEBVIEW2_FAVICON_IMAGE_FORMAT_PNG,
                        Microsoft::WRL::Callback<ICoreWebView2GetFaviconCompletedHandler>(
                            [this, host](HRESULT result, IStream* stream) -> HRESULT {
                                if (shutdown_ || FAILED(result) || stream == nullptr) {
                                    return S_OK;
                                }
                                std::string bytes;
                                char chunk[8192];
                                ULONG read = 0;
                                while (SUCCEEDED(stream->Read(chunk, sizeof(chunk), &read)) && read > 0 &&
                                       bytes.size() < (1u << 20)) {
                                    bytes.append(chunk, read);
                                }
                                std::shared_ptr<Gdiplus::Bitmap> icon = DecodeIcon(bytes);
                                if (!icon) {
                                    return S_OK;
                                }
                                if (KeepsIcon(host)) {
                                    std::error_code error;
                                    std::filesystem::create_directories(IconFolder(), error);
                                    std::ofstream(IconFolder() / (host + L".png"), std::ios::binary | std::ios::trunc) << bytes;
                                }
                                const bool dark = LostOnDark(*icon);
                                icons_[host] = {std::move(icon), dark, ++iconSerial_};
                                InvalidateBar();
                                if (titleChanged_) {
                                    titleChanged_();  // the tab's icon
                                }
                                return S_OK;
                            })
                            .Get());
}

const BrowserView::SiteIcon& BrowserView::Icon(const std::wstring& host) {
    static const SiteIcon none;
    if (host.empty() || gdip_ == 0) {
        return none;
    }
    if (const auto found = icons_.find(host); found != icons_.end()) {
        return found->second;
    }
    SiteIcon& slot = icons_[host];
    slot.image = DecodeIcon(BuiltInIcon(host));
    if (!slot.image && PlainHost(host)) {
        if (std::ifstream in(IconFolder() / (host + L".png"), std::ios::binary); in) {
            std::stringstream bytes;
            bytes << in.rdbuf();
            slot.image = DecodeIcon(bytes.str());
            slot.dark = slot.image && LostOnDark(*slot.image);
        }
    }
    slot.serial = ++iconSerial_;
    return slot;
}

std::wstring BrowserView::PageIconKey(int slot) {
    const std::wstring host = BookmarkHost(PageAddress(slot));
    const SiteIcon& icon = Icon(host);
    return icon.image ? host + L"#" + std::to_wstring(icon.serial) : std::wstring();
}

std::vector<uint8_t> BrowserView::PageIcon(int slot, int px) {
    const SiteIcon& icon = Icon(BookmarkHost(PageAddress(slot)));
    if (!icon.image || px <= 0 || px > 256) {
        return {};
    }
    Gdiplus::Bitmap picture(px, px, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics canvas(&picture);
        Smooth(canvas);
        canvas.Clear(Gdiplus::Color(0, 0, 0, 0));
        RECT at{0, 0, px, px};
        if (icon.dark) {
            FillRound(canvas, at, static_cast<float>(px) * 0.22f, Ink(0xe4e6ea));
            InflateRect(&at, -std::max(1, px / 8), -std::max(1, px / 8));
        }
        canvas.DrawImage(icon.image.get(), Gdiplus::RectF(static_cast<float>(at.left), static_cast<float>(at.top),
                                                          static_cast<float>(WidthOf(at)), static_cast<float>(HeightOf(at))));
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(px) * static_cast<size_t>(px) * 4);
    Gdiplus::BitmapData data{};
    data.Width = static_cast<UINT>(px);
    data.Height = static_cast<UINT>(px);
    data.Stride = px * 4;
    data.PixelFormat = PixelFormat32bppPARGB;
    data.Scan0 = pixels.data();
    Gdiplus::Rect all(0, 0, px, px);
    if (picture.LockBits(&all, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeUserInputBuf, PixelFormat32bppPARGB, &data) !=
        Gdiplus::Ok) {
        return {};
    }
    picture.UnlockBits(&data);
    return pixels;
}

}  // namespace aic
