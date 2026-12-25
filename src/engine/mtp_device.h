#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "copy_engine.h"

namespace sc {

struct MtpTarget {
    std::wstring device_spec; // Index ("0", "1"), friendly name substring, or raw WPD device ID
    std::wstring sub_path;    // Relative path inside device (e.g. "Internal shared storage/DCIM/Camera")
};

struct MtpDeviceInfo {
    uint32_t index{0};
    std::wstring device_id;
    std::wstring friendly_name;
    std::wstring manufacturer;
    std::wstring description;
    std::vector<std::wstring> storages;
};

struct DiskDeviceInfo {
    std::wstring root;         // e.g. "E:\\"
    std::wstring label;
    std::wstring fs_name;
    std::wstring media_label;
    UINT drive_type{0};
    uint64_t total_bytes{0};
    uint64_t free_bytes{0};
    bool is_removable_or_ext{false};
    bool is_network{false};
};

// Parses "mtp://<device>[/<path>]" (returns false for non-MTP paths)
bool parse_mtp_url(const std::wstring& s, MtpTarget& out);

// Enumerates local/USB/SD/external/network disks + connected MTP/WPD phones/cameras
std::vector<DiskDeviceInfo> enumerate_disk_devices();
std::vector<MtpDeviceInfo> enumerate_mtp_devices();
int print_connected_devices();

// Lists entries inside an MTP device path (e.g. mtp://0/ or mtp://0/Internal shared storage/DCIM)
int list_mtp_directory(const MtpTarget& target);

// MTP Device -> Local Disk (Pull / Offload) with optimal WPD buffer streaming, diff skip, filters & verify
CopyResult mtp_pull_to_disk(
    const MtpTarget& src_target,
    const std::wstring& local_dest,
    const CopyOptions& opts,
    LiveProgressCallback on_live_progress = nullptr,
    std::atomic<bool>* cancel_flag = nullptr,
    std::atomic<uint32_t>* live_limit_mbps = nullptr
);

// Local Disk -> MTP Device (Push) creating folders and streaming objects via WPD COM
CopyResult mtp_push_from_disk(
    const std::vector<std::wstring>& local_sources,
    const MtpTarget& dst_target,
    const CopyOptions& opts,
    LiveProgressCallback on_live_progress = nullptr,
    std::atomic<bool>* cancel_flag = nullptr,
    std::atomic<uint32_t>* live_limit_mbps = nullptr
);

} // namespace sc
