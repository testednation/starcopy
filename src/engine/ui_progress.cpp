#include "ui_progress.h"
#include "../common/xp_compat.h"
#include "../common/win_paths.h"
#include "trusted_installer.h"
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>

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
constexpr int kCmbThemeId       = 1011;
constexpr int kBtnPinId         = 1012;
constexpr int kBtnCompactId     = 1013;

constexpr UINT kMsgRefresh = WM_APP + 10;
constexpr UINT kMsgDone    = WM_APP + 11;
constexpr UINT kMsgTray    = WM_APP + 12;
constexpr UINT kMsgShot    = WM_APP + 13;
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
    if (radius <= 1) {
        Rectangle(hdc, r.left, r.top, r.right, r.bottom);
    } else {
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    }
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(br);
    if (border_px > 0) DeleteObject(pen);
}

bool save_hbitmap_to_bmp24(HDC hdc, HBITMAP hbmp, int w, int h, const std::wstring& path) {
    if (!hbmp || w <= 0 || h <= 0) return false;
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = h; // bottom-up standard BMP
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;
    int stride = ((w * 3 + 3) & ~3);
    DWORD img_bytes = static_cast<DWORD>(stride * h);
    std::vector<uint8_t> pixels(img_bytes);
    if (!GetDIBits(hdc, hbmp, 0, static_cast<UINT>(h), pixels.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS)) {
        return false;
    }

    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42; // 'BM'
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + img_bytes;

    std::ofstream ofs(wide_to_utf8(path), std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    ofs.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
    ofs.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
    return ofs.good();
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
                               PostCopyAction initial_after,
                               const std::wstring& theme_id,
                               bool start_topmost,
                               bool start_compact)
    : title_(title), subtitle_(subtitle), dest_folder_(dest_folder),
      cancel_flag_(cancel_flag), pause_flag_(pause_flag),
      live_limit_mbps_(live_limit_mbps), run_now_flag_(run_now_flag),
      post_action_(static_cast<uint32_t>(initial_after)),
      notify_on_complete_(notify_on_complete),
      topmost_(start_topmost),
      compact_mode_(start_compact),
      theme_id_(theme_id.empty() ? load_saved_theme_id() : normalize_theme_id(theme_id)),
      theme_(resolve_theme(theme_id_)),
      theme_choices_(list_theme_choices()),
      tray_id_(g_next_tray_id.fetch_add(1, std::memory_order_relaxed)) {
    latest_.bottleneck_hint = L"Starting...";
}

ProgressWindow::~ProgressWindow() {
    close_and_join();
}

PostCopyAction ProgressWindow::selected_post_action() const {
    return static_cast<PostCopyAction>(post_action_.load(std::memory_order_relaxed));
}

std::wstring ProgressWindow::active_theme_id() const {
    return theme_id_;
}

void ProgressWindow::set_auto_close_on_finish(bool enable) {
    auto_close_on_finish_.store(enable, std::memory_order_relaxed);
}

void ProgressWindow::start() {
    ui_thread_ = std::thread(&ProgressWindow::ui_thread_main, this);
    for (int i = 0; i < 80 && !ready_.load(std::memory_order_acquire); ++i) {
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
        if (mbps > peak_mbps_) peak_mbps_ = mbps;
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
        latest_.file_bytes_done = latest_.file_bytes_total;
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

void ProgressWindow::wait_until_closed() {
    if (ui_thread_.joinable()) ui_thread_.join();
}

bool ProgressWindow::capture_bmp(const std::wstring& out_bmp_path) {
    if (!hwnd_) return false;
    {
        std::lock_guard<std::mutex> g(mtx_);
        pending_shot_path_ = out_bmp_path;
    }
    shot_ok_.store(false, std::memory_order_relaxed);
    shot_done_.store(false, std::memory_order_release);
    PostMessageW(hwnd_, kMsgShot, 0, 0);
    for (int i = 0; i < 200 && !shot_done_.load(std::memory_order_acquire); ++i) {
        Sleep(15);
    }
    return shot_ok_.load(std::memory_order_relaxed);
}

void ProgressWindow::apply_theme(const std::wstring& id, bool persist) {
    theme_id_ = normalize_theme_id(id);
    theme_ = resolve_theme(theme_id_);
    if (persist) {
        save_default_theme_id(theme_id_);
    }
    if (bg_brush_) { DeleteObject(bg_brush_); bg_brush_ = nullptr; }
    if (list_bg_brush_) { DeleteObject(list_bg_brush_); list_bg_brush_ = nullptr; }
    bg_brush_ = CreateSolidBrush(theme_.bg);
    list_bg_brush_ = CreateSolidBrush(theme_.list_bg);

    if (hwnd_) {
        xp_apply_dwm_window_polish(hwnd_, theme_.is_dark);
        relayout_controls();
        InvalidateRect(hwnd_, nullptr, TRUE);
        for (HWND c : {btn_open_, btn_run_now_, btn_pin_, btn_compact_, btn_pause_, btn_cancel_,
                       btn_retry_, btn_unlock_retry_, btn_ti_retry_, btn_copy_log_, list_errors_}) {
            if (c) InvalidateRect(c, nullptr, TRUE);
        }
        UpdateWindow(hwnd_);
    }
}

void ProgressWindow::relayout_controls() {
    if (!hwnd_) return;
    int dual_extra = theme_.show_dual_bar ? 22 : 0;
    int base_h = compact_mode_ ? (248 + dual_extra) : (366 + dual_extra);
    int total_h = drawer_expanded_ ? (base_h + 162) : base_h;

    int row1_y = compact_mode_ ? (130 + dual_extra) : (246 + dual_extra);
    int row2_y = compact_mode_ ? (164 + dual_extra) : (280 + dual_extra);

    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST,
                 wr.left, wr.top, S(616), S(total_h), SWP_NOACTIVATE);

    if (cmb_limit_)   MoveWindow(cmb_limit_,   S(16),  S(row1_y), S(146), S(200), TRUE);
    if (cmb_after_)   MoveWindow(cmb_after_,   S(170), S(row1_y), S(164), S(200), TRUE);
    if (cmb_theme_)   MoveWindow(cmb_theme_,   S(342), S(row1_y), S(242), S(260), TRUE);

    if (btn_open_)    MoveWindow(btn_open_,    S(16),  S(row2_y), S(98),  S(30), TRUE);
    if (btn_run_now_) MoveWindow(btn_run_now_, S(122), S(row2_y), S(82),  S(30), TRUE);
    if (btn_pin_)     MoveWindow(btn_pin_,     S(212), S(row2_y), S(78),  S(30), TRUE);
    if (btn_compact_) MoveWindow(btn_compact_, S(298), S(row2_y), S(82),  S(30), TRUE);
    if (btn_pause_)   MoveWindow(btn_pause_,   S(392), S(row2_y), S(90),  S(30), TRUE);
    if (btn_cancel_)  MoveWindow(btn_cancel_,  S(490), S(row2_y), S(94),  S(30), TRUE);

    if (drawer_expanded_) {
        int list_y = row2_y + 40;
        int err_btn_y = list_y + 120;
        if (list_errors_)      MoveWindow(list_errors_,      S(16),  S(list_y),    S(568), S(112), TRUE);
        if (btn_retry_)        MoveWindow(btn_retry_,        S(16),  S(err_btn_y), S(104), S(30),  TRUE);
        if (btn_unlock_retry_) MoveWindow(btn_unlock_retry_, S(128), S(err_btn_y), S(118), S(30),  TRUE);
        if (btn_ti_retry_)     MoveWindow(btn_ti_retry_,     S(254), S(err_btn_y), S(198), S(30),  TRUE);
        if (btn_copy_log_)     MoveWindow(btn_copy_log_,     S(460), S(err_btn_y), S(124), S(30),  TRUE);
    }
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

    COLORREF cBg     = theme_.bg;
    COLORREF cFill   = theme_.btn_bg;
    COLORREF cBorder = theme_.btn_border;
    COLORREF cText   = theme_.btn_text;

    if (id == kBtnRunNowId) {
        cFill   = theme_.btn_primary_bg;
        cBorder = theme_.btn_primary_border;
        cText   = theme_.btn_primary_text;
    } else if (id == kBtnPinId && topmost_) {
        cFill   = theme_.btn_primary_bg;
        cBorder = theme_.btn_primary_border;
        cText   = theme_.btn_primary_text;
    } else if (id == kBtnCompactId && compact_mode_) {
        cFill   = theme_.info_bg;
        cBorder = theme_.info;
        cText   = theme_.info;
    } else if (id == kBtnTiRetryId) {
        cFill   = theme_.is_dark ? RGB(109, 40, 217) : RGB(124, 58, 237);
        cBorder = theme_.is_dark ? RGB(157, 114, 246) : RGB(109, 40, 217);
        cText   = RGB(255, 255, 255);
    } else if (id == kBtnCancelId && !done) {
        cFill   = theme_.btn_cancel_bg;
        cBorder = theme_.btn_cancel_border;
        cText   = theme_.btn_cancel_text;
    }

    if (pressed) {
        cFill = !theme_.is_dark
            ? RGB(std::max(0, GetRValue(cFill) - 18), std::max(0, GetGValue(cFill) - 18), std::max(0, GetBValue(cFill) - 18))
            : RGB(std::min(255, GetRValue(cFill) + 18), std::min(255, GetGValue(cFill) + 18), std::min(255, GetBValue(cFill) + 18));
    }
    if (disabled) {
        cFill   = !theme_.is_dark ? RGB(236, 240, 246) : RGB(26, 31, 41);
        cBorder = !theme_.is_dark ? RGB(218, 224, 234) : RGB(42, 49, 63);
        cText   = !theme_.is_dark ? RGB(148, 163, 184) : RGB(96, 108, 128);
    } else if (focused) {
        cBorder = theme_.accent;
    }

    HBRUSH bgBr = CreateSolidBrush(cBg);
    FillRect(hdc, &rc, bgBr);
    DeleteObject(bgBr);

    int rad = std::max(2, S(std::min(theme_.corner_radius, 8)));
    draw_round_box(hdc, rc, rad, cFill, cBorder, 1);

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

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    list_errors_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT,
                                   S(16), S(320), S(568), S(112), hwnd_, reinterpret_cast<HMENU>(kListErrorsId), hInst, nullptr);
    btn_retry_ = CreateWindowW(L"BUTTON", L"Retry Failed", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                               S(16), S(440), S(104), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnRetryId), hInst, nullptr);
    btn_unlock_retry_ = CreateWindowW(L"BUTTON", L"Unlock && Retry", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                      S(128), S(440), S(118), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnUnlockRetryId), hInst, nullptr);
    btn_ti_retry_ = CreateWindowW(L"BUTTON", L"Retry as TrustedInstaller", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(254), S(440), S(198), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnTiRetryId), hInst, nullptr);
    btn_copy_log_ = CreateWindowW(L"BUTTON", L"Copy Log", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(460), S(440), S(124), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnCopyLogId), hInst, nullptr);
    if (ui_font_sm_) {
        SendMessageW(list_errors_, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_sm_), TRUE);
    }
    if (ui_font_) {
        for (HWND b : {btn_retry_, btn_unlock_retry_, btn_ti_retry_, btn_copy_log_}) {
            SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
        }
    }

    relayout_controls();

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
    static const wchar_t* kCls = L"StarCopyProgressWndV5";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ProgressWindow::wnd_proc;
    wc.hInstance = hInst;
    wc.hIcon = hIcon;
    wc.hIconSm = hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    dpi_ = xp_get_window_dpi(nullptr);
    int dual_extra = theme_.show_dual_bar ? 22 : 0;
    int init_h_px = compact_mode_ ? (248 + dual_extra) : (366 + dual_extra);
    int w = S(616), h = S(init_h_px);
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    DWORD ex_style = WS_EX_APPWINDOW | (topmost_ ? WS_EX_TOPMOST : 0);
    hwnd_ = CreateWindowExW(
        ex_style,
        kCls, title_.c_str(),
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        sx, sy, w, h, nullptr, nullptr, hInst, this
    );

    if (hwnd_) {
        dpi_ = xp_get_window_dpi(hwnd_);
        bg_brush_ = CreateSolidBrush(theme_.bg);
        list_bg_brush_ = CreateSolidBrush(theme_.list_bg);
        xp_apply_dwm_window_polish(hwnd_, theme_.is_dark);

        ui_font_ = CreateFontW(-S(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        ui_font_sm_ = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        // Row 1 controls: live speed limit + post-copy action + live Theme selector!
        cmb_limit_ = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                   S(16), S(246), S(146), S(200), hwnd_, reinterpret_cast<HMENU>(kCmbLimitId), hInst, nullptr);
        for (const auto* lbl : kLimitLabels) SendMessageW(cmb_limit_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
        int lim_sel = 0;
        if (live_limit_mbps_) {
            uint32_t cur = live_limit_mbps_->load(std::memory_order_relaxed);
            for (int i = 0; i < 6; ++i) if (kLimitChoices[i] == cur) lim_sel = i;
        }
        SendMessageW(cmb_limit_, CB_SETCURSEL, lim_sel, 0);

        cmb_after_ = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                   S(170), S(246), S(164), S(200), hwnd_, reinterpret_cast<HMENU>(kCmbAfterId), hInst, nullptr);
        for (const auto* lbl : kAfterLabels) SendMessageW(cmb_after_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
        SendMessageW(cmb_after_, CB_SETCURSEL, static_cast<WPARAM>(post_action_.load()), 0);

        cmb_theme_ = CreateWindowW(L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
                                   S(342), S(246), S(242), S(260), hwnd_, reinterpret_cast<HMENU>(kCmbThemeId), hInst, nullptr);
        int theme_sel = 0;
        for (size_t i = 0; i < theme_choices_.size(); ++i) {
            std::wstring label = L"Theme: " + theme_choices_[i].display_name;
            SendMessageW(cmb_theme_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (theme_choices_[i].id == theme_id_) theme_sel = static_cast<int>(i);
        }
        SendMessageW(cmb_theme_, CB_SETCURSEL, theme_sel, 0);

        // Row 2 owner-drawn rounded buttons
        btn_open_ = CreateWindowW(L"BUTTON", L"Open Folder", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                  S(16), S(280), S(98), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnOpenId), hInst, nullptr);
        btn_run_now_ = CreateWindowW(L"BUTTON", L"Run Now", WS_CHILD | BS_OWNERDRAW,
                                     S(122), S(280), S(82), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnRunNowId), hInst, nullptr);
        btn_pin_ = CreateWindowW(L"BUTTON", topmost_ ? L"Pinned" : L"Pin Top", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 S(212), S(280), S(78), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnPinId), hInst, nullptr);
        btn_compact_ = CreateWindowW(L"BUTTON", compact_mode_ ? L"Full UI" : L"Compact", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                     S(298), S(280), S(82), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnCompactId), hInst, nullptr);
        btn_pause_ = CreateWindowW(L"BUTTON", L"Pause", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                   S(392), S(280), S(90), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnPauseId), hInst, nullptr);
        btn_cancel_ = CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                    S(490), S(280), S(94), S(30), hwnd_, reinterpret_cast<HMENU>(kBtnCancelId), hInst, nullptr);

        if (ui_font_) {
            for (HWND c : {cmb_limit_, cmb_after_, cmb_theme_, btn_open_, btn_run_now_, btn_pin_, btn_compact_, btn_pause_, btn_cancel_}) {
                SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
            }
        }

        relayout_controls();
        SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_NOTOPMOST,
                     (GetSystemMetrics(SM_CXSCREEN) - S(616)) / 2,
                     (GetSystemMetrics(SM_CYSCREEN) - S(init_h_px)) / 2,
                     S(616), S(init_h_px), SWP_NOACTIVATE);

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
    if (bg_brush_) { DeleteObject(bg_brush_); bg_brush_ = nullptr; }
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
        case WM_ERASEBKGND:
            return 1; // Double-buffered WM_PAINT avoids flicker

        case kMsgRefresh:
            update_taskbar_and_tray();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case kMsgShot: {
            std::wstring path;
            { std::lock_guard<std::mutex> g(mtx_); path = pending_shot_path_; }
            UpdateWindow(hwnd);
            RECT cr{};
            GetClientRect(hwnd, &cr);
            int w = cr.right;
            int h = cr.bottom;
            bool ok = false;
            if (w > 0 && h > 0 && !path.empty()) {
                HDC wdc = GetDC(hwnd);
                HDC mem = CreateCompatibleDC(wdc);
                HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
                HGDIOBJ old = SelectObject(mem, bmp);

                // 1. Render full themed client surface (header, speed graph, dual/glossy progress bars, stats, status pill)
                render_surface(mem, cr);

                // 2. Composite child comboboxes cleanly using styled themed boxes + current text
                auto paint_combo = [&](HWND hc) {
                    if (!hc || !IsWindowVisible(hc)) return;
                    RECT r{};
                    GetWindowRect(hc, &r);
                    MapWindowPoints(HWND_DESKTOP, hwnd, reinterpret_cast<LPPOINT>(&r), 2);
                    int r_rad = std::max(2, S(std::min(theme_.corner_radius, 6)));
                    COLORREF cb_bg = theme_.is_dark ? theme_.card : RGB(255, 255, 255);
                    draw_round_box(mem, r, r_rad, cb_bg, theme_.btn_border, 1);
                    wchar_t txt[128] = {};
                    int sel = static_cast<int>(SendMessageW(hc, CB_GETCURSEL, 0, 0));
                    if (sel >= 0) SendMessageW(hc, CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(txt));
                    SetBkMode(mem, TRANSPARENT);
                    SetTextColor(mem, theme_.text);
                    HGDIOBJ of = ui_font_sm_ ? SelectObject(mem, ui_font_sm_) : nullptr;
                    RECT tr{r.left + S(8), r.top, r.right - S(20), r.bottom};
                    DrawTextW(mem, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    // Dropdown chevron
                    int cx = r.right - S(12);
                    int cy = (r.top + r.bottom) / 2;
                    HPEN chev = CreatePen(PS_SOLID, 1, theme_.muted);
                    HGDIOBJ op = SelectObject(mem, chev);
                    MoveToEx(mem, cx - S(3), cy - S(2), nullptr);
                    LineTo(mem, cx, cy + S(2));
                    LineTo(mem, cx + S(4), cy - S(2));
                    SelectObject(mem, op);
                    DeleteObject(chev);
                    if (of) SelectObject(mem, of);
                };
                for (HWND c : {cmb_limit_, cmb_after_, cmb_theme_}) paint_combo(c);

                // 3. Composite all visible owner-drawn buttons using our exact draw_owner_button renderer
                for (HWND b : {btn_open_, btn_run_now_, btn_pin_, btn_compact_, btn_pause_, btn_cancel_}) {
                    if (!b || !IsWindowVisible(b)) continue;
                    RECT r{};
                    GetWindowRect(b, &r);
                    MapWindowPoints(HWND_DESKTOP, hwnd, reinterpret_cast<LPPOINT>(&r), 2);
                    DRAWITEMSTRUCT dis{};
                    dis.CtlType = ODT_BUTTON;
                    dis.CtlID = static_cast<UINT>(GetDlgCtrlID(b));
                    dis.hwndItem = b;
                    dis.hDC = mem;
                    dis.rcItem = r;
                    dis.itemState = IsWindowEnabled(b) ? 0 : ODS_DISABLED;
                    draw_owner_button(&dis);
                }

                ok = save_hbitmap_to_bmp24(mem, bmp, w, h, path);
                SelectObject(mem, old);
                DeleteObject(bmp);
                DeleteDC(mem);
                ReleaseDC(hwnd, wdc);
            }
            shot_ok_.store(ok, std::memory_order_relaxed);
            shot_done_.store(true, std::memory_order_release);
            return 0;
        }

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
            } else if (auto_close_on_finish_.load(std::memory_order_relaxed)) {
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
            SetTextColor(hdc, theme_.list_text);
            SetBkColor(hdc, theme_.list_bg);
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
            } else if (id == kCmbThemeId && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(cmb_theme_, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && static_cast<size_t>(sel) < theme_choices_.size()) {
                    apply_theme(theme_choices_[sel].id, true);
                }
            } else if (id == kBtnPinId) {
                topmost_ = !topmost_;
                SetWindowTextW(btn_pin_, topmost_ ? L"Pinned" : L"Pin Top");
                relayout_controls();
                InvalidateRect(btn_pin_, nullptr, TRUE);
            } else if (id == kBtnCompactId) {
                compact_mode_ = !compact_mode_;
                SetWindowTextW(btn_compact_, compact_mode_ ? L"Full UI" : L"Compact");
                relayout_controls();
                InvalidateRect(hwnd, nullptr, TRUE);
                InvalidateRect(btn_compact_, nullptr, TRUE);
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

void ProgressWindow::render_surface(HDC mem, const RECT& rc) {
    const ThemePalette& th = theme_;
    int rad = S(th.corner_radius);

    HBRUSH bg = CreateSolidBrush(th.bg);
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
    HFONT fTiny  = CreateFontW(-S(11), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    int pad = S(16);
    int right = rc.right - pad;

    // Header row: subtitle + live speed readout
    double cur_mbps = static_cast<double>(lp.wire.speed_bps) / (1024.0 * 1024.0);
    wchar_t speed_txt[64];
    swprintf(speed_txt, 64, L"%.1f MB/s", cur_mbps);

    SelectObject(mem, fTitle);
    SetTextColor(mem, th.text);
    RECT rSub{pad, S(10), right - S(130), S(34)};
    DrawTextW(mem, subtitle_.c_str(), -1, &rSub, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    SetTextColor(mem, (paused || lp.queued_waiting) ? th.warn : (has_err ? th.err : th.accent));
    RECT rSpd{right - S(132), S(10), right, S(34)};
    DrawTextW(mem, lp.queued_waiting ? L"QUEUED" : (paused ? L"PAUSED" : speed_txt), -1, &rSpd, DT_RIGHT | DT_SINGLELINE);

    SelectObject(mem, fBody);
    SetTextColor(mem, th.muted);
    std::wstring cur_label = lp.current_file.empty() ? L"Preparing files..." : (L"File: " + lp.current_file);
    RECT rCur{pad, S(36), right - S(136), S(54)};
    DrawTextW(mem, cur_label.c_str(), -1, &rCur, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    wchar_t peak_txt[64];
    swprintf(peak_txt, 64, L"Peak %.0f MB/s", peak);
    RECT rPeak{right - S(136), S(36), right, S(54)};
    DrawTextW(mem, peak_txt, -1, &rPeak, DT_RIGHT | DT_SINGLELINE);

    int y = S(58);

    // Optional Rounded Speed Graph Card (hidden in Compact mini-mode)
    if (!compact_mode_) {
        RECT gbox{pad, y, right, y + S(84)};
        draw_round_box(mem, gbox, rad, th.graph_bg, th.card_border, 1);

        HRGN clipGraph = CreateRoundRectRgn(gbox.left + 1, gbox.top + 1, gbox.right, gbox.bottom, std::max(1, rad - 1), std::max(1, rad - 1));
        SelectClipRgn(mem, clipGraph);

        HPEN gridPen = CreatePen(PS_SOLID, 1, th.grid);
        HGDIOBJ oldPen = SelectObject(mem, gridPen);
        for (int i = 1; i <= 3; ++i) {
            int gy = gbox.top + ((gbox.bottom - gbox.top) * i) / 4;
            MoveToEx(mem, gbox.left, gy, nullptr);
            LineTo(mem, gbox.right, gy);
        }

        if (hist.size() >= 2) {
            int gw = gbox.right - gbox.left - S(4);
            int gh = gbox.bottom - gbox.top - S(10);
            std::vector<POINT> poly;
            poly.reserve(hist.size() + 2);
            double graph_max = std::max(peak * 1.15, 10.0);
            for (size_t i = 0; i < hist.size(); ++i) {
                int x = gbox.left + S(2) + static_cast<int>((static_cast<double>(i) / 63.0) * gw);
                double norm = std::clamp(hist[i] / graph_max, 0.0, 1.0);
                int py = gbox.bottom - S(3) - static_cast<int>(norm * gh);
                poly.push_back({x, py});
            }
            std::vector<POINT> fillPts = poly;
            fillPts.push_back({poly.back().x, gbox.bottom - 1});
            fillPts.push_back({poly.front().x, gbox.bottom - 1});
            HBRUSH areaBrush = CreateSolidBrush(th.area_fill);
            HPEN nullPen = static_cast<HPEN>(GetStockObject(NULL_PEN));
            HGDIOBJ ob = SelectObject(mem, areaBrush);
            SelectObject(mem, nullPen);
            Polygon(mem, fillPts.data(), static_cast<int>(fillPts.size()));
            SelectObject(mem, ob);
            DeleteObject(areaBrush);

            HPEN linePen = CreatePen(PS_SOLID, std::max(2, S(2)), paused ? th.warn : th.accent);
            SelectObject(mem, linePen);
            Polyline(mem, poly.data(), static_cast<int>(poly.size()));
            SelectObject(mem, gridPen);
            DeleteObject(linePen);
        }
        SelectObject(mem, oldPen);
        DeleteObject(gridPen);
        SelectClipRgn(mem, nullptr);
        DeleteObject(clipGraph);

        // Subtle theme badge in top-right corner of graph
        SelectObject(mem, fTiny);
        SetTextColor(mem, th.muted);
        RECT rThemeTag{gbox.left + S(8), gbox.top + S(4), gbox.right - S(8), gbox.top + S(18)};
        DrawTextW(mem, th.display_name, -1, &rThemeTag, DT_RIGHT | DT_SINGLELINE);

        y = gbox.bottom + S(8);
    }

    auto draw_progress_bar = [&](const RECT& bar_rc, double pct_val, COLORREF fill_col, COLORREF hi_col, const wchar_t* label_txt, bool glossy) {
        draw_round_box(mem, bar_rc, rad, th.bar_bg, th.card_border, 1);
        int fillW = static_cast<int>(std::clamp(pct_val, 0.0, 1.0) * (bar_rc.right - bar_rc.left));
        if (fillW > 2) {
            HRGN clipBar = CreateRoundRectRgn(bar_rc.left + 1, bar_rc.top + 1, bar_rc.right, bar_rc.bottom, std::max(1, rad - 1), std::max(1, rad - 1));
            SelectClipRgn(mem, clipBar);
            RECT pfill{bar_rc.left, bar_rc.top, bar_rc.left + fillW, bar_rc.bottom};
            HBRUSH pfg = CreateSolidBrush(fill_col);
            FillRect(mem, &pfill, pfg);
            DeleteObject(pfg);

            if (glossy) {
                int midY = bar_rc.top + (bar_rc.bottom - bar_rc.top) / 2;
                RECT phi{bar_rc.left, bar_rc.top, bar_rc.left + fillW, midY};
                HBRUSH phb = CreateSolidBrush(hi_col);
                FillRect(mem, &phi, phb);
                DeleteObject(phb);
            }

            SelectClipRgn(mem, nullptr);
            DeleteObject(clipBar);
        }
        if (label_txt && label_txt[0] != L'\0') {
            SelectObject(mem, fSmall);
            SetTextColor(mem, (pct_val < 0.48) ? th.bar_text_empty : th.bar_text_fill);
            DrawTextW(mem, label_txt, -1, const_cast<LPRECT>(&bar_rc), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    };

    // TeraCopy-style Dual Progress Bars (Current File strip + Overall Bar)
    if (th.show_dual_bar) {
        double file_pct = 0.0;
        if (finished) file_pct = 1.0;
        else if (lp.file_bytes_total > 0) file_pct = std::clamp(static_cast<double>(lp.file_bytes_done) / static_cast<double>(lp.file_bytes_total), 0.0, 1.0);
        else if (lp.wire.bytes_total > 0) file_pct = std::clamp(static_cast<double>(lp.wire.bytes_done) / static_cast<double>(lp.wire.bytes_total), 0.0, 1.0);

        RECT fbar{pad, y, right, y + S(16)};
        wchar_t ft_txt[64];
        swprintf(ft_txt, 64, L"Current File: %.0f%%", file_pct * 100.0);
        COLORREF fcol = has_err ? th.err : ((paused || lp.queued_waiting) ? th.warn : th.bar_file_fill);
        COLORREF fhi = RGB(std::min(255, GetRValue(fcol) + 34), std::min(255, GetGValue(fcol) + 34), std::min(255, GetBValue(fcol) + 34));
        draw_progress_bar(fbar, file_pct, fcol, fhi, ft_txt, th.glossy_bar);
        y = fbar.bottom + S(6);
    }

    // Main Overall Progress Bar
    double pct = 0.0;
    if (finished) pct = 1.0;
    else if (lp.wire.bytes_total > 0) pct = std::clamp(static_cast<double>(lp.wire.bytes_done) / static_cast<double>(lp.wire.bytes_total), 0.0, 1.0);
    else if (lp.wire.files_total > 0) pct = std::clamp(static_cast<double>(lp.wire.files_done) / static_cast<double>(lp.wire.files_total), 0.0, 1.0);

    RECT pbar{pad, y, right, y + S(22)};
    wchar_t pct_txt[48];
    if (th.show_dual_bar) swprintf(pct_txt, 48, L"Total: %.0f%%", pct * 100.0);
    else swprintf(pct_txt, 48, L"%.0f%%", pct * 100.0);
    COLORREF mcol = has_err ? th.err : ((paused || lp.queued_waiting) ? th.warn : th.bar_fill);
    draw_progress_bar(pbar, pct, mcol, th.bar_highlight, pct_txt, th.glossy_bar);

    y = pbar.bottom + S(7);

    // Stats + ETA line
    SelectObject(mem, fBody);
    SetTextColor(mem, th.text);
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
    RECT rStats{pad, y, right, y + S(20)};
    DrawTextW(mem, stats_txt, -1, &rStats, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    y += S(25);

    // Rounded Engine & Bottleneck status pill (hidden in compact mode to keep mini view super crisp)
    if (!compact_mode_) {
        bool warn_hint = is_warning_hint(lp.bottleneck_hint);
        RECT rPill{pad, y, right, y + S(26)};
        draw_round_box(mem, rPill, std::max(2, S(std::min(th.corner_radius, 8))),
                       warn_hint ? th.warn_bg : th.info_bg, warn_hint ? th.warn : th.card_border, 1);

        int dotSz = S(7);
        int dotX = rPill.left + S(10);
        int dotY = (rPill.top + rPill.bottom - dotSz) / 2;
        HBRUSH dotBr = CreateSolidBrush(has_err ? th.err : (warn_hint ? th.warn : th.accent));
        HPEN nullPen = static_cast<HPEN>(GetStockObject(NULL_PEN));
        HGDIOBJ ob = SelectObject(mem, dotBr);
        HGDIOBJ op = SelectObject(mem, nullPen);
        Ellipse(mem, dotX, dotY, dotX + dotSz, dotY + dotSz);
        SelectObject(mem, ob);
        SelectObject(mem, op);
        DeleteObject(dotBr);

        SelectObject(mem, fSmall);
        SetTextColor(mem, warn_hint ? th.warn : th.info);
        wchar_t badge_txt[256];
        swprintf(badge_txt, 256, L"%ls  |  %ls", pipeline_name(lp.wire.active_pipeline), lp.bottleneck_hint.c_str());
        RECT rBadge{dotX + dotSz + S(8), rPill.top, rPill.right - S(8), rPill.bottom};
        DrawTextW(mem, badge_txt, -1, &rBadge, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    DeleteObject(fTitle);
    DeleteObject(fBody);
    DeleteObject(fSmall);
    DeleteObject(fTiny);
}

void ProgressWindow::paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    render_surface(mem, rc);

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

int run_theme_preview_demo(const std::wstring& theme_id,
                           const std::wstring& shot_bmp_path,
                           bool start_topmost,
                           bool start_compact) {
    std::atomic<bool> cancel{false};
    std::atomic<bool> pause{false};
    std::atomic<uint32_t> limit{0};
    std::atomic<bool> run_now{false};

    const ThemePalette& th = resolve_theme(theme_id);
    std::wstring title = std::wstring(L"StarCopy v0.7.0 - ") + th.display_name;
    ProgressWindow ui(title, L"Copying to D:\\Backups\\Windows11_Archive\\",
                      L"D:\\Backups\\Windows11_Archive",
                      &cancel, &pause, false, &limit, &run_now,
                      PostCopyAction::None, theme_id, start_topmost, start_compact);
    ui.set_auto_close_on_finish(false);
    ui.start();

    // Feed a realistic speed curve & transfer state (64% total, 78% current file)
    static const double kCurve[] = {
        42, 118, 245, 390, 488, 512, 504, 520, 518, 495, 510, 528, 535, 522, 515, 529,
        542, 538, 524, 519, 531, 540, 548, 536, 529, 533, 545, 552, 541, 536, 544, 549,
        539, 532, 540, 547, 551, 543, 537, 546, 554, 548, 541, 539, 545, 550
    };
    const uint64_t total_bytes = 4200ULL * 1024ULL * 1024ULL;
    const uint64_t file_total  = 1850ULL * 1024ULL * 1024ULL;

    if (!shot_bmp_path.empty()) {
        for (size_t i = 0; i < std::size(kCurve); ++i) {
            LiveProgress lp{};
            lp.wire.files_total = 128;
            lp.wire.files_done = static_cast<uint64_t>((i * 82) / std::size(kCurve));
            lp.wire.bytes_total = total_bytes;
            lp.wire.bytes_done = (total_bytes * (18 + i)) / 100;
            lp.wire.speed_bps = static_cast<uint64_t>(kCurve[i] * 1024.0 * 1024.0);
            lp.wire.active_pipeline = 2; // Unbuffered IOCP
            lp.current_file = L"Windows11_24H2_Enterprise_x64.iso";
            lp.file_bytes_total = file_total;
            lp.file_bytes_done = (file_total * 78) / 100;
            lp.elapsed_ms = 5100;
            lp.bottleneck_hint = L"NVMe -> NVMe (optimal dual-bus unbuffered pipeline)";
            ui.update(lp);
        }
        Sleep(250);
        bool ok = ui.capture_bmp(shot_bmp_path);
        ui.close_and_join();
        return ok ? 0 : 1;
    }

    // Interactive animated preview until user clicks Cancel/Close
    size_t tick = 0;
    while (!cancel.load(std::memory_order_relaxed)) {
        if (!pause.load(std::memory_order_relaxed)) {
            double sp = kCurve[tick % std::size(kCurve)] + std::sin(static_cast<double>(tick) * 0.35) * 14.0;
            LiveProgress lp{};
            lp.wire.files_total = 128;
            lp.wire.files_done = (tick * 2) % 128;
            lp.wire.bytes_total = total_bytes;
            lp.wire.bytes_done = (total_bytes * ((tick * 2) % 100)) / 100;
            lp.wire.speed_bps = static_cast<uint64_t>(std::max(10.0, sp) * 1024.0 * 1024.0);
            lp.wire.active_pipeline = 2;
            lp.current_file = L"Windows11_24H2_Enterprise_x64.iso";
            lp.file_bytes_total = file_total;
            lp.file_bytes_done = (file_total * ((tick * 5) % 100)) / 100;
            lp.elapsed_ms = static_cast<uint64_t>(tick * 120);
            lp.bottleneck_hint = L"Theme Preview Mode (pick any theme from the dropdown!)";
            ui.update(lp);
            ++tick;
        }
        Sleep(120);
    }
    ui.close_and_join();
    return 0;
}

} // namespace sc
