#include "sys_replace.h"
#include "trusted_installer.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace sc {

namespace {

std::wstring to_lower_w(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool is_forbidden_target(const std::wstring& t) {
    std::wstring l = to_lower_w(t);
    return l.find(L"kernel32") != std::wstring::npos ||
           l.find(L"kernelbase") != std::wstring::npos ||
           l.find(L"ntdll") != std::wstring::npos;
}

struct TargetSpec {
    std::wstring canonical;     // e.g. "robocopy.exe", "windows.storage.dll"
    std::wstring orig_name;     // e.g. "robocopy.starcopy.orig.exe", "windows.storage.orig.dll"
    std::wstring intercept_sym; // e.g. "DllGetClassObject" or "SHFileOperationW"
    bool is_dll{false};
};

bool resolve_target_spec(const std::wstring& target, TargetSpec& out) {
    std::wstring l = to_lower_w(target);
    if (l == L"robocopy" || l == L"robocopy.exe") {
        out = {L"robocopy.exe", L"robocopy.starcopy.orig.exe", L"", false};
        return true;
    }
    if (l == L"xcopy" || l == L"xcopy.exe") {
        out = {L"xcopy.exe", L"xcopy.starcopy.orig.exe", L"", false};
        return true;
    }
    if (l == L"windows.storage" || l == L"windows.storage.dll") {
        out = {L"windows.storage.dll", L"windows.storage.orig.dll", L"DllGetClassObject", true};
        return true;
    }
    if (l == L"shell32" || l == L"shell32.dll") {
        out = {L"shell32.dll", L"shell32.orig.dll", L"SHFileOperationW", true};
        return true;
    }
    return false;
}

std::wstring resolve_base_dir(const std::wstring& test_root) {
    if (!test_root.empty()) return test_root;
    wchar_t sysdir[MAX_PATH] = {};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    return std::wstring(sysdir);
}

bool read_file_bytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(to_long_path(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0 || li.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(li.QuadPart));
    DWORD got = 0;
    size_t total = 0;
    while (total < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 16u * 1024 * 1024));
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

bool rva_to_file_offset(uint32_t rva, const IMAGE_SECTION_HEADER* secs, uint16_t num_secs, size_t file_sz, size_t& out_off) {
    for (uint16_t i = 0; i < num_secs; ++i) {
        uint32_t va = secs[i].VirtualAddress;
        uint32_t sz = std::max(secs[i].Misc.VirtualSize, secs[i].SizeOfRawData);
        if (rva >= va && rva < va + sz) {
            size_t off = static_cast<size_t>(secs[i].PointerToRawData) + (rva - va);
            if (off < file_sz) {
                out_off = off;
                return true;
            }
        }
    }
    return false;
}

bool write_text_file(const std::wstring& path, const std::string& utf8) {
    HANDLE h = CreateFileW(to_long_path(path).c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == utf8.size();
}

std::string narrow_ascii(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w) s.push_back((c < 128) ? static_cast<char>(c) : '?');
    return s;
}

} // namespace

CodeIntegrityStatus query_code_integrity_status() {
    CodeIntegrityStatus st{};
    struct SystemCiInfo {
        ULONG Length;
        ULONG CodeIntegrityOptions;
    };
    using FnNtQuerySysInfo = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
    auto fn = hNt ? reinterpret_cast<FnNtQuerySysInfo>(
                        reinterpret_cast<void*>(GetProcAddress(hNt, "NtQuerySystemInformation")))
                  : nullptr;
    if (!fn) return st;

    SystemCiInfo ci{};
    ci.Length = sizeof(ci);
    ULONG ret_len = 0;
    constexpr ULONG kSystemCodeIntegrityInformation = 103;
    if (fn(kSystemCodeIntegrityInformation, &ci, sizeof(ci), &ret_len) == 0) {
        st.queried = true;
        st.raw_options = ci.CodeIntegrityOptions;
        st.ci_enabled   = (ci.CodeIntegrityOptions & 0x00000001u) != 0; // CODEINTEGRITY_OPTION_ENABLED
        st.test_signing = (ci.CodeIntegrityOptions & 0x00000002u) != 0; // CODEINTEGRITY_OPTION_TESTSIGN
        st.hvci_umci    = (ci.CodeIntegrityOptions & 0x00000400u) != 0; // CODEINTEGRITY_OPTION_HVCI_KMCI_ENABLED
    }
    return st;
}

bool inspect_pe_exports(const std::wstring& dll_path, std::vector<PeExportEntry>& out_exports,
                        bool& out_is_pe64, std::wstring& err_msg) {
    out_exports.clear();
    out_is_pe64 = false;

    std::vector<uint8_t> buf;
    if (!read_file_bytes(dll_path, buf)) {
        err_msg = L"Cannot read PE file: " + dll_path;
        return false;
    }
    if (buf.size() < sizeof(IMAGE_DOS_HEADER)) { err_msg = L"File too small for DOS header"; return false; }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(buf.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { err_msg = L"Invalid MZ signature"; return false; }

    size_t nt_off = static_cast<size_t>(dos->e_lfanew);
    if (nt_off + sizeof(uint32_t) + sizeof(IMAGE_FILE_HEADER) + sizeof(uint16_t) > buf.size()) {
        err_msg = L"Truncated NT header";
        return false;
    }
    uint32_t sig = 0;
    std::memcpy(&sig, buf.data() + nt_off, sizeof(sig));
    if (sig != IMAGE_NT_SIGNATURE) { err_msg = L"Invalid PE signature"; return false; }

    const auto* fh = reinterpret_cast<const IMAGE_FILE_HEADER*>(buf.data() + nt_off + 4);
    size_t opt_off = nt_off + 4 + sizeof(IMAGE_FILE_HEADER);
    uint16_t opt_magic = 0;
    std::memcpy(&opt_magic, buf.data() + opt_off, sizeof(opt_magic));

    uint32_t exp_rva = 0, exp_sz = 0;
    if (opt_magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        out_is_pe64 = true;
        if (opt_off + sizeof(IMAGE_OPTIONAL_HEADER64) > buf.size()) { err_msg = L"Truncated PE64 optional header"; return false; }
        const auto* oh = reinterpret_cast<const IMAGE_OPTIONAL_HEADER64*>(buf.data() + opt_off);
        exp_rva = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
        exp_sz  = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
    } else if (opt_magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        out_is_pe64 = false;
        if (opt_off + sizeof(IMAGE_OPTIONAL_HEADER32) > buf.size()) { err_msg = L"Truncated PE32 optional header"; return false; }
        const auto* oh = reinterpret_cast<const IMAGE_OPTIONAL_HEADER32*>(buf.data() + opt_off);
        exp_rva = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
        exp_sz  = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
    } else {
        err_msg = L"Unknown PE optional header magic";
        return false;
    }

    size_t sec_off = opt_off + fh->SizeOfOptionalHeader;
    if (sec_off + fh->NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > buf.size()) {
        err_msg = L"Truncated section table";
        return false;
    }
    const auto* secs = reinterpret_cast<const IMAGE_SECTION_HEADER*>(buf.data() + sec_off);

    if (exp_rva == 0 || exp_sz == 0) return true; // Valid PE with 0 exports (e.g. EXE)

    size_t exp_file_off = 0;
    if (!rva_to_file_offset(exp_rva, secs, fh->NumberOfSections, buf.size(), exp_file_off) ||
        exp_file_off + sizeof(IMAGE_EXPORT_DIRECTORY) > buf.size()) {
        err_msg = L"Cannot map Export Directory RVA";
        return false;
    }
    const auto* ed = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(buf.data() + exp_file_off);

    size_t funcs_off = 0, names_off = 0, ords_off = 0;
    if (!rva_to_file_offset(ed->AddressOfFunctions, secs, fh->NumberOfSections, buf.size(), funcs_off)) {
        err_msg = L"Cannot map AddressOfFunctions";
        return false;
    }
    bool has_names = (ed->NumberOfNames > 0) &&
                     rva_to_file_offset(ed->AddressOfNames, secs, fh->NumberOfSections, buf.size(), names_off) &&
                     rva_to_file_offset(ed->AddressOfNameOrdinals, secs, fh->NumberOfSections, buf.size(), ords_off);

    std::vector<std::string> idx_to_name(ed->NumberOfFunctions);
    if (has_names) {
        const auto* name_rvas = reinterpret_cast<const uint32_t*>(buf.data() + names_off);
        const auto* name_ords = reinterpret_cast<const uint16_t*>(buf.data() + ords_off);
        for (uint32_t i = 0; i < ed->NumberOfNames; ++i) {
            if (names_off + (i + 1) * 4 > buf.size() || ords_off + (i + 1) * 2 > buf.size()) break;
            uint16_t fidx = name_ords[i];
            if (fidx >= ed->NumberOfFunctions) continue;
            size_t s_off = 0;
            if (rva_to_file_offset(name_rvas[i], secs, fh->NumberOfSections, buf.size(), s_off)) {
                size_t max_len = std::min<size_t>(256, buf.size() - s_off);
                const char* cstr = reinterpret_cast<const char*>(buf.data() + s_off);
                size_t len = strnlen(cstr, max_len);
                idx_to_name[fidx].assign(cstr, len);
            }
        }
    }

    const auto* func_rvas = reinterpret_cast<const uint32_t*>(buf.data() + funcs_off);
    out_exports.reserve(ed->NumberOfFunctions);
    for (uint32_t i = 0; i < ed->NumberOfFunctions; ++i) {
        if (funcs_off + (i + 1) * 4 > buf.size()) break;
        uint32_t frva = func_rvas[i];
        if (frva == 0) continue; // Unused ordinal slot
        PeExportEntry e;
        e.ordinal = static_cast<uint16_t>(ed->Base + i);
        e.name = idx_to_name[i];
        e.is_forwarded = (frva >= exp_rva && frva < exp_rva + exp_sz);
        out_exports.push_back(std::move(e));
    }
    return true;
}

int inspect_system_binary(const std::wstring& target, const std::wstring& test_root) {
    if (is_forbidden_target(target)) {
        fwprintf(stderr, L"[StarCopy] REFUSED: %ls is a boot-critical KnownDll (kernel32/kernelbase/ntdll must never be replaced).\n", target.c_str());
        return 2;
    }
    TargetSpec spec;
    if (!resolve_target_spec(target, spec)) {
        fwprintf(stderr, L"[StarCopy] Unsupported target '%ls'. Supported: robocopy, xcopy, windows.storage, shell32\n", target.c_str());
        return 2;
    }

    std::wstring base = resolve_base_dir(test_root);
    std::wstring full = base + L"\\" + spec.canonical;
    auto ci = query_code_integrity_status();

    wprintf(L"[StarCopy Direct Binary Inspector]\n");
    wprintf(L"  Target         : %ls (%ls)\n", full.c_str(), spec.is_dll ? L"System DLL" : L"Standalone CLI EXE");
    wprintf(L"  Backup Name    : %ls\n", spec.orig_name.c_str());
    wprintf(L"  Code Integrity : queried=%ls  CI=%ls  TestSigning=%ls  HVCI=%ls (0x%08x)\n",
            ci.queried ? L"yes" : L"no (XP/legacy)",
            ci.ci_enabled ? L"ON" : L"OFF",
            ci.test_signing ? L"ON" : L"OFF",
            ci.hvci_umci ? L"ON" : L"OFF",
            ci.raw_options);

    if (spec.is_dll) {
        std::vector<PeExportEntry> exps;
        bool is64 = false;
        std::wstring err;
        if (!inspect_pe_exports(full, exps, is64, err)) {
            fwprintf(stderr, L"  Export Audit   : FAILED (%ls)\n", err.c_str());
            return 1;
        }
        size_t named = 0, ord_only = 0, fwd = 0;
        bool has_intercept = false;
        std::string want = narrow_ascii(spec.intercept_sym);
        for (const auto& e : exps) {
            if (!e.name.empty()) {
                ++named;
                if (e.name == want) has_intercept = true;
            } else {
                ++ord_only;
            }
            if (e.is_forwarded) ++fwd;
        }
        wprintf(L"  PE Format      : %ls\n", is64 ? L"PE32+ (x64)" : L"PE32 (x86)");
        wprintf(L"  Export Table   : %zu total (%zu named, %zu ordinal-only, %zu forwarded)\n",
                exps.size(), named, ord_only, fwd);
        wprintf(L"  Intercept Sym  : %ls (%ls)\n", spec.intercept_sym.c_str(), has_intercept ? L"FOUND" : L"not present");
        if (ci.ci_enabled && !ci.test_signing) {
            wprintf(L"  Safety Gate    : WARNING - Code Integrity is active; unsigned DLL swap is blocked unless --force is used on an offline/test-signed rig.\n");
        } else {
            wprintf(L"  Safety Gate    : CLEAR (build-exact forwarder proxy can be generated with --generate-proxy-def)\n");
        }
    } else {
        bool exists = (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES);
        wprintf(L"  Status         : %ls (safe for standalone EXE replacement or zero-edit --install-cli-shims)\n",
                exists ? L"EXISTS" : L"NOT FOUND");
    }
    return 0;
}

int generate_system_proxy_def(const std::wstring& target, const std::wstring& out_dir, const std::wstring& test_root) {
    if (is_forbidden_target(target)) {
        fwprintf(stderr, L"[StarCopy] REFUSED: boot-critical KnownDll %ls cannot be proxied.\n", target.c_str());
        return 2;
    }
    TargetSpec spec;
    if (!resolve_target_spec(target, spec) || !spec.is_dll) {
        fwprintf(stderr, L"[StarCopy] --generate-proxy-def requires a DLL target: windows.storage or shell32\n");
        return 2;
    }

    std::wstring base = resolve_base_dir(test_root);
    std::wstring full = base + L"\\" + spec.canonical;
    std::vector<PeExportEntry> exps;
    bool is64 = false;
    std::wstring err;
    if (!inspect_pe_exports(full, exps, is64, err)) {
        fwprintf(stderr, L"[StarCopy] PE export parse failed: %ls\n", err.c_str());
        return 1;
    }

    CreateDirectoryW(out_dir.c_str(), nullptr);

    // Strip ".dll" from orig_name for PE forwarder module prefix (e.g. "windows.storage.orig")
    std::string orig_mod = narrow_ascii(spec.orig_name);
    if (orig_mod.size() > 4 && orig_mod.substr(orig_mod.size() - 4) == ".dll") {
        orig_mod.resize(orig_mod.size() - 4);
    }
    std::string intercept = narrow_ascii(spec.intercept_sym);

    std::string def;
    def += "; Auto-generated by StarCopy v0.5.0 for exact host build exports\n";
    def += "; Host DLL : " + narrow_ascii(full) + (is64 ? " (PE32+ x64)\n" : " (PE32 x86)\n");
    def += "; Forwarder: " + orig_mod + ".dll (" + std::to_string(exps.size()) + " exports preserved 1:1)\n";
    def += "LIBRARY \"" + narrow_ascii(spec.canonical) + "\"\n";
    def += "EXPORTS\n";

    char line[512];
    for (const auto& e : exps) {
        if (!e.name.empty()) {
            if (e.name == intercept) {
                snprintf(line, sizeof(line), "  %s = StarProxy_%s @%u\n", e.name.c_str(), e.name.c_str(), e.ordinal);
            } else {
                snprintf(line, sizeof(line), "  %s = %s.%s @%u\n", e.name.c_str(), orig_mod.c_str(), e.name.c_str(), e.ordinal);
            }
        } else {
            snprintf(line, sizeof(line), "  __sc_ord_%u = %s.#%u @%u NONAME\n", e.ordinal, orig_mod.c_str(), e.ordinal, e.ordinal);
        }
        def += line;
    }

    std::wstring def_path = out_dir + L"\\" + spec.canonical + L".proxy.def";
    if (!write_text_file(def_path, def)) {
        fwprintf(stderr, L"[StarCopy] Failed writing %ls\n", def_path.c_str());
        return 1;
    }

    // Generate companion C++ proxy stub matching this DLL
    std::string stub;
    stub += "// Auto-generated StarCopy Build-Exact System Proxy Stub (" + narrow_ascii(spec.canonical) + ")\n";
    stub += "#include <windows.h>\n#include <shellapi.h>\n\n";
    stub += "static HMODULE load_orig() {\n";
    stub += "    static HMODULE h = LoadLibraryW(L\"" + narrow_ascii(spec.orig_name) + "\");\n";
    stub += "    return h;\n}\n\n";
    if (intercept == "DllGetClassObject") {
        stub += "extern \"C\" HRESULT WINAPI StarProxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {\n";
        stub += "    // Intercept CLSID_FileOperation -> StarCopyShell.dll; forward all other CLSIDs to original DLL\n";
        stub += "    static HMODULE hStar = LoadLibraryW(L\"StarCopyShell.dll\");\n";
        stub += "    static const CLSID kFop = {0x3ad05575,0x8857,0x4850,{0x92,0x77,0x11,0xb8,0x5b,0xdb,0x8e,0x09}};\n";
        stub += "    if (hStar && IsEqualCLSID(rclsid, kFop)) {\n";
        stub += "        auto fn = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID,REFIID,void**)>(GetProcAddress(hStar, \"DllGetClassObject\"));\n";
        stub += "        if (fn) return fn(rclsid, riid, ppv);\n";
        stub += "    }\n";
        stub += "    HMODULE ho = load_orig();\n";
        stub += "    auto orig_fn = ho ? reinterpret_cast<HRESULT(WINAPI*)(REFCLSID,REFIID,void**)>(GetProcAddress(ho, \"DllGetClassObject\")) : nullptr;\n";
        stub += "    return orig_fn ? orig_fn(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;\n";
        stub += "}\n";
    } else {
        stub += "extern \"C\" int WINAPI StarProxy_SHFileOperationW(LPSHFILEOPSTRUCTW lpFileOp) {\n";
        stub += "    static HMODULE hHook = LoadLibraryW(L\"StarCopyXpHook.dll\");\n";
        stub += "    if (hHook) {\n";
        stub += "        auto fn = reinterpret_cast<int(WINAPI*)(LPSHFILEOPSTRUCTW)>(GetProcAddress(hHook, \"StarCopy_SHFileOperationW\"));\n";
        stub += "        if (fn) return fn(lpFileOp);\n";
        stub += "    }\n";
        stub += "    HMODULE ho = load_orig();\n";
        stub += "    auto orig_fn = ho ? reinterpret_cast<int(WINAPI*)(LPSHFILEOPSTRUCTW)>(GetProcAddress(ho, \"SHFileOperationW\")) : nullptr;\n";
        stub += "    return orig_fn ? orig_fn(lpFileOp) : ERROR_FILE_NOT_FOUND;\n";
        stub += "}\n";
    }

    std::wstring stub_path = out_dir + L"\\" + spec.canonical + L".proxy.cpp";
    write_text_file(stub_path, stub);

    wprintf(L"[StarCopy] Generated build-exact proxy definition (%zu exports preserved):\n", exps.size());
    wprintf(L"  DEF  : %ls\n", def_path.c_str());
    wprintf(L"  Stub : %ls\n", stub_path.c_str());
    return 0;
}

int replace_system_binary(const std::wstring& target, const std::wstring& starcopy_exe,
                          const std::wstring& proxy_dll_path, const std::wstring& test_root,
                          bool dry_run, bool force) {
    if (is_forbidden_target(target)) {
        fwprintf(stderr, L"[StarCopy] REFUSED: %ls is boot-critical (KnownDll) and must never be replaced.\n", target.c_str());
        return 2;
    }
    TargetSpec spec;
    if (!resolve_target_spec(target, spec)) {
        fwprintf(stderr, L"[StarCopy] Unsupported target '%ls'. Supported: robocopy, xcopy, windows.storage, shell32\n", target.c_str());
        return 2;
    }

    bool is_live_sys = test_root.empty();
    std::wstring base = resolve_base_dir(test_root);
    std::wstring dst_path  = base + L"\\" + spec.canonical;
    std::wstring orig_path = base + L"\\" + spec.orig_name;
    std::wstring src_replacement = spec.is_dll ? proxy_dll_path : starcopy_exe;

    if (GetFileAttributesW(dst_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"[StarCopy] Target file not found: %ls\n", dst_path.c_str());
        return 1;
    }
    if (src_replacement.empty() || GetFileAttributesW(src_replacement.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"[StarCopy] Replacement binary missing (%ls). For DLLs pass --proxy-dll=<path>.\n", src_replacement.c_str());
        return 1;
    }

    // Safety Gate 1: Code Integrity / HVCI check for live System32 DLL replacement
    if (spec.is_dll && is_live_sys) {
        auto ci = query_code_integrity_status();
        if (ci.queried && (ci.hvci_umci || (ci.ci_enabled && !ci.test_signing)) && !force) {
            fwprintf(stderr, L"[StarCopy] SAFETY ABORT: Windows Code Integrity / HVCI is enforced (0x%08x).\n"
                             L"  Replacing %ls on a Code-Integrity-enforced Windows 10/11 system with an unsigned DLL will break Explorer/WinUI!\n"
                             L"  Use StarCopy's zero-edit COM drop-in (--install-shell) or in-memory hook instead,\n"
                             L"  or pass --force only on an offline/test-signed lab machine.\n",
                     ci.raw_options, spec.canonical.c_str());
            return 3;
        }
    }

    // Safety Gate 2: Require elevated Admin on live System32
    if (is_live_sys && !is_process_elevated() && !dry_run) {
        fwprintf(stderr, L"[StarCopy] Live System32 replacement requires an elevated Administrator shell.\n");
        return 5;
    }

    // Safety Gate 3: Generate WinRE / Safe Mode recovery script BEFORE modifying anything
    std::wstring rollback_cmd = base + L"\\restore-" + spec.canonical + L".cmd";
    std::string cmd_txt =
        "@echo off\r\n"
        "REM StarCopy WinRE / Safe Mode Emergency Rollback Script\r\n"
        "echo Restoring " + narrow_ascii(spec.canonical) + " from " + narrow_ascii(spec.orig_name) + "...\r\n"
        "takeown /F \"" + narrow_ascii(dst_path) + "\" >nul 2>&1\r\n"
        "icacls \"" + narrow_ascii(dst_path) + "\" /grant Administrators:F >nul 2>&1\r\n"
        "if exist \"" + narrow_ascii(orig_path) + "\" (\r\n"
        "  move /Y \"" + narrow_ascii(dst_path) + "\" \"" + narrow_ascii(dst_path) + ".starcopy.removed\" >nul 2>&1\r\n"
        "  move /Y \"" + narrow_ascii(orig_path) + "\" \"" + narrow_ascii(dst_path) + "\"\r\n"
        "  echo Restored OK.\r\n"
        ") else (\r\n"
        "  echo Backup file not found: " + narrow_ascii(orig_path) + "\r\n"
        ")\r\n";

    if (dry_run) {
        wprintf(L"[StarCopy DRY-RUN] Would replace %ls\n  Backup   : %ls\n  Source   : %ls\n  Rollback : %ls\n",
                dst_path.c_str(), orig_path.c_str(), src_replacement.c_str(), rollback_cmd.c_str());
        return 0;
    }

    if (!write_text_file(rollback_cmd, cmd_txt)) {
        fwprintf(stderr, L"[StarCopy] Failed to write rollback script %ls - aborting swap.\n", rollback_cmd.c_str());
        return 1;
    }

    TrustedInstallerContext ti;
    std::wstring ti_status;
    if (is_live_sys) {
        ti.acquire(ti_status);
        take_ownership_and_grant_admin(to_long_path(dst_path));
    }
    TrustedInstallerContext::ThreadGuard guard(is_live_sys ? &ti : nullptr);

    // Atomic backup: only move original -> orig_path if backup does not already exist (never clobber stock backup!)
    if (GetFileAttributesW(orig_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (!MoveFileExW(dst_path.c_str(), orig_path.c_str(), MOVEFILE_WRITE_THROUGH)) {
            fwprintf(stderr, L"[StarCopy] Failed to move %ls -> %ls (err=%lu)\n", dst_path.c_str(), orig_path.c_str(), GetLastError());
            return 1;
        }
    } else {
        DeleteFileW(dst_path.c_str());
    }

    if (!CopyFileW(src_replacement.c_str(), dst_path.c_str(), FALSE)) {
        DWORD err = GetLastError();
        // Roll back immediately on failure!
        MoveFileExW(orig_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        fwprintf(stderr, L"[StarCopy] Failed copying replacement to %ls (err=%lu) - rolled back.\n", dst_path.c_str(), err);
        return 1;
    }

    wprintf(L"[StarCopy] Replaced %ls successfully!\n", dst_path.c_str());
    wprintf(L"  Original backup : %ls\n", orig_path.c_str());
    wprintf(L"  Rollback script : %ls\n", rollback_cmd.c_str());
    if (!ti_status.empty()) wprintf(L"  Privilege       : %ls\n", ti_status.c_str());
    return 0;
}

int restore_system_binary(const std::wstring& target, const std::wstring& test_root) {
    TargetSpec spec;
    if (!resolve_target_spec(target, spec)) {
        fwprintf(stderr, L"[StarCopy] Unsupported target '%ls'.\n", target.c_str());
        return 2;
    }
    bool is_live_sys = test_root.empty();
    std::wstring base = resolve_base_dir(test_root);
    std::wstring dst_path  = base + L"\\" + spec.canonical;
    std::wstring orig_path = base + L"\\" + spec.orig_name;

    if (GetFileAttributesW(orig_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"[StarCopy] Backup not found: %ls (already stock?)\n", orig_path.c_str());
        return 1;
    }

    TrustedInstallerContext ti;
    std::wstring ti_status;
    if (is_live_sys) {
        ti.acquire(ti_status);
        take_ownership_and_grant_admin(to_long_path(dst_path));
    }
    TrustedInstallerContext::ThreadGuard guard(is_live_sys ? &ti : nullptr);

    std::wstring trash = dst_path + L".starcopy.old";
    DeleteFileW(trash.c_str());
    MoveFileExW(dst_path.c_str(), trash.c_str(), MOVEFILE_REPLACE_EXISTING);

    if (!MoveFileExW(orig_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        // Restore swapped file if rename failed
        MoveFileExW(trash.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        fwprintf(stderr, L"[StarCopy] Failed to restore %ls (err=%lu)\n", dst_path.c_str(), GetLastError());
        return 1;
    }
    DeleteFileW(trash.c_str());
    DeleteFileW((base + L"\\restore-" + spec.canonical + L".cmd").c_str());
    wprintf(L"[StarCopy] Restored original %ls cleanly.\n", dst_path.c_str());
    return 0;
}

} // namespace sc
