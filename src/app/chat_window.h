#pragma once

#include <windows.h>

namespace aic {

// WM_COPYDATA to the main window: the page `claude auth login` wants shown, as "<ticket>\n<address>" in UTF-8. It comes
// from a second aicontrols.exe, which the CLI runs as its BROWSER (main.cpp, AIC_SIGNIN).
inline constexpr ULONG_PTR kSignInCopy = 0x41495331;

// The main window: the chat feed, the input below it. Runs the message loop until it closes.
int RunChatWindow(HINSTANCE instance, int show);

}  // namespace aic
