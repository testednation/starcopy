#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "../common/protocol.h"
#include "features.h"
#include "topology.h"

namespace sc {

struct CopyOptions {
    CopyMode mode{CopyMode::Force};
    ConflictPolicy conflict{ConflictPolicy::Overwrite};
    bool verify{false};
    bool resume{false};
    bool use_unbuffered{true};
    bool use_ioring{true};
    bool use_zerocopy{true};
    bool preserve_acl{false};
    bool preserve_altstream{false};
    bool preserve_sparse{false};
    bool preserve_hardlinks{false};
    bool trusted_installer{false};
    bool silent{false};
    uint32_t buffer_mb{64};
    uint32_t threads{0};
    uint32_t limit_mbps{0}; // 0 = unlimited
    uint64_t large_file_threshold{2 * 1024 * 1024};
    std::vector<std::wstring> include_patterns;
    std::vector<std::wstring> exclude_patterns;
    PostCopyAction after_action{PostCopyAction::None};
};

struct CopyStats {
    std::atomic<uint64_t> files_discovered{0};
    std::atomic<uint64_t> bytes_discovered{0};
    std::atomic<uint64_t> files_copied{0};
    std::atomic<uint64_t> files_skipped{0};
    std::atomic<uint64_t> dirs_created{0};
    std::atomic<uint64_t> bytes_copied{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> verified_ok{0};
    std::atomic<uint64_t> verified_fail{0};
    std::atomic<uint64_t> count_zerocopy{0};
    std::atomic<uint64_t> count_unbuffered{0};
    std::atomic<uint64_t> count_ioring{0};
    std::atomic<uint64_t> count_buffered{0};
    std::atomic<uint64_t> count_resumed{0};
    std::atomic<uint64_t> count_hardlinks{0};
    std::atomic<uint64_t> count_sparse{0};
    std::atomic<uint32_t> active_pipeline{0};
};

struct CopyErrorItem {
    std::wstring path;
    std::wstring dst_path;
    DWORD win32_error{0};
    std::wstring message;
};

struct CopyResult {
    HRESULT hr{S_OK};
    uint64_t files_copied{0};
    uint64_t files_skipped{0};
    uint64_t dirs_created{0};
    uint64_t bytes_copied{0};
    uint64_t errors{0};
    uint64_t verified_ok{0};
    uint64_t verified_fail{0};
    uint64_t count_zerocopy{0};
    uint64_t count_unbuffered{0};
    uint64_t count_ioring{0};
    uint64_t count_buffered{0};
    uint64_t count_resumed{0};
    uint64_t count_hardlinks{0};
    uint64_t count_sparse{0};
    uint64_t elapsed_ms{0};
    VolumeTopology src_topo;
    VolumeTopology dst_topo;
    std::wstring bottleneck_hint;
    std::wstring elevation_status;
    std::vector<CopyErrorItem> error_list;
};

struct LiveProgress {
    ProgressPayload wire{};
    std::wstring current_file;
    std::wstring bottleneck_hint;
    uint64_t elapsed_ms{0};
    uint64_t file_bytes_done{0};
    uint64_t file_bytes_total{0};
    bool queued_waiting{false};
};

using ProgressCallback = std::function<void(const ProgressPayload&)>;
using LiveProgressCallback = std::function<void(const LiveProgress&)>;

class CopyEngine {
public:
    CopyResult execute(
        const std::vector<std::wstring>& sources,
        const std::wstring& destination,
        const std::vector<std::wstring>& dest_names,
        const CopyOptions& opts,
        ProgressCallback on_progress = nullptr,
        std::atomic<bool>* cancel_flag = nullptr,
        std::atomic<bool>* pause_flag = nullptr,
        LiveProgressCallback on_live_progress = nullptr,
        std::atomic<uint32_t>* live_limit_mbps = nullptr,
        std::atomic<bool>* run_now_flag = nullptr
    );
};

} // namespace sc
