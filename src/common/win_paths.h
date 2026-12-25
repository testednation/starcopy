#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace sc {

inline std::wstring to_long_path(const std::wstring& raw) {
    if (raw.empty()) return raw;
    if (raw.rfind(L"\\\\?\\", 0) == 0 || raw.rfind(L"\\\\.\\", 0) == 0) {
        return raw;
    }
    DWORD need = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
    std::wstring full = raw;
    if (need > 0) {
        full.resize(need);
        DWORD got = GetFullPathNameW(raw.c_str(), need, full.data(), nullptr);
        if (got > 0 && got < need) {
            full.resize(got);
        }
    }
    if (full.rfind(L"\\\\?\\", 0) == 0) return full;
    if (full.size() >= 2 && full[0] == L'\\' && full[1] == L'\\') {
        return L"\\\\?\\UNC\\" + full.substr(2);
    }
    return L"\\\\?\\" + full;
}

inline std::wstring strip_long_prefix(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        return L"\\\\" + p.substr(8);
    }
    if (p.rfind(L"\\\\?\\", 0) == 0) {
        return p.substr(4);
    }
    return p;
}

inline std::wstring join_path(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

inline std::wstring base_name(const std::wstring& p) {
    std::wstring s = strip_long_prefix(p);
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) {
        if (s.size() == 3 && s[1] == L':') break;
        s.pop_back();
    }
    size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? s : s.substr(pos + 1);
}

inline std::wstring parent_dir(const std::wstring& p) {
    std::wstring s = p;
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"" : s.substr(0, pos);
}

inline bool is_unc_path(const std::wstring& p) {
    return p.rfind(L"\\\\?\\UNC\\", 0) == 0 ||
           (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\' &&
            p.rfind(L"\\\\?\\", 0) != 0 && p.rfind(L"\\\\.\\", 0) != 0);
}

inline std::wstring volume_root_from_path(const std::wstring& p) {
    std::wstring clean = strip_long_prefix(p);
    wchar_t root[MAX_PATH] = {};
    if (GetVolumePathNameW(clean.c_str(), root, MAX_PATH)) {
        return std::wstring(root);
    }
    if (clean.size() >= 2 && clean[1] == L':') {
        return clean.substr(0, 2) + L"\\";
    }
    return L"";
}

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

inline std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline bool ensure_directories(const std::wstring& dir_long) {
    if (dir_long.empty()) return false;
    DWORD attr = GetFileAttributesW(dir_long.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return true;
    }
    std::wstring parent = parent_dir(dir_long);
    if (!parent.empty() && parent != dir_long && parent != L"\\\\?" && parent != L"\\\\?\\UNC") {
        // Stop at drive root like \\?\C:
        if (!(parent.size() == 6 && parent.rfind(L"\\\\?\\", 0) == 0 && parent[5] == L':')) {
            ensure_directories(parent);
        }
    }
    if (CreateDirectoryW(dir_long.c_str(), nullptr)) return true;
    DWORD err = GetLastError();
    return err == ERROR_ALREADY_EXISTS;
}

} // namespace sc
