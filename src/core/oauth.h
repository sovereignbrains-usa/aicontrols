#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aic {

// OAuth for a native app as RFC 8252 has it: a page in a browser (the client's own tab, see SignInOpener), the answer
// back on 127.0.0.1 at a port of the moment, PKCE, and a state no other page can guess.

struct HttpsReply {
    int status = 0;  // 0: no answer, `error` says why
    std::string body;
    std::string error;
};

// One HTTPS request through the system's proxy settings; the body is cut at `cap` bytes.
HttpsReply HttpsRequest(const wchar_t* method, const wchar_t* host, const std::wstring& path, const std::wstring& headers,
                        const std::string& body = {}, size_t cap = 4u << 20);

std::string UrlEncode(std::string_view text);
// `bytes` (64 at most) from the system's generator, as URL-safe text; empty when it failed.
std::string RandomToken(size_t bytes);
// key=value&… with the values encoded.
std::string FormBody(const std::vector<std::pair<std::string, std::string>>& fields);
inline constexpr const wchar_t* kFormHeaders = L"Content-Type: application/x-www-form-urlencoded\r\n";

// What the browser came back with, for the token request.
struct OAuthGrant {
    std::string code;
    std::string verifier;  // PKCE: the secret whose hash went with the authorization
    std::string redirect;  // the redirect_uri as sent: the token request names it again
};

// The page the browser is left on: AIControls' dark one, the words in its middle.
std::string OAuthPage(std::string_view message, bool ok);

enum class BrowserEnd {
    Answered,   // a code came back and `exchange` ran
    Refused,    // the site said no (the user declined, or it would not have the app)
    Cancelled,
    TimedOut,
    Broken,     // no port to listen on, no random numbers
};

// Where the sign-in page is shown, when the system's browser is not the place: `url` is the address to open and
// `returnUrl` the one the site sends the person back to (http://127.0.0.1:<port><path>, no query). Called once more
// with both empty when the sign-in is over, however it ended: the page can go. It runs on the thread that waits, so it
// only hands the two over to whoever shows the page.
using SignInOpener = std::function<void(const std::string& url, const std::string& returnUrl)>;

// Who shows the page of a sign-in that names no opener of its own (Google Drive's: a tool call starts it, far from any
// window). Empty: the system's browser.
void SetSignInOpener(SignInOpener open);

// The address on this computer an authorization link sends the person back to: its redirect_uri, decoded. Empty when it
// names none or one elsewhere. A browser tab that refuses local addresses lets exactly this one through.
std::string ReturnAddress(std::string_view authorizeUrl);

// Opens the browser at `authorize` (its query so far, without redirect_uri, state and the PKCE challenge) and waits
// up to `wait` for the redirect to http://127.0.0.1:<port><path>. With a code, `exchange` runs while the browser waits
// and returns the page to show it (the token is had by then, so the page can say whose it is). Anything but Answered
// sets `error`, in English, `service` naming the site. `open` empty: the one of SetSignInOpener.
BrowserEnd BrowserSignIn(const std::string& authorize, const std::string& path, std::string_view service,
                         const std::function<std::string(const OAuthGrant&)>& exchange, const std::atomic<bool>& cancel,
                         std::chrono::seconds wait, std::string& error, const SignInOpener& open = {});

}  // namespace aic
