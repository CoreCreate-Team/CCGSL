/*
 * CCGSL - CoreCreateGameServerLauncher
 * Win32 command-line argument encoding, error text and ANSI escape removal.
 */
#pragma once

#include <string>
#include <vector>

namespace ccgsl {

// --- win32 helpers --------------------------------------------------------
std::string lastErrorText(const char* what);
// Encode argv using Windows CRT rules. This does not escape shell command syntax.
std::wstring buildWindowsCmdline(const std::vector<std::wstring>& args);
std::wstring stripAnsi(const std::wstring& s);

} // namespace ccgsl
