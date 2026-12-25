#pragma once
#include <string>
#include <vector>

namespace sc {

// Detects if argv[0] indicates multi-call invocation as robocopy.exe or xcopy.exe.
// Returns L"robocopy", L"xcopy", or empty string.
std::wstring detect_multicall_shim(const wchar_t* argv0);

// Translates robocopy CLI arguments into StarCopy engine execution (with Robocopy-compatible exit codes).
// Transparently delegates to original System32/backup robocopy.exe on unsupported exotic flags.
int run_robocopy_shim(const std::vector<std::wstring>& args);

// Translates xcopy CLI arguments into StarCopy engine execution.
// Transparently delegates to original System32/backup xcopy.exe on unsupported exotic flags.
int run_xcopy_shim(const std::vector<std::wstring>& args);

// Safe PATH shim management (creates {exe_dir}\shims\robocopy.exe + xcopy.exe hardlinks/copies
// and prepends {exe_dir}\shims to HKCU Environment\Path - zero System32 edits, XP through Win11).
int install_cli_shims(const std::wstring& starcopy_exe);
int release_cli_shims(const std::wstring& starcopy_exe);

} // namespace sc
