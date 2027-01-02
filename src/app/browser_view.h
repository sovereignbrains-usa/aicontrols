#pragma once

#include <windows.h>

#include <objbase.h>
#include <WebView2.h>
#include <wil/com.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/bookmarks.h"
#include "core/browser.h"
#include "core/browser_history.h"

namespace Gdiplus {
class Bitmap;
}

namespace aic {

// The browser tool's page inside the client: a WebView2 of its own (profile %LOCALAPPDATA%\AIControls\browser-tool)
// in the left column, driven over the DevTools Protocol. The person's tabs stay on browser-view. The tool's calls
// come from worker threads; everything that touches the WebView runs on the window's thread (a task posted as
// `message`, run by RunTask).
class BrowserView final : public BrowserPage {
public:
    // `show` makes the column's browser tab appear and places the page (UI thread); `hide` removes the tab.
    BrowserView(HWND window, UINT message, std::function<void()> show, std::function<void()> hide);

    // The window's handler for `message`: runs the posted task.
    static void RunTask(LPARAM param);

    // UI thread: the user's button wants the page (starts it) or has put it away. The tool's own open and close
    // go through Ready and Close.
    void Want(bool on);
    // UI thread: the pages start (the person's tabs wait for their profile), but the tool's own tab does not come up.
    void Start();
    // UI thread: the window's own menu (its style) and its "another browser tab", for the bookmarks row.
    void SetHooks(std::function<int(HMENU, POINT)> menu, std::function<void()> newTab);
    void SetPopupHooks(std::function<void(int)> opened, std::function<void(int)> closed);
    // UI thread: `changed` runs when a page's title, address or icon changes (the tabs are named after them).
    void SetTitleHook(std::function<void()> changed);
    // UI thread: the browser's keys reach the tabs: `close` the one of this page (Ctrl+W), `step` to the next (+1) or
    // the previous (-1) one; `confirm` is the client's own yes/no, a question and a note under it.
    void SetTabHooks(std::function<void(int)> close, std::function<void(int)> step,
                     std::function<bool(const std::wstring&, const std::wstring&)> confirm);
    // UI thread: what the page in `slot` is called (its title, else its address's host); empty while it has none.
    std::wstring PageTitle(int slot) const;
    // UI thread: the site's icon for the tab: a key that changes with the picture (empty: none), and the picture, px by
    // px, premultiplied BGRA.
    std::wstring PageIconKey(int slot);
    std::vector<uint8_t> PageIcon(int slot, int px);
    // UI thread: the address the page in `slot` is at; empty for a blank page and for one that is not up yet.
    std::wstring PageAddress(int slot) const;
    // UI thread: the address field, so a person can type where to go. The tool does not call this.
    void FocusAddress();
    // UI thread: the page on show goes to `url` (or will, once it exists). For the client's own sign-in tab.
    void Navigate(const std::wstring& url);
    // UI thread: the local addresses a page may be sent to while sign-ins wait for their answers: the listeners on this
    // computer (the client's own, a CLI's), each without a query. Everything else local stays refused.
    void AllowReturn(std::vector<std::string> urls);
    // Whether this computer has the engine at all (WebView2 comes with Edge; a stripped Windows may lack it).
    static bool Available();
    // UI thread: another page beside the tool's. 0 is the tool's page; the rest are the person's own tabs.
    // The number stays put after the page is closed, so a tab keeps pointing at it.
    int AddPage();
    void ShowPage(int slot);
    void ClosePage(int slot);
    // UI thread: where the page sits (and whether it shows); a page taken away goes blank.
    void Place(const RECT& bounds, bool visible);
    void Blank();
    // UI thread, before the window goes: the WebView's processes end.
    void Shutdown();

    // What the column paints while the page is not up yet.
    struct Status {
        bool ready = false;
        std::string failure;
    };
    Status State();
    // The window moved: tell WebView2 so it does not leave a stale surface.
    void ParentMoved();

    // BrowserPage, worker threads.
    bool Ready(bool& fresh, std::string& error, const std::atomic<bool>& cancel) override;
    bool Call(const std::string& method, const Json& params, Json& result, std::string& error,
              const std::atomic<bool>& cancel, std::chrono::seconds timeout) override;
    bool WaitEvent(const std::string& method, std::chrono::seconds timeout, const std::atomic<bool>& cancel) override;
    void Forget(const std::string& method) override;
    bool Close() override;

private:
    // --- browser_view.cpp: the engine, its pages and the window they stand in ---
    bool Post(std::function<void()> task);
    void Create();  // UI thread
    void Fail(const std::string& why, HRESULT code = S_OK);
    void NoteUserFailure(const std::string& why, HRESULT code = S_OK);  // the person's tabs; does not fail the tool
    void BeginEnvironment(const std::wstring& data, bool tool);
    void EnsureHost();   // the page's own window: the client's Direct2D present paints over child windows
    void ApplyPlace();
    void LayoutPage();
    void Go(const std::wstring& url);  // the page on show goes there (or will, once it exists)
    bool MayNavigateTo(const std::string& url) const;  // MayNavigate, and the sign-ins' way back
    ICoreWebView2* ViewOf(int slot) const;
    ICoreWebView2* ActiveView() const { return ViewOf(page_); }
    ICoreWebView2Controller* ActiveController() const;
    int SlotOf(ICoreWebView2* view) const;  // -1: not one of these
    std::wstring& Pending();                // the page on show's
    // A page the engine has just made: its settings, where it may go, and what the bar follows of it.
    void Adopt(ICoreWebView2Controller* controller, ICoreWebView2* view, ICoreWebView2Environment* opener);
    void WatchAddress(ICoreWebView2* view);
    void Arm(ICoreWebView2* view, ICoreWebView2Environment* opener);
    void CreateExtra(size_t index);
    void OpenPopup(ICoreWebView2NewWindowRequestedEventArgs* args, ICoreWebView2Environment* opener);
    void CloseRequested(ICoreWebView2* view);
    void ReadTitle(ICoreWebView2* view);  // a page's title or address changed: read it once, tell the window
    static std::wstring TitleOf(ICoreWebView2* view);
    void FocusPage();  // the keys go to the page, if they are in the bar now
    std::wstring ActiveSource() const { return PageAddress(page_); }
    std::wstring ShownUrl() const;  // what the field says: where the person sent the page, until it is there
    static LRESULT CALLBACK HostProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    // --- browser_chrome.cpp: the bar, the bookmarks, the start page ---
    // What the pointer may be over; `index` says which bookmark, recent page or download.
    enum class Part {
        None, Back, Forward, Reload, Home, Field, Zoom, Star, More, Rest, Mark, Tile, Visit, VisitRemove,
        ShelfYes, ShelfNo, ShelfOpen, ShelfFolder, ShelfClose,
    };
    struct Hit {
        Part part = Part::None;
        size_t index = 0;
        bool operator==(const Hit&) const = default;
    };
    struct SiteIcon {
        std::shared_ptr<Gdiplus::Bitmap> image;  // empty: looked, none
        bool dark = false;                       // lost on the dark ground: it gets a light plate
        int serial = 0;
    };
    int Dip(int dip) const;
    float DipF(float dip) const;
    int TopHeight() const;  // the address row and the bookmarks row
    int BarHeight() const;  // and the downloads under them: the page starts here
    RECT FieldRect(const RECT& client) const;
    RECT StripRect(const RECT& client) const;  // the loading line, the bookmarks' lower edge
    void ApplyFont();
    void LoadMarks();
    void SaveMarks();
    void LayoutBar();
    void LayoutStart();
    bool StartShown() const;  // a blank page of the person's: the bookmarks and the recent pages stand in its place
    bool MarksShown() const { return !marks_.empty() && !StartShown(); }  // the row; the start page has them itself
    Hit HitAt(POINT point) const;
    RECT RectOf(Hit hit) const;
    void SetHot(Hit hot);
    void OnPress(POINT point, bool middle);
    void OnMove(POINT point, bool held);
    void OnRelease(POINT point, bool middle);
    void OnMenu(POINT point);
    void OnWheel(POINT point, int delta, bool sideways);
    bool OnHostKey(UINT message, WPARAM key);
    void DragMark(POINT point);
    void ScrollMarks(int pixels);  // the bookmarks row by that many px (positive: further right)
    void ToggleStar();
    void OpenUrl(const std::wstring& url, bool newTab);
    void MarkMenu(size_t index, POINT screen, RECT nameBox);
    void VisitMenu(size_t index, POINT screen);
    void MoreMenu();
    void RestMenu();
    bool Marked(const std::wstring& source) const;
    void BeginRename(size_t index, RECT box);
    void EndRename(bool keep);
    void Act(Part part);  // a button of the bar
    bool Shortcut(UINT key, bool control, bool shift, bool alt, bool fromPage);  // true: one of the browser's own
    void Zoom(int step);  // +1, -1; 0 is 100 %
    double ZoomNow() const;
    void FindOnPage();
    void GoHome();
    void Reopen();
    void CopyAddress();
    void ClearEverything();
    void Changed();  // another page is on show, or it is at another address: the field and the layout follow
    void TickLoading();
    void InvalidateBar();
    void PaintHost(HDC dc, const RECT& client, const RECT& dirty);
    void PaintChrome(HDC dc, const RECT& client);
    void PaintMarks(HDC dc);
    void PaintStart(HDC dc, const RECT& client);
    void PaintSite(HDC dc, const RECT& box, const std::wstring& host, const std::wstring& name, HFONT letter);
    void PaintStrip(HDC dc, const RECT& client);
    void UpdateTip();
    std::wstring TipFor(Hit hit) const;
    void WatchIcon(ICoreWebView2* view);
    void FetchIcon(ICoreWebView2* view);
    const SiteIcon& Icon(const std::wstring& host);
    bool KeepsIcon(const std::wstring& host) const;  // bookmarked or in the history: its icon stays on the disk
    void PruneIcons();                               // the history is gone: so are its sites' icons
    static LRESULT CALLBACK RenameProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR self);

    // --- browser_panels.cpp: the address being typed and what it offers, the history, the downloads ---
    struct Download {
        enum class State { Ask, Busy, Done, Failed, Note };
        size_t id = 0;  // its buttons' Hit::index: a row may go while another's button is held
        int slot = 0;
        State state = State::Ask;
        std::wstring name, path, from;
        int64_t got = 0;
        int64_t total = -1;
        bool runs = false;  // a program or a script: it is not opened from here
        wil::com_ptr<ICoreWebView2DownloadStartingEventArgs> args;
        wil::com_ptr<ICoreWebView2Deferral> deferral;
        wil::com_ptr<ICoreWebView2DownloadOperation> operation;
    };
    struct ShelfButton {
        RECT rect{};
        Hit hit;
        std::wstring label;  // empty: a cross
        bool main = false;
    };
    void EnterAddress();    // the field takes the keys, the whole address in it selected
    void LeaveAddress();    // back to showing where the page is
    void SettleAddress();   // the keys went elsewhere: what was typed stays, an untouched address is painted again
    void SyncAddress();     // the edit is there while it is used, or while there is no address to paint
    void SetAddressText(const std::wstring& text, bool typed);
    std::wstring AddressText() const;
    void OnTyped();
    void SubmitAddress();
    bool AddressKey(WPARAM key);
    void ShowSuggestions();
    void CloseSuggestions();
    void MoveSuggestion(int by);
    void PaintSuggestions(HDC dc, const RECT& client);
    void RecordVisit(int slot);
    void HistoryChanged();
    void SaveHistoryNow();
    void OnDownload(ICoreWebView2* sender, ICoreWebView2DownloadStartingEventArgs* args);
    void AnswerDownload(size_t id, bool yes);
    void WatchDownload(size_t id);
    void ReadDownload(size_t id);  // how far it is, or how it ended
    void DropDownload(size_t id);
    void DropQuestions(int slot);  // the page is going (-1: every page): what it asked to save is not saved
    void ShelfNote(const std::wstring& text);
    void ShelfAct(Hit hit);
    void ShelfChanged();
    void LayoutShelf();
    void PaintShelf(HDC dc, const RECT& client);
    static LRESULT CALLBACK EditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR self);
    void EditMenu(POINT screen);
    Download* FindDownload(size_t id);
    static LRESULT CALLBACK SuggestProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    HWND window_;
    HWND host_ = nullptr;  // owned popup, over the column; the WebView is its child
    HWND edit_ = nullptr;  // the address, at the top of host_
    HFONT font_ = nullptr;
    HFONT boldFont_ = nullptr;   // a downloaded file's name, a button's
    HFONT chipFont_ = nullptr;   // the bookmarks' names
    HFONT monoFont_ = nullptr;   // the letter of a bookmark whose site has not shown its icon yet
    HFONT tileFont_ = nullptr;   // the same letter on the start page
    HBRUSH field_ = nullptr;
    HBRUSH ground_ = nullptr;
    RECT bounds_{};  // client coordinates of window_, the last place asked for
    bool placeVisible_ = false;
    bool focusBar_ = false;
    bool focusPage_ = false;   // the page takes the keys once it has something to show
    bool toolDrives_ = false;  // the agent works on the tool's page: no start page over it, nothing of it is remembered
    int startSeen_ = -1;       // the slot whose start page is on the screen: it stays there until the page comes
    UINT message_;
    std::function<void()> show_;
    std::function<void()> hide_;
    std::function<int(HMENU, POINT)> menu_;
    std::function<void()> newTab_;
    std::function<void(int)> popupOpened_;  // a page opened a window (a sign-in): its slot, already a tab to show
    std::function<void(int)> popupClosed_;  // that window asked to close itself (window.close)
    std::function<void()> titleChanged_;    // a page's title, address or icon changed
    std::function<void(int)> closeTab_;
    std::function<void(int)> stepTab_;
    std::function<bool(const std::wstring&, const std::wstring&)> confirm_;
    std::map<ICoreWebView2*, std::wstring> titles_;  // what each page is called, by view (UI thread)

    // UI thread only: the bar.
    struct Chip {
        RECT rect{};
        size_t index = 0;
    };
    std::vector<Bookmark> marks_;
    bool marksLoaded_ = false;
    std::vector<Chip> chips_;          // the ones in view (a part of one at an edge too), left to right
    RECT markView_{};                  // where the chips show; they are cut at its edges
    int markScroll_ = 0;               // px the row is scrolled left (the wheel over it)
    int markMax_ = 0;                  // the most it scrolls: what does not fit
    RECT rest_{};                      // the button that lists what does not fit
    RECT back_{}, forward_{}, reload_{}, home_{}, more_{};  // empty: no room for it
    RECT star_{}, zoom_{};             // in the field's right end
    Hit hot_, pressed_;
    POINT pressAt_{};
    bool dragging_ = false;            // a bookmark is being moved along the row
    bool dragged_ = false;             // and it has changed its place
    bool tracking_ = false;
    HWND tip_ = nullptr;
    std::wstring tipText_;
    HWND rename_ = nullptr;            // a bookmark's name being edited, over the name itself
    size_t renameIndex_ = 0;
    std::map<std::wstring, SiteIcon> icons_;  // by host
    int iconSerial_ = 0;

    // The start page.
    struct Cell {
        RECT rect{};
        RECT aside{};  // a recent page's cross
        size_t index = 0;
    };
    std::vector<Cell> tiles_;
    std::vector<Cell> recent_;
    RECT recentTitle_{};
    int startScroll_ = 0;
    int startMax_ = 0;

    // The address and what it offers.
    bool editing_ = false;   // the field is an edit now; else the address is painted in it
    bool quiet_ = false;     // the text is being set from here, not typed
    bool erased_ = false;    // the last key took letters away: nothing is completed
    std::wstring typed_;     // what the person typed, without the completion
    HWND suggest_ = nullptr;
    std::vector<Suggestion> rows_;
    int row_ = 0;
    int rowHot_ = -1;        // the one under the pointer; Enter does not take it
    std::vector<Visit> visits_;
    bool visitsChanged_ = false;
    std::vector<std::wstring> closed_;  // the addresses of the tabs put away, the last one at the end

    std::vector<Download> downloads_;
    std::vector<ShelfButton> shelf_;
    size_t nextDownload_ = 0;

    std::atomic<bool> shown_{false};
    std::atomic<bool> shutdown_{false};

    // UI thread only.
    wil::com_ptr<ICoreWebView2Environment> environment_;      // the person's tabs: browser-view
    wil::com_ptr<ICoreWebView2Environment> toolEnvironment_;  // the tool's page: browser-tool
    wil::com_ptr<ICoreWebView2Controller> controller_;
    wil::com_ptr<ICoreWebView2> view_;
    wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceiver> loadReceiver_;
    // The person's own pages (the "+" on a browser tab). Slot 0 is the tool's page above; these are 1, 2, ...
    struct ExtraPage {
        wil::com_ptr<ICoreWebView2Controller> controller;
        wil::com_ptr<ICoreWebView2> view;
        bool opening = false;  // the controller is on its way: do not start a second one
        bool closed = false;   // the tab went away before the controller arrived
        std::wstring pending;  // where it goes once it is up
    };
    std::vector<ExtraPage> extras_;
    // What the bar knows of each page, by slot.
    struct Live {
        bool popup = false;     // a window a page opened: no start page over it, however blank
        bool personal = false;  // on the person's profile: it goes into the history
        bool bare = false;      // sent somewhere before its start page was ever seen: none flashes up on the way
        bool loading = false;
        bool failed = false;
        UINT64 navigation = 0;
        ULONGLONG since = 0;    // when the loading began, and when it ended
        ULONGLONG until = 0;
        std::wstring target;    // where the person sent it, until it gets there
    };
    std::map<int, Live> live_;
    int page_ = 0;             // which page the column is showing
    std::wstring pending_;     // the tool's page: typed before it existed
    std::vector<std::string> signInReturns_;  // the sign-ins' ways back (AllowReturn); empty when none waits
    ULONG_PTR gdip_ = 0;
    bool creating_ = false;

    std::mutex mutex_;
    std::condition_variable changed_;
    bool ready_ = false;           // guarded by mutex_
    bool fresh_ = false;           // just made: nothing set on it yet
    std::string failure_;          // why the tool's page could not start
    std::string userFailure_;      // why the person's tabs could not start
    std::map<std::string, int> events_;
};

// The timers of host_: the loading line's steps, the history's saving, a note's end.
inline constexpr UINT_PTR kBrowserLoadTimer = 1, kBrowserHistoryTimer = 2, kBrowserNoteTimer = 3;

}  // namespace aic
