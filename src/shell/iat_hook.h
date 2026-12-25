#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

namespace sc {

// Installs an in-memory IAT hook on shell32.dll!SHFileOperationW in the host process
// (only activates when hosted inside explorer.exe or when force_any_process=true).
// 100% zero System32 modification, XP SP3 through Windows 11 compatible.
bool install_shfileop_iat_hook(bool force_any_process = false);
void uninstall_shfileop_iat_hook();

} // namespace sc

extern "C" int WINAPI StarCopy_SHFileOperationW(LPSHFILEOPSTRUCTW lpFileOp);
