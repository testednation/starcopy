#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sc {

struct PeExportEntry {
    uint16_t ordinal{0};
    std::string name; // Empty if exported by ordinal only
    bool is_forwarded{false};
};

struct CodeIntegrityStatus {
    bool queried{false};
    bool ci_enabled{false};
    bool test_signing{false};
    bool hvci_umci{false};
    uint32_t raw_options{0};
};

// Queries NtQuerySystemInformation(SystemCodeIntegrityInformation = 103) dynamically (XP-safe).
CodeIntegrityStatus query_code_integrity_status();

// Parses PE32 or PE32+ Export Directory directly from disk (supports x86 XP DLLs & x64 Win11 DLLs).
bool inspect_pe_exports(const std::wstring& dll_path, std::vector<PeExportEntry>& out_exports,
                        bool& out_is_pe64, std::wstring& err_msg);

// Prints OS binary info, HVCI/Code Integrity gate status, and export table summary.
int inspect_system_binary(const std::wstring& target, const std::wstring& test_root);

// Generates a build-exact .def forwarder + C++ proxy stub + build.cmd matching the host machine's exact DLL exports.
int generate_system_proxy_def(const std::wstring& target, const std::wstring& out_dir, const std::wstring& test_root);

// Expert opt-in direct binary replacement (robocopy|xcopy|windows.storage|shell32) with:
//   - Hard refusal of kernel32/kernelbase (boot-critical KnownDlls)
//   - Code Integrity / HVCI pre-flight check (aborts DLL swap if CI enforced unless --force)
//   - Atomic .starcopy.orig backup + standalone WinRE/Safe Mode rollback script (restore-system-binary.cmd)
//   - --test-root=<dir> sandbox support for safe automated verification
int replace_system_binary(const std::wstring& target, const std::wstring& starcopy_exe,
                          const std::wstring& proxy_dll_path, const std::wstring& test_root,
                          bool dry_run, bool force);

int restore_system_binary(const std::wstring& target, const std::wstring& test_root);

} // namespace sc
