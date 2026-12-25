#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <string>

namespace sc {

enum class MediaKind {
    Unknown,
    NVMe,
    SataSsd,
    UsbSsd,
    Hdd,
    NetworkSmb,
};

struct VolumeTopology {
    std::wstring volume_root;      // e.g. "C:\" or "\\server\share\"
    std::wstring fs_name;          // e.g. "NTFS", "ReFS", "exFAT"
    DWORD fs_flags{0};
    bool is_network{false};
    bool has_disk_number{false};
    DWORD disk_number{0xFFFFFFFF};
    bool is_ssd{true};
    DWORD bus_type{0};             // STORAGE_BUS_TYPE
    DWORD logical_sector{512};
    DWORD physical_sector{4096};
    DWORD cluster_bytes{4096};
    uint64_t total_bytes{0};
    uint64_t free_bytes{0};
    bool supports_block_clone{false};
    MediaKind media{MediaKind::Unknown};

    double free_percent() const {
        if (total_bytes == 0) return 100.0;
        return (static_cast<double>(free_bytes) * 100.0) / static_cast<double>(total_bytes);
    }

    std::wstring media_label() const {
        switch (media) {
            case MediaKind::NVMe:       return L"NVMe SSD";
            case MediaKind::SataSsd:    return L"SATA SSD";
            case MediaKind::UsbSsd:     return L"USB Storage";
            case MediaKind::Hdd:        return L"HDD";
            case MediaKind::NetworkSmb: return L"Network/SMB";
            default:                    return L"Disk";
        }
    }
};

VolumeTopology probe_volume_topology(const std::wstring& any_path);
bool same_physical_disk(const VolumeTopology& a, const VolumeTopology& b);
bool same_volume(const VolumeTopology& a, const VolumeTopology& b);
std::wstring diagnose_bottleneck_hint(const VolumeTopology& src, const VolumeTopology& dst, double observed_mbps = -1.0);

} // namespace sc
