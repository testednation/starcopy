#include "features.h"
#include "../common/hash_xxh.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <aclapi.h>
#ifndef STARCOPY_XP
#include <bcrypt.h>
#include <restartmanager.h>
#endif
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <functional>
#include <sstream>
#include <unordered_set>

namespace sc {

namespace {

std::wstring lower_copy(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = static_cast<wchar_t>(std::towlower(c));
    return r;
}

bool glob_match_impl(const wchar_t* p, const wchar_t* s) {
    while (*p) {
        if (*p == L'*') {
            while (*p == L'*') ++p;
            if (!*p) return true;
            while (*s) {
                if (glob_match_impl(p, s)) return true;
                ++s;
            }
            return false;
        }
        if (!*s) return false;
        if (*p != L'?' && std::towlower(*p) != std::towlower(*s)) return false;
        ++p; ++s;
    }
    return *s == L'\0';
}

std::wstring app_data_dir() {
    wchar_t buf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0) {
        std::wstring d = std::wstring(buf) + L"\\StarCopy";
        CreateDirectoryW(d.c_str(), nullptr);
        return d;
    }
    return L".";
}

} // namespace

std::wstring resolve_unique_rename_path(const std::wstring& dst_long) {
    if (GetFileAttributesW(dst_long.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return dst_long;
    }
    size_t slash = dst_long.find_last_of(L"\\/");
    std::wstring dir = (slash == std::wstring::npos) ? L"" : dst_long.substr(0, slash + 1);
    std::wstring fname = (slash == std::wstring::npos) ? dst_long : dst_long.substr(slash + 1);
    size_t dot = fname.find_last_of(L'.');
    std::wstring stem = (dot == std::wstring::npos || dot == 0) ? fname : fname.substr(0, dot);
    std::wstring ext  = (dot == std::wstring::npos || dot == 0) ? L"" : fname.substr(dot);

    for (uint32_t idx = 2; idx < 100000; ++idx) {
        std::wstring cand = dir + stem + L" (" + std::to_wstring(idx) + L")" + ext;
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return cand;
        }
    }
    return dst_long;
}

std::vector<std::wstring> split_patterns(const std::wstring& spec) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : spec) {
        if (c == L';' || c == L',') {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool glob_match_ci(const std::wstring& pattern, const std::wstring& text) {
    return glob_match_impl(pattern.c_str(), text.c_str());
}

bool matches_filters(const std::wstring& rel_or_name,
                     const std::vector<std::wstring>& includes,
                     const std::vector<std::wstring>& excludes) {
    std::wstring name = base_name(rel_or_name);
    for (const auto& ex : excludes) {
        if (glob_match_ci(ex, name) || glob_match_ci(ex, rel_or_name)) {
            return false;
        }
    }
    if (!includes.empty()) {
        bool any = false;
        for (const auto& inc : includes) {
            if (glob_match_ci(inc, name) || glob_match_ci(inc, rel_or_name)) {
                any = true;
                break;
            }
        }
        if (!any) return false;
    }
    return true;
}

std::wstring presets_ini_path() {
    return app_data_dir() + L"\\presets.ini";
}

bool save_preset(const std::wstring& name, const PresetConfig& p) {
    std::wstring ini = presets_ini_path();
    auto put = [&](const wchar_t* k, const std::wstring& v) {
        return WritePrivateProfileStringW(name.c_str(), k, v.c_str(), ini.c_str()) != 0;
    };
    bool ok = true;
    ok &= put(L"mode", p.mode);
    ok &= put(L"include", p.include_spec);
    ok &= put(L"exclude", p.exclude_spec);
    ok &= put(L"verify", p.verify ? L"1" : L"0");
    ok &= put(L"resume", p.resume ? L"1" : L"0");
    ok &= put(L"acl", p.acl ? L"1" : L"0");
    ok &= put(L"altstream", p.altstream ? L"1" : L"0");
    ok &= put(L"sparse", p.sparse ? L"1" : L"0");
    ok &= put(L"hardlinks", p.hardlinks ? L"1" : L"0");
    ok &= put(L"limit_mbps", std::to_wstring(p.limit_mbps));
    ok &= put(L"after", p.after);
    ok &= put(L"conflict", p.conflict.empty() ? L"overwrite" : p.conflict);
    if (!p.theme.empty()) ok &= put(L"theme", p.theme);
    return ok;
}

bool load_preset(const std::wstring& name, PresetConfig& out) {
    std::wstring ini = presets_ini_path();
    wchar_t buf[1024] = {};
    if (GetPrivateProfileStringW(name.c_str(), L"mode", L"", buf, 1024, ini.c_str()) == 0) {
        return false;
    }
    out.mode = buf;
    auto get_s = [&](const wchar_t* k, const wchar_t* def) -> std::wstring {
        buf[0] = L'\0';
        GetPrivateProfileStringW(name.c_str(), k, def, buf, 1024, ini.c_str());
        return std::wstring(buf);
    };
    out.include_spec = get_s(L"include", L"");
    out.exclude_spec = get_s(L"exclude", L"");
    out.verify       = GetPrivateProfileIntW(name.c_str(), L"verify", 0, ini.c_str()) != 0;
    out.resume       = GetPrivateProfileIntW(name.c_str(), L"resume", 0, ini.c_str()) != 0;
    out.acl          = GetPrivateProfileIntW(name.c_str(), L"acl", 0, ini.c_str()) != 0;
    out.altstream    = GetPrivateProfileIntW(name.c_str(), L"altstream", 0, ini.c_str()) != 0;
    out.sparse       = GetPrivateProfileIntW(name.c_str(), L"sparse", 0, ini.c_str()) != 0;
    out.hardlinks    = GetPrivateProfileIntW(name.c_str(), L"hardlinks", 0, ini.c_str()) != 0;
    out.limit_mbps   = static_cast<uint32_t>(GetPrivateProfileIntW(name.c_str(), L"limit_mbps", 0, ini.c_str()));
    out.after        = get_s(L"after", L"none");
    out.conflict     = get_s(L"conflict", L"overwrite");
    out.theme        = get_s(L"theme", L"");
    return true;
}

std::vector<std::wstring> list_presets() {
    std::vector<std::wstring> out;
    std::wstring ini = presets_ini_path();
    std::vector<wchar_t> buf(32768, L'\0');
    DWORD n = GetPrivateProfileSectionNamesW(buf.data(), static_cast<DWORD>(buf.size()), ini.c_str());
    const wchar_t* p = buf.data();
    const wchar_t* end = p + n;
    while (p < end && *p) {
        out.emplace_back(p);
        p += wcslen(p) + 1;
    }
    return out;
}

std::wstring history_log_path() {
    return app_data_dir() + L"\\history.log";
}

bool append_transfer_history(const TransferHistoryEntry& e, const std::wstring& extra_log_path) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    double sec = static_cast<double>(std::max<uint64_t>(e.elapsed_ms, 1)) / 1000.0;
    double mb = static_cast<double>(e.bytes_copied) / (1024.0 * 1024.0);
    double mbps = mb / sec;

    wchar_t hdr[256];
    swprintf(hdr, 256,
             L"%04u-%02u-%02u %02u:%02u:%02u | %-12ls | %6llu ok %4llu skip %3llu err | %8.2f MB @ %6.1f MB/s (%5.2fs) | V:%llu/%llu | ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             e.mode.c_str(), e.files_copied, e.files_skipped, e.errors,
             mb, mbps, sec, e.verified_ok, e.verified_fail);
    std::wstring line = std::wstring(hdr) + e.source + L" -> " + e.destination + L"\n";
    std::string u8 = wide_to_utf8(line);

    auto write_file = [&](const std::wstring& path) -> bool {
        if (path.empty()) return true;
        std::ofstream ofs(wide_to_utf8(path), std::ios::binary | std::ios::app);
        if (!ofs) return false;
        ofs.write(u8.data(), static_cast<std::streamsize>(u8.size()));
        return ofs.good();
    };

    bool ok1 = write_file(history_log_path());
    bool ok2 = extra_log_path.empty() ? true : write_file(extra_log_path);
    return ok1 && ok2;
}

int print_transfer_history(size_t max_entries) {
    std::wstring p = history_log_path();
    std::ifstream ifs(wide_to_utf8(p), std::ios::binary);
    if (!ifs) {
        wprintf(L"[StarCopy] No transfer history yet (%ls)\n", p.c_str());
        return 0;
    }
    std::vector<std::string> lines;
    std::string raw;
    while (std::getline(ifs, raw)) {
        while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n')) raw.pop_back();
        if (!raw.empty()) lines.push_back(raw);
    }
    wprintf(L"[StarCopy] Transfer History (%ls) - showing last %zu of %zu:\n",
            p.c_str(), std::min(max_entries, lines.size()), lines.size());
    size_t start = (lines.size() > max_entries) ? (lines.size() - max_entries) : 0;
    for (size_t i = start; i < lines.size(); ++i) {
        std::wstring w = utf8_to_wide(lines[i]);
        wprintf(L"  %ls\n", w.c_str());
    }
    return 0;
}

bool copy_ntfs_acl(const std::wstring& src_long, const std::wstring& dst_long) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(
        src_long.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &dacl, nullptr, &sd
    );
    if (rc != ERROR_SUCCESS || !sd) return false;

    DWORD set_rc = SetNamedSecurityInfoW(
        const_cast<LPWSTR>(dst_long.c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr
    );
    LocalFree(sd);
    return set_rc == ERROR_SUCCESS;
}

uint32_t copy_ntfs_alt_streams(const std::wstring& src_long, const std::wstring& dst_long) {
#ifdef STARCOPY_XP
    (void)src_long; (void)dst_long;
    return 0;
#else
    WIN32_FIND_STREAM_DATA fsd{};
    HANDLE hf = FindFirstStreamW(src_long.c_str(), FindStreamInfoStandard, &fsd, 0);
    if (hf == INVALID_HANDLE_VALUE) return 0;

    uint32_t copied = 0;
    do {
        std::wstring sname(fsd.cStreamName);
        if (sname.empty() || sname == L"::$DATA") continue; // Skip primary data stream
        std::wstring src_stream = src_long + sname;
        std::wstring dst_stream = dst_long + sname;

        HANDLE hIn = CreateFileW(src_stream.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hIn == INVALID_HANDLE_VALUE) continue;

        HANDLE hOut = CreateFileW(dst_stream.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut != INVALID_HANDLE_VALUE) {
            std::vector<uint8_t> buf(256 * 1024);
            DWORD rd = 0;
            bool ok = true;
            while (ReadFile(hIn, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) && rd > 0) {
                DWORD wr = 0;
                if (!WriteFile(hOut, buf.data(), rd, &wr, nullptr) || wr != rd) { ok = false; break; }
            }
            CloseHandle(hOut);
            if (ok) ++copied;
        }
        CloseHandle(hIn);
    } while (FindNextStreamW(hf, &fsd));

    FindClose(hf);
    return copied;
#endif
}

bool copy_ntfs_sparse_file(const std::wstring& src_long, const std::wstring& dst_long,
                           uint64_t file_size, uint64_t& bytes_out, DWORD& err_out) {
    HANDLE hSrc = CreateFileW(src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hSrc == INVALID_HANDLE_VALUE) { err_out = GetLastError(); return false; }

    HANDLE hDst = CreateFileW(dst_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDst == INVALID_HANDLE_VALUE) { err_out = GetLastError(); CloseHandle(hSrc); return false; }

    DWORD tmp = 0;
    if (!DeviceIoControl(hDst, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &tmp, nullptr)) {
        CloseHandle(hDst); CloseHandle(hSrc);
        return false; // Destination FS doesn't support sparse files -> caller falls back
    }

    xp_set_file_eof(hDst, file_size);

    FILE_ALLOCATED_RANGE_BUFFER query{};
    query.FileOffset.QuadPart = 0;
    query.Length.QuadPart = static_cast<LONGLONG>(file_size);

    std::vector<FILE_ALLOCATED_RANGE_BUFFER> ranges(1024);
    std::vector<uint8_t> buf(1024 * 1024);
    bool ok = true;
    bytes_out = 0;

    while (ok && query.Length.QuadPart > 0) {
        DWORD ret_bytes = 0;
        BOOL more = !DeviceIoControl(hSrc, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query),
                                     ranges.data(), static_cast<DWORD>(ranges.size() * sizeof(FILE_ALLOCATED_RANGE_BUFFER)),
                                     &ret_bytes, nullptr);
        DWORD e = GetLastError();
        if (more && e != ERROR_MORE_DATA) { ok = false; err_out = e; break; }
        size_t count = ret_bytes / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
        if (count == 0) break;

        for (size_t i = 0; i < count && ok; ++i) {
            uint64_t off = static_cast<uint64_t>(ranges[i].FileOffset.QuadPart);
            uint64_t rem = static_cast<uint64_t>(ranges[i].Length.QuadPart);
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(off);
            SetFilePointerEx(hSrc, li, nullptr, FILE_BEGIN);
            SetFilePointerEx(hDst, li, nullptr, FILE_BEGIN);
            while (rem > 0) {
                DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, buf.size()));
                DWORD rd = 0, wr = 0;
                if (!ReadFile(hSrc, buf.data(), chunk, &rd, nullptr) || rd == 0) { ok = false; err_out = GetLastError(); break; }
                if (!WriteFile(hDst, buf.data(), rd, &wr, nullptr) || wr != rd) { ok = false; err_out = GetLastError(); break; }
                bytes_out += wr;
                rem -= rd;
            }
        }

        if (!more) break;
        LONGLONG next_off = ranges[count - 1].FileOffset.QuadPart + ranges[count - 1].Length.QuadPart;
        query.FileOffset.QuadPart = next_off;
        query.Length.QuadPart = static_cast<LONGLONG>(file_size) - next_off;
    }

    CloseHandle(hDst);
    CloseHandle(hSrc);
    if (!ok) DeleteFileW(dst_long.c_str());
    return ok;
}

bool compute_file_sha256_hex(const std::wstring& path_long, std::wstring& hex_out) {
#ifdef STARCOPY_XP
    HANDLE hf = CreateFileW(path_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    PureSha256 sha;
    std::vector<uint8_t> buf(2 * 1024 * 1024);
    DWORD rd = 0;
    while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) && rd > 0) {
        sha.update(buf.data(), rd);
    }
    CloseHandle(hf);
    hex_out = sha.final_hex();
    return true;
#else
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;

    DWORD obj_len = 0, cb = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0);
    std::vector<uint8_t> hash_obj(obj_len);
    if (BCryptCreateHash(hAlg, &hHash, hash_obj.data(), obj_len, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    HANDLE hf = CreateFileW(path_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    std::vector<uint8_t> buf(2 * 1024 * 1024);
    DWORD rd = 0;
    bool ok = true;
    while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr)) {
        if (rd == 0) break;
        if (BCryptHashData(hHash, buf.data(), rd, 0) != 0) { ok = false; break; }
    }
    CloseHandle(hf);

    uint8_t digest[32] = {};
    if (ok && BCryptFinishHash(hHash, digest, 32, 0) == 0) {
        wchar_t hex[65] = {};
        for (int i = 0; i < 32; ++i) swprintf(hex + i * 2, 3, L"%02x", digest[i]);
        hex_out = hex;
    } else {
        ok = false;
    }
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
#endif
}

bool compute_file_xxh64_hex(const std::wstring& path_long, std::wstring& hex_out) {
    HANDLE hf = CreateFileW(path_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;

    XxHash64 h;
    std::vector<uint8_t> buf(2 * 1024 * 1024);
    DWORD rd = 0;
    while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr)) {
        if (rd == 0) break;
        h.update(buf.data(), rd);
    }
    CloseHandle(hf);
    wchar_t hex[17] = {};
    swprintf(hex, 17, L"%016llx", h.digest());
    hex_out = hex;
    return true;
}

int run_hash_export(const std::vector<std::wstring>& targets, const std::wstring& algo, const std::wstring& out_file) {
    bool use_sha = (lower_copy(algo) == L"sha256");
    std::vector<std::pair<std::wstring, std::wstring>> files; // (full_long, display_rel)

    std::function<void(const std::wstring&, const std::wstring&)> collect =
        [&](const std::wstring& dir_long, const std::wstring& rel_prefix) {
            WIN32_FIND_DATAW fd{};
            HANDLE hf = xp_find_first_file(join_path(dir_long, L"*"), fd);
            if (hf == INVALID_HANDLE_VALUE) return;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring child = join_path(dir_long, fd.cFileName);
                std::wstring rel = rel_prefix.empty() ? std::wstring(fd.cFileName) : (rel_prefix + L"\\" + fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) collect(child, rel);
                } else {
                    files.push_back({child, rel});
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        };

    for (const auto& t : targets) {
        std::wstring lp = to_long_path(t);
        DWORD a = GetFileAttributesW(lp.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) continue;
        if (a & FILE_ATTRIBUTE_DIRECTORY) collect(lp, base_name(lp));
        else files.push_back({lp, base_name(lp)});
    }

    std::ofstream ofs;
    if (!out_file.empty()) {
        ofs.open(wide_to_utf8(out_file), std::ios::binary | std::ios::trunc);
        if (!ofs) { fwprintf(stderr, L"[StarCopy] Cannot write checksum file: %ls\n", out_file.c_str()); return 1; }
    }

    int errs = 0;
    for (const auto& kv : files) {
        std::wstring hex;
        bool ok = use_sha ? compute_file_sha256_hex(kv.first, hex) : compute_file_xxh64_hex(kv.first, hex);
        if (!ok) { ++errs; continue; }
        std::wstring line = hex + L" *" + kv.second + L"\n";
        if (ofs.is_open()) {
            std::string u8 = wide_to_utf8(line);
            ofs.write(u8.data(), static_cast<std::streamsize>(u8.size()));
        } else {
            wprintf(L"%ls", line.c_str());
        }
    }
    if (ofs.is_open()) {
        ofs.close();
        wprintf(L"[StarCopy] Wrote %zu %ls checksums -> %ls\n", files.size(),
                use_sha ? L"SHA-256" : L"xxHash64", out_file.c_str());
    }
    return errs == 0 ? 0 : 1;
}

int run_hash_verify_manifest(const std::wstring& manifest_file) {
    std::ifstream ifs(wide_to_utf8(manifest_file), std::ios::binary);
    if (!ifs) { fwprintf(stderr, L"[StarCopy] Cannot open manifest: %ls\n", manifest_file.c_str()); return 1; }
    std::wstring base_dir = parent_dir(to_long_path(manifest_file));

    int ok_cnt = 0, fail_cnt = 0;
    std::string raw;
    while (std::getline(ifs, raw)) {
        while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n')) raw.pop_back();
        if (raw.empty() || raw[0] == '#') continue;
        std::wstring line = utf8_to_wide(raw);
        size_t sp = line.find(L' ');
        if (sp == std::wstring::npos) continue;
        std::wstring expected = lower_copy(line.substr(0, sp));
        std::wstring rel = line.substr(sp + 1);
        while (!rel.empty() && (rel[0] == L' ' || rel[0] == L'*')) rel.erase(rel.begin());

        std::wstring target = join_path(base_dir, rel);
        std::wstring actual;
        bool ok = (expected.size() == 64) ? compute_file_sha256_hex(target, actual)
                                          : compute_file_xxh64_hex(target, actual);
        if (ok && lower_copy(actual) == expected) {
            ++ok_cnt;
        } else {
            ++fail_cnt;
            fwprintf(stderr, L"  [MISMATCH] %ls (expected %ls, got %ls)\n",
                     rel.c_str(), expected.c_str(), ok ? actual.c_str() : L"<missing>");
        }
    }
    wprintf(L"[StarCopy] Checksum verify: OK=%d  FAIL=%d\n", ok_cnt, fail_cnt);
    return fail_cnt == 0 ? 0 : 1;
}

std::vector<LockHolder> find_lock_holders(const std::wstring& path) {
    std::vector<LockHolder> out;
#ifdef STARCOPY_XP
    (void)path;
    return out;
#else
    DWORD session = 0;
    wchar_t key[CCH_RM_SESSION_KEY + 1] = {};
    if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return out;

    std::wstring clean = strip_long_prefix(path);
    LPCWSTR res_path = clean.c_str();
    if (RmRegisterResources(session, 1, &res_path, 0, nullptr, 0, nullptr) == ERROR_SUCCESS) {
        UINT needed = 0, count = 0;
        DWORD reason = 0;
        if (RmGetList(session, &needed, &count, nullptr, &reason) == ERROR_MORE_DATA && needed > 0) {
            std::vector<RM_PROCESS_INFO> procs(needed);
            count = needed;
            if (RmGetList(session, &needed, &count, procs.data(), &reason) == ERROR_SUCCESS) {
                static const std::unordered_set<std::wstring> kCritical = {
                    L"system", L"csrss.exe", L"lsass.exe", L"wininit.exe", L"services.exe",
                    L"smss.exe", L"svchost.exe", L"explorer.exe", L"dwm.exe", L"starcopy.exe"
                };
                for (UINT i = 0; i < count; ++i) {
                    LockHolder lh;
                    lh.pid = procs[i].Process.dwProcessId;
                    lh.app_name = procs[i].strAppName;
                    std::wstring low = lower_copy(lh.app_name);
                    lh.is_critical = (lh.pid <= 4) || (procs[i].ApplicationType == RmCritical) ||
                                     (kCritical.count(low) > 0);
                    out.push_back(std::move(lh));
                }
            }
        }
    }
    RmEndSession(session);
    return out;
#endif
}

bool unlock_file_holders(const std::wstring& path, int& terminated_count) {
    terminated_count = 0;
    auto holders = find_lock_holders(path);
    for (const auto& h : holders) {
        if (h.is_critical || h.pid == GetCurrentProcessId()) continue;
        HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, h.pid);
        if (hp) {
            if (TerminateProcess(hp, 1)) ++terminated_count;
            CloseHandle(hp);
        }
    }
    return terminated_count > 0;
}

bool safe_eject_volume(const std::wstring& any_path_on_volume, std::wstring& status_msg) {
    std::wstring root = volume_root_from_path(any_path_on_volume);
    if (root.size() < 2 || root[1] != L':') {
        status_msg = L"Not a removable drive letter";
        return false;
    }
    std::wstring vol_dev = L"\\\\.\\" + root.substr(0, 2);
    HANDLE hVol = CreateFileW(vol_dev.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        status_msg = L"Could not open volume (err=" + std::to_wstring(GetLastError()) + L")";
        return false;
    }

    FlushFileBuffers(hVol);
    DWORD ret = 0;
    DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
    DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);

    STORAGE_DEVICE_NUMBER sdn{};
    bool have_sdn = DeviceIoControl(hVol, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &ret, nullptr) != 0;

    PREVENT_MEDIA_REMOVAL pmr{};
    pmr.PreventMediaRemoval = FALSE;
    DeviceIoControl(hVol, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &ret, nullptr);
    BOOL ejected = DeviceIoControl(hVol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &ret, nullptr);
    CloseHandle(hVol);

    if (ejected) {
        status_msg = L"Safely ejected " + root;
        return true;
    }
    status_msg = have_sdn ? (L"Flushed & dismounted " + root + L" (ready to unplug)")
                          : (L"Flushed " + root);
    return true;
}

void execute_post_copy_action(PostCopyAction action, const std::wstring& dest_path) {
    switch (action) {
        case PostCopyAction::OpenFolder:
            if (!dest_path.empty()) {
                ShellExecuteW(nullptr, L"open", strip_long_prefix(dest_path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case PostCopyAction::SafeEject: {
            std::wstring msg;
            safe_eject_volume(dest_path, msg);
            wprintf(L"[StarCopy] Eject: %ls\n", msg.c_str());
            break;
        }
        case PostCopyAction::Sleep:
            SetSuspendState(FALSE, FALSE, FALSE);
            break;
        case PostCopyAction::Hibernate:
            SetSuspendState(TRUE, FALSE, FALSE);
            break;
        case PostCopyAction::Shutdown:
            ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/s /t 15", nullptr, SW_HIDE);
            break;
        default:
            break;
    }
}

int export_file_manager_integrations(const std::wstring& exe_path, const std::wstring& out_dir) {
    ensure_directories(to_long_path(out_dir));
    std::string exe_u8 = wide_to_utf8(exe_path);

    // 1. Directory Opus toolbar button snippet
    {
        std::ofstream f(wide_to_utf8(join_path(out_dir, L"DirectoryOpus-StarCopy.txt")));
        f << "# Directory Opus - StarCopy Button Commands\n\n"
          << "[Copy with StarCopy]\n"
          << "\"" << exe_u8 << "\" --ui --verify {allfilepath$} \"{destpath$}\"\n\n"
          << "[Move with StarCopy]\n"
          << "\"" << exe_u8 << "\" --ui --mode=move {allfilepath$} \"{destpath$}\"\n\n"
          << "[Sync Folder with StarCopy]\n"
          << "\"" << exe_u8 << "\" --ui --mode=sync \"{sourcepath$}\" \"{destpath$}\"\n";
    }
    // 2. Total Commander usercmd.ini snippet
    {
        std::ofstream f(wide_to_utf8(join_path(out_dir, L"TotalCommander-usercmd.ini")));
        f << "[em_StarCopy]\n"
          << "cmd=" << exe_u8 << "\n"
          << "param=--ui %P%S \"%T\"\n"
          << "menu=Copy with StarCopy\n\n"
          << "[em_StarMove]\n"
          << "cmd=" << exe_u8 << "\n"
          << "param=--ui --mode=move %P%S \"%T\"\n"
          << "menu=Move with StarCopy\n";
    }
    // 3. rustyfiles custom command guide
    {
        std::ofstream f(wide_to_utf8(join_path(out_dir, L"rustyfiles-StarCopy.md")));
        f << "# Using StarCopy with rustyfiles\n\n"
          << "1. **Automatic:** With `StarCopy --install-shell` active, any shell `IFileOperation` copy routes through `StarCopyShell.dll` -> `StarCopy.exe`.\n"
          << "2. **Direct CLI / Custom Action:**\n"
          << "   - Copy: `\"" << exe_u8 << "\" --ui --verify <sources...> <dest>`\n"
          << "   - Sync: `\"" << exe_u8 << "\" --ui --mode=sync <src> <dest>`\n"
          << "   - LAN Peer Push: `\"" << exe_u8 << "\" --ui <src> starcopy://<peer-ip>/C:/Inbox`\n";
    }

    wprintf(L"[StarCopy] Exported file-manager presets to %ls\n", out_dir.c_str());
    return 0;
}

bool windows_uses_light_theme() {
    DWORD val = 0;
    if (xp_reg_get_dword(HKEY_CURRENT_USER,
                         L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                         L"AppsUseLightTheme", val)) {
        return val != 0;
    }
    return false;
}

} // namespace sc
