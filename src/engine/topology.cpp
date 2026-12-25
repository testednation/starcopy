#include "topology.h"
#include "../common/win_paths.h"
#include <winioctl.h>
#include <ntddstor.h>
#include <algorithm>
#include <cwctype>

namespace sc {

static std::wstring to_upper(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towupper(c));
    return s;
}

VolumeTopology probe_volume_topology(const std::wstring& any_path) {
    VolumeTopology t;
    std::wstring clean = strip_long_prefix(any_path);

    if (is_unc_path(any_path)) {
        t.is_network = true;
        t.media = MediaKind::NetworkSmb;
        // Extract \\server\share\ prefix
        if (clean.size() > 2) {
            size_t s1 = clean.find(L'\\', 2);
            if (s1 != std::wstring::npos) {
                size_t s2 = clean.find(L'\\', s1 + 1);
                t.volume_root = (s2 == std::wstring::npos) ? (clean + L"\\") : clean.substr(0, s2 + 1);
            }
        }
    } else {
        t.volume_root = volume_root_from_path(clean);
    }

    if (!t.volume_root.empty()) {
        wchar_t fs_buf[64] = {};
        DWORD max_comp = 0, flags = 0;
        if (GetVolumeInformationW(t.volume_root.c_str(), nullptr, 0, nullptr, &max_comp, &flags, fs_buf, 64)) {
            t.fs_name = fs_buf;
            t.fs_flags = flags;
#ifdef FILE_SUPPORTS_BLOCK_REFCOUNTING
            t.supports_block_clone = (flags & FILE_SUPPORTS_BLOCK_REFCOUNTING) != 0;
#else
            t.supports_block_clone = (flags & 0x08000000u) != 0;
#endif
        }

        DWORD spc = 0, bps = 0, fc = 0, tc = 0;
        if (GetDiskFreeSpaceW(t.volume_root.c_str(), &spc, &bps, &fc, &tc)) {
            if (bps >= 512) t.logical_sector = bps;
            if (spc > 0 && bps > 0) t.cluster_bytes = spc * bps;
        }

        ULARGE_INTEGER avail{}, total{}, freeb{};
        if (GetDiskFreeSpaceExW(t.volume_root.c_str(), &avail, &total, &freeb)) {
            t.total_bytes = total.QuadPart;
            t.free_bytes = avail.QuadPart;
        }

        UINT dtype = GetDriveTypeW(t.volume_root.c_str());
        if (dtype == DRIVE_REMOTE) {
            t.is_network = true;
            t.media = MediaKind::NetworkSmb;
        }
    }

    if (t.is_network || t.volume_root.size() < 2 || t.volume_root[1] != L':') {
        return t;
    }

    // Open volume handle \\.\X: to get physical disk number
    std::wstring vol_dev = L"\\\\.\\" + t.volume_root.substr(0, 2);
    HANDLE hVol = CreateFileW(vol_dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol != INVALID_HANDLE_VALUE) {
        BYTE ext_buf[sizeof(VOLUME_DISK_EXTENTS) + 4 * sizeof(DISK_EXTENT)] = {};
        DWORD ret = 0;
        if (DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                            ext_buf, sizeof(ext_buf), &ret, nullptr)) {
            auto* exts = reinterpret_cast<VOLUME_DISK_EXTENTS*>(ext_buf);
            if (exts->NumberOfDiskExtents >= 1) {
                t.has_disk_number = true;
                t.disk_number = exts->Extents[0].DiskNumber;
            }
        }
        CloseHandle(hVol);
    }

    if (!t.has_disk_number) return t;

    std::wstring phys = L"\\\\.\\PhysicalDrive" + std::to_wstring(t.disk_number);
    HANDLE hDisk = CreateFileW(phys.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    if (hDisk != INVALID_HANDLE_VALUE) {
        DWORD ret = 0;

        // 1) Device descriptor -> BusType
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        BYTE desc_buf[1024] = {};
        if (DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            desc_buf, sizeof(desc_buf), &ret, nullptr)) {
            auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(desc_buf);
            t.bus_type = static_cast<DWORD>(d->BusType);
        }

        // 2) Seek penalty -> SSD vs HDD
        q.PropertyId = StorageDeviceSeekPenaltyProperty;
        DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
        if (DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            &sp, sizeof(sp), &ret, nullptr)) {
            t.is_ssd = !sp.IncursSeekPenalty;
        }

#ifndef STARCOPY_XP
        // 3) Access alignment -> logical & physical sector size
        q.PropertyId = StorageAccessAlignmentProperty;
        STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR aa{};
        if (DeviceIoControl(hDisk, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            &aa, sizeof(aa), &ret, nullptr)) {
            if (aa.BytesPerLogicalSector >= 512) t.logical_sector = aa.BytesPerLogicalSector;
            if (aa.BytesPerPhysicalSector >= t.logical_sector) t.physical_sector = aa.BytesPerPhysicalSector;
        }
#endif

        CloseHandle(hDisk);
    }

    constexpr DWORD kBusTypeNvme = 17;
    if (t.bus_type == kBusTypeNvme) {
        t.media = MediaKind::NVMe;
    } else if (t.bus_type == BusTypeUsb) {
        t.media = MediaKind::UsbSsd;
    } else if (!t.is_ssd) {
        t.media = MediaKind::Hdd;
    } else {
        t.media = MediaKind::SataSsd;
    }

    return t;
}

bool same_physical_disk(const VolumeTopology& a, const VolumeTopology& b) {
    if (a.is_network || b.is_network) return false;
    return a.has_disk_number && b.has_disk_number && (a.disk_number == b.disk_number);
}

bool same_volume(const VolumeTopology& a, const VolumeTopology& b) {
    if (a.volume_root.empty() || b.volume_root.empty()) return false;
    return to_upper(a.volume_root) == to_upper(b.volume_root);
}

std::wstring diagnose_bottleneck_hint(const VolumeTopology& src, const VolumeTopology& dst, double observed_mbps) {
    if ((src.media == MediaKind::UsbSsd || dst.media == MediaKind::UsbSsd) &&
        observed_mbps > 0.0 && observed_mbps < 45.0) {
        return L"USB throughput <45 MB/s (likely USB 2.0 port/cable)";
    }
    if (!dst.is_network && dst.total_bytes > 0 && dst.free_percent() < 10.0) {
        return L"Destination volume >90% full (SSD SLC cache pressure)";
    }
    if (src.is_network || dst.is_network) {
        return L"Network/SMB transfer (Wi-Fi/LAN link & SMB latency bound)";
    }
    if (same_physical_disk(src, dst)) {
        return dst.is_ssd ? L"Same SSD (shared bus bandwidth)" : L"Same HDD (sequential slab mode active)";
    }
    return L"Optimal (independent devices)";
}

} // namespace sc
