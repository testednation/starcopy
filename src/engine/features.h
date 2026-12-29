#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace sc {

enum class PostCopyAction : uint32_t {
    None = 0,
    OpenFolder = 1,
    SafeEject = 2,
    Sleep = 3,
    Hibernate = 4,
    Shutdown = 5,
};

enum class ConflictPolicy : uint32_t {
    Overwrite = 0,  // Default: follow CopyMode
    Skip = 1,       // Skip existing files
    Newer = 2,      // Overwrite only if source is newer
    Rename = 3,     // TeraCopy-style Keep Both: "file (2).ext", "file (3).ext"
};

// --- TeraCopy-style Auto-Rename on Collision ---
std::wstring resolve_unique_rename_path(const std::wstring& dst_long);

// --- Glob filtering ("*.iso;*.wim", "node_modules;.git;*.tmp") ---
std::vector<std::wstring> split_patterns(const std::wstring& spec);
bool glob_match_ci(const std::wstring& pattern, const std::wstring& text);
bool matches_filters(const std::wstring& rel_or_name,
                     const std::vector<std::wstring>& includes,
                     const std::vector<std::wstring>& excludes);

// --- Saved Named Presets (%LOCALAPPDATA%\StarCopy\presets.ini) ---
struct PresetConfig {
    std::wstring mode{L"force"};
    std::wstring include_spec;
    std::wstring exclude_spec;
    bool verify{false};
    bool resume{false};
    bool acl{false};
    bool altstream{false};
    bool sparse{false};
    bool hardlinks{false};
    uint32_t limit_mbps{0};
    std::wstring after{L"none"};
    std::wstring conflict{L"overwrite"};
    std::wstring theme;
};
std::wstring presets_ini_path();
bool save_preset(const std::wstring& name, const PresetConfig& p);
bool load_preset(const std::wstring& name, PresetConfig& out);
std::vector<std::wstring> list_presets();

// --- Transfer History & Report Logging (%LOCALAPPDATA%\StarCopy\history.log) ---
struct TransferHistoryEntry {
    std::wstring mode;
    std::wstring source;
    std::wstring destination;
    uint64_t files_copied{0};
    uint64_t files_skipped{0};
    uint64_t bytes_copied{0};
    uint64_t elapsed_ms{0};
    uint64_t errors{0};
    uint64_t verified_ok{0};
    uint64_t verified_fail{0};
};
std::wstring history_log_path();
bool append_transfer_history(const TransferHistoryEntry& entry, const std::wstring& extra_log_path = L"");
int print_transfer_history(size_t max_entries = 20);

// --- Full NTFS Fidelity Helpers ---
bool copy_ntfs_acl(const std::wstring& src_long, const std::wstring& dst_long);
uint32_t copy_ntfs_alt_streams(const std::wstring& src_long, const std::wstring& dst_long);
bool copy_ntfs_sparse_file(const std::wstring& src_long, const std::wstring& dst_long,
                           uint64_t file_size, uint64_t& bytes_out, DWORD& err_out);

// --- Checksum Export & Manifest Verification (xxHash64 + CNG SHA-256) ---
bool compute_file_sha256_hex(const std::wstring& path_long, std::wstring& hex_out);
bool compute_file_xxh64_hex(const std::wstring& path_long, std::wstring& hex_out);
int run_hash_export(const std::vector<std::wstring>& targets, const std::wstring& algo, const std::wstring& out_file);
int run_hash_verify_manifest(const std::wstring& manifest_file);

// --- Restart Manager Lock Holder Detection & Force-Unlock ---
struct LockHolder {
    DWORD pid{0};
    std::wstring app_name;
    bool is_critical{false};
};
std::vector<LockHolder> find_lock_holders(const std::wstring& path);
bool unlock_file_holders(const std::wstring& path, int& terminated_count);

// --- Safe USB Eject & Post-Copy System Power Actions ---
bool safe_eject_volume(const std::wstring& any_path_on_volume, std::wstring& status_msg);
void execute_post_copy_action(PostCopyAction action, const std::wstring& dest_path);

// --- External File Manager Integration Exporter (rustyfiles / Directory Opus / Total Commander) ---
int export_file_manager_integrations(const std::wstring& exe_path, const std::wstring& out_dir);

// --- Windows Theme Detection (true = Light, false = Dark) ---
bool windows_uses_light_theme();

} // namespace sc
