cmake_minimum_required(VERSION 3.28)
project(aicontrols LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
# The CRT linked in: one exe, no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options(/W4 /WX /permissive- /EHsc /utf-8)
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# __FILE__ (assert, wil) would carry the builder's folders into the exe, user name included. Cut the source root off.
if(MSVC)
  file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}" AIC_SOURCE_NATIVE)
  add_compile_options("/d1trimfile:${AIC_SOURCE_NATIVE}\\")
endif()

option(AIC_ENABLE_ANALYZE "Build with MSVC /analyze static analysis" OFF)
if (AIC_ENABLE_ANALYZE)
  add_compile_options(/analyze /analyze:external-)
endif()

find_package(wil CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-webview2 CONFIG REQUIRED)  # the HTML preview: the static loader, Edge's runtime does the rest

# Everything that is not UI: claude.exe and its protocol.
add_library(aic_core STATIC
  src/core/app_update.cpp
  src/core/attachment.cpp
  src/core/ask.cpp
  src/core/auth.cpp
  src/core/bookmarks.cpp
  src/core/bridge.cpp
  src/core/browser.cpp
  src/core/browser_history.cpp
  src/core/chat_export.cpp
  src/core/cheap_ask.cpp
  src/core/claude_install.cpp
  src/core/claude_process.cpp
  src/core/gdrive.cpp
  src/core/github.cpp
  src/core/grok_process.cpp
  src/core/highlight.cpp
  src/core/instructions.cpp
  src/core/journal.cpp
  src/core/loopback_server.cpp
  src/core/markdown.cpp
  src/core/memory_writer.cpp
  src/core/model_router.cpp
  src/core/oauth.cpp
  src/core/pty.cpp
  src/core/reminders.cpp
  src/core/secret_guard.cpp
  src/core/secrets.cpp
  src/core/store.cpp
  src/core/title_writer.cpp
  src/core/tools.cpp
  src/core/usage.cpp
  src/core/vt_screen.cpp
  src/core/voice.cpp)
target_include_directories(aic_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The GitHub OAuth App AIControls signs in with, built in from GITHUB_OAUTH_ID and GITHUB_OAUTH_SECRET in the
# environment (the stored secrets of these names win at run time). Without them the header keeps what an earlier
# configure wrote, or is empty: then only stored secrets can sign in. The build folder is not in git, nor is this.
set(AIC_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated)
if (DEFINED ENV{GITHUB_OAUTH_ID} AND DEFINED ENV{GITHUB_OAUTH_SECRET})
  set(AIC_GITHUB_OAUTH_ID "$ENV{GITHUB_OAUTH_ID}")
  set(AIC_GITHUB_OAUTH_SECRET "$ENV{GITHUB_OAUTH_SECRET}")
elseif (EXISTS ${AIC_GENERATED}/github_app.h)
  set(AIC_GITHUB_KEEP ON)
endif()
if (NOT AIC_GITHUB_KEEP)
  file(CONFIGURE OUTPUT ${AIC_GENERATED}/github_app.h CONTENT
"#pragma once
inline constexpr const char* kBuiltGithubClientId = \"@AIC_GITHUB_OAUTH_ID@\";
inline constexpr const char* kBuiltGithubClientSecret = \"@AIC_GITHUB_OAUTH_SECRET@\";
" @ONLY)
endif()
target_include_directories(aic_core PRIVATE ${AIC_GENERATED})
target_link_libraries(aic_core PUBLIC WIL::WIL nlohmann_json::nlohmann_json ws2_32 shell32 ole32 crypt32 wintrust windowscodecs winhttp bcrypt winmm iphlpapi mfplat mfreadwrite mfuuid)

add_executable(aicontrols WIN32
  src/app/main.cpp
  src/app/chat_window.cpp
  src/app/browser_view.cpp
  src/app/browser_chrome.cpp
  src/app/browser_panels.cpp
  src/app/fonts.cpp
  src/app/popup_menu.cpp
  src/app/toast.cpp
  src/app/aicontrols.manifest
  src/app/aicontrols.rc)
target_link_libraries(aicontrols PRIVATE aic_core d2d1 dwrite dwmapi comctl32 shlwapi runtimeobject propsys uuid unofficial::webview2::webview2)
# A map beside the exe: a crash dump (WER LocalDumps) is then read with tools\probes\dumpscan.ps1 and this file.
if(MSVC)
  target_link_options(aicontrols PRIVATE /MAP)
endif()

# Tests of the core without the UI: `ctest --test-dir build/dev`.
enable_testing()
foreach(name tools markdown highlight vt_screen pty auth claude_install attachment app_update usage store model_router bridge grok_ask secret_label turn_loop instructions reminders github)
  add_executable(aic_${name}_test tests/${name}_test.cpp)
  target_link_libraries(aic_${name}_test PRIVATE aic_core)
  add_test(NAME ${name} COMMAND aic_${name}_test)
endforeach()
target_compile_definitions(aic_store_test PRIVATE AIC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")  # reads aicontrols.rc

# Probes, run by hand against the real world (see each file's header):
#   aic_e2e_probe     claude.exe calling our tools (spends a request)
#   aic_grok_probe    grok.exe calling our tools over ACP (spends a request)
#   aic_github_probe  the repositories the GITHUB secret reaches, and a clone
#   aic_store_probe   the titles of the real chats; --delete <id>
#   aic_memory_probe  the memory folder committed and pushed (GITHUB in the environment)
#   aic_bridge_probe  the CLIs' way out listening, for curl -x; --no-direct: as with the VPN off
#   aic_signin_probe  the GitHub browser sign-in with the built-in app: prints the login, keeps no token
#   aic_browser_probe the browser tool live: opens a URL in Edge's own profile, prints the text, a picture to
#                     %TEMP%\aic-browser.jpg, closes the window (opens a visible window, runs a few seconds)
foreach(name e2e grok github store memory bridge signin browser)
  add_executable(aic_${name}_probe tests/probes/${name}_probe.cpp)
  target_link_libraries(aic_${name}_probe PRIVATE aic_core)
endforeach()
