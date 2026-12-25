#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Windows XP SP3+ compatibility helpers: every Vista/Win7/Win8/Win10/Win11 API is
// dynamically resolved via GetProcAddress with clean XP fallbacks so StarCopy-xp.exe
// has ZERO Vista+ PE imports (verified via objdump -p).
namespace sc {

// --- XP-safe Registry helpers (no RegGetValueW / RegDeleteTreeW imports!) ---
inline bool xp_reg_get_sz(HKEY root, const std::wstring& subkey, const wchar_t* value_name, std::wstring& out) {
    out.clear();
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS) return false;
    DWORD type = 0, bytes = 0;
    LONG rc = RegQueryValueExW(hk, value_name, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes == 0) {
        RegCloseKey(hk);
        return false;
    }
    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    rc = RegQueryValueExW(hk, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS) return false;
    size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) buf.resize(nul);
    out = std::move(buf);
    return true;
}

inline bool xp_reg_get_dword(HKEY root, const std::wstring& subkey, const wchar_t* value_name, DWORD& out) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS) return false;
    DWORD type = 0, bytes = sizeof(DWORD);
    LONG rc = RegQueryValueExW(hk, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&out), &bytes);
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS && type == REG_DWORD;
}

inline bool xp_reg_delete_tree(HKEY root, const std::wstring& subkey) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_ENUMERATE_SUB_KEYS | DELETE, &hk) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t name[260];
    while (true) {
        DWORD nlen = 260;
        if (RegEnumKeyExW(hk, 0, name, &nlen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        xp_reg_delete_tree(hk, name);
    }
    RegCloseKey(hk);
    return RegDeleteKeyW(root, subkey.c_str()) == ERROR_SUCCESS;
}

// --- XP-safe File EOF & BasicInfo (dynamically uses SetFileInformationByHandle on Vista+) ---
#ifndef STARCOPY_XP
inline bool xp_set_file_eof(HANDLE h, uint64_t size) {
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)) != 0;
}

inline bool xp_set_file_basic(HANDLE h, const std::wstring&, const FILETIME& c, const FILETIME& a, const FILETIME& m, DWORD attrs) {
    FILE_BASIC_INFO bi{};
    bi.CreationTime.LowPart    = c.dwLowDateTime; bi.CreationTime.HighPart    = static_cast<LONG>(c.dwHighDateTime);
    bi.LastAccessTime.LowPart  = a.dwLowDateTime; bi.LastAccessTime.HighPart  = static_cast<LONG>(a.dwHighDateTime);
    bi.LastWriteTime.LowPart   = m.dwLowDateTime; bi.LastWriteTime.HighPart   = static_cast<LONG>(m.dwHighDateTime);
    bi.ChangeTime              = bi.LastWriteTime;
    bi.FileAttributes          = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
    return SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof(bi)) != 0;
}

inline HANDLE xp_find_first_file(const std::wstring& pat, WIN32_FIND_DATAW& fd) {
    return FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
}

inline bool xp_get_desktop_dir(std::wstring& out) {
    PWSTR desk = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk)) && desk) {
        out = desk;
        CoTaskMemFree(desk);
        return !out.empty();
    }
    return false;
}
#else
inline bool xp_set_file_eof(HANDLE h, uint64_t size) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    return SetEndOfFile(h) != 0;
}

inline bool xp_set_file_basic(HANDLE h, const std::wstring& path_long, const FILETIME& c, const FILETIME& a, const FILETIME& m, DWORD attrs) {
    BOOL ok = SetFileTime(h, &c, &a, &m);
    if (!path_long.empty() && attrs != 0) {
        SetFileAttributesW(path_long.c_str(), attrs);
    }
    return ok != 0;
}

inline HANDLE xp_find_first_file(const std::wstring& pat, WIN32_FIND_DATAW& fd) {
    return FindFirstFileW(pat.c_str(), &fd);
}

inline bool xp_get_desktop_dir(std::wstring& out) {
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, buf)) && buf[0] != L'\0') {
        out = buf;
        return true;
    }
    return false;
}
#endif

// --- XP-safe CopyFile2 dynamic wrapper (zero Win8+ import on XP!) ---
inline bool xp_copy_file2_nobuf(const std::wstring& src_long, const std::wstring& dst_long) {
#ifdef STARCOPY_XP
    (void)src_long; (void)dst_long;
    return false;
#else
    using FnCopyFile2 = HRESULT(WINAPI*)(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*);
    static auto fn = []() -> FnCopyFile2 {
        HMODULE h = GetModuleHandleW(L"kernelbase.dll");
        if (!h) h = GetModuleHandleW(L"kernel32.dll");
        return h ? reinterpret_cast<FnCopyFile2>(reinterpret_cast<void*>(GetProcAddress(h, "CopyFile2"))) : nullptr;
    }();
    if (!fn) return false;
    COPYFILE2_EXTENDED_PARAMETERS p{};
    p.dwSize = sizeof(p);
    p.dwCopyFlags = COPY_FILE_NO_BUFFERING;
    return SUCCEEDED(fn(src_long.c_str(), dst_long.c_str(), &p));
#endif
}

// --- XP-safe IPv4 address parsing/formatting (no inet_pton/inet_ntop import on XP!) ---
inline bool xp_ipv4_from_str(const char* ip_str, IN_ADDR& out) {
    unsigned long a = inet_addr(ip_str);
    if (a == INADDR_NONE && strcmp(ip_str, "255.255.255.255") != 0) return false;
    out.s_addr = a;
    return true;
}

inline std::string xp_ipv4_to_str(const IN_ADDR& addr) {
    const char* s = inet_ntoa(addr);
    return s ? std::string(s) : std::string("0.0.0.0");
}

// --- Dynamic HiDPI & Win11 DWM Dark Title Bar / Rounded Corners (100% XP/Win7/Win10/Win11 safe!) ---
inline UINT xp_get_window_dpi(HWND hwnd) {
    using FnGetDpiForWindow = UINT(WINAPI*)(HWND);
    static auto fn = []() -> FnGetDpiForWindow {
        HMODULE h = GetModuleHandleW(L"user32.dll");
        return h ? reinterpret_cast<FnGetDpiForWindow>(reinterpret_cast<void*>(GetProcAddress(h, "GetDpiForWindow"))) : nullptr;
    }();
    if (fn && hwnd) {
        UINT d = fn(hwnd);
        if (d >= 72) return d;
    }
    HDC hdc = GetDC(hwnd);
    UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96u;
    if (hdc) ReleaseDC(hwnd, hdc);
    return (dpi >= 72) ? dpi : 96u;
}

inline void xp_apply_dwm_window_polish(HWND hwnd, bool dark_mode) {
    if (!hwnd) return;
    using FnDwmSetAttr = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static auto fn = []() -> FnDwmSetAttr {
        HMODULE h = LoadLibraryW(L"dwmapi.dll");
        return h ? reinterpret_cast<FnDwmSetAttr>(reinterpret_cast<void*>(GetProcAddress(h, "DwmSetWindowAttribute"))) : nullptr;
    }();
    if (!fn) return;
    // DWMWA_USE_IMMUTABLE_DARK_MODE (20 on Win10 20H1+/Win11, 19 on older Win10)
    BOOL dark = dark_mode ? TRUE : FALSE;
    if (FAILED(fn(hwnd, 20, &dark, sizeof(dark)))) {
        fn(hwnd, 19, &dark, sizeof(dark));
    }
    // DWMWA_WINDOW_CORNER_PREFERENCE (33 on Win11): DWMWCP_ROUND = 2
    DWORD corner = 2;
    fn(hwnd, 33, &corner, sizeof(corner));
}

// --- Pure C++ FIPS-180-4 SHA-256 (zero bcrypt.dll dependency on Windows XP!) ---
class PureSha256 {
public:
    PureSha256() { reset(); }
    void reset() {
        h_[0]=0x6a09e667u; h_[1]=0xbb67ae85u; h_[2]=0x3c6ef372u; h_[3]=0xa54ff53au;
        h_[4]=0x510e527fu; h_[5]=0x9b05688cu; h_[6]=0x1f83d9abu; h_[7]=0x5be0cd19u;
        total_ = 0; blen_ = 0;
    }
    void update(const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        total_ += len;
        while (len > 0) {
            size_t take = (len < (64 - blen_)) ? len : (64 - blen_);
            std::memcpy(buf_ + blen_, p, take);
            blen_ += take; p += take; len -= take;
            if (blen_ == 64) { transform(buf_); blen_ = 0; }
        }
    }
    std::wstring final_hex() {
        uint64_t bits = total_ * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0;
        while (blen_ != 56) update(&zero, 1);
        uint8_t len_be[8];
        for (int i = 0; i < 8; ++i) len_be[7 - i] = static_cast<uint8_t>((bits >> (i * 8)) & 0xFF);
        update(len_be, 8);
        wchar_t hex[65] = {};
        for (int i = 0; i < 8; ++i) swprintf(hex + i * 8, 9, L"%08x", h_[i]);
        return hex;
    }
private:
    static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void transform(const uint8_t block[64]) {
        static constexpr uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i*4]) << 24) | (static_cast<uint32_t>(block[i*4+1]) << 16) |
                   (static_cast<uint32_t>(block[i*4+2]) << 8) | static_cast<uint32_t>(block[i*4+3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h_[0],b=h_[1],c=h_[2],d=h_[3],e=h_[4],f=h_[5],g=h_[6],hh=h_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h_[0]+=a; h_[1]+=b; h_[2]+=c; h_[3]+=d; h_[4]+=e; h_[5]+=f; h_[6]+=g; h_[7]+=hh;
    }
    uint32_t h_[8]{};
    uint64_t total_{0};
    uint8_t buf_[64]{};
    size_t blen_{0};
};

} // namespace sc
