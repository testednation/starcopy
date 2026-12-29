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
#include <vector>
#include "../common/protocol.h"
#include "copy_engine.h"
#include "features.h"
#include "themes.h"

namespace sc {

void send_windows_notification(const std::wstring& title, const std::wstring& body, DWORD info_flags);

// Interactive theme preview / automated screenshot capture (--preview-theme / --demo-ui / --shot-bmp)
int run_theme_preview_demo(const std::wstring& theme_id,
                           const std::wstring& shot_bmp_path = L"",
                           bool start_topmost = false,
                           bool start_compact = false);

class ProgressWindow {
public:
    ProgressWindow(const std::wstring& title, const std::wstring& subtitle,
                   const std::wstring& dest_folder,
                   std::atomic<bool>* cancel_flag,
                   std::atomic<bool>* pause_flag,
                   bool notify_on_complete = true,
                   std::atomic<uint32_t>* live_limit_mbps = nullptr,
                   std::atomic<bool>* run_now_flag = nullptr,
                   PostCopyAction initial_after = PostCopyAction::None,
                   const std::wstring& theme_id = L"",
                   bool start_topmost = false,
                   bool start_compact = false);
    ~ProgressWindow();

    void start();
    void update(const LiveProgress& prog);
    void finish(const CopyResult& res);
    void close_and_join();
    void wait_until_closed();
    void set_auto_close_on_finish(bool enable);
    bool capture_bmp(const std::wstring& out_bmp_path);
    PostCopyAction selected_post_action() const;
    std::wstring active_theme_id() const;

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handle_msg(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    int S(int px) const { return MulDiv(px, static_cast<int>(dpi_), 96); }
    void apply_theme(const std::wstring& id, bool persist);
    void relayout_controls();
    void draw_owner_button(const DRAWITEMSTRUCT* dis);
    void paint(HWND hwnd);
    void render_surface(HDC mem, const RECT& rc);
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
    std::atomic<bool> auto_close_on_finish_{true};
    bool notify_on_complete_{true};
    bool topmost_{false};
    bool compact_mode_{false};
    std::wstring theme_id_{L"auto"};
    ThemePalette theme_{};
    std::vector<ThemeChoice> theme_choices_;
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
    std::wstring pending_shot_path_;
    std::atomic<bool> shot_done_{false};
    std::atomic<bool> shot_ok_{false};

    HWND hwnd_{nullptr};
    HWND cmb_limit_{nullptr};
    HWND cmb_after_{nullptr};
    HWND cmb_theme_{nullptr};
    HWND btn_run_now_{nullptr};
    HWND btn_open_{nullptr};
    HWND btn_pin_{nullptr};
    HWND btn_compact_{nullptr};
    HWND btn_pause_{nullptr};
    HWND btn_cancel_{nullptr};
    HWND list_errors_{nullptr};
    HWND btn_retry_{nullptr};
    HWND btn_unlock_retry_{nullptr};
    HWND btn_ti_retry_{nullptr};
    HWND btn_copy_log_{nullptr};
    HFONT ui_font_{nullptr};
    HFONT ui_font_sm_{nullptr};
    HBRUSH bg_brush_{nullptr};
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
