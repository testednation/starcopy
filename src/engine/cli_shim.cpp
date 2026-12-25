#include "cli_shim.h"
#include "copy_engine.h"
#include "features.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>

namespace sc {

namespace {

std::wstring to_lower_copy(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring basename_lower(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return to_lower_copy((pos == std::wstring::npos) ? p : p.substr(pos + 1));
}

std::wstring quote_arg(const std::wstring& a) {
    if (a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    for (wchar_t c : a) {
        if (c == L'"') out += L"\\\"";
        else out += c;
    }
    out += L"\"";
    return out;
}

std::wstring find_original_tool(const wchar_t* base_name) {
    // 1. Check for .starcopy.orig.exe next to current exe or in System32
    wchar_t sysdir[MAX_PATH] = {};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    std::wstring sdir(sysdir);

    std::wstring orig_sys = sdir + L"\\" + base_name + L".starcopy.orig.exe";
    if (GetFileAttributesW(orig_sys.c_str()) != INVALID_FILE_ATTRIBUTES) return orig_sys;

    std::wstring stock_sys = sdir + L"\\" + base_name + L".exe";
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (to_lower_copy(stock_sys) != to_lower_copy(self) &&
        GetFileAttributesW(stock_sys.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return stock_sys;
    }
    return L"";
}

int delegate_to_original(const wchar_t* base_name, const std::vector<std::wstring>& args) {
    std::wstring orig = find_original_tool(base_name);
    if (orig.empty()) {
        fwprintf(stderr, L"[StarCopy shim] Original %ls.exe not found for fallback.\n", base_name);
        return 16;
    }
    std::wstring cmd = quote_arg(orig);
    for (const auto& a : args) {
        cmd += L" ";
        cmd += quote_arg(a);
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(orig.c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        fwprintf(stderr, L"[StarCopy shim] Failed to launch fallback %ls (err=%lu)\n", orig.c_str(), GetLastError());
        return 16;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
}

bool set_user_path(const std::wstring& new_path) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = RegSetValueExW(hk, L"Path", 0, REG_EXPAND_SZ,
                             reinterpret_cast<const BYTE*>(new_path.c_str()),
                             static_cast<DWORD>((new_path.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hk);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"),
                        SMTO_ABORTIFHUNG, 500, nullptr);
    return rc == ERROR_SUCCESS;
}

} // namespace

std::wstring detect_multicall_shim(const wchar_t* argv0) {
    if (!argv0) return L"";
    std::wstring b = basename_lower(argv0);
    if (b == L"robocopy.exe" || b == L"robocopy") return L"robocopy";
    if (b == L"xcopy.exe" || b == L"xcopy") return L"xcopy";
    return L"";
}

int run_robocopy_shim(const std::vector<std::wstring>& args) {
    if (args.size() < 2) {
        return delegate_to_original(L"robocopy", args);
    }

    CopyOptions opts;
    opts.mode = CopyMode::DiffSizeDate; // Robocopy default skips identical size+timestamp
    std::vector<std::wstring> positional;
    std::vector<std::wstring> file_masks;
    bool quiet_log = false;
    bool mirror = false;
    bool move_mode = false;
    bool force_overwrite = false;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        if (!a.empty() && (a[0] == L'/' || a[0] == L'-')) {
            std::wstring sw = to_lower_copy(a.substr(1));
            // Exotic flags -> transparent fallback to real robocopy.exe
            if (sw == L"l" || sw == L"create" || sw == L"secfix" || sw == L"timfix" ||
                sw == L"dcopy:t" || sw.rfind(L"mon:", 0) == 0 || sw.rfind(L"mot:", 0) == 0 ||
                sw.rfind(L"job:", 0) == 0 || sw.rfind(L"save:", 0) == 0 ||
                sw.rfind(L"log:", 0) == 0 || sw.rfind(L"log+:", 0) == 0 ||
                sw.rfind(L"unilog:", 0) == 0 || sw.rfind(L"maxage:", 0) == 0 ||
                sw.rfind(L"minage:", 0) == 0 || sw.rfind(L"max:", 0) == 0 || sw.rfind(L"min:", 0) == 0 ||
                sw == L"?" || sw == L"help") {
                return delegate_to_original(L"robocopy", args);
            }
            if (sw == L"mir") { mirror = true; opts.mode = CopyMode::Sync; }
            else if (sw == L"purge") { mirror = true; opts.mode = CopyMode::Sync; }
            else if (sw == L"mov" || sw == L"move") { move_mode = true; opts.mode = CopyMode::Move; }
            else if (sw == L"xo") { if (!mirror && !move_mode) opts.mode = CopyMode::DiffNewer; }
            else if (sw == L"is" || sw == L"it") { force_overwrite = true; }
            else if (sw == L"j") { opts.use_unbuffered = true; }
            else if (sw == L"b" || sw == L"zb") { opts.trusted_installer = true; }
            else if (sw == L"copyall" || sw == L"sec" || sw.rfind(L"copy:", 0) == 0) {
                if (sw == L"copyall" || sw == L"sec" || sw.find(L's') != std::wstring::npos) opts.preserve_acl = true;
            }
            else if (sw.rfind(L"mt", 0) == 0) {
                if (sw.size() > 3 && sw[2] == L':') opts.threads = static_cast<uint32_t>(_wtoi(sw.c_str() + 3));
            }
            else if (sw == L"e" || sw == L"s" || sw == L"np" || sw == L"ndl" || sw == L"nfl" ||
                     sw == L"njh" || sw == L"njs" || sw == L"nc" || sw == L"ns" || sw == L"z" ||
                     sw.rfind(L"r:", 0) == 0 || sw.rfind(L"w:", 0) == 0) {
                if (sw == L"njh" || sw == L"njs") quiet_log = true;
            }
            else if (sw == L"xd" || sw == L"xf") {
                while (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != L'/' && args[i + 1][0] != L'-') {
                    opts.exclude_patterns.push_back(args[++i]);
                }
            }
            else {
                // Unknown robocopy flag -> safe fallback
                return delegate_to_original(L"robocopy", args);
            }
        } else {
            positional.push_back(a);
        }
    }

    if (positional.size() < 2) return delegate_to_original(L"robocopy", args);
    std::wstring src = positional[0];
    std::wstring dst = positional[1];
    for (size_t i = 2; i < positional.size(); ++i) file_masks.push_back(positional[i]);

    // Trim trailing slash quirks from robocopy args (e.g. "C:\src\" -> "C:\src")
    while (src.size() > 3 && (src.back() == L'\\' || src.back() == L'/')) src.pop_back();
    while (dst.size() > 3 && (dst.back() == L'\\' || dst.back() == L'/')) dst.pop_back();

    if (force_overwrite && !mirror && !move_mode) opts.mode = CopyMode::Force;
    if (!file_masks.empty()) opts.include_patterns = file_masks;
    opts.silent = quiet_log;

    // Robocopy ALWAYS copies contents of <src> directly into <dst> (never nests <dst>\<src_name>)!
    // Build direct child list when not in Sync mode (Sync already mirrors src -> dst in-place).
    std::vector<std::wstring> sources;
    if (opts.mode == CopyMode::Sync) {
        sources.push_back(src);
    } else {
        DWORD sa = GetFileAttributesW(to_long_path(src).c_str());
        if (sa != INVALID_FILE_ATTRIBUTES && (sa & FILE_ATTRIBUTE_DIRECTORY)) {
            CreateDirectoryW(to_long_path(dst).c_str(), nullptr);
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = xp_find_first_file(to_long_path(src + L"\\*"), fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    if (!opts.exclude_patterns.empty() && !matches_filters(fd.cFileName, {}, opts.exclude_patterns)) continue;
                    sources.push_back(src + L"\\" + fd.cFileName);
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
            dst += L"\\";
        } else {
            sources.push_back(src);
            dst += L"\\";
        }
    }

    if (sources.empty()) {
        if (!quiet_log) wprintf(L"[StarCopy robocopy-shim] Nothing to copy (0 items).\n");
        return 0;
    }

    CopyEngine engine;
    CopyResult res = engine.execute(sources, dst, {}, opts);

    if (!quiet_log) {
        double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
        double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
        wprintf(L"[StarCopy robocopy-shim] %.2f MB @ %.1f MB/s in %.3fs | copied=%llu skipped=%llu errors=%llu\n",
                mb, mb / sec, sec, res.files_copied, res.files_skipped, res.errors);
    }

    // Standard Robocopy exit code bitmask: 0=no change, 1=copied, 8=errors
    int rc = 0;
    if (res.files_copied > 0) rc |= 1;
    if (res.errors > 0) rc |= 8;
    return rc;
}

int run_xcopy_shim(const std::vector<std::wstring>& args) {
    if (args.empty()) return delegate_to_original(L"xcopy", args);

    CopyOptions opts;
    opts.mode = CopyMode::Force;
    std::vector<std::wstring> positional;
    bool quiet = false;

    for (const auto& a : args) {
        if (!a.empty() && (a[0] == L'/' || a[0] == L'-')) {
            std::wstring sw = to_lower_copy(a.substr(1));
            if (sw == L"?" || sw == L"l" || sw == L"p" || sw == L"w" || sw == L"t" ||
                sw == L"u" || sw == L"m" || sw == L"a" || sw.rfind(L"exclude:", 0) == 0 ||
                (sw.size() > 1 && sw[0] == L'd' && sw[1] == L':')) {
                return delegate_to_original(L"xcopy", args);
            }
            if (sw == L"d") opts.mode = CopyMode::DiffNewer;
            else if (sw == L"j") opts.use_unbuffered = true;
            else if (sw == L"o" || sw == L"x") opts.preserve_acl = true;
            else if (sw == L"b") opts.trusted_installer = true;
            else if (sw == L"q") quiet = true;
            else if (sw == L"e" || sw == L"s" || sw == L"y" || sw == L"i" || sw == L"h" ||
                     sw == L"r" || sw == L"k" || sw == L"c" || sw == L"f" || sw == L"g") {
                // Supported natively by StarCopy
            } else {
                return delegate_to_original(L"xcopy", args);
            }
        } else {
            positional.push_back(a);
        }
    }

    if (positional.size() < 2) return delegate_to_original(L"xcopy", args);
    std::wstring src = positional[0];
    std::wstring dst = positional[1];
    if (src.find_first_of(L"*?") != std::wstring::npos) {
        // Split wildcard mask into parent dir + include pattern
        size_t pos = src.find_last_of(L"\\/");
        std::wstring mask = (pos == std::wstring::npos) ? src : src.substr(pos + 1);
        std::wstring dir  = (pos == std::wstring::npos) ? L"." : src.substr(0, pos);
        opts.include_patterns.push_back(mask);
        src = dir;
    }

    while (src.size() > 3 && (src.back() == L'\\' || src.back() == L'/')) src.pop_back();
    while (dst.size() > 3 && (dst.back() == L'\\' || dst.back() == L'/')) dst.pop_back();

    std::vector<std::wstring> sources;
    DWORD sa = GetFileAttributesW(to_long_path(src).c_str());
    if (sa != INVALID_FILE_ATTRIBUTES && (sa & FILE_ATTRIBUTE_DIRECTORY)) {
        CreateDirectoryW(to_long_path(dst).c_str(), nullptr);
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = xp_find_first_file(to_long_path(src + L"\\*"), fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                sources.push_back(src + L"\\" + fd.cFileName);
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        dst += L"\\";
    } else {
        sources.push_back(src);
        DWORD da = GetFileAttributesW(to_long_path(dst).c_str());
        if (da != INVALID_FILE_ATTRIBUTES && (da & FILE_ATTRIBUTE_DIRECTORY)) dst += L"\\";
    }

    if (sources.empty()) return 0;

    opts.silent = quiet;
    CopyEngine engine;
    CopyResult res = engine.execute(sources, dst, {}, opts);
    if (!quiet) {
        double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
        double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
        wprintf(L"[StarCopy xcopy-shim] %llu File(s) copied (%.2f MB @ %.1f MB/s in %.3fs)\n",
                res.files_copied, mb, mb / sec, sec);
    }
    return (res.errors == 0) ? 0 : 4;
}

int install_cli_shims(const std::wstring& starcopy_exe) {
    size_t pos = starcopy_exe.find_last_of(L"\\/");
    std::wstring dir = (pos == std::wstring::npos) ? L"." : starcopy_exe.substr(0, pos);
    std::wstring shim_dir = dir + L"\\shims";
    CreateDirectoryW(shim_dir.c_str(), nullptr);

    for (const wchar_t* name : {L"robocopy.exe", L"xcopy.exe"}) {
        std::wstring dst = shim_dir + L"\\" + name;
        DeleteFileW(dst.c_str());
        // Try zero-byte hardlink first, fall back to copy if cross-volume/FAT32
        if (!CreateHardLinkW(dst.c_str(), starcopy_exe.c_str(), nullptr)) {
            if (!CopyFileW(starcopy_exe.c_str(), dst.c_str(), FALSE)) {
                fwprintf(stderr, L"[StarCopy] Failed to create shim %ls (err=%lu)\n", dst.c_str(), GetLastError());
                return 1;
            }
        }
    }

    // Prepend shim_dir to HKCU\Environment\Path so it takes priority over System32 without touching System32!
    std::wstring cur_path;
    xp_reg_get_sz(HKEY_CURRENT_USER, L"Environment", L"Path", cur_path);
    std::wstring lower_cur = L";" + to_lower_copy(cur_path) + L";";
    std::wstring lower_shim = L";" + to_lower_copy(shim_dir) + L";";
    if (lower_cur.find(lower_shim) == std::wstring::npos) {
        std::wstring updated = cur_path.empty() ? shim_dir : (shim_dir + L";" + cur_path);
        if (!set_user_path(updated)) {
            fwprintf(stderr, L"[StarCopy] Shims created in %ls, but failed updating HKCU Path.\n", shim_dir.c_str());
            return 1;
        }
    }
    wprintf(L"[StarCopy] Safe CLI shims installed (robocopy.exe + xcopy.exe -> %ls)\n", shim_dir.c_str());
    wprintf(L"  Prepended to user PATH (zero System32 edits; works on XP through Win11).\n");
    return 0;
}

int release_cli_shims(const std::wstring& starcopy_exe) {
    size_t pos = starcopy_exe.find_last_of(L"\\/");
    std::wstring dir = (pos == std::wstring::npos) ? L"." : starcopy_exe.substr(0, pos);
    std::wstring shim_dir = dir + L"\\shims";

    DeleteFileW((shim_dir + L"\\robocopy.exe").c_str());
    DeleteFileW((shim_dir + L"\\xcopy.exe").c_str());
    RemoveDirectoryW(shim_dir.c_str());

    std::wstring cur_path;
    if (xp_reg_get_sz(HKEY_CURRENT_USER, L"Environment", L"Path", cur_path)) {
        std::wstring target_l = to_lower_copy(shim_dir);
        std::wstring rebuilt;
        size_t start = 0;
        while (start <= cur_path.size()) {
            size_t semi = cur_path.find(L';', start);
            std::wstring seg = (semi == std::wstring::npos) ? cur_path.substr(start) : cur_path.substr(start, semi - start);
            if (!seg.empty() && to_lower_copy(seg) != target_l) {
                if (!rebuilt.empty()) rebuilt += L";";
                rebuilt += seg;
            }
            if (semi == std::wstring::npos) break;
            start = semi + 1;
        }
        set_user_path(rebuilt);
    }
    wprintf(L"[StarCopy] CLI shims cleanly removed (%ls).\n", shim_dir.c_str());
    return 0;
}

} // namespace sc
