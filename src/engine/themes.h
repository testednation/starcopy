#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace sc {

struct ThemePalette {
    const wchar_t* id;            // CLI / registry key (e.g. L"teracopy-dark")
    const wchar_t* display_name;  // UI display name (e.g. L"TeraCopy Dark")
    const wchar_t* category;      // e.g. L"TeraCopy", L"StarCopy", L"Classic", L"Modern"
    bool is_dark;                 // Drives DWM dark titlebar & dark control colors
    int corner_radius;            // Rounded box corner radius in 96-DPI px
    bool glossy_bar;              // TeraCopy-style specular top sheen on progress bar
    bool show_dual_bar;           // TeraCopy-style Current File + Overall dual progress bars

    COLORREF bg;
    COLORREF card;
    COLORREF card_border;
    COLORREF graph_bg;
    COLORREF grid;
    COLORREF text;
    COLORREF muted;

    COLORREF bar_bg;
    COLORREF bar_fill;
    COLORREF bar_highlight;       // Glossy top highlight / secondary bar tone
    COLORREF bar_file_fill;       // Current-file mini bar fill (dual-bar themes)
    COLORREF bar_text_empty;
    COLORREF bar_text_fill;

    COLORREF accent;
    COLORREF area_fill;
    COLORREF warn;
    COLORREF warn_bg;
    COLORREF info;
    COLORREF info_bg;
    COLORREF err;

    COLORREF btn_bg;
    COLORREF btn_border;
    COLORREF btn_text;
    COLORREF btn_cancel_bg;
    COLORREF btn_cancel_border;
    COLORREF btn_cancel_text;
    COLORREF btn_primary_bg;
    COLORREF btn_primary_border;
    COLORREF btn_primary_text;
    COLORREF list_bg;
    COLORREF list_text;
};

// Returns all built-in concrete themes (excluding the virtual "auto" alias).
const std::vector<ThemePalette>& builtin_themes();

// Returns the list of selectable theme IDs/names including "auto" at index 0.
struct ThemeChoice {
    std::wstring id;
    std::wstring display_name;
    std::wstring category;
};
std::vector<ThemeChoice> list_theme_choices();

// Resolve a theme ID ("auto", "teracopy-dark", "teracopy-classic", etc.) to a concrete palette.
// Unknown or empty IDs fall back to the saved user theme (or "auto").
const ThemePalette& resolve_theme(const std::wstring& requested_id);

// Validate whether a theme ID is recognized ("auto" or any built-in theme ID, case-insensitive).
bool is_valid_theme_id(const std::wstring& id);

// Normalize a theme ID (lowercase, accepts handy aliases like "teracopy", "dark", "light", "classic").
std::wstring normalize_theme_id(const std::wstring& id);

// Load/save the persistent default theme in HKCU\Software\StarCopy\Theme (+ INI fallback).
std::wstring load_saved_theme_id();
bool save_default_theme_id(const std::wstring& id);

} // namespace sc
