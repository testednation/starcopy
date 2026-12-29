#include "themes.h"
#include "features.h"
#include "../common/xp_compat.h"
#include <algorithm>
#include <cwctype>

namespace sc {

namespace {

std::wstring to_lower_trim(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') continue;
        out.push_back(static_cast<wchar_t>(std::towlower(c)));
    }
    return out;
}

std::wstring settings_ini_path() {
    wchar_t buf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0) {
        std::wstring d = std::wstring(buf) + L"\\StarCopy";
        CreateDirectoryW(d.c_str(), nullptr);
        return d + L"\\settings.ini";
    }
    return L"starcopy_settings.ini";
}

} // namespace

const std::vector<ThemePalette>& builtin_themes() {
    static const std::vector<ThemePalette> kThemes = {
        // 0. StarCopy Dark (Signature default dark)
        {
            L"starcopy-dark", L"StarCopy Dark", L"StarCopy",
            true, 10, false, false,
            RGB(18, 22, 30),    // bg
            RGB(24, 30, 41),    // card
            RGB(44, 53, 70),    // card_border
            RGB(13, 17, 24),    // graph_bg
            RGB(33, 41, 55),    // grid
            RGB(240, 245, 252), // text
            RGB(148, 163, 184), // muted
            RGB(32, 39, 53),    // bar_bg
            RGB(56, 224, 138),  // bar_fill
            RGB(108, 242, 174), // bar_highlight
            RGB(56, 189, 248),  // bar_file_fill
            RGB(230, 238, 248), // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(56, 224, 138),  // accent
            RGB(20, 66, 48),    // area_fill
            RGB(251, 191, 66),  // warn
            RGB(52, 40, 18),    // warn_bg
            RGB(125, 196, 255), // info
            RGB(22, 36, 56),    // info_bg
            RGB(232, 82, 82),   // err
            RGB(33, 40, 54),    // btn_bg
            RGB(56, 68, 89),    // btn_border
            RGB(236, 242, 250), // btn_text
            RGB(78, 30, 36),    // btn_cancel_bg
            RGB(185, 68, 76),   // btn_cancel_border
            RGB(255, 212, 215), // btn_cancel_text
            RGB(28, 158, 92),   // btn_primary_bg
            RGB(52, 211, 134),  // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(13, 17, 24),    // list_bg
            RGB(230, 237, 247)  // list_text
        },
        // 1. StarCopy Light
        {
            L"starcopy-light", L"StarCopy Light", L"StarCopy",
            false, 10, false, false,
            RGB(245, 247, 251), // bg
            RGB(255, 255, 255), // card
            RGB(218, 225, 236), // card_border
            RGB(250, 252, 255), // graph_bg
            RGB(228, 234, 243), // grid
            RGB(20, 28, 40),    // text
            RGB(92, 106, 126),  // muted
            RGB(224, 231, 241), // bar_bg
            RGB(22, 163, 94),   // bar_fill
            RGB(74, 222, 128),  // bar_highlight
            RGB(14, 165, 233),  // bar_file_fill
            RGB(20, 28, 40),    // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(22, 163, 94),   // accent
            RGB(214, 245, 227), // area_fill
            RGB(194, 114, 10),  // warn
            RGB(254, 243, 199), // warn_bg
            RGB(29, 104, 206),  // info
            RGB(236, 244, 255), // info_bg
            RGB(220, 38, 38),   // err
            RGB(255, 255, 255), // btn_bg
            RGB(203, 213, 225), // btn_border
            RGB(24, 32, 44),    // btn_text
            RGB(254, 242, 242), // btn_cancel_bg
            RGB(248, 113, 113), // btn_cancel_border
            RGB(185, 28, 28),   // btn_cancel_text
            RGB(22, 163, 94),   // btn_primary_bg
            RGB(16, 132, 76),   // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(255, 255, 255), // list_bg
            RGB(30, 41, 59)     // list_text
        },
        // 2. TeraCopy Dark (Authentic TeraCopy 3/4 Dark — Gunmetal + Iconic Blue Glossy Dual Bars)
        {
            L"teracopy-dark", L"TeraCopy Dark", L"TeraCopy",
            true, 6, true, true,
            RGB(30, 30, 30),    // bg (TeraCopy charcoal)
            RGB(37, 37, 38),    // card
            RGB(66, 68, 72),    // card_border
            RGB(22, 23, 25),    // graph_bg
            RGB(46, 48, 52),    // grid
            RGB(242, 242, 242), // text
            RGB(166, 170, 176), // muted
            RGB(46, 48, 52),    // bar_bg
            RGB(42, 130, 218),  // bar_fill (TeraCopy signature blue)
            RGB(82, 168, 248),  // bar_highlight (glossy top band)
            RGB(46, 196, 122),  // bar_file_fill (TeraCopy green current-file strip)
            RGB(235, 238, 242), // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(56, 158, 248),  // accent
            RGB(22, 52, 84),    // area_fill
            RGB(245, 184, 52),  // warn
            RGB(56, 46, 22),    // warn_bg
            RGB(118, 192, 255), // info
            RGB(27, 42, 58),    // info_bg
            RGB(235, 77, 75),   // err
            RGB(48, 49, 52),    // btn_bg
            RGB(82, 84, 90),    // btn_border
            RGB(240, 240, 240), // btn_text
            RGB(84, 34, 36),    // btn_cancel_bg
            RGB(178, 66, 70),   // btn_cancel_border
            RGB(255, 218, 220), // btn_cancel_text
            RGB(42, 130, 218),  // btn_primary_bg
            RGB(82, 168, 248),  // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(22, 23, 25),    // list_bg
            RGB(236, 238, 240)  // list_text
        },
        // 3. TeraCopy Classic (Iconic TeraCopy 2/3 Light — Cool Silver + Vivid Glossy Green Dual Bars)
        {
            L"teracopy-classic", L"TeraCopy Classic", L"TeraCopy",
            false, 4, true, true,
            RGB(238, 240, 243), // bg (classic Windows/TeraCopy surface)
            RGB(255, 255, 255), // card
            RGB(184, 192, 204), // card_border
            RGB(252, 253, 255), // graph_bg
            RGB(224, 229, 236), // grid
            RGB(24, 30, 38),    // text
            RGB(92, 100, 112),  // muted
            RGB(218, 222, 228), // bar_bg
            RGB(38, 178, 76),   // bar_fill (iconic TeraCopy green)
            RGB(96, 214, 126),  // bar_highlight (glossy sheen)
            RGB(36, 132, 220),  // bar_file_fill (classic TeraCopy blue file bar)
            RGB(28, 34, 42),    // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(28, 148, 64),   // accent
            RGB(206, 242, 216), // area_fill
            RGB(184, 104, 8),   // warn
            RGB(255, 244, 204), // warn_bg
            RGB(22, 98, 184),   // info
            RGB(232, 242, 252), // info_bg
            RGB(212, 42, 42),   // err
            RGB(248, 249, 251), // btn_bg
            RGB(172, 180, 192), // btn_border
            RGB(26, 32, 40),    // btn_text
            RGB(252, 236, 236), // btn_cancel_bg
            RGB(220, 96, 96),   // btn_cancel_border
            RGB(172, 24, 24),   // btn_cancel_text
            RGB(38, 178, 76),   // btn_primary_bg
            RGB(26, 136, 56),   // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(255, 255, 255), // list_bg
            RGB(28, 34, 42)     // list_text
        },
        // 4. TeraCopy Pro (Midnight Cyan — Sleek Dark Navy + Electric Cyan Dual Bars)
        {
            L"teracopy-pro", L"TeraCopy Pro (Cyan)", L"TeraCopy",
            true, 6, true, true,
            RGB(18, 24, 34),    // bg
            RGB(24, 32, 46),    // card
            RGB(48, 64, 88),    // card_border
            RGB(12, 17, 25),    // graph_bg
            RGB(32, 44, 62),    // grid
            RGB(236, 246, 255), // text
            RGB(142, 166, 194), // muted
            RGB(30, 40, 56),    // bar_bg
            RGB(0, 188, 235),   // bar_fill (electric cyan)
            RGB(78, 224, 255),  // bar_highlight
            RGB(62, 222, 168),  // bar_file_fill (mint file strip)
            RGB(224, 238, 250), // bar_text_empty
            RGB(10, 20, 30),    // bar_text_fill
            RGB(0, 212, 255),   // accent
            RGB(14, 58, 78),    // area_fill
            RGB(255, 196, 61),  // warn
            RGB(54, 42, 18),    // warn_bg
            RGB(112, 224, 255), // info
            RGB(18, 42, 60),    // info_bg
            RGB(244, 86, 98),   // err
            RGB(28, 38, 54),    // btn_bg
            RGB(54, 74, 102),   // btn_border
            RGB(234, 244, 255), // btn_text
            RGB(78, 28, 38),    // btn_cancel_bg
            RGB(188, 66, 82),   // btn_cancel_border
            RGB(255, 214, 220), // btn_cancel_text
            RGB(0, 168, 214),   // btn_primary_bg
            RGB(64, 214, 248),  // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(12, 17, 25),    // list_bg
            RGB(228, 240, 252)  // list_text
        },
        // 5. TeraCopy Slate (Amber Gold — Industrial Graphite + Amber Dual Bars)
        {
            L"teracopy-slate", L"TeraCopy Slate (Amber)", L"TeraCopy",
            true, 6, true, true,
            RGB(32, 35, 40),    // bg
            RGB(40, 44, 50),    // card
            RGB(68, 74, 84),    // card_border
            RGB(24, 26, 30),    // graph_bg
            RGB(48, 52, 60),    // grid
            RGB(244, 244, 246), // text
            RGB(162, 168, 178), // muted
            RGB(48, 52, 60),    // bar_bg
            RGB(234, 152, 18),  // bar_fill (amber)
            RGB(252, 198, 86),  // bar_highlight
            RGB(56, 189, 248),  // bar_file_fill
            RGB(234, 236, 240), // bar_text_empty
            RGB(20, 18, 12),    // bar_text_fill
            RGB(245, 176, 38),  // accent
            RGB(76, 54, 18),    // area_fill
            RGB(251, 191, 66),  // warn
            RGB(62, 46, 16),    // warn_bg
            RGB(248, 206, 114), // info
            RGB(54, 44, 24),    // info_bg
            RGB(239, 83, 80),   // err
            RGB(48, 52, 60),    // btn_bg
            RGB(80, 86, 98),    // btn_border
            RGB(242, 244, 248), // btn_text
            RGB(82, 32, 36),    // btn_cancel_bg
            RGB(186, 68, 72),   // btn_cancel_border
            RGB(255, 214, 218), // btn_cancel_text
            RGB(218, 140, 12),  // btn_primary_bg
            RGB(250, 188, 66),  // btn_primary_border
            RGB(20, 16, 10),    // btn_primary_text
            RGB(24, 26, 30),    // list_bg
            RGB(238, 240, 244)  // list_text
        },
        // 6. FastCopy Classic (Crisp Utility Light + Royal Blue)
        {
            L"fastcopy-classic", L"FastCopy Classic", L"Classic",
            false, 3, false, false,
            RGB(242, 242, 238), // bg
            RGB(255, 255, 255), // card
            RGB(178, 178, 172), // card_border
            RGB(255, 255, 255), // graph_bg
            RGB(224, 224, 218), // grid
            RGB(18, 20, 24),    // text
            RGB(88, 92, 98),    // muted
            RGB(222, 224, 228), // bar_bg
            RGB(0, 95, 184),    // bar_fill
            RGB(48, 142, 224),  // bar_highlight
            RGB(16, 137, 62),   // bar_file_fill
            RGB(20, 22, 26),    // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(0, 95, 184),    // accent
            RGB(214, 232, 250), // area_fill
            RGB(180, 94, 0),    // warn
            RGB(255, 244, 214), // warn_bg
            RGB(0, 82, 164),    // info
            RGB(232, 241, 252), // info_bg
            RGB(204, 34, 34),   // err
            RGB(248, 248, 246), // btn_bg
            RGB(160, 162, 166), // btn_border
            RGB(18, 20, 24),    // btn_text
            RGB(252, 236, 236), // btn_cancel_bg
            RGB(206, 86, 86),   // btn_cancel_border
            RGB(168, 24, 24),   // btn_cancel_text
            RGB(0, 95, 184),    // btn_primary_bg
            RGB(0, 74, 148),    // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(255, 255, 255), // list_bg
            RGB(18, 20, 24)     // list_text
        },
        // 7. Windows 11 Fluent (Mica Dark + Accent Sky Blue)
        {
            L"windows11-mica", L"Windows 11 Fluent", L"Modern",
            true, 10, false, true,
            RGB(32, 32, 32),    // bg
            RGB(43, 43, 43),    // card
            RGB(66, 66, 66),    // card_border
            RGB(24, 24, 24),    // graph_bg
            RGB(48, 48, 48),    // grid
            RGB(252, 252, 252), // text
            RGB(178, 178, 178), // muted
            RGB(54, 54, 54),    // bar_bg
            RGB(96, 205, 255),  // bar_fill (Win11 accent blue)
            RGB(152, 224, 255), // bar_highlight
            RGB(108, 203, 95),  // bar_file_fill (Win11 green)
            RGB(240, 240, 240), // bar_text_empty
            RGB(12, 22, 30),    // bar_text_fill
            RGB(96, 205, 255),  // accent
            RGB(28, 60, 78),    // area_fill
            RGB(252, 225, 0),   // warn
            RGB(66, 56, 16),    // warn_bg
            RGB(152, 224, 255), // info
            RGB(34, 48, 58),    // info_bg
            RGB(255, 153, 164), // err
            RGB(45, 45, 45),    // btn_bg
            RGB(74, 74, 74),    // btn_border
            RGB(250, 250, 250), // btn_text
            RGB(76, 32, 36),    // btn_cancel_bg
            RGB(186, 74, 82),   // btn_cancel_border
            RGB(255, 218, 222), // btn_cancel_text
            RGB(0, 120, 212),   // btn_primary_bg
            RGB(96, 205, 255),  // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(24, 24, 24),    // list_bg
            RGB(244, 244, 244)  // list_text
        },
        // 8. Nord Frost
        {
            L"nord", L"Nord Frost", L"Modern",
            true, 8, false, false,
            RGB(46, 52, 64),    // bg (Nord0)
            RGB(59, 66, 82),    // card (Nord1)
            RGB(76, 86, 106),   // card_border (Nord3)
            RGB(36, 41, 51),    // graph_bg
            RGB(59, 66, 82),    // grid
            RGB(236, 239, 244), // text (Nord6)
            RGB(165, 177, 194), // muted
            RGB(59, 66, 82),    // bar_bg
            RGB(136, 192, 208), // bar_fill (Nord8)
            RGB(168, 212, 224), // bar_highlight
            RGB(163, 190, 140), // bar_file_fill (Nord14)
            RGB(229, 233, 240), // bar_text_empty
            RGB(36, 41, 51),    // bar_text_fill
            RGB(136, 192, 208), // accent
            RGB(54, 78, 92),    // area_fill
            RGB(235, 203, 139), // warn (Nord13)
            RGB(74, 64, 46),    // warn_bg
            RGB(143, 188, 187), // info (Nord7)
            RGB(50, 62, 74),    // info_bg
            RGB(191, 97, 106),  // err (Nord11)
            RGB(59, 66, 82),    // btn_bg
            RGB(86, 98, 120),   // btn_border
            RGB(236, 239, 244), // btn_text
            RGB(88, 46, 52),    // btn_cancel_bg
            RGB(191, 97, 106),  // btn_cancel_border
            RGB(246, 222, 224), // btn_cancel_text
            RGB(94, 129, 172),  // btn_primary_bg (Nord10)
            RGB(136, 192, 208), // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(36, 41, 51),    // list_bg
            RGB(229, 233, 240)  // list_text
        },
        // 9. Dracula
        {
            L"dracula", L"Dracula", L"Modern",
            true, 8, false, false,
            RGB(40, 42, 54),    // bg
            RGB(52, 55, 70),    // card
            RGB(78, 82, 106),   // card_border
            RGB(30, 31, 41),    // graph_bg
            RGB(56, 60, 78),    // grid
            RGB(248, 248, 242), // text
            RGB(158, 166, 204), // muted
            RGB(68, 71, 90),    // bar_bg
            RGB(189, 147, 249), // bar_fill (Dracula Purple)
            RGB(214, 184, 255), // bar_highlight
            RGB(80, 250, 123),  // bar_file_fill (Dracula Green)
            RGB(240, 240, 246), // bar_text_empty
            RGB(30, 31, 41),    // bar_text_fill
            RGB(80, 250, 123),  // accent
            RGB(42, 74, 62),    // area_fill
            RGB(241, 250, 140), // warn
            RGB(68, 66, 40),    // warn_bg
            RGB(139, 233, 253), // info
            RGB(42, 54, 72),    // info_bg
            RGB(255, 85, 85),   // err
            RGB(56, 60, 78),    // btn_bg
            RGB(98, 114, 164),  // btn_border
            RGB(248, 248, 242), // btn_text
            RGB(96, 38, 46),    // btn_cancel_bg
            RGB(255, 85, 85),   // btn_cancel_border
            RGB(255, 224, 224), // btn_cancel_text
            RGB(152, 98, 234),  // btn_primary_bg
            RGB(189, 147, 249), // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(30, 31, 41),    // list_bg
            RGB(248, 248, 242)  // list_text
        },
        // 10. Synthwave Neon
        {
            L"synthwave", L"Synthwave Neon", L"Modern",
            true, 8, true, true,
            RGB(20, 16, 38),    // bg
            RGB(30, 24, 56),    // card
            RGB(84, 52, 134),   // card_border
            RGB(14, 10, 28),    // graph_bg
            RGB(48, 32, 82),    // grid
            RGB(246, 238, 255), // text
            RGB(168, 148, 212), // muted
            RGB(38, 28, 68),    // bar_bg
            RGB(255, 46, 151),  // bar_fill (neon magenta)
            RGB(255, 118, 188), // bar_highlight
            RGB(0, 245, 212),   // bar_file_fill (neon cyan)
            RGB(238, 228, 255), // bar_text_empty
            RGB(255, 255, 255), // bar_text_fill
            RGB(0, 245, 212),   // accent
            RGB(18, 72, 84),    // area_fill
            RGB(254, 228, 64),  // warn
            RGB(66, 56, 20),    // warn_bg
            RGB(0, 245, 212),   // info
            RGB(22, 38, 64),    // info_bg
            RGB(255, 76, 108),  // err
            RGB(38, 28, 72),    // btn_bg
            RGB(116, 72, 184),  // btn_border
            RGB(246, 238, 255), // btn_text
            RGB(92, 24, 56),    // btn_cancel_bg
            RGB(255, 46, 151),  // btn_cancel_border
            RGB(255, 216, 236), // btn_cancel_text
            RGB(218, 34, 132),  // btn_primary_bg
            RGB(255, 92, 178),  // btn_primary_border
            RGB(255, 255, 255), // btn_primary_text
            RGB(14, 10, 28),    // list_bg
            RGB(240, 232, 255)  // list_text
        },
        // 11. High Contrast (WCAG AAA)
        {
            L"high-contrast", L"High Contrast", L"Accessibility",
            true, 2, false, true,
            RGB(0, 0, 0),       // bg
            RGB(0, 0, 0),       // card
            RGB(255, 255, 0),   // card_border
            RGB(0, 0, 0),       // graph_bg
            RGB(80, 80, 80),    // grid
            RGB(255, 255, 255), // text
            RGB(210, 210, 210), // muted
            RGB(24, 24, 24),    // bar_bg
            RGB(0, 255, 102),   // bar_fill
            RGB(128, 255, 178), // bar_highlight
            RGB(0, 230, 255),   // bar_file_fill
            RGB(255, 255, 255), // bar_text_empty
            RGB(0, 0, 0),       // bar_text_fill
            RGB(0, 255, 102),   // accent
            RGB(0, 64, 28),     // area_fill
            RGB(255, 230, 0),   // warn
            RGB(40, 36, 0),     // warn_bg
            RGB(0, 230, 255),   // info
            RGB(0, 28, 36),     // info_bg
            RGB(255, 64, 64),   // err
            RGB(0, 0, 0),       // btn_bg
            RGB(255, 255, 255), // btn_border
            RGB(255, 255, 255), // btn_text
            RGB(0, 0, 0),       // btn_cancel_bg
            RGB(255, 80, 80),   // btn_cancel_border
            RGB(255, 120, 120), // btn_cancel_text
            RGB(0, 255, 102),   // btn_primary_bg
            RGB(255, 255, 255), // btn_primary_border
            RGB(0, 0, 0),       // btn_primary_text
            RGB(0, 0, 0),       // list_bg
            RGB(255, 255, 255)  // list_text
        }
    };
    return kThemes;
}

std::vector<ThemeChoice> list_theme_choices() {
    std::vector<ThemeChoice> out;
    out.push_back({L"auto", L"Auto (Windows Theme)", L"System"});
    for (const auto& t : builtin_themes()) {
        out.push_back({t.id, t.display_name, t.category});
    }
    return out;
}

std::wstring normalize_theme_id(const std::wstring& id) {
    std::wstring low = to_lower_trim(id);
    if (low.empty() || low == L"default" || low == L"system") return L"auto";
    if (low == L"dark") return L"starcopy-dark";
    if (low == L"light") return L"starcopy-light";
    if (low == L"teracopy" || low == L"tc" || low == L"tc-dark") return L"teracopy-dark";
    if (low == L"teracopy-light" || low == L"tc-classic" || low == L"tc-light" || low == L"classic") return L"teracopy-classic";
    if (low == L"tc-pro" || low == L"teracopy-cyan") return L"teracopy-pro";
    if (low == L"tc-slate" || low == L"teracopy-amber") return L"teracopy-slate";
    if (low == L"fastcopy") return L"fastcopy-classic";
    if (low == L"win11" || low == L"fluent" || low == L"mica") return L"windows11-mica";
    if (low == L"cyberpunk" || low == L"neon") return L"synthwave";
    if (low == L"hc" || low == L"contrast") return L"high-contrast";
    return low;
}

bool is_valid_theme_id(const std::wstring& id) {
    std::wstring norm = normalize_theme_id(id);
    if (norm == L"auto") return true;
    for (const auto& t : builtin_themes()) {
        if (norm == t.id) return true;
    }
    return false;
}

std::wstring load_saved_theme_id() {
    std::wstring val;
    if (xp_reg_get_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"Theme", val) && !val.empty()) {
        std::wstring norm = normalize_theme_id(val);
        if (is_valid_theme_id(norm)) return norm;
    }
    wchar_t buf[128] = {};
    if (GetPrivateProfileStringW(L"UI", L"Theme", L"", buf, 128, settings_ini_path().c_str()) > 0) {
        std::wstring norm = normalize_theme_id(buf);
        if (is_valid_theme_id(norm)) return norm;
    }
    return L"auto";
}

bool save_default_theme_id(const std::wstring& id) {
    std::wstring norm = normalize_theme_id(id);
    if (!is_valid_theme_id(norm)) return false;
    bool ok = false;
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\StarCopy", 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        ok = (RegSetValueExW(hk, L"Theme", 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(norm.c_str()),
                             static_cast<DWORD>((norm.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
        RegCloseKey(hk);
    }
    WritePrivateProfileStringW(L"UI", L"Theme", norm.c_str(), settings_ini_path().c_str());
    return ok;
}

const ThemePalette& resolve_theme(const std::wstring& requested_id) {
    std::wstring effective = requested_id.empty() ? load_saved_theme_id() : normalize_theme_id(requested_id);
    const auto& themes = builtin_themes();
    if (effective == L"auto") {
        return windows_uses_light_theme() ? themes[1] : themes[0];
    }
    for (const auto& t : themes) {
        if (effective == t.id) return t;
    }
    return windows_uses_light_theme() ? themes[1] : themes[0];
}

} // namespace sc
