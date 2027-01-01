#pragma once

#include <atomic>
#include <string>
#include <utility>
#include <vector>

#include "core/oauth.h"

namespace aic {

struct GithubRepo {
    std::string fullName;  // owner/name
    std::string name;
    std::string cloneUrl;  // https://github.com/owner/name.git
    std::string description;
    bool isPrivate = false;
};

// The OAuth App AIControls signs in to GitHub as. For a native app its secret is no secret (RFC 8252: anyone can
// read it out of the exe); what keeps a token safe is the loopback redirect and PKCE.
struct GithubApp {
    std::string clientId;
    std::string clientSecret;
};
// The one built in (empty when the build had no GITHUB_OAUTH_ID and GITHUB_OAUTH_SECRET).
GithubApp BuiltGithubApp();

// Whose the token is. `rejected`: GitHub said 401 (or there is no token), so it has to be had again; an error
// without it is the network, and says nothing about the token.
struct GithubLogin {
    std::string login;
    std::string error;
    bool rejected = false;
};
GithubLogin WhoIsGithub(const std::string& token);

// GitHub's sign-in in the user's browser (the web flow to 127.0.0.1, PKCE): a token for the repositories and
// their workflows, and whose it is. Waits for the browser up to 3 minutes; `token` empty with `error` set when
// it did not come (`cancelled` when `cancel` ended it). `open` shows the page where the caller wants it (the
// client's own browser tab); empty, the system's browser does.
struct GithubSignIn {
    std::string token;
    std::string login;
    std::string error;
    bool cancelled = false;
};
GithubSignIn SignInGithub(const GithubApp& app, const std::atomic<bool>& cancel, const SignInOpener& open = {});

// The repositories the token can reach, the most recently pushed first (GitHub's REST API, up to 300).
// On failure the list is empty and `error` says why.
std::vector<GithubRepo> ListGithubRepos(const std::string& token, std::string& error);

// The repositories as the API answers them (one page), for the tests.
std::vector<GithubRepo> ParseGithubRepos(const std::string& json);

// Where a repository is cloned: %USERPROFILE%\projects\<name>.
std::wstring RepoFolder(const GithubRepo& repo);

// What git needs in its environment to reach github.com with the token: an Authorization header, never a prompt.
std::vector<std::pair<std::wstring, std::wstring>> GithubGitEnvironment(const std::string& token);

// Where Git for Windows may be when PATH does not have it: the folder its installer left in the registry, then the
// usual ones. Read anew each time, so a Git installed while the client runs is found without a restart.
std::vector<std::wstring> GitInstallFolders();
// git.exe: the one on PATH, else the first of `installs` that has cmd\git.exe, else "".
std::wstring FindGit(const std::vector<std::wstring>& installs);

// Claude's memory folder is a clone of a private repository: everything in it committed and pushed (pulled
// and pushed again when it changed elsewhere first). `nothing`: there was nothing new to save.
struct MemorySave {
    bool ok = false;
    bool nothing = false;
    std::string output;
    // Filled by the caller when Haiku wrote first (WriteMemoryFromChat).
    bool written = true;
    int created = 0;
    int appended = 0;
    std::string writeError;
};
MemorySave SaveMemory(const std::wstring& folder, const std::string& token);

// `git clone` of the repository into `folder`, the token passed to git as an HTTP header through the
// environment (never on a command line, never saved in the clone's config). True when the clone is there.
bool CloneGithubRepo(const GithubRepo& repo, const std::wstring& folder, const std::string& token,
                     const std::atomic<bool>* cancel, std::string& output);

}  // namespace aic
