#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/protocol.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"
#include "cli_shim.h"
#include "copy_engine.h"
#include "explorer_hook.h"
#include "features.h"
#include "ioring_loader.h"
#include "mtp_device.h"
#include "peer_net.h"
#include "sys_replace.h"
#include "themes.h"
#include "trusted_installer.h"
#include "ui_progress.h"

namespace {

static constexpr const wchar_t* kStarCopyVersion = L"0.7.0";
#if defined(STARCOPY_XP)
static constexpr const wchar_t* kStarCopyArchTag = L"x86 Windows XP SP3+";
#elif defined(_WIN64)
static constexpr const wchar_t* kStarCopyArchTag = L"x64";
#else
static constexpr const wchar_t* kStarCopyArchTag = L"x86";
#endif

static constexpr const wchar_t* kClsidFileOperation = L"{3ad05575-8857-4850-9277-11b85bdb8e09}";
static constexpr const wchar_t* kClsidStarDragDrop  = L"{9E7C4B12-6A31-4D85-9C2F-54A18B7D3E01}";
static constexpr const wchar_t* kRunKey             = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr const wchar_t* kRunValueName       = L"StarCopy";

bool is_sole_console_owner() {
    using FnGetConsoleProcessList = DWORD(WINAPI*)(LPDWORD, DWORD);
    static auto fn = []() -> FnGetConsoleProcessList {
        HMODULE h = GetModuleHandleW(L"kernel32.dll");
        return h ? reinterpret_cast<FnGetConsoleProcessList>(reinterpret_cast<void*>(GetProcAddress(h, "GetConsoleProcessList"))) : nullptr;
    }();
    if (!fn) return true;
    DWORD pids[4] = {};
    DWORD count = fn(pids, 4);
    return count <= 1;
}

void auto_close_console_on_startup(bool force_close) {
    HWND hCon = GetConsoleWindow();
    if (!hCon) return;
    bool sole = is_sole_console_owner();
    if (!force_close && !sole) return;
    if (sole) {
        ShowWindow(hCon, SW_HIDE);
    }
    FreeConsole();
    (void)freopen("NUL", "r", stdin);
    (void)freopen("NUL", "w", stdout);
    (void)freopen("NUL", "w", stderr);
}

HANDLE acquire_daemon_single_instance() {
    HANDLE hMtx = CreateMutexW(nullptr, TRUE, L"Local\\StarCopyDaemonInstanceV1");
    if (hMtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMtx);
        return nullptr;
    }
    return hMtx;
}

std::wstring exe_full_path() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf);
}

std::wstring exe_dir() {
    std::wstring p = exe_full_path();
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : p.substr(0, pos);
}

bool set_reg_sz(HKEY root, const std::wstring& subkey, const wchar_t* name, const std::wstring& val) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS) return false;
    LONG rc = RegSetValueExW(hk, name, 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(val.c_str()),
                             static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS;
}

sc::CopyMode parse_mode_str(const std::wstring& m, bool& ok) {
    ok = true;
    if (m == L"force") return sc::CopyMode::Force;
    if (m == L"diff-newer") return sc::CopyMode::DiffNewer;
    if (m == L"diff-sizedate") return sc::CopyMode::DiffSizeDate;
    if (m == L"diff-noover") return sc::CopyMode::DiffNoOverwrite;
    if (m == L"sync") return sc::CopyMode::Sync;
    if (m == L"move") return sc::CopyMode::Move;
    if (m == L"delete") return sc::CopyMode::Delete;
    ok = false;
    return sc::CopyMode::Force;
}

sc::ConflictPolicy parse_conflict_str(const std::wstring& c, bool& ok) {
    ok = true;
    if (c.empty() || c == L"overwrite" || c == L"replace") return sc::ConflictPolicy::Overwrite;
    if (c == L"skip" || c == L"noover") return sc::ConflictPolicy::Skip;
    if (c == L"newer") return sc::ConflictPolicy::Newer;
    if (c == L"rename" || c == L"keep-both" || c == L"keepboth") return sc::ConflictPolicy::Rename;
    ok = false;
    return sc::ConflictPolicy::Overwrite;
}

sc::PostCopyAction parse_after_str(const std::wstring& a) {
    if (a == L"open") return sc::PostCopyAction::OpenFolder;
    if (a == L"eject") return sc::PostCopyAction::SafeEject;
    if (a == L"sleep") return sc::PostCopyAction::Sleep;
    if (a == L"hibernate") return sc::PostCopyAction::Hibernate;
    if (a == L"shutdown") return sc::PostCopyAction::Shutdown;
    return sc::PostCopyAction::None;
}

int install_shell_integration(bool all_users) {
    HKEY root = all_users ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring dir = exe_dir();
    std::wstring exe = exe_full_path();

#ifdef STARCOPY_XP
    std::wstring xp_dll = dir + L"\\StarCopyXpHook.dll";
    bool ok = true;
    ok &= set_reg_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"EnginePath", exe);
    ok &= set_reg_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"Enabled", L"1");
    if (GetFileAttributesW(xp_dll.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring dnd_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidStarDragDrop;
        ok &= set_reg_sz(root, dnd_key, nullptr, L"StarCopy XP DragDrop & SHFileOperationW Hook");
        ok &= set_reg_sz(root, dnd_key + L"\\InProcServer32", nullptr, xp_dll);
        ok &= set_reg_sz(root, dnd_key + L"\\InProcServer32", L"ThreadingModel", L"Apartment");
        ok &= set_reg_sz(root, L"Software\\Classes\\Directory\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);
        ok &= set_reg_sz(root, L"Software\\Classes\\Drive\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);
        ok &= set_reg_sz(root, L"Software\\Classes\\Folder\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);
        wprintf(L"[StarCopy XP] Registered StarCopyXpHook.dll (%ls) - DragDrop + in-memory SHFileOperationW hook (zero System32 edits).\n",
                all_users ? L"HKLM" : L"HKCU");
    } else {
        wprintf(L"[StarCopy XP] StarCopyXpHook.dll not found next to exe; use --install-hook for Explorer Ctrl+V acceleration.\n");
    }
    return ok ? 0 : 1;
#else
    std::wstring dll = dir + L"\\StarCopyShell.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring alt = dir + L"\\StarCopyShell-x86.dll";
        if (GetFileAttributesW(alt.c_str()) != INVALID_FILE_ATTRIBUTES) dll = alt;
    }
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"[StarCopy] ERROR: StarCopyShell.dll not found next to StarCopy.exe (%ls)\n", dll.c_str());
        return 1;
    }

    std::wstring fop_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidFileOperation;
    bool ok = true;
    ok &= set_reg_sz(root, fop_key, nullptr, L"StarCopy FileOperation Drop-In Proxy");
    ok &= set_reg_sz(root, fop_key + L"\\InProcServer32", nullptr, dll);
    ok &= set_reg_sz(root, fop_key + L"\\InProcServer32", L"ThreadingModel", L"Apartment");

    std::wstring dnd_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidStarDragDrop;
    ok &= set_reg_sz(root, dnd_key, nullptr, L"StarCopy DragDrop Shell Extension");
    ok &= set_reg_sz(root, dnd_key + L"\\InProcServer32", nullptr, dll);
    ok &= set_reg_sz(root, dnd_key + L"\\InProcServer32", L"ThreadingModel", L"Apartment");

    ok &= set_reg_sz(root, L"Software\\Classes\\Directory\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);
    ok &= set_reg_sz(root, L"Software\\Classes\\Drive\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);
    ok &= set_reg_sz(root, L"Software\\Classes\\Folder\\shellex\\DragDropHandlers\\StarCopy", nullptr, kClsidStarDragDrop);

    // Tier 1B: On 64-bit Windows, ALSO register 32-bit StarCopyShell-x86.dll in WOW6432Node so 32-bit apps get COM drop-in!
    bool wow64_ok = false;
#if defined(_WIN64)
    std::wstring dll32 = dir + L"\\StarCopyShell-x86.dll";
    if (GetFileAttributesW(dll32.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring wow_fop = std::wstring(L"Software\\Classes\\WOW6432Node\\CLSID\\") + kClsidFileOperation;
        std::wstring wow_dnd = std::wstring(L"Software\\Classes\\WOW6432Node\\CLSID\\") + kClsidStarDragDrop;
        wow64_ok = true;
        wow64_ok &= set_reg_sz(root, wow_fop, nullptr, L"StarCopy FileOperation Drop-In Proxy (x86)");
        wow64_ok &= set_reg_sz(root, wow_fop + L"\\InProcServer32", nullptr, dll32);
        wow64_ok &= set_reg_sz(root, wow_fop + L"\\InProcServer32", L"ThreadingModel", L"Apartment");
        wow64_ok &= set_reg_sz(root, wow_dnd, nullptr, L"StarCopy DragDrop Shell Extension (x86)");
        wow64_ok &= set_reg_sz(root, wow_dnd + L"\\InProcServer32", nullptr, dll32);
        wow64_ok &= set_reg_sz(root, wow_dnd + L"\\InProcServer32", L"ThreadingModel", L"Apartment");
    }
#endif

    ok &= set_reg_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"EnginePath", exe);
    ok &= set_reg_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"Enabled", L"1");

    if (!ok) { fwprintf(stderr, L"[StarCopy] Failed to write registry keys.\n"); return 1; }
    wprintf(L"[StarCopy] Shell COM drop-in installed (%ls%ls).\n",
            all_users ? L"HKLM" : L"HKCU", wow64_ok ? L" + WOW6432Node x86" : L"");
    return 0;
#endif
}

int release_shell_integration(bool all_users) {
    HKEY root = all_users ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring fop_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidFileOperation;
    std::wstring dnd_key = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidStarDragDrop;
    std::wstring wow_fop = std::wstring(L"Software\\Classes\\WOW6432Node\\CLSID\\") + kClsidFileOperation;
    std::wstring wow_dnd = std::wstring(L"Software\\Classes\\WOW6432Node\\CLSID\\") + kClsidStarDragDrop;
    if (!all_users) {
        sc::xp_reg_delete_tree(root, fop_key);
        sc::xp_reg_delete_tree(root, wow_fop);
    } else {
        set_reg_sz(root, fop_key, nullptr, L"Copy/Move/Rename/Delete/Link Object");
        set_reg_sz(root, fop_key + L"\\InProcServer32", nullptr, L"%SystemRoot%\\system32\\windows.storage.dll");
        set_reg_sz(root, wow_fop, nullptr, L"Copy/Move/Rename/Delete/Link Object");
        set_reg_sz(root, wow_fop + L"\\InProcServer32", nullptr, L"%SystemRoot%\\system32\\windows.storage.dll");
    }
    sc::xp_reg_delete_tree(root, dnd_key);
    sc::xp_reg_delete_tree(root, wow_dnd);
    sc::xp_reg_delete_tree(root, L"Software\\Classes\\Directory\\shellex\\DragDropHandlers\\StarCopy");
    sc::xp_reg_delete_tree(root, L"Software\\Classes\\Drive\\shellex\\DragDropHandlers\\StarCopy");
    sc::xp_reg_delete_tree(root, L"Software\\Classes\\Folder\\shellex\\DragDropHandlers\\StarCopy");
    sc::xp_reg_delete_tree(HKEY_CURRENT_USER, L"Software\\StarCopy");
    wprintf(L"[StarCopy] Shell COM drop-in cleanly released (%ls).\n", all_users ? L"HKLM" : L"HKCU");
    return 0;
}

int install_hook_startup() {
    std::wstring cmd = L"\"" + exe_full_path() + L"\" --daemon --hook --peer --silent --hide-console";
    if (!set_reg_sz(HKEY_CURRENT_USER, kRunKey, kRunValueName, cmd)) return 1;
    wprintf(L"[StarCopy] Logon daemon + Explorer Ctrl+V hook + LAN Peer registered (auto-close console enabled):\n  %ls\n", cmd.c_str());
    return 0;
}

int release_hook_startup() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
        RegDeleteValueW(hk, kRunValueName);
        RegCloseKey(hk);
    }
    wprintf(L"[StarCopy] Startup hook entry removed.\n");
    return 0;
}

int print_themes() {
    std::wstring active = sc::load_saved_theme_id();
    const auto& resolved = sc::resolve_theme(active);
    wprintf(L"StarCopy v%ls UI Themes (Active default: %ls -> %ls)\n\n",
            kStarCopyVersion, active.c_str(), resolved.display_name);
    for (const auto& c : sc::list_theme_choices()) {
        bool is_cur = (c.id == active);
        wprintf(L"  %lc %-18ls  %-24ls  [%ls]\n",
                is_cur ? L'*' : L' ', c.id.c_str(), c.display_name.c_str(), c.category.c_str());
    }
    wprintf(L"\nSet default:  StarCopy.exe --set-theme=teracopy-dark\n");
    wprintf(L"Live preview: StarCopy.exe --preview-theme=teracopy-dark\n");
    return 0;
}

int print_status() {
    const auto& io = sc::IoRingApi::get();
    auto ci = sc::query_code_integrity_status();
    std::wstring saved_theme = sc::load_saved_theme_id();
    const auto& resolved_theme = sc::resolve_theme(saved_theme);
    wprintf(L"StarCopy v%ls (%ls native C++20/Win32 - QD=4/8 IOCP + IoRing + LAN Peer + TrustedInstaller + Themes)\n",
            kStarCopyVersion, kStarCopyArchTag);
    wprintf(L"  Process Privileges    : %ls\n", sc::is_process_elevated() ? L"Administrator (elevated; --trusted-installer ready)" : L"Standard User");
    wprintf(L"  Windows 11 IoRing API : %ls\n", io.available ? L"AVAILABLE (enabled)" : L"unavailable (IOCP fallback)");
    wprintf(L"  Code Integrity / HVCI : CI=%ls  TestSign=%ls  HVCI=%ls\n",
            ci.ci_enabled ? L"ON" : L"OFF", ci.test_signing ? L"ON" : L"OFF", ci.hvci_umci ? L"ON" : L"OFF");
    wprintf(L"  UI Theme              : %ls (%ls, Windows=%ls)\n",
            saved_theme.c_str(), resolved_theme.display_name,
            sc::windows_uses_light_theme() ? L"Light" : L"Dark");
    wprintf(L"  Auto-Close Console    : ON (auto-closes cmd window on daemon/hook/peer/standalone UI startup)\n");
    wprintf(L"  Transfer History Log  : %ls\n", sc::history_log_path().c_str());

    std::wstring val;
    std::wstring fop_inproc = std::wstring(L"Software\\Classes\\CLSID\\") + kClsidFileOperation + L"\\InProcServer32";
    if (sc::xp_reg_get_sz(HKEY_CURRENT_USER, fop_inproc, nullptr, val)) {
        wprintf(L"  HKCU FileOperation    : ACTIVE -> %ls\n", val.c_str());
    } else {
        wprintf(L"  HKCU FileOperation    : stock Windows (windows.storage.dll)\n");
    }

    std::wstring wow_inproc = std::wstring(L"Software\\Classes\\WOW6432Node\\CLSID\\") + kClsidFileOperation + L"\\InProcServer32";
    if (sc::xp_reg_get_sz(HKEY_CURRENT_USER, wow_inproc, nullptr, val)) {
        wprintf(L"  WOW6432Node (x86 COM) : ACTIVE -> %ls\n", val.c_str());
    } else {
        wprintf(L"  WOW6432Node (x86 COM) : off\n");
    }

    if (sc::xp_reg_get_sz(HKEY_CURRENT_USER, kRunKey, kRunValueName, val)) {
        wprintf(L"  Logon Daemon/Hook     : ACTIVE -> %ls\n", val.c_str());
    } else {
        wprintf(L"  Logon Daemon/Hook     : off\n");
    }

    std::wstring shim_rc = exe_dir() + L"\\shims\\robocopy.exe";
    if (GetFileAttributesW(shim_rc.c_str()) != INVALID_FILE_ATTRIBUTES) {
        wprintf(L"  CLI Shims (PATH)      : ACTIVE -> %ls\\shims (robocopy.exe + xcopy.exe)\n", exe_dir().c_str());
    } else {
        wprintf(L"  CLI Shims (PATH)      : off (enable via --install-cli-shims)\n");
    }
    return 0;
}

void handle_pipe_client(HANDLE hPipe) {
    sc::MsgHeader hdr{};
    if (!sc::read_all(hPipe, &hdr, sizeof(hdr)) || hdr.magic != sc::kProtocolMagic || hdr.version != sc::kProtocolVersion) {
        CloseHandle(hPipe);
        return;
    }

    if (hdr.type == static_cast<uint32_t>(sc::MsgType::Ping)) {
        sc::MsgHeader pong{sc::kProtocolMagic, sc::kProtocolVersion, static_cast<uint32_t>(sc::MsgType::Pong), 0};
        sc::write_all(hPipe, &pong, sizeof(pong));
        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return;
    }

    if (hdr.type != static_cast<uint32_t>(sc::MsgType::SubmitJob) || hdr.payload_bytes > 64 * 1024 * 1024) {
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return;
    }

    std::vector<uint8_t> payload(hdr.payload_bytes);
    if (!sc::read_all(hPipe, payload.data(), hdr.payload_bytes)) {
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return;
    }

    sc::WireJobRequest req;
    if (!req.deserialize(payload.data(), payload.size())) {
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
        return;
    }

    sc::CopyOptions opts;
    opts.mode = req.mode;
    opts.verify = (req.flags & sc::kFlagVerify) != 0;
    opts.silent = (req.flags & sc::kFlagSilent) != 0;
    opts.use_unbuffered = (req.flags & sc::kFlagNoUnbuffered) == 0;
    opts.use_ioring = (req.flags & sc::kFlagNoIoRing) == 0;
    opts.use_zerocopy = (req.flags & sc::kFlagNoZeroCopy) == 0;
    opts.preserve_acl = (req.flags & sc::kFlagPreserveAcl) != 0;

    std::atomic<bool> cancel{false};
    std::atomic<bool> pause{false};
    std::atomic<uint32_t> live_limit{0};
    std::atomic<bool> run_now{false};
    std::unique_ptr<sc::ProgressWindow> ui;
    if (!opts.silent) {
        std::wstring title = (opts.mode == sc::CopyMode::Move) ? L"StarCopy - Moving" : L"StarCopy - Copying";
        std::wstring sub = ((opts.mode == sc::CopyMode::Move) ? L"Moving to " : L"Copying to ") + req.destination;
        ui = std::make_unique<sc::ProgressWindow>(title, sub, req.destination, &cancel, &pause, true, &live_limit, &run_now);
        ui->start();
    }

    std::mutex pipe_write_mtx;
    sc::CopyEngine engine;
    sc::CopyResult res = engine.execute(req.sources, req.destination, req.dest_names, opts,
        [&](const sc::ProgressPayload& prog) {
            std::lock_guard<std::mutex> g(pipe_write_mtx);
            sc::MsgHeader ph{sc::kProtocolMagic, sc::kProtocolVersion, static_cast<uint32_t>(sc::MsgType::Progress), sizeof(prog)};
            sc::write_all(hPipe, &ph, sizeof(ph));
            sc::write_all(hPipe, &prog, sizeof(prog));
        },
        &cancel, &pause,
        ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
        &live_limit, &run_now
    );

    sc::PostCopyAction after = ui ? ui->selected_post_action() : sc::PostCopyAction::None;
    if (ui) ui->finish(res);

    sc::CompletePayload done{};
    done.hresult       = static_cast<int32_t>(res.hr);
    done.errors        = static_cast<uint32_t>(res.errors);
    done.files_copied  = res.files_copied;
    done.files_skipped = res.files_skipped;
    done.bytes_copied  = res.bytes_copied;
    done.elapsed_ms    = res.elapsed_ms;
    done.verified_ok   = static_cast<uint32_t>(res.verified_ok);
    done.verified_fail = static_cast<uint32_t>(res.verified_fail);

    {
        std::lock_guard<std::mutex> g(pipe_write_mtx);
        sc::MsgHeader ch{sc::kProtocolMagic, sc::kProtocolVersion, static_cast<uint32_t>(sc::MsgType::Complete), sizeof(done)};
        sc::write_all(hPipe, &ch, sizeof(ch));
        sc::write_all(hPipe, &done, sizeof(done));
    }

    FlushFileBuffers(hPipe);
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);

    if (ui) ui->close_and_join();
    if (res.errors == 0 && after != sc::PostCopyAction::None) {
        sc::execute_post_copy_action(after, req.destination);
    }
}

void print_usage() {
    wprintf(
        L"StarCopy v%ls (%ls) - FastCopy-class Engine, Shell Drop-In, Themes, Network, MTP & Device-to-Disk\n\n"
        L"Usage:\n"
        L"  StarCopy.exe [options] <src|starcopy://...|mtp://...> <dst|starcopy://...|mtp://...>\n"
        L"  StarCopy.exe --devices                        List local/USB/SD/network disks & MTP phones/cameras\n"
        L"  StarCopy.exe --mtp-ls mtp://0/[path]          Browse folders & files on a connected MTP device\n"
        L"  StarCopy.exe --offload <dev_or_mtp> <dst>     Incremental verified Device-to-Disk offload\n"
        L"  StarCopy.exe --daemon [--hook] [--peer] [--silent] [--hide-console|--keep-console]\n"
        L"  StarCopy.exe --list-themes                    List all 12 built-in themes (TeraCopy, FastCopy, Fluent, Nord, Dracula...)\n"
        L"  StarCopy.exe --set-theme=<id>                 Set persistent default UI theme (e.g. teracopy-dark, teracopy-classic)\n"
        L"  StarCopy.exe --preview-theme[=<id>]           Launch interactive live theme preview UI\n"
        L"  StarCopy.exe --history[=N]                    Show last N completed transfers from history.log\n"
        L"  StarCopy.exe --shim=robocopy|xcopy <args...>  Run StarCopy with robocopy/xcopy CLI syntax\n"
        L"  StarCopy.exe --install-shell | --release-shell [--all-users]  (x64 + WOW6432Node x86 + XP hook)\n"
        L"  StarCopy.exe --install-cli-shims | --release-cli-shims        (Safe PATH robocopy/xcopy shims)\n"
        L"  StarCopy.exe --install-hook  | --release-hook                 (Explorer Ctrl+V hook + daemon, auto-closes console)\n"
        L"  StarCopy.exe --inspect-system-binary --target=windows.storage|shell32|robocopy|xcopy\n"
        L"  StarCopy.exe --generate-proxy-def    --target=windows.storage|shell32 [--out=<dir>]\n"
        L"  StarCopy.exe --replace-system-binary --target=... [--proxy-dll=<p>] [--dry-run] [--force]\n"
        L"  StarCopy.exe --restore-system-binary --target=...\n"
        L"  StarCopy.exe --peers | --hash=sha256|xxh64 | --hash-check=<f> | --export-integrations | --status\n\n"
        L"Copy & UI Options:\n"
        L"  --mode=force|diff-newer|diff-sizedate|diff-noover|sync|move|delete\n"
        L"  --conflict=overwrite|skip|newer|rename        (rename = TeraCopy-style Keep Both 'file (2).ext')\n"
        L"  --theme=<id>             Override UI theme for this transfer (teracopy-dark, teracopy-classic, teracopy-pro...)\n"
        L"  --topmost / --compact    Pin progress window Always-On-Top / Start in Compact Mini-Mode\n"
        L"  --log=<file>             Append transfer summary report to custom log file\n"
        L"  --include=\"*.iso;*.wim\"  --exclude=\"node_modules;.git;*.tmp\"\n"
        L"  --preset=<name>          --save-preset=<name>   --list-presets\n"
        L"  --trusted-installer      (--ti) Impersonate NT SERVICE\\TrustedInstaller + SeBackup/SeRestore\n"
        L"  --verify / --resume / --limit=<MB/s> / --acl --altstream --sparse --hardlinks\n"
        L"  --after=none|open|eject|sleep|hibernate|shutdown / --ui / --notify / --silent\n",
        kStarCopyVersion, kStarCopyArchTag
    );
}

} // namespace

namespace sc {

int run_daemon_loop(bool quiet) {
    if (!quiet) {
        wprintf(L"[StarCopy v%ls] Daemon listening on %ls (IoRing=%ls)...\n",
                kStarCopyVersion, sc::kPipeName, sc::IoRingApi::get().available ? L"ON" : L"OFF");
        fflush(stdout);
    }
    while (true) {
        HANDLE hPipe = CreateNamedPipeW(
            sc::kPipeName,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536, 65536, 0, nullptr
        );
        if (hPipe == INVALID_HANDLE_VALUE) { Sleep(100); continue; }
        BOOL connected = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (connected) std::thread(handle_pipe_client, hPipe).detach();
        else CloseHandle(hPipe);
    }
    return 0;
}

} // namespace sc

int wmain(int argc, wchar_t** argv) {
    // Tier 2 Multi-Call Binary detection: when invoked as robocopy.exe or xcopy.exe!
    if (argc >= 1) {
        std::wstring mc = sc::detect_multicall_shim(argv[0]);
        if (!mc.empty()) {
            std::vector<std::wstring> forwarded;
            for (int i = 1; i < argc; ++i) forwarded.emplace_back(argv[i]);
            return (mc == L"robocopy") ? sc::run_robocopy_shim(forwarded) : sc::run_xcopy_shim(forwarded);
        }
    }

    // Immediate startup scan: auto-close console window for background daemon/hook/peer or standalone GUI launches!
    {
        bool pre_bg = false, pre_hide = false, pre_keep = false, pre_gui = false;
        for (int i = 1; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a == L"--daemon" || a == L"--hook" || a == L"--peer") pre_bg = true;
            else if (a == L"--hide-console" || a == L"--auto-close-console") pre_hide = true;
            else if (a == L"--keep-console" || a == L"--console") pre_keep = true;
            else if (a == L"--ui" || a == L"--demo-ui" || a == L"--preview-theme" || a.rfind(L"--preview-theme=", 0) == 0) pre_gui = true;
        }
        if (!pre_keep) {
            if (pre_bg || pre_hide) {
                auto_close_console_on_startup(true);
            } else if (pre_gui) {
                auto_close_console_on_startup(false); // Closes auto-spawned cmd window, keeps interactive terminal intact
            }
        }
    }

    if (argc < 2) {
        // If double-clicked directly from Explorer (sole console owner), auto-close cmd and open interactive Theme Preview!
        if (is_sole_console_owner() && GetConsoleWindow() != nullptr) {
            auto_close_console_on_startup(true);
            return sc::run_theme_preview_demo(sc::load_saved_theme_id());
        }
        print_usage();
        return 0;
    }

    // Explicit --shim=robocopy / --shim=xcopy prefix forwards all remaining arguments verbatim
    {
        std::wstring first = argv[1];
        if (first == L"--shim=robocopy" || first == L"--shim=xcopy") {
            std::vector<std::wstring> forwarded;
            for (int i = 2; i < argc; ++i) forwarded.emplace_back(argv[i]);
            return (first == L"--shim=robocopy") ? sc::run_robocopy_shim(forwarded) : sc::run_xcopy_shim(forwarded);
        }
    }

    sc::CopyOptions opts;
    std::wstring mode_str = L"force";
    std::wstring conflict_str = L"overwrite";
    std::wstring include_str, exclude_str, after_str = L"none";
    std::wstring preset_load, preset_save;
    std::wstring hash_algo, hash_out, hash_check;
    std::wstring sys_target = L"windows.storage", proxy_dll_path, test_root;
    std::wstring theme_override, set_theme_val, shot_bmp_path, custom_log_path;
    bool daemon = false, hook = false, peer = false, list_peers = false;
    bool list_devices = false, mtp_ls = false, offload_mode = false, mode_explicit = false;
    bool show_ui = false, notify = false, list_presets_flag = false;
    bool list_themes_flag = false, preview_theme_flag = false;
    bool show_history = false;
    size_t history_count = 20;
    bool ui_topmost = false, ui_compact = false;
    bool install_shell = false, release_shell = false;
    bool install_hook = false, release_hook = false;
    bool install_shims = false, release_shims = false;
    bool inspect_sys = false, gen_proxy = false, replace_sys = false, restore_sys = false;
    bool dry_run = false, force_flag = false;
    bool export_integ = false, all_users = false, status = false;
    uint16_t peer_port = sc::kPeerTcpPort;
    std::vector<std::wstring> positional;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--help" || a == L"-h" || a == L"/?") { print_usage(); return 0; }
        else if (a == L"--version" || a == L"-v") { wprintf(L"StarCopy v%ls (%ls)\n", kStarCopyVersion, kStarCopyArchTag); return 0; }
        else if (a == L"--daemon") daemon = true;
        else if (a == L"--hook") hook = true;
        else if (a == L"--peer") peer = true;
        else if (a == L"--peers") list_peers = true;
        else if (a == L"--devices") list_devices = true;
        else if (a == L"--mtp-ls") mtp_ls = true;
        else if (a == L"--offload") offload_mode = true;
        else if (a == L"--ui") show_ui = true;
        else if (a == L"--notify") notify = true;
        else if (a == L"--topmost" || a == L"--always-on-top") ui_topmost = true;
        else if (a == L"--compact" || a == L"--mini") ui_compact = true;
        else if (a == L"--hide-console" || a == L"--auto-close-console" || a == L"--keep-console" || a == L"--console") { /* handled above */ }
        else if (a == L"--list-themes") list_themes_flag = true;
        else if (a == L"--preview-theme" || a == L"--demo-ui") preview_theme_flag = true;
        else if (a.rfind(L"--preview-theme=", 0) == 0) { preview_theme_flag = true; theme_override = a.substr(16); }
        else if (a.rfind(L"--theme=", 0) == 0) theme_override = a.substr(8);
        else if (a.rfind(L"--set-theme=", 0) == 0) set_theme_val = a.substr(12);
        else if (a.rfind(L"--shot-bmp=", 0) == 0) { preview_theme_flag = true; shot_bmp_path = a.substr(11); }
        else if (a == L"--history") show_history = true;
        else if (a.rfind(L"--history=", 0) == 0) { show_history = true; int n = _wtoi(a.c_str() + 10); if (n > 0) history_count = static_cast<size_t>(n); }
        else if (a.rfind(L"--log=", 0) == 0) custom_log_path = a.substr(6);
        else if (a == L"--install-shell") install_shell = true;
        else if (a == L"--release-shell") release_shell = true;
        else if (a == L"--install-hook") install_hook = true;
        else if (a == L"--release-hook") release_hook = true;
        else if (a == L"--install-cli-shims") install_shims = true;
        else if (a == L"--release-cli-shims") release_shims = true;
        else if (a == L"--inspect-system-binary") inspect_sys = true;
        else if (a == L"--generate-proxy-def") gen_proxy = true;
        else if (a == L"--replace-system-binary") replace_sys = true;
        else if (a == L"--restore-system-binary") restore_sys = true;
        else if (a == L"--dry-run") dry_run = true;
        else if (a == L"--force") force_flag = true;
        else if (a == L"--export-integrations") export_integ = true;
        else if (a == L"--all-users") all_users = true;
        else if (a == L"--status") status = true;
        else if (a == L"--list-presets") list_presets_flag = true;
        else if (a == L"--trusted-installer" || a == L"--ti") opts.trusted_installer = true;
        else if (a == L"--verify") opts.verify = true;
        else if (a == L"--resume") opts.resume = true;
        else if (a == L"--acl") opts.preserve_acl = true;
        else if (a == L"--altstream") opts.preserve_altstream = true;
        else if (a == L"--sparse") opts.preserve_sparse = true;
        else if (a == L"--hardlinks") opts.preserve_hardlinks = true;
        else if (a == L"--eject") { after_str = L"eject"; opts.after_action = sc::PostCopyAction::SafeEject; }
        else if (a == L"--no-unbuffered") opts.use_unbuffered = false;
        else if (a == L"--no-ioring") opts.use_ioring = false;
        else if (a == L"--no-zerocopy") opts.use_zerocopy = false;
        else if (a == L"--silent" || a == L"-q") opts.silent = true;
        else if (a.rfind(L"--buf=", 0) == 0) opts.buffer_mb = static_cast<uint32_t>(_wtoi(a.c_str() + 6));
        else if (a.rfind(L"--threads=", 0) == 0) opts.threads = static_cast<uint32_t>(_wtoi(a.c_str() + 10));
        else if (a.rfind(L"--limit=", 0) == 0) opts.limit_mbps = static_cast<uint32_t>(_wtoi(a.c_str() + 8));
        else if (a.rfind(L"--port=", 0) == 0) peer_port = static_cast<uint16_t>(_wtoi(a.c_str() + 7));
        else if (a.rfind(L"--include=", 0) == 0) include_str = a.substr(10);
        else if (a.rfind(L"--exclude=", 0) == 0) exclude_str = a.substr(10);
        else if (a.rfind(L"--preset=", 0) == 0) preset_load = a.substr(9);
        else if (a.rfind(L"--save-preset=", 0) == 0) preset_save = a.substr(14);
        else if (a.rfind(L"--hash=", 0) == 0) hash_algo = a.substr(7);
        else if (a.rfind(L"--out=", 0) == 0) hash_out = a.substr(6);
        else if (a.rfind(L"--hash-check=", 0) == 0) hash_check = a.substr(13);
        else if (a.rfind(L"--target=", 0) == 0) sys_target = a.substr(9);
        else if (a.rfind(L"--proxy-dll=", 0) == 0) proxy_dll_path = a.substr(12);
        else if (a.rfind(L"--test-root=", 0) == 0) test_root = a.substr(12);
        else if (a.rfind(L"--after=", 0) == 0) { after_str = a.substr(8); opts.after_action = parse_after_str(after_str); }
        else if (a.rfind(L"--conflict=", 0) == 0) {
            conflict_str = a.substr(11);
            bool ok = false;
            opts.conflict = parse_conflict_str(conflict_str, ok);
            if (!ok) { fwprintf(stderr, L"Unknown conflict policy: %ls (use overwrite|skip|newer|rename)\n", conflict_str.c_str()); return 2; }
        }
        else if (a.rfind(L"--mode=", 0) == 0) {
            mode_str = a.substr(7);
            mode_explicit = true;
            bool ok = false;
            opts.mode = parse_mode_str(mode_str, ok);
            if (!ok) { fwprintf(stderr, L"Unknown mode: %ls\n", mode_str.c_str()); return 2; }
        } else {
            positional.push_back(a);
        }
    }

    if (list_themes_flag) return print_themes();
    if (!set_theme_val.empty()) {
        std::wstring norm = sc::normalize_theme_id(set_theme_val);
        if (!sc::is_valid_theme_id(norm)) {
            fwprintf(stderr, L"[StarCopy] Unknown theme '%ls'. Run --list-themes to see available themes.\n", set_theme_val.c_str());
            return 2;
        }
        sc::save_default_theme_id(norm);
        const auto& resolved = sc::resolve_theme(norm);
        wprintf(L"[StarCopy] Default UI theme set to '%ls' (%ls).\n", norm.c_str(), resolved.display_name);
        if (!preview_theme_flag && positional.empty()) return 0;
    }
    if (preview_theme_flag) {
        std::wstring tid = theme_override.empty() ? sc::load_saved_theme_id() : theme_override;
        if (!sc::is_valid_theme_id(tid)) {
            fwprintf(stderr, L"[StarCopy] Unknown theme '%ls'. Run --list-themes.\n", tid.c_str());
            return 2;
        }
        return sc::run_theme_preview_demo(tid, shot_bmp_path, ui_topmost, ui_compact);
    }
    if (show_history) return sc::print_transfer_history(history_count);

    if (status) return print_status();
    if (list_devices) return sc::print_connected_devices();
    if (mtp_ls) {
        if (positional.empty()) { fwprintf(stderr, L"Usage: StarCopy.exe --mtp-ls mtp://0/[path]\n"); return 2; }
        sc::MtpTarget mt;
        if (!sc::parse_mtp_url(positional[0], mt)) { fwprintf(stderr, L"Invalid MTP URI: %ls (expected mtp://<device>/[path])\n", positional[0].c_str()); return 2; }
        return sc::list_mtp_directory(mt);
    }
    if (offload_mode) {
        if (!mode_explicit) opts.mode = sc::CopyMode::DiffSizeDate;
        opts.verify = true;
    }
    if (install_shell) return install_shell_integration(all_users);
    if (release_shell) return release_shell_integration(all_users);
    if (install_hook) return install_hook_startup();
    if (release_hook) return release_hook_startup();
    if (install_shims) return sc::install_cli_shims(exe_full_path());
    if (release_shims) return sc::release_cli_shims(exe_full_path());
    if (inspect_sys) return sc::inspect_system_binary(sys_target, test_root);
    if (gen_proxy) {
        std::wstring out_d = hash_out.empty() ? (exe_dir() + L"\\proxy_gen") : hash_out;
        return sc::generate_system_proxy_def(sys_target, out_d, test_root);
    }
    if (replace_sys) return sc::replace_system_binary(sys_target, exe_full_path(), proxy_dll_path, test_root, dry_run, force_flag);
    if (restore_sys) return sc::restore_system_binary(sys_target, test_root);

    if (export_integ) {
        std::wstring out_d = positional.empty() ? (exe_dir() + L"\\integrations") : positional[0];
        return sc::export_file_manager_integrations(exe_full_path(), out_d);
    }
    if (list_presets_flag) {
        auto list = sc::list_presets();
        wprintf(L"Saved presets (%ls): %zu\n", sc::presets_ini_path().c_str(), list.size());
        for (const auto& n : list) wprintf(L"  - %ls\n", n.c_str());
        return 0;
    }
    if (!preset_save.empty()) {
        sc::PresetConfig pc;
        pc.mode = mode_str;
        pc.include_spec = include_str;
        pc.exclude_spec = exclude_str;
        pc.verify = opts.verify;
        pc.resume = opts.resume;
        pc.acl = opts.preserve_acl;
        pc.altstream = opts.preserve_altstream;
        pc.sparse = opts.preserve_sparse;
        pc.hardlinks = opts.preserve_hardlinks;
        pc.limit_mbps = opts.limit_mbps;
        pc.after = after_str;
        pc.conflict = conflict_str;
        pc.theme = theme_override;
        if (!sc::save_preset(preset_save, pc)) { fwprintf(stderr, L"Failed to save preset.\n"); return 1; }
        wprintf(L"[StarCopy] Saved preset '%ls' -> %ls\n", preset_save.c_str(), sc::presets_ini_path().c_str());
        if (positional.size() < 2) return 0;
    }
    if (!preset_load.empty()) {
        sc::PresetConfig pc;
        if (!sc::load_preset(preset_load, pc)) { fwprintf(stderr, L"Preset not found: %ls\n", preset_load.c_str()); return 1; }
        bool ok = false;
        opts.mode = parse_mode_str(pc.mode, ok);
        if (conflict_str == L"overwrite" && !pc.conflict.empty()) {
            bool cok = false;
            opts.conflict = parse_conflict_str(pc.conflict, cok);
        }
        if (theme_override.empty() && !pc.theme.empty()) theme_override = pc.theme;
        if (include_str.empty()) include_str = pc.include_spec;
        if (exclude_str.empty()) exclude_str = pc.exclude_spec;
        opts.verify             |= pc.verify;
        opts.resume             |= pc.resume;
        opts.preserve_acl       |= pc.acl;
        opts.preserve_altstream |= pc.altstream;
        opts.preserve_sparse    |= pc.sparse;
        opts.preserve_hardlinks |= pc.hardlinks;
        if (opts.limit_mbps == 0) opts.limit_mbps = pc.limit_mbps;
        if (opts.after_action == sc::PostCopyAction::None) opts.after_action = parse_after_str(pc.after);
    }
    if (!include_str.empty()) opts.include_patterns = sc::split_patterns(include_str);
    if (!exclude_str.empty()) opts.exclude_patterns = sc::split_patterns(exclude_str);

    if (!hash_algo.empty()) return sc::run_hash_export(positional, hash_algo, hash_out);
    if (!hash_check.empty()) return sc::run_hash_verify_manifest(hash_check);

    if (list_peers) {
        auto peers = sc::discover_lan_peers(650);
        wprintf(L"[StarCopy] Discovered %zu LAN peer(s):\n", peers.size());
        for (const auto& p : peers) {
            wprintf(L"  starcopy://%ls:%u/  (%ls)\n", p.ip.c_str(), p.port, p.hostname.c_str());
        }
        return 0;
    }

    // Background modes (--daemon, --hook, --peer can all run together in ONE process!)
    if (peer && !daemon && !hook) return sc::run_peer_server(peer_port, opts.silent);
    if (hook || daemon) {
        HANDLE hSingle = acquire_daemon_single_instance();
        if (!hSingle) return 0; // Another StarCopy daemon instance is already active
        int rc = 0;
        if (hook) {
            if (peer) std::thread([peer_port, s = opts.silent]() { sc::run_peer_server(peer_port, s); }).detach();
            rc = sc::run_explorer_paste_hook(daemon, opts.silent);
        } else {
            if (peer) std::thread([peer_port, s = opts.silent]() { sc::run_peer_server(peer_port, s); }).detach();
            rc = sc::run_daemon_loop(opts.silent);
        }
        CloseHandle(hSingle);
        return rc;
    }

    if (opts.mode == sc::CopyMode::Delete) {
        if (positional.empty()) { fwprintf(stderr, L"No targets for --mode=delete\n"); return 2; }
        sc::CopyEngine engine;
        auto res = engine.execute(positional, L"", {}, opts);
        if (!opts.silent) {
            if (!res.elevation_status.empty()) wprintf(L"  Privilege : %ls\n", res.elevation_status.c_str());
            wprintf(L"Deleted %llu items in %llu ms (errors=%llu)\n", res.files_copied, res.elapsed_ms, res.errors);
        }
        return (res.errors == 0) ? 0 : 1;
    }

    if (positional.size() < 2) {
        fwprintf(stderr, L"Need at least one source and one destination.\n");
        return 2;
    }

    std::wstring dst = positional.back();
    positional.pop_back();

    // 1. MTP / WPD Portable Device -> Local Disk (Pull / Device-to-Disk Offload)
    sc::MtpTarget mtp_src, mtp_dst;
    if (positional.size() == 1 && sc::parse_mtp_url(positional[0], mtp_src)) {
        std::atomic<bool> cancel{false}, pause{false};
        std::atomic<uint32_t> live_limit{opts.limit_mbps};
        std::unique_ptr<sc::ProgressWindow> ui;
        if (show_ui && !opts.silent) {
            ui = std::make_unique<sc::ProgressWindow>(L"StarCopy - MTP Device to Disk", L"Offloading " + positional[0] + L" -> " + dst, dst, &cancel, &pause, true, &live_limit, nullptr, opts.after_action, theme_override, ui_topmost, ui_compact);
            ui->start();
        }
        auto res = sc::mtp_pull_to_disk(mtp_src, dst, opts,
            ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
            &cancel, &live_limit);
        sc::PostCopyAction final_after = ui ? ui->selected_post_action() : opts.after_action;
        if (ui) { ui->finish(res); ui->close_and_join(); }
        sc::append_transfer_history({L"mtp-pull", positional[0], dst, res.files_copied, res.files_skipped, res.bytes_copied, res.elapsed_ms, res.errors, res.verified_ok, res.verified_fail}, custom_log_path);
        if (!opts.silent) {
            double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
            double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
            wprintf(L"[StarCopy MTP->Disk] Done in %.3f s | %.2f MB @ %.1f MB/s | copied=%llu skipped=%llu errors=%llu\n",
                    sec, mb, mb / sec, res.files_copied, res.files_skipped, res.errors);
            if (opts.verify) wprintf(L"  Verify : OK=%llu  FAIL=%llu\n", res.verified_ok, res.verified_fail);
            for (const auto& e : res.error_list) fwprintf(stderr, L"  [ERR %lu] %ls (%ls)\n", e.win32_error, e.path.c_str(), e.message.c_str());
        }
        if (res.errors == 0 && res.verified_fail == 0 && final_after != sc::PostCopyAction::None) sc::execute_post_copy_action(final_after, dst);
        return (res.errors == 0 && res.verified_fail == 0) ? 0 : 1;
    }

    // 2. Local Disk -> MTP / WPD Portable Device (Push)
    if (sc::parse_mtp_url(dst, mtp_dst)) {
        std::atomic<bool> cancel{false}, pause{false};
        std::atomic<uint32_t> live_limit{opts.limit_mbps};
        std::unique_ptr<sc::ProgressWindow> ui;
        if (show_ui && !opts.silent) {
            ui = std::make_unique<sc::ProgressWindow>(L"StarCopy - Disk to MTP Device", L"Sending to " + dst, L"", &cancel, &pause, true, &live_limit, nullptr, sc::PostCopyAction::None, theme_override, ui_topmost, ui_compact);
            ui->start();
        }
        auto res = sc::mtp_push_from_disk(positional, mtp_dst, opts,
            ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
            &cancel, &live_limit);
        if (ui) { ui->finish(res); ui->close_and_join(); }
        sc::append_transfer_history({L"mtp-push", positional[0], dst, res.files_copied, res.files_skipped, res.bytes_copied, res.elapsed_ms, res.errors, res.verified_ok, res.verified_fail}, custom_log_path);
        if (!opts.silent) {
            double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
            double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
            wprintf(L"[StarCopy Disk->MTP] Done in %.3f s | %.2f MB @ %.1f MB/s | copied=%llu errors=%llu\n",
                    sec, mb, mb / sec, res.files_copied, res.errors);
            for (const auto& e : res.error_list) fwprintf(stderr, L"  [ERR %lu] %ls (%ls)\n", e.win32_error, e.path.c_str(), e.message.c_str());
        }
        return (res.errors == 0) ? 0 : 1;
    }

    // 3. StarCopy LAN Peer -> Local Disk (Bidirectional PULL!)
    sc::PeerTarget peer_src;
    if (positional.size() == 1 && sc::parse_peer_url(positional[0], peer_src)) {
        std::atomic<bool> cancel{false}, pause{false};
        std::atomic<uint32_t> live_limit{opts.limit_mbps};
        std::unique_ptr<sc::ProgressWindow> ui;
        if (show_ui && !opts.silent) {
            ui = std::make_unique<sc::ProgressWindow>(L"StarCopy - LAN Peer Pull", L"Pulling from " + positional[0] + L" -> " + dst, dst, &cancel, &pause, true, &live_limit, nullptr, opts.after_action, theme_override, ui_topmost, ui_compact);
            ui->start();
        }
        auto st = sc::pull_from_peer(peer_src, dst,
            ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
            &cancel, &live_limit);
        sc::PostCopyAction final_after = ui ? ui->selected_post_action() : opts.after_action;
        if (ui) {
            sc::CopyResult fake;
            fake.files_copied = st.files_sent;
            fake.bytes_copied = st.bytes_logical;
            fake.elapsed_ms = st.elapsed_ms;
            fake.errors = st.errors;
            fake.bottleneck_hint = L"StarCopy LAN Peer Pull (delta + LZ compression)";
            ui->finish(fake);
            ui->close_and_join();
        }
        sc::append_transfer_history({L"peer-pull", positional[0], dst, st.files_sent, 0, st.bytes_logical, st.elapsed_ms, st.errors, 0, 0}, custom_log_path);
        if (!opts.silent) {
            double sec = static_cast<double>(std::max<uint64_t>(st.elapsed_ms, 1)) / 1000.0;
            double mb_log = static_cast<double>(st.bytes_logical) / (1024.0 * 1024.0);
            double mb_wire = static_cast<double>(st.bytes_wire) / (1024.0 * 1024.0);
            wprintf(L"[StarCopy Peer Pull] Received %llu file(s) | %.2f MB logical (%.2f MB on wire) @ %.1f MB/s eff | delta_skip=%llu compressed=%llu errors=%u\n",
                    st.files_sent, mb_log, mb_wire, mb_log / sec, st.blocks_skipped_delta, st.blocks_compressed, st.errors);
        }
        if (st.errors == 0 && final_after != sc::PostCopyAction::None) sc::execute_post_copy_action(final_after, dst);
        return st.errors == 0 ? 0 : 1;
    }

    // 4. Local Disk -> StarCopy LAN Peer URL (starcopy://host[:port]/remote_path)
    sc::PeerTarget peer_target;
    if (sc::parse_peer_url(dst, peer_target)) {
        std::atomic<bool> cancel{false}, pause{false};
        std::atomic<uint32_t> live_limit{opts.limit_mbps};
        std::unique_ptr<sc::ProgressWindow> ui;
        if (show_ui && !opts.silent) {
            ui = std::make_unique<sc::ProgressWindow>(L"StarCopy - LAN Peer Push", L"Sending to " + dst, L"", &cancel, &pause, true, &live_limit, nullptr, sc::PostCopyAction::None, theme_override, ui_topmost, ui_compact);
            ui->start();
        }
        auto st = sc::push_to_peer(positional, peer_target,
            ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
            &cancel, &live_limit);
        if (ui) {
            sc::CopyResult fake;
            fake.files_copied = st.files_sent;
            fake.bytes_copied = st.bytes_logical;
            fake.elapsed_ms = st.elapsed_ms;
            fake.errors = st.errors;
            fake.bottleneck_hint = L"StarCopy LAN Peer (delta + LZ compression)";
            ui->finish(fake);
            ui->close_and_join();
        }
        sc::append_transfer_history({L"peer-push", positional[0], dst, st.files_sent, 0, st.bytes_logical, st.elapsed_ms, st.errors, 0, 0}, custom_log_path);
        if (!opts.silent) {
            double sec = static_cast<double>(std::max<uint64_t>(st.elapsed_ms, 1)) / 1000.0;
            double mb_log = static_cast<double>(st.bytes_logical) / (1024.0 * 1024.0);
            double mb_wire = static_cast<double>(st.bytes_wire) / (1024.0 * 1024.0);
            wprintf(L"[StarCopy Peer] Sent %llu file(s) | %.2f MB logical (%.2f MB on wire) @ %.1f MB/s eff | delta_skip=%llu compressed=%llu errors=%u\n",
                    st.files_sent, mb_log, mb_wire, mb_log / sec, st.blocks_skipped_delta, st.blocks_compressed, st.errors);
        }
        return st.errors == 0 ? 0 : 1;
    }

    std::atomic<bool> cancel{false}, pause{false}, run_now{false};
    std::atomic<uint32_t> live_limit{opts.limit_mbps};
    std::unique_ptr<sc::ProgressWindow> ui;
    if (show_ui && !opts.silent) {
        std::wstring title = (opts.mode == sc::CopyMode::Move) ? L"StarCopy - Moving" : L"StarCopy - Copying";
        std::wstring sub = ((opts.mode == sc::CopyMode::Move) ? L"Moving to " : L"Copying to ") + dst;
        ui = std::make_unique<sc::ProgressWindow>(title, sub, dst, &cancel, &pause, true, &live_limit, &run_now, opts.after_action, theme_override, ui_topmost, ui_compact);
        ui->start();
    }

    sc::CopyEngine engine;
    sc::CopyResult res = engine.execute(positional, dst, {}, opts,
        opts.silent ? sc::ProgressCallback{} : [&](const sc::ProgressPayload& p) {
            double mbps = static_cast<double>(p.speed_bps) / (1024.0 * 1024.0);
            double mb_done = static_cast<double>(p.bytes_done) / (1024.0 * 1024.0);
            wprintf(L"\r  %llu/%llu files | %.1f MB | %.1f MB/s   ", p.files_done, p.files_total, mb_done, mbps);
            fflush(stdout);
        },
        &cancel, &pause,
        ui ? sc::LiveProgressCallback{[&](const sc::LiveProgress& lp) { ui->update(lp); }} : sc::LiveProgressCallback{},
        &live_limit, &run_now
    );

    sc::PostCopyAction final_after = ui ? ui->selected_post_action() : opts.after_action;
    if (ui) {
        ui->finish(res);
        ui->close_and_join();
    } else if (notify) {
        double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
        double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
        wchar_t body[256];
        swprintf(body, 256, L"%llu files (%.1f MB) @ %.1f MB/s in %.2fs - %llu errors",
                 res.files_copied, mb, mb / sec, sec, res.errors);
        sc::send_windows_notification(
            (res.errors == 0) ? L"StarCopy complete" : L"StarCopy finished with errors",
            body, (res.errors == 0) ? NIIF_INFO : NIIF_ERROR);
    }

    sc::append_transfer_history({mode_str, positional[0], dst, res.files_copied, res.files_skipped, res.bytes_copied, res.elapsed_ms, res.errors, res.verified_ok, res.verified_fail}, custom_log_path);

    if (!opts.silent) {
        double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
        double mb = static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0);
        wprintf(L"\r                                                              \r");
        wprintf(L"[StarCopy v%ls] Done in %.3f s | %.2f MB @ %.1f MB/s | copied=%llu skipped=%llu errors=%llu\n",
                kStarCopyVersion, sec, mb, mb / sec, res.files_copied, res.files_skipped, res.errors);
        if (!res.elevation_status.empty()) {
            wprintf(L"  Privilege : %ls\n", res.elevation_status.c_str());
        }
        wprintf(L"  Topology  : %ls (%ls) -> %ls (%ls)\n",
                res.src_topo.media_label().c_str(), res.src_topo.fs_name.c_str(),
                res.dst_topo.media_label().c_str(), res.dst_topo.fs_name.c_str());
        wprintf(L"  Pipelines : ZeroCopy=%llu  Unbuffered=%llu  IoRing=%llu  Buffered=%llu  Resumed=%llu  Hardlinks=%llu  Sparse=%llu\n",
                res.count_zerocopy, res.count_unbuffered, res.count_ioring, res.count_buffered,
                res.count_resumed, res.count_hardlinks, res.count_sparse);
        if (opts.verify) {
            wprintf(L"  Verify    : OK=%llu  FAIL=%llu (unbuffered read-back xxHash64)\n", res.verified_ok, res.verified_fail);
        }
        wprintf(L"  Hint      : %ls\n", res.bottleneck_hint.c_str());
        for (size_t i = 0; i < std::min<size_t>(res.error_list.size(), 10); ++i) {
            fwprintf(stderr, L"  [ERR %lu] %ls (%ls)\n",
                     res.error_list[i].win32_error, res.error_list[i].path.c_str(), res.error_list[i].message.c_str());
        }
    }

    if (res.errors == 0 && res.verified_fail == 0 && final_after != sc::PostCopyAction::None) {
        sc::execute_post_copy_action(final_after, dst);
    }
    return (res.errors == 0 && res.verified_fail == 0) ? 0 : 1;
}
