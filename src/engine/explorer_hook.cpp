#include "explorer_hook.h"
#include "copy_engine.h"
#include "themes.h"
#include "ui_progress.h"
#include "../common/protocol.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <exdisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <shellapi.h>
#include <oleauto.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace sc {

namespace {

constexpr ULONG_PTR kSyntheticMarker = 0x53544350ULL; // 'STCP' - lets fallback Ctrl+V pass untouched
constexpr UINT kMsgHandlePaste  = WM_APP + 77;
constexpr UINT kMsgDaemonTray   = WM_APP + 78;
constexpr UINT kTrayMenuToggle  = 2001;
constexpr UINT kTrayMenuOpen    = 2002;
constexpr UINT kTrayMenuExit    = 2003;
constexpr UINT kTrayMenuPreview = 2004;
constexpr UINT kTrayThemeBase   = 2100;

HWND g_hook_hwnd = nullptr;
HHOOK g_kbd_hook = nullptr;
bool g_hook_silent = false;
std::atomic<bool> g_hook_paused{false};

bool is_explorer_window(HWND hwnd, bool& is_desktop) {
    is_desktop = false;
    if (!hwnd) return false;
    wchar_t cls[64] = {};
    if (!GetClassNameW(hwnd, cls, 64)) return false;
    if (wcscmp(cls, L"CabinetWClass") == 0 || wcscmp(cls, L"ExploreWClass") == 0) {
        return true;
    }
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
        is_desktop = true;
        return true;
    }
    return false;
}

void resend_ctrl_v_to_explorer() {
    INPUT in[4] = {};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_CONTROL; in[0].ki.dwExtraInfo = kSyntheticMarker;
    in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = 'V';        in[1].ki.dwExtraInfo = kSyntheticMarker;
    in[2].type = INPUT_KEYBOARD; in[2].ki.wVk = 'V';        in[2].ki.dwFlags = KEYEVENTF_KEYUP; in[2].ki.dwExtraInfo = kSyntheticMarker;
    in[3].type = INPUT_KEYBOARD; in[3].ki.wVk = VK_CONTROL; in[3].ki.dwFlags = KEYEVENTF_KEYUP; in[3].ki.dwExtraInfo = kSyntheticMarker;
    SendInput(4, in, sizeof(INPUT));
}

bool get_active_explorer_folder(HWND fg, bool is_desktop, std::wstring& out_path) {
    out_path.clear();
    if (is_desktop) {
        return xp_get_desktop_dir(out_path);
    }

    IShellWindows* psw = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_IShellWindows, reinterpret_cast<void**>(&psw))) || !psw) {
        return false;
    }

    long count = 0;
    psw->get_Count(&count);
    bool found = false;

    for (long i = 0; i < count && !found; ++i) {
        VARIANT vi{};
        vi.vt = VT_I4;
        vi.lVal = i;
        IDispatch* disp = nullptr;
        if (SUCCEEDED(psw->Item(vi, &disp)) && disp) {
            IWebBrowserApp* wb = nullptr;
            if (SUCCEEDED(disp->QueryInterface(IID_IWebBrowserApp, reinterpret_cast<void**>(&wb))) && wb) {
                SHANDLE_PTR h = 0;
                if (SUCCEEDED(wb->get_HWND(&h)) && reinterpret_cast<HWND>(h) == fg) {
                    IServiceProvider* sp = nullptr;
                    if (SUCCEEDED(wb->QueryInterface(IID_IServiceProvider, reinterpret_cast<void**>(&sp))) && sp) {
                        IShellBrowser* sb = nullptr;
                        if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, reinterpret_cast<void**>(&sb))) && sb) {
                            IShellView* sv = nullptr;
                            if (SUCCEEDED(sb->QueryActiveShellView(&sv)) && sv) {
                                IFolderView* fv = nullptr;
                                if (SUCCEEDED(sv->QueryInterface(IID_IFolderView, reinterpret_cast<void**>(&fv))) && fv) {
                                    IPersistFolder2* pf = nullptr;
                                    if (SUCCEEDED(fv->GetFolder(IID_IPersistFolder2, reinterpret_cast<void**>(&pf))) && pf) {
                                        PIDLIST_ABSOLUTE pidl = nullptr;
                                        if (SUCCEEDED(pf->GetCurFolder(&pidl)) && pidl) {
                                            wchar_t buf[MAX_PATH] = {};
                                            if (SHGetPathFromIDListW(pidl, buf) && buf[0] != L'\0') {
                                                out_path = buf;
                                                found = true;
                                            }
                                            CoTaskMemFree(pidl);
                                        }
                                        pf->Release();
                                    }
                                    fv->Release();
                                }
                                sv->Release();
                            }
                            sb->Release();
                        }
                        sp->Release();
                    }
                }
                wb->Release();
            }
            disp->Release();
        }
    }

    psw->Release();
    return found;
}

bool read_clipboard_files(std::vector<std::wstring>& out_files, bool& is_move) {
    out_files.clear();
    is_move = false;
    if (!OpenClipboard(nullptr)) return false;

    HANDLE hDropMem = GetClipboardData(CF_HDROP);
    if (hDropMem) {
        HDROP hDrop = static_cast<HDROP>(GlobalLock(hDropMem));
        if (hDrop) {
            UINT n = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                std::wstring s(len + 1, L'\0');
                DragQueryFileW(hDrop, i, s.data(), len + 1);
                s.resize(len);
                out_files.push_back(std::move(s));
            }
            GlobalUnlock(hDropMem);
        }
    }

    UINT fmtDropEffect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    HANDLE hEff = GetClipboardData(fmtDropEffect);
    if (hEff) {
        DWORD* pe = static_cast<DWORD*>(GlobalLock(hEff));
        if (pe) {
            is_move = (*pe & DROPEFFECT_MOVE) != 0;
            GlobalUnlock(hEff);
        }
    }

    CloseClipboard();
    return !out_files.empty();
}

void handle_explorer_paste(HWND fg) {
    bool is_desktop = false;
    if (!is_explorer_window(fg, is_desktop)) {
        resend_ctrl_v_to_explorer();
        return;
    }

    std::vector<std::wstring> files;
    bool is_move = false;
    if (!read_clipboard_files(files, is_move)) {
        resend_ctrl_v_to_explorer();
        return;
    }

    std::wstring dst_folder;
    if (!get_active_explorer_folder(fg, is_desktop, dst_folder)) {
        // Virtual folder (MTP, ZIP, Control Panel, This PC) -> let stock Explorer handle Ctrl+V!
        resend_ctrl_v_to_explorer();
        return;
    }

    // Dispatch copy/move on a background thread with native progress UI
    std::thread([files = std::move(files), dst_folder = std::move(dst_folder), is_move]() {
        CopyOptions opts;
        opts.mode = is_move ? CopyMode::Move : CopyMode::Force;
        opts.silent = false;

        std::atomic<bool> cancel{false};
        std::atomic<bool> pause{false};
        std::atomic<uint32_t> live_limit{0};
        std::atomic<bool> run_now{false};
        std::wstring title = is_move ? L"StarCopy - Moving" : L"StarCopy - Copying";
        std::wstring sub = (is_move ? L"Moving to " : L"Copying to ") + dst_folder;

        auto ui = std::make_unique<ProgressWindow>(title, sub, dst_folder, &cancel, &pause, true, &live_limit, &run_now);
        ui->start();

        CopyEngine engine;
        auto res = engine.execute(files, dst_folder + L"\\", {}, opts,
            nullptr, &cancel, &pause,
            [&](const LiveProgress& lp) {
                ui->update(lp);
            },
            &live_limit, &run_now
        );

        PostCopyAction after = ui->selected_post_action();
        ui->finish(res);
        ui->close_and_join();
        if (res.errors == 0 && after != PostCopyAction::None) {
            execute_post_copy_action(after, dst_folder);
        }
    }).detach();
}

LRESULT CALLBACK kbd_hook_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && !g_hook_paused.load(std::memory_order_relaxed) &&
        (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb->vkCode == 'V' && kb->dwExtraInfo != kSyntheticMarker) {
            bool ctrl  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            bool alt   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (ctrl && !alt && !shift) {
                HWND fg = GetForegroundWindow();
                bool is_desk = false;
                if (is_explorer_window(fg, is_desk) && IsClipboardFormatAvailable(CF_HDROP)) {
                    // Defer COM work off the low-level hook thread so keyboard input never stalls!
                    if (g_hook_hwnd) {
                        PostMessageW(g_hook_hwnd, kMsgHandlePaste, reinterpret_cast<WPARAM>(fg), 0);
                        return 1; // Swallowed (will resend if folder turns out to be virtual)
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_kbd_hook, nCode, wParam, lParam);
}

LRESULT CALLBACK hook_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgHandlePaste) {
        handle_explorer_paste(reinterpret_cast<HWND>(wParam));
        return 0;
    }
    if (msg == kMsgDaemonTray && (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU)) {
        POINT pt{};
        GetCursorPos(&pt);
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"StarCopy v0.7.0 (COM + Ctrl+V + LAN Peer + MTP)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kTrayMenuToggle,
                    g_hook_paused.load() ? L"Resume Explorer Ctrl+V Hook" : L"Pause Explorer Ctrl+V Hook");

        HMENU theme_sub = CreatePopupMenu();
        auto choices = list_theme_choices();
        std::wstring cur_theme = load_saved_theme_id();
        for (size_t i = 0; i < choices.size(); ++i) {
            UINT flags = MF_STRING | ((choices[i].id == cur_theme) ? MF_CHECKED : MF_UNCHECKED);
            AppendMenuW(theme_sub, flags, kTrayThemeBase + static_cast<UINT>(i), choices[i].display_name.c_str());
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(theme_sub), L"UI Theme");
        AppendMenuW(menu, MF_STRING, kTrayMenuPreview, L"Preview Theme UI...");
        AppendMenuW(menu, MF_STRING, kTrayMenuOpen, L"Open StarCopy Folder");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kTrayMenuExit, L"Exit StarCopy Daemon");
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
        return 0;
    }
    if (msg == WM_COMMAND) {
        UINT id = LOWORD(wParam);
        auto choices = list_theme_choices();
        if (id >= kTrayThemeBase && id < kTrayThemeBase + choices.size()) {
            save_default_theme_id(choices[id - kTrayThemeBase].id);
        } else if (id == kTrayMenuPreview) {
            std::wstring active = load_saved_theme_id();
            std::thread([active]() { run_theme_preview_demo(active); }).detach();
        } else if (id == kTrayMenuToggle) {
            g_hook_paused.store(!g_hook_paused.load());
        } else if (id == kTrayMenuOpen) {
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, path, MAX_PATH);
            std::wstring p(path);
            size_t pos = p.find_last_of(L"\\/");
            if (pos != std::wstring::npos) p.resize(pos);
            ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (id == kTrayMenuExit) {
            DestroyWindow(hwnd);
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 101;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

// Declared in main.cpp so --daemon --hook can run in one background process
extern int run_daemon_loop(bool quiet);

int run_explorer_paste_hook(bool with_daemon, bool silent) {
    g_hook_silent = silent;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (with_daemon) {
        std::thread([silent]() { run_daemon_loop(silent); }).detach();
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &hook_wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"StarCopyPasteHookWnd";
    RegisterClassExW(&wc);

    g_hook_hwnd = CreateWindowExW(0, wc.lpszClassName, L"StarCopyHook", 0,
                                  0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);

    if (g_hook_hwnd) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = g_hook_hwnd;
        nid.uID = 101;
        nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
        nid.uCallbackMessage = kMsgDaemonTray;
        HICON hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
        nid.hIcon = hIcon ? hIcon : LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy(nid.szTip, L"StarCopy v0.7.0 - Active (COM + Ctrl+V + Peer + MTP)", 127);
        Shell_NotifyIconW(NIM_ADD, &nid);
    }

    g_kbd_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &kbd_hook_proc, hInst, 0);
    if (!g_kbd_hook) {
        fwprintf(stderr, L"[StarCopy] Failed to install keyboard hook (err=%lu)\n", GetLastError());
        CoUninitialize();
        return 1;
    }

    if (!silent) {
        wprintf(L"[StarCopy] Explorer Ctrl+V paste hook active%ls.\n",
                with_daemon ? L" (+ Named Pipe daemon)" : L"");
        fflush(stdout);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(g_kbd_hook);
    g_kbd_hook = nullptr;
    if (g_hook_hwnd) { DestroyWindow(g_hook_hwnd); g_hook_hwnd = nullptr; }
    CoUninitialize();
    return 0;
}

} // namespace sc
