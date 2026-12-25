#include "app/toast.h"

#include <propidl.h>
#include <propkey.h>
#include <propvarutil.h>

// propkey.h only declares these unless INITGUID is set, and propsys.lib does not define them.
EXTERN_C const PROPERTYKEY PKEY_AppUserModel_ID = INIT_PKEY_AppUserModel_ID;
EXTERN_C const PROPERTYKEY PKEY_AppUserModel_ToastActivatorCLSID = INIT_PKEY_AppUserModel_ToastActivatorCLSID;
#include <roapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <windows.data.xml.dom.h>
#include <windows.ui.notifications.h>
#include <NotificationActivationCallback.h>

#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <wil/resource.h>

#include <chrono>
#include <mutex>
#include <string>

namespace aic {
namespace {

// The shortcut's System.AppUserModel.ToastActivatorCLSID. Fixed: a click after an update still finds this class.
constexpr GUID kActivatorClsid = {
    0x5AC4EBF9, 0x5B2D, 0x4C9C, {0x9B, 0xAF, 0x39, 0xF6, 0xFB, 0xDB, 0x72, 0x44}};

// Without a registered activator, Windows starts the shortcut's exe for a click and a second window opens.
// The running process registers this class; COM delivers the click here instead of launching again.
class Activator final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                            INotificationActivationCallback> {
 public:
    IFACEMETHODIMP Activate(LPCWSTR /*appUserModelId*/, LPCWSTR invokedArgs,
                            const NOTIFICATION_USER_INPUT_DATA* /*data*/, ULONG /*count*/) override;
};

class Factory final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                          IClassFactory> {
 public:
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        *object = nullptr;
        if (outer != nullptr) {
            return CLASS_E_NOAGGREGATION;
        }
        auto made = Microsoft::WRL::Make<Activator>();
        return made ? made.CopyTo(iid, object) : E_OUTOFMEMORY;
    }

    IFACEMETHODIMP LockServer(BOOL) override { return S_OK; }
};

std::mutex g_mu;
HWND g_hwnd = nullptr;
bool g_deliver = false;  // until the chat list is loaded, a click is only remembered
std::string g_pending;
Microsoft::WRL::ComPtr<IClassFactory> g_factory;
DWORD g_cookie = 0;

std::wstring ExePath() {
    std::wstring path(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length);
    return path;
}

bool InstalledCopy() {
    wil::unique_cotaskmem_string local;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, local.put()))) {
        return false;
    }
    const std::wstring prefix = std::wstring(local.get()) + L"\\Programs\\AIControls\\";
    const std::wstring exe = ExePath();
    return exe.size() >= prefix.size() && CompareStringOrdinal(exe.c_str(), static_cast<int>(prefix.size()),
                                                                prefix.c_str(), static_cast<int>(prefix.size()),
                                                                TRUE) == CSTR_EQUAL;
}

std::wstring EscapeXml(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (const wchar_t c : text) {
        switch (c) {
        case L'&':
            out += L"&amp;";
            break;
        case L'<':
            out += L"&lt;";
            break;
        case L'>':
            out += L"&gt;";
            break;
        case L'"':
            out += L"&quot;";
            break;
        case L'\'':
            out += L"&apos;";
            break;
        default:
            if (c >= 0x20 || c == L'\t') {
                out += c;
            }
            break;
        }
    }
    return out;
}

// Tag is 16 characters and group is 64, and a group may not be empty. One group per chat, one tag, so the next
// notice for that chat replaces the one still sitting in Action Center.
std::wstring GroupOf(std::string_view session) {
    std::wstring group;
    group.reserve(session.size());
    for (const unsigned char c : session) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            group.push_back(static_cast<wchar_t>(c));
        }
    }
    if (group.empty()) {
        group = L"chat";
    }
    if (group.size() > 64) {
        group.resize(64);
    }
    return group;
}

std::string Ascii(std::wstring_view text) {
    std::string out;
    out.reserve(text.size());
    for (const wchar_t c : text) {
        if (c == 0) {
            break;
        }
        if (c < 128) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

void PostOpen(HWND hwnd, std::string session) {
    auto owned = std::make_unique<std::string>(std::move(session));
    if (PostMessageW(hwnd, kToastOpen, 0, reinterpret_cast<LPARAM>(owned.get()))) {
        owned.release();
    }
}

// A click before the chat list exists is stored. A later click is posted: SendMessage from here would deadlock,
// the callback runs on the window's thread.
void Deliver(std::string session) {
    const bool quiet = session.starts_with("remind:done:") || session.starts_with("remind:later:");
    HWND hwnd = nullptr;
    bool post = false;
    {
        const std::lock_guard lock(g_mu);
        hwnd = g_hwnd;
        if (!g_deliver || g_hwnd == nullptr) {
            g_pending = std::move(session);
        } else {
            post = true;
        }
    }
    if (hwnd != nullptr && !quiet) {
        // The click is what Windows treats as a user action, so the raise is allowed from here and from nowhere later.
        if (IsIconic(hwnd)) {
            ShowWindow(hwnd, SW_RESTORE);
        }
        SetForegroundWindow(hwnd);
    }
    if (post) {
        PostOpen(hwnd, std::move(session));
    }
}

void StampLink(const std::wstring& path, bool create) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        return;
    }
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(link.As(&file))) {
        return;
    }
    const bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (exists) {
        if (FAILED(file->Load(path.c_str(), STGM_READWRITE))) {
            return;
        }
        wchar_t target[MAX_PATH]{};
        WIN32_FIND_DATAW found{};
        if (FAILED(link->GetPath(target, MAX_PATH, &found, SLGP_RAWPATH))) {
            return;
        }
        const wchar_t* slash = wcsrchr(target, L'\\');
        const wchar_t* name = slash != nullptr ? slash + 1 : target;
        if (CompareStringOrdinal(name, -1, L"aicontrols.exe", -1, TRUE) != CSTR_EQUAL) {
            return;
        }
    } else if (!create) {
        return;
    } else if (FAILED(link->SetPath(ExePath().c_str()))) {
        return;
    }
    Microsoft::WRL::ComPtr<IPropertyStore> store;
    if (FAILED(link.As(&store))) {
        return;
    }
    if (exists) {  // stamped before: the file is not written again at every start
        PROPVARIANT oldId{};
        PROPVARIANT oldClsid{};
        const bool same = SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &oldId)) && oldId.vt == VT_LPWSTR &&
                          oldId.pwszVal != nullptr &&
                          CompareStringOrdinal(oldId.pwszVal, -1, kAppUserModelId, -1, FALSE) == CSTR_EQUAL &&
                          SUCCEEDED(store->GetValue(PKEY_AppUserModel_ToastActivatorCLSID, &oldClsid)) &&
                          oldClsid.vt == VT_CLSID && oldClsid.puuid != nullptr &&
                          IsEqualCLSID(*oldClsid.puuid, kActivatorClsid);
        PropVariantClear(&oldId);
        PropVariantClear(&oldClsid);
        if (same) {
            return;
        }
    }
    PROPVARIANT id{};
    if (SUCCEEDED(InitPropVariantFromString(kAppUserModelId, &id))) {
        store->SetValue(PKEY_AppUserModel_ID, id);
        PropVariantClear(&id);
    }
    PROPVARIANT clsid{};
    if (SUCCEEDED(InitPropVariantFromCLSID(kActivatorClsid, &clsid))) {
        store->SetValue(PKEY_AppUserModel_ToastActivatorCLSID, clsid);
        PropVariantClear(&clsid);
    }
    if (FAILED(store->Commit())) {
        return;
    }
    file->Save(path.c_str(), TRUE);
}

void StampShortcuts() {
    const bool create = InstalledCopy();
    const auto stamp = [&](REFKNOWNFOLDERID folder, bool mayCreate) {
        wil::unique_cotaskmem_string root;
        if (FAILED(SHGetKnownFolderPath(folder, 0, nullptr, root.put())) || root.get() == nullptr) {
            return;
        }
        StampLink(std::wstring(root.get()) + L"\\AIControls.lnk", mayCreate && create);
    };
    stamp(FOLDERID_Programs, true);
    stamp(FOLDERID_Desktop, false);
}

void RegisterActivatorKey() {
    wchar_t guid[64]{};
    if (StringFromGUID2(kActivatorClsid, guid, static_cast<int>(std::size(guid))) == 0) {
        return;
    }
    const std::wstring subkey = std::wstring(L"Software\\Classes\\CLSID\\") + guid + L"\\LocalServer32";
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr,
                        &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    const auto close = wil::scope_exit([key] { RegCloseKey(key); });
    const std::wstring command = L"\"" + ExePath() + L"\"";
    wchar_t current[MAX_PATH + 3]{};
    DWORD size = sizeof(current) - sizeof(wchar_t);
    const bool read = RegQueryValueExW(key, nullptr, nullptr, nullptr, reinterpret_cast<BYTE*>(current), &size) ==
                      ERROR_SUCCESS;
    if (read && CompareStringOrdinal(current, -1, command.c_str(), -1, TRUE) == CSTR_EQUAL) {
        return;
    }
    // A copy run from elsewhere (a build folder) does not take a notification's click from the installed one:
    // it writes itself in only when nothing is there yet or what is there is gone.
    if (read && !InstalledCopy()) {
        std::wstring target = current;
        if (target.size() >= 2 && target.front() == L'"') {
            target = target.substr(1, target.find(L'"', 1) - 1);
        }
        if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return;
        }
    }
    const DWORD bytes = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
    RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()), bytes);
}

struct RecentNotice {
    std::wstring heading;
    std::string session;
    std::chrono::steady_clock::time_point when{};
};

RecentNotice g_recent;

namespace xml = ABI::Windows::Data::Xml::Dom;
namespace notices = ABI::Windows::UI::Notifications;

constexpr wchar_t kAlarmGroup[] = L"remind";

Microsoft::WRL::ComPtr<xml::IXmlDocument> LoadToast(const std::wstring& text) {
    using Microsoft::WRL::Wrappers::HStringReference;
    Microsoft::WRL::ComPtr<IInspectable> inspectable;
    Microsoft::WRL::ComPtr<xml::IXmlDocument> document;
    Microsoft::WRL::ComPtr<xml::IXmlDocumentIO> loader;
    if (FAILED(RoActivateInstance(HStringReference(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument).Get(),
                                  &inspectable)) ||
        FAILED(inspectable.As(&document)) || FAILED(document.As(&loader)) ||
        FAILED(loader->LoadXml(HStringReference(text.c_str()).Get()))) {
        return {};
    }
    return document;
}

Microsoft::WRL::ComPtr<notices::IToastNotifier> Notifier() {
    using Microsoft::WRL::Wrappers::HStringReference;
    Microsoft::WRL::ComPtr<notices::IToastNotificationManagerStatics> manager;
    Microsoft::WRL::ComPtr<notices::IToastNotifier> notifier;
    if (FAILED(RoGetActivationFactory(
            HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(),
            IID_PPV_ARGS(&manager))) ||
        FAILED(manager->CreateToastNotifierWithId(HStringReference(kAppUserModelId).Get(), &notifier))) {
        return {};
    }
    return notifier;
}

bool ShowNow(const std::wstring& text, const std::wstring& tag, const std::wstring& group) {
    using Microsoft::WRL::Wrappers::HStringReference;
    const auto document = LoadToast(text);
    const auto notifier = Notifier();
    Microsoft::WRL::ComPtr<notices::IToastNotificationFactory> factory;
    Microsoft::WRL::ComPtr<notices::IToastNotification> toast;
    if (!document || !notifier ||
        FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotification).Get(),
                                      IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateToastNotification(document.Get(), &toast))) {
        return false;
    }
    Microsoft::WRL::ComPtr<notices::IToastNotification2> tagged;
    if (SUCCEEDED(toast.As(&tagged))) {
        tagged->put_Tag(HStringReference(tag.c_str()).Get());
        tagged->put_Group(HStringReference(group.c_str()).Get());
    }
    return SUCCEEDED(notifier->Show(toast.Get()));
}

// "alarm" keeps it on the screen, but only with a button in it.
std::wstring AlarmXml(const AlarmToast& alarm) {
    const std::wstring id = EscapeXml(std::wstring(alarm.id.begin(), alarm.id.end()));
    return L"<toast scenario=\"alarm\" launch=\"remind:open:" + id +
           L"\" activationType=\"foreground\"><visual><binding template=\"ToastGeneric\"><text>" + EscapeXml(alarm.title) +
           L"</text><text>" + EscapeXml(alarm.body) +
           L"</text></binding></visual><audio src=\"ms-winsoundevent:Notification.Looping.Alarm\" loop=\"true\"/><actions>"
           L"<action content=\"Готово\" activationType=\"background\" arguments=\"remind:done:" + id +
           L"\"/><action content=\"Позже\" activationType=\"background\" arguments=\"remind:later:" + id +
           L"\"/></actions></toast>";
}

constexpr long long kTicks = 10'000'000;               // of a FILETIME, in a second
constexpr long long kUnixInFileTime = 11'644'473'600;  // seconds from 1601 to 1970

IFACEMETHODIMP Activator::Activate(LPCWSTR /*appUserModelId*/, LPCWSTR invokedArgs,
                                   const NOTIFICATION_USER_INPUT_DATA* /*data*/, ULONG /*count*/) {
    Deliver(Ascii(invokedArgs != nullptr ? invokedArgs : L""));
    return S_OK;
}

}  // namespace

void PrepareToasts() {
    SetCurrentProcessExplicitAppUserModelID(kAppUserModelId);
    StampShortcuts();
    RegisterActivatorKey();
    g_factory = Microsoft::WRL::Make<Factory>();
    if (g_factory == nullptr) {
        return;
    }
    // Suspended until the window exists: a click during startup waits instead of arriving with nowhere to go.
    // A failed registration must not leave a cookie: StopToasts would revoke it.
    DWORD cookie = 0;
    if (SUCCEEDED(CoRegisterClassObject(kActivatorClsid, g_factory.Get(), CLSCTX_LOCAL_SERVER,
                                        REGCLS_MULTIPLEUSE | REGCLS_SUSPENDED, &cookie))) {
        g_cookie = cookie;
    }
}

void AttachToastWindow(HWND window) {
    {
        const std::lock_guard lock(g_mu);
        g_hwnd = window;
    }
    (void)CoResumeClassObjects();  // no fallback if it fails: only the notifications' clicks are at stake
}

std::string TakePendingToast() {
    const std::lock_guard lock(g_mu);
    g_deliver = true;
    return std::exchange(g_pending, {});
}

void StopToasts() {
    if (g_cookie != 0) {
        CoRevokeClassObject(g_cookie);
        g_cookie = 0;
    }
    g_factory.Reset();
    const std::lock_guard lock(g_mu);
    g_hwnd = nullptr;
    g_deliver = false;
}

void ShowToast(std::wstring_view heading, std::wstring_view body, std::string_view sessionId) {
    const auto now = std::chrono::steady_clock::now();
    const std::string session(sessionId);
    if (session == g_recent.session && heading == g_recent.heading && now - g_recent.when < std::chrono::seconds(20)) {
        return;
    }
    // launch is a session id, ASCII. The two text nodes are the heading and the chat's name.
    const std::wstring launch(sessionId.begin(), sessionId.end());
    const std::wstring toastXml =
        L"<toast launch=\"" + EscapeXml(launch) +
        L"\" activationType=\"foreground\"><visual><binding template=\"ToastGeneric\"><text>" + EscapeXml(heading) +
        L"</text><text>" + EscapeXml(body) + L"</text></binding></visual></toast>";
    if (ShowNow(toastXml, L"turn", GroupOf(sessionId))) {
        g_recent = {std::wstring(heading), session, now};
    }
}

void ShowAlarm(const AlarmToast& alarm) {
    ShowNow(AlarmXml(alarm), std::wstring(alarm.id.begin(), alarm.id.end()), kAlarmGroup);
}

void ScheduleAlarms(const std::vector<AlarmToast>& alarms) {
    using Microsoft::WRL::ComPtr;
    using Microsoft::WRL::Wrappers::HString;
    using Microsoft::WRL::Wrappers::HStringReference;
    const auto notifier = Notifier();
    if (!notifier) {
        return;
    }
    FILETIME clock{};
    GetSystemTimeAsFileTime(&clock);
    const long long now = static_cast<long long>(ULARGE_INTEGER{{clock.dwLowDateTime, clock.dwHighDateTime}}.QuadPart);
    // Those still ahead go; one whose time has just come is left, Windows may not have shown it yet.
    ComPtr<__FIVectorView_1_Windows__CUI__CNotifications__CScheduledToastNotification> planned;
    unsigned count = 0;
    if (SUCCEEDED(notifier->GetScheduledToastNotifications(&planned)) && planned) {
        planned->get_Size(&count);
    }
    for (unsigned i = 0; i < count; ++i) {
        ComPtr<notices::IScheduledToastNotification> toast;
        ComPtr<notices::IScheduledToastNotification2> tagged;
        HString group;
        ABI::Windows::Foundation::DateTime at{};
        if (SUCCEEDED(planned->GetAt(i, &toast)) && SUCCEEDED(toast.As(&tagged)) &&
            SUCCEEDED(tagged->get_Group(group.GetAddressOf())) && SUCCEEDED(toast->get_DeliveryTime(&at)) &&
            at.UniversalTime > now && std::wstring_view(group.GetRawBuffer(nullptr)) == kAlarmGroup) {
            notifier->RemoveFromSchedule(toast.Get());
        }
    }
    ComPtr<notices::IScheduledToastNotificationFactory> factory;
    if (FAILED(RoGetActivationFactory(
            HStringReference(RuntimeClass_Windows_UI_Notifications_ScheduledToastNotification).Get(),
            IID_PPV_ARGS(&factory)))) {
        return;
    }
    for (const AlarmToast& alarm : alarms) {
        const ABI::Windows::Foundation::DateTime at{(alarm.at + kUnixInFileTime) * kTicks};
        const auto document = LoadToast(AlarmXml(alarm));
        ComPtr<notices::IScheduledToastNotification> toast;
        if (at.UniversalTime <= now || !document ||
            FAILED(factory->CreateScheduledToastNotification(document.Get(), at, &toast))) {
            continue;
        }
        ComPtr<notices::IScheduledToastNotification2> tagged;
        if (SUCCEEDED(toast.As(&tagged))) {
            const std::wstring tag(alarm.id.begin(), alarm.id.end());
            tagged->put_Tag(HStringReference(tag.c_str()).Get());
            tagged->put_Group(HStringReference(kAlarmGroup).Get());
        }
        notifier->AddToSchedule(toast.Get());
    }
}

bool AlarmSoundMuted() {
    wchar_t sound[MAX_PATH]{};
    DWORD size = sizeof(sound);
    const LSTATUS read = RegGetValueW(HKEY_CURRENT_USER,
                                      L"AppEvents\\Schemes\\Apps\\.Default\\Notification.Looping.Alarm\\.Current", nullptr,
                                      RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, sound, &size);
    return read != ERROR_SUCCESS || sound[0] == 0;
}

bool WindowIsAway(HWND window) {
    if (window == nullptr || !IsWindowVisible(window) || IsIconic(window)) {
        return true;
    }
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr || foreground == window || IsChild(window, foreground)) {
        return foreground == nullptr;
    }
    return GetAncestor(foreground, GA_ROOTOWNER) != window;
}

bool RaiseRunningWindow() {
    const HWND window = FindWindowW(L"AIControlsWindow", nullptr);
    if (window == nullptr) {
        return false;
    }
    const DWORD foregroundThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const DWORD self = GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != self && AttachThreadInput(self, foregroundThread, TRUE);
    if (IsIconic(window)) {
        ShowWindow(window, SW_RESTORE);
    } else {
        ShowWindow(window, SW_SHOW);
    }
    SetForegroundWindow(window);
    BringWindowToTop(window);
    if (attached) {
        AttachThreadInput(self, foregroundThread, FALSE);
    }
    return true;
}

}  // namespace aic
