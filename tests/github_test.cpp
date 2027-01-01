// Finding git.exe, on PATH and off it. Exit code 0: all passed.
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "core/github.h"

namespace {

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / L"aic_github_test";
    std::error_code error;
    fs::remove_all(dir, error);
    const fs::path onPath = dir / L"on path";
    const fs::path install = dir / L"Git";
    fs::create_directories(onPath, error);
    fs::create_directories(install / L"cmd", error);
    std::ofstream(install / L"cmd" / L"git.exe") << "x";
    const std::wstring missing = (dir / L"missing").wstring();

    SetEnvironmentVariableW(L"PATH", onPath.c_str());  // this process only; no git there yet
    Expect(aic::FindGit({}).empty() && aic::FindGit({missing}).empty(), "no git anywhere: none");
    Expect(fs::path(aic::FindGit({missing, install.wstring()})) == install / L"cmd" / L"git.exe",
           "not on PATH: the install that has it");
    std::ofstream(onPath / L"git.exe") << "x";
    Expect(fs::path(aic::FindGit({install.wstring()})) == onPath / L"git.exe", "the one on PATH goes first");

    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    const auto folders = aic::GitInstallFolders();
    Expect(std::ranges::find(folders, (dir / L"Programs" / L"Git").wstring()) != folders.end(),
           "the per-user install is among the usual folders");

    fs::remove_all(dir, error);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
