#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace sc {

// Runs a lightweight, zero-injection Explorer Ctrl+V paste interceptor (--hook).
// Detects Ctrl+V when an Explorer/Desktop window is focused and clipboard holds CF_HDROP,
// resolves the active folder via IShellWindows, and routes Copy/Move through StarCopy's engine.
// Virtual folders (MTP, ZIP, Control Panel) transparently pass Ctrl+V back to Explorer!
int run_explorer_paste_hook(bool with_daemon, bool silent);

} // namespace sc
