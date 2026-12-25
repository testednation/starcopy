#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shobjidl.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include "../common/protocol.h"
#include "copy_engine.h"
#include "features.h"

namespace sc {

void send_windows_notification(const std::wstring& title, const std::wstring& body, DWORD info_flags);

class ProgressWindow {
public:
    ProgressWindow(const std::wstring& title, const std::wstring& subtitle,
                   const std::wstring& dest_folder,
                   std::atomic<bool>* cancel_flag,
                   std::atomic<bool>* pause_flag,
                   bool notify_on_complete = true,
                   std::atomic<uint32_t>* live_limit_mbps = nullptr,
                   std::atomic<bool>* run_now_flag = nullptr,
                   PostCopyAction initial_after = PostCopyAction::None);
    ~ProgressWindow();

    void start();
    void update(const LiveProgress& prog);
    void finish(const CopyResult& res);
    void close_and_join();
    PostCopyAction selected_post_action() const;

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handle_msg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    int S(int px) const { return MulDiv(px, static_cast<int>(dpi_), 96); }
    void draw_owner_button(const DRAWITEMSTRUCT* dis);
    void paint(HWND hwnd);
    void update_taskbar_and_tray();
    void show_completion_notification(const CopyResult& res);
    void expand_error_drawer();
    void retry_failed_items(bool unlock_first, bool use_trusted_installer);
    void copy_errors_to_clipboard();
    void ui_thread_main();

    std::wstring title_;
    std::wstring subtitle_;
    std::wstring dest_folder_;
    std::atomic<bool>* cancel_flag_{nullptr};
    std::atomic<bool>* pause_flag_{nullptr};
    std::atomic<uint32_t>* live_limit_mbps_{nullptr};
    std::atomic<bool>* run_now_flag_{nullptr};
    std::atomic<uint32_t> post_action_{0};
    bool notify_on_complete_{true};
    bool light_theme_{false};
    UINT dpi_{96};

    std::mutex mtx_;
    LiveProgress latest_{};
    std::wstring summary_;
    CopyResult final_res_{};
    std::deque<double> speed_history_;
    double peak_mbps_{50.0};
    bool finished_{false};
    bool has_errors_{false};
    bool drawer_expanded_{false};

    HWND hwnd_{nullptr};
    HWND cmb_limit_{nullptr};
    HWND cmb_after_{nullptr};
    HWND btn_run_now_{nullptr};
    HWND btn_open_{nullptr};
    HWND btn_pause_{nullptr};
    HWND btn_cancel_{nullptr};
    HWND list_errors_{nullptr};
    HWND btn_retry_{nullptr};
    HWND btn_unlock_retry_{nullptr};
    HWND btn_ti_retry_{nullptr};
    HWND btn_copy_log_{nullptr};
    HFONT ui_font_{nullptr};
    HFONT ui_font_sm_{nullptr};
    HBRUSH list_bg_brush_{nullptr};
#ifndef STARCOPY_XP
    ITaskbarList3* taskbar_{nullptr};
#endif
    UINT tray_id_{0};
    bool tray_added_{false};
    std::atomic<bool> ready_{false};
    std::thread ui_thread_;
};

} // namespace sc
