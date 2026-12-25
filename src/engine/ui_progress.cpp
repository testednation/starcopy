#include "ui_progress.h"
#include "../common/xp_compat.h"
#include "../common/win_paths.h"
#include "trusted_installer.h"
#include <shellapi.h>
#include <algorithm>
#include <cstdio>

namespace sc {

namespace {
constexpr int kBtnOpenId        = 1000;
constexpr int kBtnPauseId       = 1001;
constexpr int kBtnCancelId      = 1002;
constexpr int kCmbLimitId       = 1003;
constexpr int kCmbAfterId       = 1004;
constexpr int kBtnRunNowId      = 1005;
constexpr int kListErrorsId     = 1006;
constexpr int kBtnRetryId       = 1007;
constexpr int kBtnUnlockRetryId = 1008;
constexpr int kBtnCopyLogId     = 1009;
constexpr int kBtnTiRetryId     = 1010;

constexpr UINT kMsgRefresh = WM_APP + 10;
constexpr UINT kMsgDone    = WM_APP + 11;
constexpr UINT kMsgTray    = WM_APP + 12;
constexpr UINT_PTR kTimerAutoClose = 42;
std::atomic<UINT> g_next_tray_id{500};

constexpr uint32_t kLimitChoices[] = {0, 200, 100, 50, 25, 10};
const wchar_t* kLimitLabels[] = {
    L"Speed: Unlimited", L"Limit: 200 MB/s", L"Limit: 100 MB/s",
    L"Limit: 50 MB/s", L"Limit: 25 MB/s", L"Limit: 10 MB/s"
};
const wchar_t* kAfterLabels[] = {
    L"After: Nothing", L"After: Open Folder", L"After: Safe Eject USB",
    L"After: Sleep PC", L"After: Hibernate", L"After: Shutdown PC"
};

HICON load_starcopy_icon(HINSTANCE hInst) {
    HICON h = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
}

const wchar_t* pipeline_name(uint32_t p) {
    switch (p) {
        case 1: return L"Zero-Copy / LAN Peer";
        case 2: return L"Unbuffered IOCP (QD=4/8)";
        case 3: return L"Win11 IoRing Batch";
        case 4: return L"Buffered";
        default: return L"Initializing";
    }
}

std::wstring format_bytes(uint64_t b) {
    wchar_t buf[64];
    if (b >= (1ULL << 30)) swprintf(buf, 64, L"%.2f GB", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
    else if (b >= (1ULL << 20)) swprintf(buf, 64, L"%.1f MB", static_cast<double>(b) / (1024.0 * 1024.0));
    else if (b >= (1ULL << 10)) swprintf(buf, 64, L"%.1f KB", static_cast<double>(b) / 1024.0);
    else swprintf(buf, 64, L"%llu B", b);
    return buf;
}

std::wstring format_duration(uint64_t seconds) {
    wchar_t buf[32];
    uint64_t h = seconds / 3600;
    uint64_t m = (seconds % 3600) / 60;
    uint64_t s = seconds % 60;
    if (h > 0) swprintf(buf, 32, L"%llu:%02llu:%02llu", h, m, s);
    else swprintf(buf, 32, L"%02llu:%02llu", m, s);
    return buf;
}

bool is_warning_hint(const std::wstring& hint) {
    return hint.find(L"USB 2.0") != std::wstring::npos ||
           hint.find(L">90%") != std::wstring::npos ||
           hint.find(L"Network") != std::wstring::npos ||
           hint.find(L"Queued") != std::wstring::npos;
}

void draw_round_box(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border, int border_px = 1) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = (border_px > 0) ? CreatePen(PS_SOLID, border_px, border)
                               : static_cast<HPEN>(GetStockObject(NULL_PEN));
    HGDIOBJ ob = SelectObject(hdc, br);
    HGDIOBJ op = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(br);
    if (border_px > 0) DeleteObject(pen);
}

} // namespace

void send_windows_notification(const std::wstring& title, const std::wstring& body, DWORD info_flags) {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    static const wchar_t* kCls = L"StarCopyNotifyHost";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hInst;
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    HWND hw = CreateWindowExW(0, kCls, L"StarCopy", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    if (!hw) return;

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hw;
    nid.uID = g_next_tray_id.fetch_add(1, std::memory_order_relaxed);
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
    nid.hIcon = load_starcopy_icon(hInst);
    wcsncpy(nid.szTip, L"StarCopy", 127);
    wcsncpy(nid.szInfoTitle, title.c_str(), 63);
    wcsncpy(nid.szInfo, body.c_str(), 255);
    nid.dwInfoFlags = info_flags | NIIF_NOSOUND;

    Shell_NotifyIconW(NIM_ADD, &nid);
    Sleep(250);
    Shell_NotifyIconW(NIM_DELETE, &nid);
    DestroyWindow(hw);
}

ProgressWindow::ProgressWindow(const std::wstring& title, const std::wstring& subtitle,
                               const std::wstring& dest_folder,
                               std::atomic<bool>* cancel_flag, std::atomic<bool>* pause_flag,
                               bool notify_on_complete,
                               std::atomic<uint32_t>* live_limit_mbps,
                               std::atomic<bool>* run_now_flag,
                               PostCopyAction initial_after)
    : title_(title), subtitle_(subtitle), dest_folder_(dest_folder),
      cancel_flag_(cancel_flag), pause_flag_(pause_flag),
      live_limit_mbps_(live_limit_mbps), run_now_flag_(run_now_flag),
      post_action_(static_cast<uint32_t>(initial_after)),
      notify_on_complete_(notify_on_complete),
      light_theme_(windows_uses_light_theme()),
      tray_id_(g_next_tray_id.fetch_add(1, std::memory_order_relaxed)) {
    latest_.bottleneck_hint = L"Starting...";
}

ProgressWindow::~ProgressWindow() {
    close_and_join();
}

PostCopyAction ProgressWindow::selected_post_action() const {
    return static_cast<PostCopyAction>(post_action_.load(std::memory_order_relaxed));
}

void ProgressWindow::start() {
    ui_thread_ = std::thread(&ProgressWindow::ui_thread_main, this);
    for (int i = 0; i < 60 && !ready_.load(std::memory_order_acquire); ++i) {
        Sleep(10);
    }
}

void ProgressWindow::update(const LiveProgress& prog) {
    {
        std::lock_guard<std::mutex> g(mtx_);
        latest_ = prog;
        double mbps = static_cast<double>(prog.wire.speed_bps) / (1024.0 * 1024.0);
        speed_history_.push_back(mbps);
        if (speed_history_.size() > 64) speed_history_.pop_front();
        if (mbps > peak_mbps_) peak_mbps_ = mbps * 1.15;
    }
    if (hwnd_) PostMessageW(hwnd_, kMsgRefresh, 0, 0);
}

void ProgressWindow::finish(const CopyResult& res) {
    {
        std::lock_guard<std::mutex> g(mtx_);
        finished_ = true;
        final_res_ = res;
        has_errors_ = (res.errors > 0 || res.verified_fail > 0);
        latest_.bottleneck_hint = res.bottleneck_hint;
        latest_.queued_waiting = false;
        latest_.wire.files_done = res.files_copied + res.files_skipped;
        latest_.wire.bytes_done = res.bytes_copied;
        latest_.elapsed_ms = res.elapsed_ms;
        double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
        double mbps = (static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0)) / sec;
        wchar_t buf[256];
        swprintf(buf, 256, L"Done in %.2fs  |  %ls @ %.1f MB/s  |  %llu copied, %llu errors",
                 sec, format_bytes(res.bytes_copied).c_str(), mbps, res.files_copied, res.errors);
        summary_ = buf;
    }
    if (hwnd_) PostMessageW(hwnd_, kMsgDone, 0, 0);
}

void ProgressWindow::close_and_join() {
    if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    if (ui_thread_.joinable()) ui_thread_.join();
}

void ProgressWindow::draw_owner_button(const DRAWITEMSTRUCT* dis) {
    if (!dis) return;
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool focused  = (dis->itemState & ODS_FOCUS) != 0;
    int id = static_cast<int>(dis->CtlID);

    bool done = false;
    { std::lock_guard<std::mutex> g(mtx_); done = finished_; }

    COLORREF cBg     = light_theme_ ? RGB(245, 247, 251) : RGB(18, 22, 30);
    COLORREF cFill   = light_theme_ ? RGB(255, 255, 255) : RGB(33, 40, 54);
    COLORREF cBorder = light_theme_ ? RGB(203, 213, 225) : RGB(56, 68, 89);
    COLORREF cText   = light_theme_ ? RGB(24, 32, 44)    : RGB(236, 242, 250);

    if (id == kBtnRunNowId) {
        cFill   = light_theme_ ? RGB(22, 163, 94) : RGB(28, 158, 92);
        cBorder = light_theme_ ? RGB(16, 132, 76) : RGB(52, 211, 134);
        cText   = RGB(255, 255, 255);
    } else if (id == kBtnTiRetryId) {
        cFill   = light_theme_ ? RGB(124, 58, 237) : RGB(109, 40, 217);
        cBorder = light_theme_ ? RGB(109, 40, 217) : RGB(157, 114, 246);
        cText   = RGB(255, 255, 255);
    } else if (id == kBtnCancelId && !done) {
        cFill   = light_theme_ ? RGB(254, 242, 242) : RGB(78, 30, 36);
        cBorder = light_theme_ ? RGB(248, 113, 113) : RGB(185, 68, 76);
        cText   = light_theme_ ? RGB(185, 28, 28)   : RGB(255, 212, 215);
    }

    if (pressed) {
        cFill = light_theme_
            ? RGB(std::max(0, GetRValue(cFill) - 18), std::max(0, GetGValue(cFill) - 18), std::max(0, GetBValue(cFill) - 18))
            : RGB(std::min(255, GetRValue(cFill) + 18), std::min(255, GetGValue(cFill) + 18), std::min(255, GetBValue(cFill) + 18));
    }
    if (disabled) {
        cFill   = light_theme_ ? RGB(236, 240, 246) : RGB(26, 31, 41);
        cBorder = light_theme_ ? RGB(218, 224, 234) : RGB(42, 49, 63);
        cText   = light_theme_ ? RGB(148, 163, 184) : RGB(96, 108, 128);
    } else if (focused) {
        cBorder = light_theme_ ? RGB(37, 99, 235) : RGB(96, 165, 250);
    }

    HBRUSH bgBr = CreateSolidBrush(cBg);
    FillRect(hdc, &rc, bgBr);
    DeleteObject(bgBr);

    draw_round_box(hdc, rc, S(8), cFill, cBorder, 1);

    wchar_t text[128] = {};
    GetWindowTextW(dis->hwndItem, text, 127);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, cText);
    HGDIOBJ of = ui_font_ ? SelectObject(hdc, ui_font_) : nullptr;
    RECT tr = rc;
    if (pressed) OffsetRect(&tr, 0, 1);
    DrawTextW(hdc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (of) SelectObject(hdc, of);
}

void ProgressWindow::update_taskbar_and_tray() {
    if (!hwnd_) return;
    LiveProgress lp{};
    bool fin = false, err = false;
    (void)err;
    bool paused = pause_flag_ && pause_flag_->load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(mtx_);
        lp = latest_;
        fin = finished_;
        err = has_errors_;
    }

    if (btn_run_now_) {
        ShowWindow(btn_run_now_, (!fin && lp.queued_waiting) ? SW_SHOW : SW_HIDE);
    }

#ifndef STARCOPY_XP
    if (taskbar_) {
        if (fin) {
            taskbar_->SetProgressState(hwnd_, err ? TBPF_ERROR : TBPF_NORMAL);
            taskbar_->SetProgressValue(hwnd_, 100, 100);
        } else if (paused || lp.queued_waiting) {
            taskbar_->SetProgressState(hwnd_, TBPF_PAUSED);
        } else if (lp.wire.bytes_total > 0) {
            taskbar_->SetProgressState(hwnd_, TBPF_NORMAL);
            taskbar_->SetProgressValue(hwnd_, lp.wire.bytes_done, lp.wire.bytes_total);
        } else if (lp.wire.files_total > 0) {
            taskbar_->SetProgressState(hwnd_, TBPF_NORMAL);
            taskbar_->SetProgressValue(hwnd_, lp.wire.files_done, lp.wire.files_total);
        } else {
            taskbar_->SetProgressState(hwnd_, TBPF_INDETERMINATE);
        }
    }
#endif

    double pct = 0.0;
    if (fin) pct = 100.0;
    else if (lp.wire.bytes_total > 0) pct = std::clamp((100.0 * lp.wire.bytes_done) / lp.wire.bytes_total, 0.0, 100.0);
    else if (lp.wire.files_total > 0) pct = std::clamp((100.0 * lp.wire.files_done) / lp.wire.files_total, 0.0, 100.0);
    double mbps = static_cast<double>(lp.wire.speed_bps) / (1024.0 * 1024.0);

    wchar_t wtitle[160];
    if (fin) swprintf(wtitle, 160, L"100%% - %ls", title_.c_str());
    else if (lp.queued_waiting) swprintf(wtitle, 160, L"Queued - %ls", title_.c_str());
    else if (paused) swprintf(wtitle, 160, L"Paused (%.0f%%) - %ls", pct, title_.c_str());
    else swprintf(wtitle, 160, L"%.0f%% (%.1f MB/s) - %ls", pct, mbps, title_.c_str());
    SetWindowTextW(hwnd_, wtitle);

    if (tray_added_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = tray_id_;
        nid.uFlags = NIF_TIP;
        wcsncpy(nid.szTip, wtitle, 127);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void ProgressWindow::show_completion_notification(const CopyResult& res) {
    if (!notify_on_complete_ || !hwnd_ || !tray_added_) return;
    bool warn = is_warning_hint(res.bottleneck_hint);
    bool notable = (res.errors > 0 || res.verified_fail > 0 || warn ||
                    res.bytes_copied >= 4ULL * 1024ULL * 1024ULL || res.elapsed_ms >= 400);
    if (!notable) return;

    if (res.elapsed_ms >= 30000) {
        MessageBeep(res.errors == 0 ? MB_OK : MB_ICONEXCLAMATION);
    }

    double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
    double mbps = (static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0)) / sec;

    std::wstring ntitle = (res.errors > 0 || res.verified_fail > 0)
        ? L"StarCopy finished with errors"
        : (warn ? L"StarCopy complete (bottleneck detected)" : L"StarCopy complete");

    wchar_t body[256];
    if (res.errors > 0 || res.verified_fail > 0) {
        swprintf(body, 256, L"%llu copied, %llu errors (%llu verify fails) - %ls @ %.1f MB/s",
                 res.files_copied, res.errors, res.verified_fail,
                 format_bytes(res.bytes_copied).c_str(), mbps);
    } else if (warn) {
        swprintf(body, 256, L"%llu files (%ls) @ %.1f MB/s in %.1fs\n%ls",
                 res.files_copied, format_bytes(res.bytes_copied).c_str(), mbps, sec,
                 res.bottleneck_hint.c_str());
    } else {
        swprintf(body, 256, L"%llu files (%ls) @ %.1f MB/s in %.2fs%ls",
                 res.files_copied, format_bytes(res.bytes_copied).c_str(), mbps, sec,
                 (res.verified_ok > 0) ? L" - Verified OK" : L"");
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = tray_id_;
    nid.uFlags = NIF_INFO;
    wcsncpy(nid.szInfoTitle, ntitle.c_str(), 63);
    wcsncpy(nid.szInfo, body, 255);
    nid.dwInfoFlags = (res.errors > 0 || res.verified_fail > 0) ? NIIF_ERROR
                    : (warn ? NIIF_WARNING : NIIF_INFO);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void ProgressWindow::expand_error_drawer() {
    if (!hwnd_ || drawer_expanded_) return;
    drawer_expanded_ = true;

    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    SetWindowPos(hwnd_, nullptr, wr.left, wr.top, wr.right - wr.left, S(518), SWP_NOZORDER);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    list_errors_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT,
                                   S(16), S(314), S(564), S(112), hwnd_, reinterpret_cast<HMENU>(kListErrorsId), hInst, nullptr);
    btn_retry_ = CreateWindowW(L"BUTTON", L"Retry Failed", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                               S(16), S(434), S(104), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnRetryId), hInst, nullptr);
    btn_unlock_retry_ = CreateWindowW(L"BUTTON", L"Unlock && Retry", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                      S(128), S(434), S(118), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnUnlockRetryId), hInst, nullptr);
    btn_ti_retry_ = CreateWindowW(L"BUTTON", L"Retry as TrustedInstaller", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(254), S(434), S(198), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnTiRetryId), hInst, nullptr);
    btn_copy_log_ = CreateWindowW(L"BUTTON", L"Copy Log", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(460), S(434), S(120), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnCopyLogId), hInst, nullptr);
    if (ui_font_sm_) {
        SendMessageW(list_errors_, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_sm_), TRUE);
    }
    if (ui_font_) {
        for (HWND b : {btn_retry_, btn_unlock_retry_, btn_ti_retry_, btn_copy_log_}) {
            SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
        }
    }

    std::lock_guard<std::mutex> g(mtx_);
    for (const auto& e : final_res_.error_list) {
        wchar_t line[512];
        swprintf(line, 512, L"[Err %lu] %ls - %ls", e.win32_error, e.path.c_str(), e.message.c_str());
        SendMessageW(list_errors_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line));
    }
}

void ProgressWindow::retry_failed_items(bool unlock_first, bool use_trusted_installer) {
    std::vector<CopyErrorItem> items;
    {
        std::lock_guard<std::mutex> g(mtx_);
        items = final_res_.error_list;
    }
    if (items.empty()) return;

    int fixed = 0, still_failed = 0;
    std::vector<CopyErrorItem> remaining;
    CopyEngine eng;
    CopyOptions opts;
    opts.silent = true;
    opts.trusted_installer = use_trusted_installer;
    std::wstring elev_note;

    for (const auto& e : items) {
        if (e.dst_path.empty()) { remaining.push_back(e); still_failed++; continue; }
        if (unlock_first) {
            int killed = 0;
            unlock_file_holders(e.path, killed);
            unlock_file_holders(e.dst_path, killed);
            Sleep(150);
        }
        if (use_trusted_installer && (e.win32_error == ERROR_ACCESS_DENIED || e.win32_error == ERROR_PRIVILEGE_NOT_HELD)) {
            enable_backup_restore_privileges();
            take_ownership_and_grant_admin(to_long_path(e.path));
            take_ownership_and_grant_admin(to_long_path(e.dst_path));
        }
        auto r = eng.execute({e.path}, e.dst_path, {}, opts);
        if (!r.elevation_status.empty() && elev_note.empty()) elev_note = r.elevation_status;
        if (r.errors == 0) {
            ++fixed;
        } else {
            ++still_failed;
            remaining.push_back(e);
        }
    }

    {
        std::lock_guard<std::mutex> g(mtx_);
        final_res_.error_list = remaining;
        final_res_.errors = remaining.size();
        has_errors_ = !remaining.empty();
        wchar_t buf[256];
        swprintf(buf, 256, L"%lsRetry: %d recovered, %d remaining",
                 use_trusted_installer ? L"[TI/Privileged] " : L"", fixed, still_failed);
        summary_ = buf;
        if (!elev_note.empty()) latest_.bottleneck_hint = elev_note;
    }
    if (list_errors_) {
        SendMessageW(list_errors_, LB_RESETCONTENT, 0, 0);
        for (const auto& e : remaining) {
            wchar_t line[512];
            swprintf(line, 512, L"[Err %lu] %ls - %ls", e.win32_error, e.path.c_str(), e.message.c_str());
            SendMessageW(list_errors_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line));
        }
    }
    update_taskbar_and_tray();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ProgressWindow::copy_errors_to_clipboard() {
    std::wstring text;
    {
        std::lock_guard<std::mutex> g(mtx_);
        for (const auto& e : final_res_.error_list) {
            wchar_t line[512];
            swprintf(line, 512, L"[Err %lu] %ls -> %ls (%ls)\r\n",
                     e.win32_error, e.path.c_str(), e.dst_path.c_str(), e.message.c_str());
            text += line;
        }
    }
    if (text.empty() || !OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (hg) {
        void* p = GlobalLock(hg);
        memcpy(p, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(hg);
        SetClipboardData(CF_UNICODETEXT, hg);
    }
    CloseClipboard();
}

void ProgressWindow::ui_thread_main() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
#ifndef STARCOPY_XP
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITaskbarList3, reinterpret_cast<void**>(&taskbar_))) && taskbar_) {
        taskbar_->HrInit();
    }
#endif

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    HICON hIcon = load_starcopy_icon(hInst);
    static const wchar_t* kCls = L"StarCopyProgressWndV4";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ProgressWindow::wnd_proc;
    wc.hInstance = hInst;
    wc.hIcon = hIcon;
    wc.hIconSm = hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(light_theme_ ? RGB(245, 247, 251) : RGB(18, 22, 30));
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    dpi_ = xp_get_window_dpi(nullptr);
    int w = S(612), h = S(356);
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    hwnd_ = CreateWindowExW(
        WS_EX_APPWINDOW,
        kCls, title_.c_str(),
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        sx, sy, w, h, nullptr, nullptr, hInst, this
    );

    if (hwnd_) {
        dpi_ = xp_get_window_dpi(hwnd_);
        xp_apply_dwm_window_polish(hwnd_, !light_theme_);
        SetWindowPos(hwnd_, nullptr, (GetSystemMetrics(SM_CXSCREEN) - S(612)) / 2,
                     (GetSystemMetrics(SM_CYSCREEN) - S(356)) / 2, S(612), S(356), SWP_NOZORDER);

        list_bg_brush_ = CreateSolidBrush(light_theme_ ? RGB(255, 255, 255) : RGB(13, 17, 24));
        ui_font_ = CreateFontW(-S(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        ui_font_sm_ = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        // Row 1 controls: live speed limit + post-copy action dropdowns
        cmb_limit_ = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                   S(16), S(240), S(162), S(180), hwnd_, reinterpret_cast<HMENU>(kCmbLimitId), hInst, nullptr);
        for (const auto* lbl : kLimitLabels) SendMessageW(cmb_limit_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
        int lim_sel = 0;
        if (live_limit_mbps_) {
            uint32_t cur = live_limit_mbps_->load(std::memory_order_relaxed);
            for (int i = 0; i < 6; ++i) if (kLimitChoices[i] == cur) lim_sel = i;
        }
        SendMessageW(cmb_limit_, CB_SETCURSEL, lim_sel, 0);

        cmb_after_ = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                   S(186), S(240), S(184), S(180), hwnd_, reinterpret_cast<HMENU>(kCmbAfterId), hInst, nullptr);
        for (const auto* lbl : kAfterLabels) SendMessageW(cmb_after_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
        SendMessageW(cmb_after_, CB_SETCURSEL, static_cast<WPARAM>(post_action_.load()), 0);

        // Row 2 owner-drawn rounded buttons
        btn_open_ = CreateWindowW(L"BUTTON", L"Open Folder", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(16), S(274), S(106), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnOpenId), hInst, nullptr);
        btn_run_now_ = CreateWindowW(L"BUTTON", L"Run Now", WS_CHILD | BS_OWNERDRAW,
                                     S(130), S(274), S(90), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnRunNowId), hInst, nullptr);
        btn_pause_ = CreateWindowW(L"BUTTON", L"Pause", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                   S(392), S(274), S(90), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnPauseId), hInst, nullptr);
        btn_cancel_ = CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                    S(490), S(274), S(90), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnCancelId), hInst, nullptr);

        if (ui_font_) {
            for (HWND c : {cmb_limit_, cmb_after_, btn_open_, btn_run_now_, btn_pause_, btn_cancel_}) {
                SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
            }
        }

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = tray_id_;
        nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
        nid.uCallbackMessage = kMsgTray;
        nid.hIcon = hIcon;
        wcsncpy(nid.szTip, title_.c_str(), 127);
        tray_added_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);

        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
    }

    ready_.store(true, std::memory_order_release);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (tray_added_ && hwnd_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = tray_id_;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_added_ = false;
    }
#ifndef STARCOPY_XP
    if (taskbar_) { taskbar_->Release(); taskbar_ = nullptr; }
#endif
    if (ui_font_) { DeleteObject(ui_font_); ui_font_ = nullptr; }
    if (ui_font_sm_) { DeleteObject(ui_font_sm_); ui_font_sm_ = nullptr; }
    if (list_bg_brush_) { DeleteObject(list_bg_brush_); list_bg_brush_ = nullptr; }
    hwnd_ = nullptr;
    CoUninitialize();
}

LRESULT CALLBACK ProgressWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ProgressWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<ProgressWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ProgressWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_msg(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ProgressWindow::handle_msg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case kMsgRefresh:
            update_taskbar_and_tray();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case kMsgDone: {
            CopyResult r;
            bool keep_open = false;
            {
                std::lock_guard<std::mutex> g(mtx_);
                r = final_res_;
                keep_open = has_errors_;
            }
            if (btn_pause_) EnableWindow(btn_pause_, FALSE);
            if (btn_run_now_) ShowWindow(btn_run_now_, SW_HIDE);
            if (btn_cancel_) {
                SetWindowTextW(btn_cancel_, L"Close");
                InvalidateRect(btn_cancel_, nullptr, TRUE);
            }
            update_taskbar_and_tray();
            show_completion_notification(r);
            if (keep_open) {
                expand_error_drawer();
            } else {
                SetTimer(hwnd, kTimerAutoClose, 550, nullptr);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case kMsgTray:
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            }
            return 0;

        case WM_DRAWITEM:
            draw_owner_button(reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
            return TRUE;

        case WM_CTLCOLORLISTBOX: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, light_theme_ ? RGB(30, 41, 59) : RGB(230, 237, 247));
            SetBkColor(hdc, light_theme_ ? RGB(255, 255, 255) : RGB(13, 17, 24));
            return reinterpret_cast<LRESULT>(list_bg_brush_);
        }

        case WM_TIMER:
            if (wParam == kTimerAutoClose) {
                KillTimer(hwnd, kTimerAutoClose);
                DestroyWindow(hwnd);
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (id == kCmbLimitId && code == CBN_SELCHANGE && live_limit_mbps_) {
                int sel = static_cast<int>(SendMessageW(cmb_limit_, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < 6) live_limit_mbps_->store(kLimitChoices[sel], std::memory_order_relaxed);
            } else if (id == kCmbAfterId && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(cmb_after_, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel <= 5) post_action_.store(static_cast<uint32_t>(sel), std::memory_order_relaxed);
            } else if (id == kBtnRunNowId && run_now_flag_) {
                run_now_flag_->store(true, std::memory_order_relaxed);
                ShowWindow(btn_run_now_, SW_HIDE);
            } else if (id == kBtnOpenId && !dest_folder_.empty()) {
                ShellExecuteW(nullptr, L"open", dest_folder_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (id == kBtnPauseId && pause_flag_) {
                bool now_paused = !pause_flag_->load(std::memory_order_relaxed);
                pause_flag_->store(now_paused, std::memory_order_relaxed);
                SetWindowTextW(btn_pause_, now_paused ? L"Resume" : L"Pause");
                InvalidateRect(btn_pause_, nullptr, TRUE);
                update_taskbar_and_tray();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (id == kBtnRetryId) {
                retry_failed_items(false, false);
            } else if (id == kBtnUnlockRetryId) {
                retry_failed_items(true, false);
            } else if (id == kBtnTiRetryId) {
                retry_failed_items(true, true);
            } else if (id == kBtnCopyLogId) {
                copy_errors_to_clipboard();
            } else if (id == kBtnCancelId) {
                bool done = false;
                { std::lock_guard<std::mutex> g(mtx_); done = finished_; }
                if (done) {
                    DestroyWindow(hwnd);
                } else if (cancel_flag_) {
                    cancel_flag_->store(true, std::memory_order_relaxed);
                    SetWindowTextW(btn_cancel_, L"Stopping...");
                    EnableWindow(btn_cancel_, FALSE);
                    InvalidateRect(btn_cancel_, nullptr, TRUE);
                }
            }
            return 0;
        }

        case WM_PAINT:
            paint(hwnd);
            return 0;

        case WM_CLOSE:
            if (cancel_flag_) {
                bool done = false;
                { std::lock_guard<std::mutex> g(mtx_); done = finished_; }
                if (!done) cancel_flag_->store(true, std::memory_order_relaxed);
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
#ifndef STARCOPY_XP
            if (taskbar_) taskbar_->SetProgressState(hwnd, TBPF_NOPROGRESS);
#endif
            if (tray_added_) {
                NOTIFYICONDATAW nid{};
                nid.cbSize = sizeof(nid);
                nid.hWnd = hwnd;
                nid.uID = tray_id_;
                Shell_NotifyIconW(NIM_DELETE, &nid);
                tray_added_ = false;
            }
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ProgressWindow::paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    // Modern Dark / Light palette
    const COLORREF cBg      = light_theme_ ? RGB(245, 247, 251) : RGB(18, 22, 30);
    const COLORREF cCard    = light_theme_ ? RGB(255, 255, 255) : RGB(24, 30, 41);
    const COLORREF cCardBdr = light_theme_ ? RGB(218, 225, 236) : RGB(44, 53, 70);
    const COLORREF cGraphBg = light_theme_ ? RGB(250, 252, 255) : RGB(13, 17, 24);
    const COLORREF cGrid    = light_theme_ ? RGB(228, 234, 243) : RGB(33, 41, 55);
    const COLORREF cText    = light_theme_ ? RGB(20, 28, 40)    : RGB(240, 245, 252);
    const COLORREF cMuted   = light_theme_ ? RGB(92, 106, 126)  : RGB(148, 163, 184);
    const COLORREF cBarBg   = light_theme_ ? RGB(224, 231, 241) : RGB(32, 39, 53);
    const COLORREF cAccent  = light_theme_ ? RGB(22, 163, 94)   : RGB(56, 224, 138);
    const COLORREF cArea    = light_theme_ ? RGB(214, 245, 227) : RGB(20, 66, 48);
    const COLORREF cWarn    = light_theme_ ? RGB(194, 114, 10)  : RGB(251, 191, 66);
    const COLORREF cWarnBg  = light_theme_ ? RGB(254, 243, 199) : RGB(52, 40, 18);
    const COLORREF cInfo    = light_theme_ ? RGB(29, 104, 206)  : RGB(125, 196, 255);
    const COLORREF cInfoBg  = light_theme_ ? RGB(236, 244, 255) : RGB(22, 36, 56);
    const COLORREF cErr     = RGB(232, 82, 82);

    HBRUSH bg = CreateSolidBrush(cBg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    LiveProgress lp{};
    std::wstring summary;
    std::deque<double> hist;
    double peak = 50.0;
    bool finished = false, has_err = false;
    bool paused = pause_flag_ && pause_flag_->load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> g(mtx_);
        lp = latest_;
        summary = summary_;
        hist = speed_history_;
        peak = peak_mbps_;
        finished = finished_;
        has_err = has_errors_;
    }

    SetBkMode(mem, TRANSPARENT);
    HFONT fTitle = CreateFontW(-S(17), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT fBody  = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HFONT fSmall = CreateFontW(-S(12), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    int pad = S(16);
    int right = rc.right - pad;

    // Header row: subtitle + live speed readout
    double cur_mbps = static_cast<double>(lp.wire.speed_bps) / (1024.0 * 1024.0);
    wchar_t speed_txt[64];
    swprintf(speed_txt, 64, L"%.1f MB/s", cur_mbps);

    SelectObject(mem, fTitle);
    SetTextColor(mem, cText);
    RECT rSub{pad, S(10), right - S(130), S(34)};
    DrawTextW(mem, subtitle_.c_str(), -1, &rSub, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    SetTextColor(mem, (paused || lp.queued_waiting) ? cWarn : (has_err ? cErr : cAccent));
    RECT rSpd{right - S(132), S(10), right, S(34)};
    DrawTextW(mem, lp.queued_waiting ? L"QUEUED" : (paused ? L"PAUSED" : speed_txt), -1, &rSpd, DT_RIGHT | DT_SINGLELINE);

    SelectObject(mem, fBody);
    SetTextColor(mem, cMuted);
    std::wstring cur_label = lp.current_file.empty() ? L"Preparing files..." : (L"File: " + lp.current_file);
    RECT rCur{pad, S(36), right - S(124), S(54)};
    DrawTextW(mem, cur_label.c_str(), -1, &rCur, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    wchar_t peak_txt[64];
    swprintf(peak_txt, 64, L"Peak %.0f MB/s", peak / 1.15);
    RECT rPeak{right - S(124), S(36), right, S(54)};
    DrawTextW(mem, peak_txt, -1, &rPeak, DT_RIGHT | DT_SINGLELINE);

    // Rounded speed graph card
    RECT gbox{pad, S(58), right, S(140)};
    draw_round_box(mem, gbox, S(10), cGraphBg, cCardBdr, 1);

    HRGN clipGraph = CreateRoundRectRgn(gbox.left + 1, gbox.top + 1, gbox.right, gbox.bottom, S(9), S(9));
    SelectClipRgn(mem, clipGraph);

    HPEN gridPen = CreatePen(PS_SOLID, 1, cGrid);
    HGDIOBJ oldPen = SelectObject(mem, gridPen);
    for (int i = 1; i <= 3; ++i) {
        int y = gbox.top + ((gbox.bottom - gbox.top) * i) / 4;
        MoveToEx(mem, gbox.left, y, nullptr);
        LineTo(mem, gbox.right, y);
    }

    if (hist.size() >= 2) {
        int gw = gbox.right - gbox.left - S(4);
        int gh = gbox.bottom - gbox.top - S(10);
        std::vector<POINT> poly;
        poly.reserve(hist.size() + 2);
        for (size_t i = 0; i < hist.size(); ++i) {
            int x = gbox.left + S(2) + static_cast<int>((static_cast<double>(i) / 63.0) * gw);
            double norm = std::clamp(hist[i] / std::max(peak, 10.0), 0.0, 1.0);
            int y = gbox.bottom - S(3) - static_cast<int>(norm * gh);
            poly.push_back({x, y});
        }
        std::vector<POINT> fillPts = poly;
        fillPts.push_back({poly.back().x, gbox.bottom - 1});
        fillPts.push_back({poly.front().x, gbox.bottom - 1});
        HBRUSH areaBrush = CreateSolidBrush(cArea);
        HPEN nullPen = static_cast<HPEN>(GetStockObject(NULL_PEN));
        HGDIOBJ ob = SelectObject(mem, areaBrush);
        SelectObject(mem, nullPen);
        Polygon(mem, fillPts.data(), static_cast<int>(fillPts.size()));
        SelectObject(mem, ob);
        DeleteObject(areaBrush);

        HPEN linePen = CreatePen(PS_SOLID, std::max(2, S(2)), paused ? cWarn : cAccent);
        SelectObject(mem, linePen);
        Polyline(mem, poly.data(), static_cast<int>(poly.size()));
        SelectObject(mem, gridPen);
        DeleteObject(linePen);
    }
    SelectObject(mem, oldPen);
    DeleteObject(gridPen);
    SelectClipRgn(mem, nullptr);
    DeleteObject(clipGraph);

    // Rounded progress bar
    RECT pbar{pad, S(148), right, S(170)};
    draw_round_box(mem, pbar, S(10), cBarBg, cCardBdr, 1);

    double pct = 0.0;
    if (finished) pct = 1.0;
    else if (lp.wire.bytes_total > 0) pct = std::clamp(static_cast<double>(lp.wire.bytes_done) / static_cast<double>(lp.wire.bytes_total), 0.0, 1.0);
    else if (lp.wire.files_total > 0) pct = std::clamp(static_cast<double>(lp.wire.files_done) / static_cast<double>(lp.wire.files_total), 0.0, 1.0);

    int fillW = static_cast<int>(pct * (pbar.right - pbar.left));
    if (fillW > 2) {
        HRGN clipBar = CreateRoundRectRgn(pbar.left + 1, pbar.top + 1, pbar.right, pbar.bottom, S(9), S(9));
        SelectClipRgn(mem, clipBar);
        RECT pfill{pbar.left, pbar.top, pbar.left + fillW, pbar.bottom};
        HBRUSH pfg = CreateSolidBrush(has_err ? cErr : ((paused || lp.queued_waiting) ? cWarn : cAccent));
        FillRect(mem, &pfill, pfg);
        DeleteObject(pfg);
        SelectClipRgn(mem, nullptr);
        DeleteObject(clipBar);
    }

    wchar_t pct_txt[32];
    swprintf(pct_txt, 32, L"%.0f%%", pct * 100.0);
    SelectObject(mem, fSmall);
    SetTextColor(mem, (light_theme_ && pct < 0.48) ? cText : RGB(255, 255, 255));
    DrawTextW(mem, pct_txt, -1, &pbar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Stats + ETA line
    SelectObject(mem, fBody);
    SetTextColor(mem, cText);
    wchar_t stats_txt[256];
    if (finished && !summary.empty()) {
        wcsncpy(stats_txt, summary.c_str(), 255);
        stats_txt[255] = L'\0';
    } else {
        std::wstring eta_str = L"--:--";
        if (lp.wire.speed_bps > 0 && lp.wire.bytes_total > lp.wire.bytes_done) {
            uint64_t rem_sec = (lp.wire.bytes_total - lp.wire.bytes_done) / lp.wire.speed_bps;
            eta_str = format_duration(rem_sec);
        }
        swprintf(stats_txt, 256, L"%llu / %llu files  |  %ls / %ls  |  ETA %ls  (Elapsed %ls)",
                 lp.wire.files_done, lp.wire.files_total,
                 format_bytes(lp.wire.bytes_done).c_str(), format_bytes(lp.wire.bytes_total).c_str(),
                 eta_str.c_str(), format_duration(lp.elapsed_ms / 1000).c_str());
    }
    RECT rStats{pad, S(177), right, S(197)};
    DrawTextW(mem, stats_txt, -1, &rStats, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Rounded Engine & Bottleneck status pill
    bool warn_hint = is_warning_hint(lp.bottleneck_hint);
    RECT rPill{pad, S(203), right, S(229)};
    draw_round_box(mem, rPill, S(8), warn_hint ? cWarnBg : cInfoBg, warn_hint ? cWarn : cCardBdr, 1);

    // Status dot inside pill
    int dotSz = S(7);
    int dotX = rPill.left + S(10);
    int dotY = (rPill.top + rPill.bottom - dotSz) / 2;
    HBRUSH dotBr = CreateSolidBrush(has_err ? cErr : (warn_hint ? cWarn : cAccent));
    HPEN nullPen = static_cast<HPEN>(GetStockObject(NULL_PEN));
    HGDIOBJ ob = SelectObject(mem, dotBr);
    HGDIOBJ op = SelectObject(mem, nullPen);
    Ellipse(mem, dotX, dotY, dotX + dotSz, dotY + dotSz);
    SelectObject(mem, ob);
    SelectObject(mem, op);
    DeleteObject(dotBr);

    SelectObject(mem, fSmall);
    SetTextColor(mem, warn_hint ? cWarn : cInfo);
    wchar_t badge_txt[256];
    swprintf(badge_txt, 256, L"%ls  |  %ls", pipeline_name(lp.wire.active_pipeline), lp.bottleneck_hint.c_str());
    RECT rBadge{dotX + dotSz + S(8), rPill.top, rPill.right - S(8), rPill.bottom};
    DrawTextW(mem, badge_txt, -1, &rBadge, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    (void)cCard;
    DeleteObject(fTitle);
    DeleteObject(fBody);
    DeleteObject(fSmall);

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

} // namespace sc
