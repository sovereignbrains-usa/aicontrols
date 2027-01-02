// The browser tab's engine: the two profiles, the pages and the window they stand in. What is drawn around the pages
// is in browser_chrome.cpp (the bar, the start page, the menus) and browser_panels.cpp (the address being typed, the
// history, the downloads).
#include "app/browser_view.h"

#include "app/browser_paint.h"

#include <commctrl.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wrl/event.h>

#include <wil/resource.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <memory>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "shlwapi.lib")

#include "core/claude_process.h"
#include "core/journal.h"

namespace aic {
namespace {

using namespace std::chrono_literals;

// Where the page may go by itself (a link, a redirect, a script, the tool): http(s) outside this computer's
// network, or a blank page. The tool's own `open` is checked before, and the page's requests by the DevTools block.
bool MayNavigate(const std::string& url) {
    if (url == "about:blank" || url.starts_with("chrome-error:")) {
        return true;
    }
    return (url.starts_with("http://") || url.starts_with("https://")) && !LocalBrowserAddress(url);
}

// The addresses of the tabs put away, for "Вернуть закрытую вкладку": the last twenty.
void KeepClosed(std::vector<std::wstring>& closed, std::wstring url) {
    if (url.empty()) {
        return;
    }
    closed.push_back(std::move(url));
    if (closed.size() > 20) {
        closed.erase(closed.begin());
    }
}

}  // namespace

BrowserView::BrowserView(HWND window, UINT message, std::function<void()> show, std::function<void()> hide)
    : window_(window), message_(message), show_(std::move(show)), hide_(std::move(hide)) {}

bool BrowserView::Post(std::function<void()> task) {
    if (shutdown_) {
        return false;
    }
    auto* heap = new std::function<void()>(std::move(task));
    if (!PostMessageW(window_, message_, 0, reinterpret_cast<LPARAM>(heap))) {
        delete heap;
        return false;
    }
    return true;
}

void BrowserView::RunTask(LPARAM param) {
    std::unique_ptr<std::function<void()>> task(reinterpret_cast<std::function<void()>*>(param));
    if (task && *task) {
        (*task)();
    }
}

void BrowserView::Fail(const std::string& why, HRESULT code) {
    {
        std::lock_guard lock(mutex_);
        failure_ = why;
        if (FAILED(code)) {
            failure_ += std::format(" (0x{:08X})", static_cast<unsigned>(code));
        }
        JournalWrite("браузер", ToWide(failure_));  // the browser tab's failures go to the journal too
    }
    creating_ = false;
    changed_.notify_all();
    if (host_ != nullptr) {
        InvalidateRect(host_, nullptr, FALSE);
    }
    if (window_ != nullptr) {
        InvalidateRect(window_, nullptr, FALSE);
    }
}

void BrowserView::EnsureHost() {
    if (host_ != nullptr || window_ == nullptr) {
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSW windowClass{};
        // Redraw the whole bar on a resize: the pill's right end stayed behind at every old width (03.11.2026).
        windowClass.style = CS_HREDRAW | CS_VREDRAW;
        windowClass.lpfnWndProc = HostProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = L"AIControlsBrowserHost";
        registered = RegisterClassW(&windowClass) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    // Owned popup, not a child: the client's Direct2D present paints the whole client and covers a child
    // WebView, which is why the tab stayed black with the page already created at the right size.
    host_ = CreateWindowExW(WS_EX_TOOLWINDOW, L"AIControlsBrowserHost", L"", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 0, 0,
                            window_, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (host_ == nullptr) {
        return;
    }
    SetWindowLongPtrW(host_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    if (gdip_ == 0) {
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&gdip_, &input, nullptr);
    }
    field_ = CreateSolidBrush(RGB(0x23, 0x23, 0x27));
    ground_ = CreateSolidBrush(RGB(0x12, 0x12, 0x13));
    edit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | ES_LEFT, 0, 0, 0, 0, host_,
                            reinterpret_cast<HMENU>(1), GetModuleHandleW(nullptr), nullptr);
    if (edit_ != nullptr) {
        // Themed edits ignore WM_CTLCOLOREDIT and stay white. No theme: the dark field and the cue show.
        SetWindowTheme(edit_, L"", L"");
        ApplyFont();
        SendMessageW(edit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(Dip(2), Dip(6)));
        // FALSE: the cue hides once the field has the caret. Drawn together, the two sat on each other.
        SendMessageW(edit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Поиск или адрес"));
        SetWindowSubclass(edit_, EditProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    LoadMarks();
}

void BrowserView::LayoutPage() {
    if (host_ == nullptr) {
        return;
    }
    LayoutBar();
    LayoutStart();
    SyncAddress();
    if (startSeen_ == page_ && !StartShown()) {
        startSeen_ = -1;
    }
    RECT client{};
    GetClientRect(host_, &client);
    const int bar = BarHeight();
    if (edit_ != nullptr) {
        const RECT field = FieldRect(client);
        const int left = static_cast<int>(field.left) + Dip(30);
        // The zoom and the star sit in the field's right end.
        const int end = static_cast<int>(!IsRectEmpty(&zoom_)   ? zoom_.left
                                         : !IsRectEmpty(&star_) ? star_.left
                                                                : field.right - Dip(6));
        const int right = (std::max)(left, end - Dip(4));
        // A single-line edit pins its caret to the top of the window, so the window is the font's
        // line and sits in the middle of the pill. Geist at 13 DIP is 17 px; the old window was the
        // pill minus 8 DIP (24 px) and the bar stood against the top.
        int line = Dip(16);
        if (font_ != nullptr) {
            if (const HDC dc = GetDC(edit_); dc != nullptr) {
                const HGDIOBJ old = SelectObject(dc, font_);
                TEXTMETRICW metrics{};
                if (GetTextMetricsW(dc, &metrics) && metrics.tmHeight > 0) {
                    line = metrics.tmHeight;
                }
                SelectObject(dc, old);
                ReleaseDC(edit_, dc);
            }
        }
        const int room = static_cast<int>(field.bottom - field.top);
        const int editH = (std::min)((std::max)(line, 1), (std::max)(room, 1));
        const int top = static_cast<int>(field.top) + (std::max)(0, (room - editH) / 2);
        SetWindowPos(edit_, nullptr, left, top, right - left, editH, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const bool start = StartShown();  // painted on the host itself: the blank page would cover it
    const auto place = [&](ICoreWebView2Controller* controller, bool active) {
        if (controller == nullptr) {
            return;
        }
        controller->put_Bounds(RECT{0, bar, client.right, (std::max)(static_cast<LONG>(bar), client.bottom)});
        controller->put_IsVisible(active && placeVisible_ && !start ? TRUE : FALSE);
        controller->NotifyParentWindowPositionChanged();
    };
    place(controller_.get(), page_ == 0);
    for (size_t i = 0; i < extras_.size(); ++i) {
        place(extras_[i].controller.get(), page_ == static_cast<int>(i) + 1);
    }
}

void BrowserView::ApplyPlace() {
    if (!placeVisible_ || window_ == nullptr || IsIconic(window_) || !IsWindowVisible(window_)) {
        CloseSuggestions();
        if (host_ != nullptr) {
            ShowWindow(host_, SW_HIDE);
        }
        if (controller_) {
            controller_->put_IsVisible(FALSE);
        }
        for (ExtraPage& page : extras_) {
            if (page.controller) {
                page.controller->put_IsVisible(FALSE);
            }
        }
        return;
    }
    EnsureHost();
    if (host_ == nullptr) {
        return;
    }
    POINT origin{bounds_.left, bounds_.top};
    ClientToScreen(window_, &origin);
    const int width = std::max(0L, bounds_.right - bounds_.left);
    const int height = std::max(0L, bounds_.bottom - bounds_.top);
    if (width <= 0 || height <= 0) {
        CloseSuggestions();
        ShowWindow(host_, SW_HIDE);
        return;
    }
    RECT now{};
    GetWindowRect(host_, &now);
    const bool moved = !IsWindowVisible(host_) || now.left != origin.x || now.top != origin.y ||
                       now.right - now.left != width || now.bottom - now.top != height;
    if (moved) {
        CloseSuggestions();  // it stands under the field, in a window of its own
        // Above the owner while this app is in front. A move while another app is in front stays put,
        // so the page does not climb over it.
        const HWND foreground = GetForegroundWindow();
        const bool front = foreground == window_ || foreground == host_ || foreground == edit_ ||
                           (suggest_ != nullptr && foreground == suggest_);
        SetWindowPos(host_, front ? HWND_TOP : HWND_NOTOPMOST, origin.x, origin.y, width, height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | (front ? 0 : SWP_NOZORDER));
        LayoutPage();
        InvalidateRect(host_, nullptr, TRUE);
    }
}

void BrowserView::Navigate(const std::wstring& url) {
    if (GetFocus() == window_ && host_ != nullptr && IsWindowVisible(host_)) {
        SetFocus(host_);  // the page takes the keys from here once it comes; from the message field it does not
    }
    Go(url);
}

void BrowserView::AllowReturn(std::vector<std::string> urls) {
    std::erase(urls, std::string());
    for (std::string& url : urls) {
        // Without a path ("http://127.0.0.1:5000", Google Drive's) the browser asks for "/".
        if (const size_t host = url.find("://"); host != std::string::npos && url.find('/', host + 3) == std::string::npos) {
            url += '/';
        }
    }
    signInReturns_ = std::move(urls);
}

bool BrowserView::Available() {
    wil::unique_cotaskmem_string version;
    return SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(nullptr, &version)) && version != nullptr;
}

// What a page may be sent to by itself: MayNavigate's addresses, and the local ones the sign-ins wait at: those
// exact listeners (scheme, host, port and path), with a query or nothing after it.
bool BrowserView::MayNavigateTo(const std::string& url) const {
    if (MayNavigate(url)) {
        return true;
    }
    return std::ranges::any_of(signInReturns_, [&](const std::string& back) {
        return url.starts_with(back) && (url.size() == back.size() || url[back.size()] == '?' || url[back.size()] == '#');
    });
}

// Each page keeps its own: a second tab opened while the engine starts must not take the first one's address.
std::wstring& BrowserView::Pending() {
    const size_t index = static_cast<size_t>(page_ - 1);
    return page_ > 0 && index < extras_.size() ? extras_[index].pending : pending_;
}

void BrowserView::Go(const std::wstring& address) {
    const std::wstring url = address;  // the caller's may be one of the lists below
    if (url.empty()) {
        return;
    }
    focusBar_ = false;
    if (page_ == 0) {
        toolDrives_ = false;
    }
    Live& live = live_[page_];
    live.failed = false;
    live.bare = startSeen_ != page_;
    live.target = url;
    LeaveAddress();
    ICoreWebView2* view = ActiveView();
    if (view == nullptr) {
        Pending() = url;  // the page is still starting: it opens this once it exists
        focusPage_ = true;
    } else {
        Pending().clear();
        if (FAILED(view->Navigate(url.c_str()))) {  // not an address at all: it goes back into the field
            live_[page_].target.clear();
            Changed();
            EnterAddress();
            SetAddressText(url, true);
            return;
        }
        if (PageAddress(page_).empty()) {
            focusPage_ = true;  // hidden under the start page for now: it cannot take the keys yet
        } else {
            FocusPage();
        }
    }
    Changed();
}

void BrowserView::FocusAddress() {
    focusBar_ = true;
    Post([this] {
        if (!focusBar_) {
            return;  // the page was sent somewhere meanwhile
        }
        EnsureHost();
        EnterAddress();
        if (!creating_) {
            focusBar_ = false;
        }
    });
}

void BrowserView::FocusPage() {
    focusPage_ = false;
    const HWND focus = GetFocus();
    if (host_ == nullptr || (focus != host_ && focus != edit_) || StartShown()) {
        return;
    }
    if (ICoreWebView2Controller* controller = ActiveController()) {
        controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
}

std::wstring BrowserView::ShownUrl() const {
    if (const auto live = live_.find(page_); live != live_.end() && !live->second.target.empty()) {
        return live->second.target;
    }
    if (page_ <= 0) {
        if (!pending_.empty()) {
            return pending_;
        }
    } else if (const size_t index = static_cast<size_t>(page_ - 1); index < extras_.size() && !extras_[index].pending.empty()) {
        return extras_[index].pending;
    }
    return PageAddress(page_);
}

int BrowserView::SlotOf(ICoreWebView2* view) const {
    if (view == nullptr) {
        return -1;
    }
    if (view == view_.get()) {
        return 0;
    }
    for (size_t i = 0; i < extras_.size(); ++i) {
        if (extras_[i].view.get() == view) {
            return static_cast<int>(i) + 1;
        }
    }
    return -1;
}

LRESULT CALLBACK BrowserView::HostProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<BrowserView*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    switch (message) {
    case WM_CTLCOLOREDIT:
        if (self->field_ != nullptr) {
            const auto dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(0xf2, 0xf4, 0xf8));
            SetBkColor(dc, RGB(0x23, 0x23, 0x27));  // the pill's own colour (PaintChrome), or the edit shows as a darker slab
            return reinterpret_cast<LRESULT>(self->field_);
        }
        break;
    case WM_ERASEBKGND:
        return 1;  // PaintHost covers all of it
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(hwnd, &paint);
        RECT client{};
        GetClientRect(hwnd, &client);
        self->PaintHost(dc, client, paint.rcPaint);
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        POINT at = point;  // a wheel's point is the screen's
        ScreenToClient(hwnd, &at);
        self->OnWheel(at, GET_WHEEL_DELTA_WPARAM(wParam), message == WM_MOUSEHWHEEL);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
        self->OnPress(point, message == WM_MBUTTONDOWN);
        if (GetFocus() == self->edit_ && self->HitAt(point).part != Part::Field) {
            SetFocus(hwnd);  // a click past the field is done with it
        }
        return 0;
    case WM_MOUSEMOVE:
        self->OnMove(point, (wParam & MK_LBUTTON) != 0);
        return 0;
    case WM_MOUSELEAVE:
        self->tracking_ = false;
        self->SetHot({});
        return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
        self->OnRelease(point, message == WM_MBUTTONUP);
        return 0;
    case WM_RBUTTONUP:
        self->OnMenu(point);
        return 0;
    case WM_CAPTURECHANGED:
        self->pressed_ = {};
        self->dragging_ = false;
        if (std::exchange(self->dragged_, false)) {
            self->SaveMarks();
        }
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_CHAR:
        if (self->OnHostKey(message, wParam)) {
            return 0;
        }
        break;
    case WM_SYSCHAR:
        return 0;  // no menu here to beep about it
    case WM_COMMAND:
        if (LOWORD(wParam) == 1 && HIWORD(wParam) == EN_CHANGE) {
            self->OnTyped();
            return 0;
        }
        break;
    case WM_TIMER:
        if (wParam == kBrowserLoadTimer) {
            self->TickLoading();
        } else if (wParam == kBrowserHistoryTimer) {
            self->SaveHistoryNow();
        } else if (wParam == kBrowserNoteTimer) {
            KillTimer(hwnd, kBrowserNoteTimer);
            std::erase_if(self->downloads_, [](const Download& item) { return item.state == Download::State::Note; });
            self->ShelfChanged();
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && reinterpret_cast<HWND>(wParam) == hwnd) {  // the children's bubble up here too
            POINT cursor{};
            GetCursorPos(&cursor);
            ScreenToClient(hwnd, &cursor);
            const Part part = self->HitAt(cursor).part;
            if (part != Part::None) {
                SetCursor(LoadCursorW(nullptr, part == Part::Field ? IDC_IBEAM : IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            self->CloseSuggestions();
        }
        break;
    case WM_DPICHANGED:
        self->ApplyFont();
        self->Changed();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void BrowserView::NoteUserFailure(const std::string& why, HRESULT code) {
    std::string text = why;
    if (FAILED(code)) {
        text += std::format(" (0x{:08X})", static_cast<unsigned>(code));
    }
    {
        std::lock_guard lock(mutex_);
        userFailure_ = text;
    }
    JournalWrite("браузер", ToWide(text));
    if (host_ != nullptr) {
        InvalidateRect(host_, nullptr, FALSE);
    }
}

void BrowserView::Create() {
    if (controller_ || creating_) {
        return;
    }
    EnsureHost();
    if (host_ == nullptr) {
        Fail("Окно браузера не создалось", E_FAIL);
        return;
    }
    creating_ = true;
    wchar_t local[MAX_PATH]{};
    const DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (got == 0 || got >= MAX_PATH) {
        if (GetTempPathW(MAX_PATH, local) == 0) {
            Fail("Нет папки для данных браузера", E_FAIL);
            return;
        }
    }
    // AIC_BROWSER_PROFILE lets a gallery check use its own folder while the installed client holds the real one.
    // The tool's page is a second folder, so a page it opens never shares the person's cookies.
    std::filesystem::path userFolder = std::filesystem::path(local) / L"AIControls" / L"browser-view";
    std::filesystem::path toolFolder = std::filesystem::path(local) / L"AIControls" / L"browser-tool";
    wchar_t profileOverride[MAX_PATH]{};
    if (const DWORD over = GetEnvironmentVariableW(L"AIC_BROWSER_PROFILE", profileOverride, MAX_PATH);
        over > 0 && over < MAX_PATH) {
        userFolder = profileOverride;
        toolFolder = std::wstring(profileOverride) + L"-tool";
    }
    std::error_code userError;
    std::error_code toolError;
    std::filesystem::create_directories(userFolder, userError);
    std::filesystem::create_directories(toolFolder, toolError);
    const bool userOk = !userError;
    const bool toolOk = !toolError;
    const std::wstring userData = userFolder.wstring();
    const std::wstring toolData = toolFolder.wstring();
    if (!userOk) {
        NoteUserFailure("Не удалось создать папку браузера",
                        HRESULT_FROM_WIN32(static_cast<unsigned long>(userError.value())));
    }
    if (!toolOk) {
        Fail("Не удалось создать папку браузера",
             HRESULT_FROM_WIN32(static_cast<unsigned long>(toolError.value())));
        if (userOk) {
            BeginEnvironment(userData, false);
        }
        return;
    }
    {
        std::lock_guard lock(mutex_);
        failure_.clear();
        if (userOk) {
            userFailure_.clear();
        }
    }
    BeginEnvironment(toolData, true);
    if (userOk) {
        BeginEnvironment(userData, false);
    }
}

void BrowserView::Adopt(ICoreWebView2Controller* controller, ICoreWebView2* view, ICoreWebView2Environment* opener) {
    controller->put_IsVisible(FALSE);
    wil::com_ptr<ICoreWebView2Controller2> colored;
    if (SUCCEEDED(controller->QueryInterface(IID_PPV_ARGS(colored.put())))) {
        colored->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 0x12, 0x12, 0x13});
    }
    wil::com_ptr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(view->get_Settings(settings.put()))) {
        settings->put_IsStatusBarEnabled(FALSE);
    }
    Arm(view, opener);
    WatchAddress(view);
    EventRegistrationToken token{};
    controller->add_AcceleratorKeyPressed(  // the browser's own keys, while the page has them
        Microsoft::WRL::Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
            [this](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* args) {
                COREWEBVIEW2_KEY_EVENT_KIND kind{};
                UINT key = 0;
                if (shutdown_ || FAILED(args->get_KeyEventKind(&kind)) || FAILED(args->get_VirtualKey(&key)) ||
                    (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)) {
                    return S_OK;
                }
                const auto down = [](int code) { return (GetKeyState(code) & 0x8000) != 0; };
                if (Shortcut(key, down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU), true)) {
                    args->put_Handled(TRUE);
                }
                return S_OK;
            })
            .Get(),
        &token);
    controller->add_ZoomFactorChanged(  // the field says so when it is not 100 %
        Microsoft::WRL::Callback<ICoreWebView2ZoomFactorChangedEventHandler>(
            [this](ICoreWebView2Controller* sender, IUnknown*) {
                if (!shutdown_ && sender != nullptr && sender == ActiveController()) {
                    LayoutPage();
                    InvalidateBar();
                }
                return S_OK;
            })
            .Get(),
        &token);
}

void BrowserView::BeginEnvironment(const std::wstring& data, bool tool) {
    const HRESULT started = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, data.c_str(), nullptr,
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this, tool](HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
                if (shutdown_) {
                    return S_OK;
                }
                if (FAILED(result) || environment == nullptr) {
                    const HRESULT code = FAILED(result) ? result : E_FAIL;
                    if (tool) {
                        Fail("Нужен WebView2 (Microsoft Edge): среда не создалась", code);
                    } else {
                        NoteUserFailure("Нужен WebView2 (Microsoft Edge): среда не создалась", code);
                    }
                    return S_OK;
                }
                if (!tool) {
                    environment_ = environment;
                    for (size_t i = 0; i < extras_.size(); ++i) {  // a tab opened while this was still starting
                        CreateExtra(i);
                    }
                    return S_OK;
                }
                toolEnvironment_ = environment;  // before the controller: its callback can run at once
                const HRESULT creating = environment->CreateCoreWebView2Controller(
                    host_, Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                 [this](HRESULT created, ICoreWebView2Controller* controller) -> HRESULT {
                                     if (shutdown_) {
                                         if (controller != nullptr) {
                                             controller->Close();
                                         }
                                         return S_OK;
                                     }
                                     if (FAILED(created) || controller == nullptr) {
                                         Fail("Окно браузера не создалось", FAILED(created) ? created : E_FAIL);
                                         return S_OK;
                                     }
                                     controller_ = controller;
                                     controller_->get_CoreWebView2(view_.put());
                                     if (!view_) {
                                         controller_.reset();
                                         Fail("Окно браузера не создалось", E_FAIL);
                                         return S_OK;
                                     }
                                     Adopt(controller_.get(), view_.get(), toolEnvironment_.get());
                                     EventRegistrationToken token{};
                                     if (SUCCEEDED(view_->GetDevToolsProtocolEventReceiver(L"Page.loadEventFired",
                                                                                           loadReceiver_.put()))) {
                                         loadReceiver_->add_DevToolsProtocolEventReceived(
                                             Microsoft::WRL::Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
                                                 [this](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs*) {
                                                     {
                                                         std::lock_guard lock(mutex_);
                                                         ++events_["Page.loadEventFired"];
                                                     }
                                                     changed_.notify_all();
                                                     return S_OK;
                                                 })
                                                 .Get(),
                                             &token);
                                     }
                                     if (page_ == 0 && !pending_.empty()) {
                                         view_->Navigate(pending_.c_str());
                                         pending_.clear();
                                     } else {
                                         view_->Navigate(L"about:blank");
                                     }
                                     creating_ = false;
                                     {
                                         std::lock_guard lock(mutex_);
                                         ready_ = true;
                                         fresh_ = true;
                                         failure_.clear();
                                     }
                                     changed_.notify_all();
                                     if (shown_ && show_) {
                                         show_();  // the page gets its place
                                     }
                                     // ApplyPlace skips the layout when the host was already sitting at this rect,
                                     // which is the usual case: the tab opened before the page finished starting.
                                     Changed();
                                     if (focusBar_) {
                                         // Not when the field has the keys already: what is being typed would be selected and lost.
                                         const HWND focus = GetFocus();
                                         if (focus == nullptr || focus == window_ || focus == host_) {
                                             EnterAddress();
                                         }
                                         focusBar_ = false;
                                     }
                                     return S_OK;
                                 })
                                 .Get());
                if (FAILED(creating)) {
                    Fail("Окно браузера не создалось", creating);
                }
                return S_OK;
            })
            .Get());
    if (FAILED(started)) {
        if (tool) {
            Fail("Нужен WebView2 (Microsoft Edge)", started);
        } else {
            NoteUserFailure("Нужен WebView2 (Microsoft Edge)", started);
        }
    }
}

void BrowserView::Want(bool on) {
    shown_ = on;
    if (on) {
        Post([this] { Create(); });
    }
}

void BrowserView::Start() {
    Post([this] { Create(); });  // does nothing when it has started; `shown_` stays as it was, so no "Браузер" tab appears
}

void BrowserView::Place(const RECT& bounds, bool visible) {
    bounds_ = bounds;
    placeVisible_ = visible;
    ApplyPlace();
}

void BrowserView::Blank() {
    shown_ = false;
    placeVisible_ = false;
    if (!toolDrives_) {
        KeepClosed(closed_, PageAddress(0));
    }
    toolDrives_ = false;
    DropQuestions(0);
    live_[0].target.clear();
    pending_.clear();
    if (view_) {
        view_->Navigate(L"about:blank");
    }
    // The tool's page goes blank. A tab the person opened keeps its address.
    if (page_ == 0) {
        focusPage_ = false;
        LeaveAddress();
    }
    CloseSuggestions();
    if (controller_) {
        controller_->put_IsVisible(FALSE);
    }
    for (ExtraPage& page : extras_) {
        if (page.controller) {
            page.controller->put_IsVisible(FALSE);
        }
    }
    if (host_ != nullptr) {
        ShowWindow(host_, SW_HIDE);
    }
}

void BrowserView::Shutdown() {
    shutdown_ = true;
    DropQuestions(-1);
    downloads_.clear();
    SaveHistoryNow();
    EndRename(false);
    for (HWND* made : {&suggest_, &tip_}) {
        if (*made != nullptr) {
            DestroyWindow(std::exchange(*made, nullptr));
        }
    }
    for (ExtraPage& page : extras_) {
        if (page.controller) {
            page.controller->Close();
        }
        page.controller.reset();
        page.view.reset();
    }
    titles_.clear();
    if (controller_) {
        controller_->Close();  // the browser processes go with it; the host goes after
    }
    loadReceiver_.reset();
    view_.reset();
    controller_.reset();
    if (edit_ != nullptr) {
        RemoveWindowSubclass(edit_, EditProc, 1);
        edit_ = nullptr;
    }
    if (host_ != nullptr) {
        SetWindowLongPtrW(host_, GWLP_USERDATA, 0);  // its last messages find nothing of this
        DestroyWindow(host_);
        host_ = nullptr;
    }
    for (HFONT* made : {&font_, &boldFont_, &chipFont_, &monoFont_, &tileFont_}) {
        if (*made != nullptr) {
            DeleteObject(*made);
            *made = nullptr;
        }
    }
    icons_.clear();  // GDI+ bitmaps, before GDI+ goes
    if (field_ != nullptr) {
        DeleteObject(field_);
        field_ = nullptr;
    }
    if (ground_ != nullptr) {
        DeleteObject(ground_);
        ground_ = nullptr;
    }
    if (gdip_ != 0) {
        Gdiplus::GdiplusShutdown(gdip_);
        gdip_ = 0;
    }
}

bool BrowserView::Ready(bool& fresh, std::string& error, const std::atomic<bool>& cancel) {
    {
        std::lock_guard lock(mutex_);
        if (!ready_) {
            failure_.clear();
        }
    }
    shown_ = true;
    if (!Post([this] {
            toolDrives_ = true;
            Create();
            if (show_) {
                show_();
            }
            if (page_ == 0) {
                Changed();  // the start page makes way for the agent's
            }
        })) {
        error = "Окно клиента закрыто";
        return false;
    }
    std::unique_lock lock(mutex_);
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (!ready_ && failure_.empty()) {
        if (cancel) {
            error = "Остановлено";
            return false;
        }
        if (std::chrono::steady_clock::now() >= until) {
            error = "Браузер не запустился за 30 секунд";
            return false;
        }
        changed_.wait_for(lock, 100ms);
    }
    if (!ready_) {
        error = failure_;
        return false;
    }
    fresh = fresh_;
    fresh_ = false;
    return true;
}

bool BrowserView::Call(const std::string& method, const Json& params, Json& result, std::string& error,
                       const std::atomic<bool>& cancel, std::chrono::seconds timeout) {
    struct State {
        std::mutex mutex;
        std::condition_variable done;
        bool finished = false;
        HRESULT code = S_OK;
        std::string json;
    };
    auto state = std::make_shared<State>();
    const auto finish = [state](HRESULT code, std::string json) {
        {
            std::lock_guard lock(state->mutex);
            state->code = code;
            state->json = std::move(json);
            state->finished = true;
        }
        state->done.notify_all();
    };
    const std::wstring name = ToWide(method);
    const std::wstring body = ToWide(params.dump(-1, ' ', false, Json::error_handler_t::replace));
    if (!Post([this, finish, name, body] {
            if (!view_) {
                finish(E_FAIL, {});
                return;
            }
            const HRESULT sent = view_->CallDevToolsProtocolMethod(
                name.c_str(), body.c_str(),
                Microsoft::WRL::Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
                    [finish](HRESULT code, LPCWSTR json) {
                        finish(code, json != nullptr ? ToUtf8(json) : std::string());
                        return S_OK;
                    })
                    .Get());
            if (FAILED(sent)) {
                finish(sent, {});
            }
        })) {
        error = "Окно клиента закрыто";
        return false;
    }
    std::unique_lock lock(state->mutex);
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (!state->finished) {
        if (cancel) {
            error = "Остановлено";
            return false;
        }
        if (std::chrono::steady_clock::now() >= until) {
            error = method + ": браузер не ответил";
            return false;
        }
        state->done.wait_for(lock, 100ms);
    }
    if (FAILED(state->code)) {
        error = method + ": ошибка DevTools (" + std::format("0x{:08X}", static_cast<unsigned>(state->code)) + ")";
        return false;
    }
    result = state->json.empty() ? Json::object() : Json::parse(state->json, nullptr, false);
    if (result.is_discarded()) {
        result = Json::object();
    }
    return true;
}

bool BrowserView::WaitEvent(const std::string& method, std::chrono::seconds timeout, const std::atomic<bool>& cancel) {
    std::unique_lock lock(mutex_);
    const auto until = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (int& count = events_[method]; count > 0) {
            --count;
            return true;
        }
        if (cancel || std::chrono::steady_clock::now() >= until) {
            return false;
        }
        changed_.wait_for(lock, 100ms);
    }
}

void BrowserView::Forget(const std::string& method) {
    std::lock_guard lock(mutex_);
    events_[method] = 0;
}

bool BrowserView::Close() {
    const bool was = shown_.exchange(false);
    Post([this] {
        Blank();
        if (hide_) {
            hide_();
        }
    });
    return was;
}

BrowserView::Status BrowserView::State() {
    if (page_ > 0) {
        const size_t index = static_cast<size_t>(page_ - 1);
        if (index < extras_.size() && extras_[index].view) {
            return {true, {}};
        }
        std::lock_guard lock(mutex_);
        if (!environment_ && !userFailure_.empty()) {  // the person's folder failed; the tool's page is separate
            return {false, userFailure_};
        }
        return {false, {}};
    }
    std::lock_guard lock(mutex_);
    return {ready_, failure_};
}

void BrowserView::ParentMoved() {
    ApplyPlace();
}

std::wstring BrowserView::PageAddress(int slot) const {
    ICoreWebView2* view = ViewOf(slot);
    if (view == nullptr) {
        return {};
    }
    wil::unique_cotaskmem_string source;
    if (FAILED(view->get_Source(&source)) || source == nullptr || wcscmp(source.get(), L"about:blank") == 0) {
        return {};
    }
    return source.get();
}

ICoreWebView2* BrowserView::ViewOf(int slot) const {
    if (slot <= 0) {
        return view_.get();
    }
    const size_t index = static_cast<size_t>(slot - 1);
    return index < extras_.size() ? extras_[index].view.get() : nullptr;
}

ICoreWebView2Controller* BrowserView::ActiveController() const {
    if (page_ <= 0) {
        return controller_.get();
    }
    const size_t index = static_cast<size_t>(page_ - 1);
    return index < extras_.size() ? extras_[index].controller.get() : nullptr;
}

void BrowserView::WatchAddress(ICoreWebView2* view) {
    if (view == nullptr) {
        return;
    }
    EventRegistrationToken token{};
    view->add_HistoryChanged(  // the arrows light or dim with the page's history
        Microsoft::WRL::Callback<ICoreWebView2HistoryChangedEventHandler>(
            [this](ICoreWebView2* sender, IUnknown*) {
                if (sender != nullptr && sender == ActiveView()) {
                    InvalidateBar();
                }
                return S_OK;
            })
            .Get(),
        &token);
    view->add_SourceChanged(
        Microsoft::WRL::Callback<ICoreWebView2SourceChangedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) {
                const int slot = SlotOf(sender);
                if (slot < 0 || shutdown_) {
                    return S_OK;
                }
                // Not on a blank one: a page just made says about:blank first, and the person's address waits for it.
                const bool there = !PageAddress(slot).empty();
                if (there) {
                    Live& live = live_[slot];
                    live.target.clear();
                    live.bare = false;
                }
                ReadTitle(sender);
                if (slot == page_) {
                    Changed();  // the field, the star and the lit bookmark follow the page
                    if (there && focusPage_) {
                        FocusPage();
                    }
                }
                return S_OK;
            })
            .Get(),
        &token);
    view->add_DocumentTitleChanged(
        Microsoft::WRL::Callback<ICoreWebView2DocumentTitleChangedEventHandler>(
            [this](ICoreWebView2* sender, IUnknown*) {
                ReadTitle(sender);
                const int slot = SlotOf(sender);
                if (slot < 0 || shutdown_ || (slot == 0 ? toolDrives_ : !live_[slot].personal)) {
                    return S_OK;
                }
                if (NameVisit(visits_, PageAddress(slot), PageTitle(slot))) {
                    HistoryChanged();
                }
                return S_OK;
            })
            .Get(),
        &token);
    view->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) {
                const int slot = SlotOf(sender);
                UINT64 id = 0;
                if (slot < 0 || shutdown_ || FAILED(args->get_NavigationId(&id))) {
                    return S_OK;
                }
                Live& live = live_[slot];
                if (id != live.navigation) {
                    return S_OK;  // given up for a newer one, which is still on its way
                }
                BOOL good = FALSE;
                COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                args->get_IsSuccess(&good);
                args->get_WebErrorStatus(&status);
                live.loading = false;
                live.until = GetTickCount64();
                // A site's own "not found" page is a page too: it came, whatever the engine calls it.
                int answer = 0;
                if (wil::com_ptr<ICoreWebView2NavigationCompletedEventArgs2> more;
                    SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(more.put())))) {
                    more->get_HttpStatusCode(&answer);
                }
                live.failed = !good && answer < 400 && status != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED &&
                              status != COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED;
                live.target.clear();
                if (good) {
                    RecordVisit(slot);
                }
                if (slot == page_) {
                    Changed();
                }
                return S_OK;
            })
            .Get(),
        &token);
    WatchIcon(view);
}

void BrowserView::Arm(ICoreWebView2* view, ICoreWebView2Environment* opener) {
    if (view == nullptr) {
        return;
    }
    EventRegistrationToken token{};
    // Nothing the page does on its own may land on this computer or the home network.
    view->add_NavigationStarting(
        Microsoft::WRL::Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this](ICoreWebView2* sender, ICoreWebView2NavigationStartingEventArgs* args) {
                wil::unique_cotaskmem_string uri;
                const std::string url = SUCCEEDED(args->get_Uri(&uri)) && uri ? ToUtf8(uri.get()) : std::string{};
                const int slot = SlotOf(sender);
                if (!MayNavigateTo(url)) {
                    args->put_Cancel(TRUE);
                    if (slot >= 0 && !live_[slot].target.empty()) {  // the person's own address: it says why nothing came
                        live_[slot].target.clear();
                        const bool local = (url.starts_with("http://") || url.starts_with("https://")) && LocalBrowserAddress(url);
                        Post([this, local] {
                            ShelfNote(local ? L"Локальные адреса здесь не открываются" : L"Такой адрес здесь не открывается");
                            Changed();
                        });
                    }
                    return S_OK;
                }
                if (slot < 0 || url == "about:blank") {
                    return S_OK;
                }
                Live& live = live_[slot];
                BOOL redirected = FALSE;
                args->get_IsRedirected(&redirected);
                if (!redirected || !live.loading) {
                    live.since = GetTickCount64();
                }
                args->get_NavigationId(&live.navigation);
                live.loading = true;
                live.failed = false;
                live.until = 0;
                if (slot == page_ && host_ != nullptr) {
                    SetTimer(host_, kBrowserLoadTimer, 33, nullptr);
                    InvalidateBar();
                }
                return S_OK;
            })
            .Get(),
        &token);
    view->add_NewWindowRequested(
        Microsoft::WRL::Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [this, view, opener = wil::com_ptr<ICoreWebView2Environment>(opener)](
                ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
                wil::unique_cotaskmem_string uri;
                const bool allowed = SUCCEEDED(args->get_Uri(&uri)) && uri && MayNavigate(ToUtf8(uri.get()));
                if (!allowed) {
                    args->put_Handled(TRUE);
                } else if (opener && host_ != nullptr && !shutdown_) {
                    // A real window tied to the page that opened it, on that page's own profile: a sign-in
                    // answers through window.opener. The tool's popup stays out of the person's cookies.
                    OpenPopup(args, opener.get());
                } else {
                    args->put_Handled(TRUE);
                    view->Navigate(uri.get());
                }
                return S_OK;
            })
            .Get(),
        &token);
    view->add_WindowCloseRequested(
        Microsoft::WRL::Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
            [this](ICoreWebView2* sender, IUnknown*) {
                CloseRequested(sender);
                return S_OK;
            })
            .Get(),
        &token);
    wil::com_ptr<ICoreWebView2_4> four;
    if (SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(four.put())))) {
        four->add_DownloadStarting(  // a file lands in Downloads only after the person says yes (the agent's page too)
            Microsoft::WRL::Callback<ICoreWebView2DownloadStartingEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2DownloadStartingEventArgs* args) {
                    OnDownload(sender, args);
                    return S_OK;
                })
                .Get(),
            &token);
    }
}

void BrowserView::CreateExtra(size_t index) {
    if (!environment_ || host_ == nullptr || index >= extras_.size()) {
        return;
    }
    ExtraPage& page = extras_[index];
    if (page.closed || page.controller || page.opening) {
        return;
    }
    page.opening = true;
    const int slot = static_cast<int>(index) + 1;
    const HRESULT creating = environment_->CreateCoreWebView2Controller(
        host_, Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                   [this, index, slot](HRESULT created, ICoreWebView2Controller* controller) -> HRESULT {
                       if (index >= extras_.size()) {
                           if (controller != nullptr) {
                               controller->Close();
                           }
                           return S_OK;
                       }
                       ExtraPage& arrived = extras_[index];
                       arrived.opening = false;
                       if (shutdown_ || arrived.closed || FAILED(created) || controller == nullptr) {
                           if (controller != nullptr) {
                               controller->Close();
                           }
                           if (host_ != nullptr) {
                               InvalidateRect(host_, nullptr, FALSE);
                           }
                           return S_OK;
                       }
                       arrived.controller = controller;
                       arrived.controller->get_CoreWebView2(arrived.view.put());
                       if (!arrived.view) {
                           arrived.controller->Close();
                           arrived.controller.reset();
                           return S_OK;
                       }
                       Adopt(arrived.controller.get(), arrived.view.get(), environment_.get());
                       const std::wstring first = std::exchange(arrived.pending, {});
                       arrived.view->Navigate(first.empty() ? L"about:blank" : first.c_str());
                       Changed();
                       return S_OK;
                   })
                   .Get());
    if (FAILED(creating)) {
        page.opening = false;
    }
}

void BrowserView::SetPopupHooks(std::function<void(int)> opened, std::function<void(int)> closed) {
    popupOpened_ = std::move(opened);
    popupClosed_ = std::move(closed);
}

void BrowserView::SetTitleHook(std::function<void()> changed) {
    titleChanged_ = std::move(changed);
}

// Read on every paint and layout, so the engine is asked only when a page says its title or address changed.
std::wstring BrowserView::PageTitle(int slot) const {
    ICoreWebView2* view = ViewOf(slot);
    if (view == nullptr) {
        return {};
    }
    const auto found = titles_.find(view);
    return found == titles_.end() ? std::wstring{} : found->second;
}

void BrowserView::ReadTitle(ICoreWebView2* view) {
    if (view == nullptr) {
        return;
    }
    titles_[view] = TitleOf(view);
    if (titleChanged_) {
        titleChanged_();
    }
}

std::wstring BrowserView::TitleOf(ICoreWebView2* view) {
    wil::unique_cotaskmem_string source;
    std::wstring address;
    if (SUCCEEDED(view->get_Source(&source)) && source != nullptr && wcscmp(source.get(), L"about:blank") != 0) {
        address = source.get();
    }
    if (address.empty()) {
        return {};  // a blank page: the tab keeps its plain name
    }
    wil::unique_cotaskmem_string title;
    if (SUCCEEDED(view->get_DocumentTitle(&title)) && title != nullptr && title.get()[0] != L'\0') {
        std::wstring text = title.get();
        // The engine gives the address as the title while the page has none.
        if (text != address) {
            return text;
        }
    }
    // The host of the address: "https://www.example.com/a" -> "example.com".
    const size_t scheme = address.find(L"://");
    if (scheme == std::wstring::npos) {
        return address;
    }
    size_t start = scheme + 3;
    size_t end = address.find_first_of(L"/?#", start);
    std::wstring host = address.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
    if (host.starts_with(L"www.")) {
        host.erase(0, 4);
    }
    return host;
}

// The page asked for a new window. It gets a page of its own (a slot after the person's tabs) that
// the engine builds as that window, so that window.opener and postMessage keep working.
void BrowserView::OpenPopup(ICoreWebView2NewWindowRequestedEventArgs* args, ICoreWebView2Environment* opener) {
    if (opener == nullptr) {
        args->put_Handled(TRUE);
        return;
    }
    wil::com_ptr<ICoreWebView2Deferral> deferral;
    if (FAILED(args->GetDeferral(deferral.put()))) {
        args->put_Handled(TRUE);
        return;
    }
    wil::com_ptr<ICoreWebView2NewWindowRequestedEventArgs> request(args);
    wil::com_ptr<ICoreWebView2Environment> environment(opener);
    extras_.push_back({});
    const size_t index = extras_.size() - 1;
    const int slot = static_cast<int>(index) + 1;
    extras_[index].opening = true;
    live_[slot] = {};
    live_[slot].popup = true;
    live_[slot].personal = opener == environment_.get();
    const HRESULT creating = environment->CreateCoreWebView2Controller(
        host_, Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                   [this, index, slot, deferral, request, environment](HRESULT created, ICoreWebView2Controller* controller) -> HRESULT {
                       auto giveUp = [&] {
                           request->put_Handled(TRUE);
                           deferral->Complete();
                           if (index < extras_.size()) {
                               extras_[index].opening = false;
                               extras_[index].closed = true;
                           }
                           if (controller != nullptr) {
                               controller->Close();
                           }
                           if (!shutdown_ && popupClosed_ && index < extras_.size()) {
                               popupClosed_(slot);
                           }
                       };
                       if (index >= extras_.size() || shutdown_ || FAILED(created) || controller == nullptr) {
                           giveUp();
                           return S_OK;
                       }
                       ExtraPage& arrived = extras_[index];
                       arrived.opening = false;
                       arrived.controller = controller;
                       arrived.controller->get_CoreWebView2(arrived.view.put());
                       if (!arrived.view) {
                           arrived.controller.reset();
                           giveUp();
                           return S_OK;
                       }
                       Adopt(arrived.controller.get(), arrived.view.get(), environment.get());
                       request->put_NewWindow(arrived.view.get());
                       request->put_Handled(TRUE);
                       deferral->Complete();
                       if (popupOpened_) {
                           popupOpened_(slot);  // the tab appears and shows this page
                       } else {
                           ShowPage(slot);
                       }
                       Changed();
                       return S_OK;
                   })
                   .Get());
    if (FAILED(creating)) {
        extras_[index].opening = false;
        extras_[index].closed = true;
        args->put_Handled(TRUE);
        deferral->Complete();
        if (popupClosed_) {
            popupClosed_(slot);
        }
    }
}

// window.close() from a page: drop its tab, but not inside the engine's own event.
void BrowserView::CloseRequested(ICoreWebView2* view) {
    if (view == nullptr || view == view_.get() || shutdown_) {
        return;  // the tool's page is not closed by a page
    }
    for (size_t i = 0; i < extras_.size(); ++i) {
        if (extras_[i].view.get() == view) {
            const int slot = static_cast<int>(i) + 1;
            Post([this, slot] {
                if (popupClosed_) {
                    popupClosed_(slot);
                } else {
                    ClosePage(slot);
                }
            });
            return;
        }
    }
}

int BrowserView::AddPage() {
    EnsureHost();
    extras_.push_back({});
    const int slot = static_cast<int>(extras_.size());
    live_[slot] = {};
    live_[slot].personal = true;
    if (environment_) {
        CreateExtra(static_cast<size_t>(slot - 1));
    }
    ShowPage(slot);
    return slot;
}

void BrowserView::ShowPage(int slot) {
    slot = (std::max)(slot, 0);
    if (slot == page_) {
        LayoutPage();
        InvalidateBar();
        return;
    }
    EndRename(true);
    CloseSuggestions();
    editing_ = false;
    focusPage_ = false;
    startSeen_ = -1;
    startScroll_ = 0;
    pressed_ = {};
    dragging_ = dragged_ = false;
    page_ = slot;
    if (const auto live = live_.find(slot); live != live_.end() && live->second.loading && host_ != nullptr) {
        SetTimer(host_, kBrowserLoadTimer, 33, nullptr);
    }
    Changed();
}

void BrowserView::ClosePage(int slot) {
    if (slot <= 0) {
        return;
    }
    const size_t index = static_cast<size_t>(slot - 1);
    if (index >= extras_.size()) {
        return;
    }
    DropQuestions(slot);
    if (const auto live = live_.find(slot); live != live_.end() && live->second.personal && !live->second.popup) {
        KeepClosed(closed_, PageAddress(slot));
    }
    ExtraPage& page = extras_[index];
    page.closed = true;
    if (page.controller) {
        page.controller->Close();
    }
    titles_.erase(page.view.get());  // keyed by the pointer: a later page may get the same address
    page.controller.reset();
    page.view.reset();
    live_.erase(slot);
    // Leave page_ on this slot. The next ShowPage sees the change and lays the bar out anew;
    // zeroing it here would keep the closed page's address on the tool's tab.
}

}  // namespace aic
