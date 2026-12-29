#include "copy_engine.h"
#include "features.h"
#include "ioring_loader.h"
#include "trusted_installer.h"
#include "../common/win_paths.h"
#include "../common/hash_xxh.h"
#include "../common/xp_compat.h"

#include <winioctl.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace sc {

namespace {

inline uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}

inline uint64_t filetime_to_u64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

inline LARGE_INTEGER filetime_to_li(const FILETIME& ft) {
    LARGE_INTEGER li;
    li.LowPart = ft.dwLowDateTime;
    li.HighPart = static_cast<LONG>(ft.dwHighDateTime);
    return li;
}

struct FileTask {
    std::wstring src_long;
    std::wstring dst_long;
    uint64_t size{0};
    DWORD attrs{0};
    FILETIME ctime{};
    FILETIME atime{};
    FILETIME mtime{};
    bool is_reparse{false};
};

struct DirTimeRecord {
    std::wstring dst_long;
    FILETIME ctime{};
    FILETIME atime{};
    FILETIME mtime{};
    DWORD attrs{0};
};

// Token-bucket bandwidth pacer (supports live UI throttle changes with zero contention when 0)
class BandwidthThrottle {
public:
    BandwidthThrottle(uint32_t initial_mbps, std::atomic<uint32_t>* live_ptr)
        : initial_mbps_(initial_mbps), live_ptr_(live_ptr),
          t0_(std::chrono::steady_clock::now()) {}

    void pace(uint64_t bytes, std::atomic<bool>* cancel) {
        uint32_t mbps = live_ptr_ ? live_ptr_->load(std::memory_order_relaxed) : initial_mbps_;
        if (mbps == 0 || bytes == 0) return;
        std::lock_guard<std::mutex> g(mtx_);
        bytes_window_ += bytes;
        auto now = std::chrono::steady_clock::now();
        double elapsed_s = std::chrono::duration<double>(now - t0_).count();
        double target_s = static_cast<double>(bytes_window_) / (static_cast<double>(mbps) * 1024.0 * 1024.0);
        if (target_s > elapsed_s + 0.005) {
            DWORD wait_ms = static_cast<DWORD>((target_s - elapsed_s) * 1000.0);
            while (wait_ms > 0 && !(cancel && cancel->load(std::memory_order_relaxed))) {
                DWORD step = std::min<DWORD>(wait_ms, 50);
                Sleep(step);
                wait_ms -= step;
            }
        }
        // Reset window periodically so dynamic limit changes respond immediately
        if (elapsed_s > 2.0) {
            t0_ = std::chrono::steady_clock::now();
            bytes_window_ = 0;
        }
    }

private:
    uint32_t initial_mbps_{0};
    std::atomic<uint32_t>* live_ptr_{nullptr};
    std::mutex mtx_;
    std::chrono::steady_clock::time_point t0_;
    uint64_t bytes_window_{0};
};

// Crash-resumable sidecar checkpoint (<dst>.starcopy.ckpt)
#pragma pack(push, 1)
struct ResumeCheckpoint {
    uint32_t magic;       // 'SCKP'
    uint32_t version;     // 1
    uint64_t src_size;
    uint64_t src_mtime;
    uint64_t committed_offset;
};
#pragma pack(pop)
static constexpr uint32_t kCkptMagic = 0x53434B50;

static bool read_resume_ckpt(const std::wstring& ckpt_long, uint64_t src_size, uint64_t src_mtime, uint64_t& out_offset) {
    HANDLE h = CreateFileW(ckpt_long.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    ResumeCheckpoint c{};
    DWORD rd = 0;
    BOOL ok = ReadFile(h, &c, sizeof(c), &rd, nullptr);
    CloseHandle(h);
    if (!ok || rd != sizeof(c) || c.magic != kCkptMagic || c.version != 1) return false;
    if (c.src_size != src_size || c.src_mtime != src_mtime || c.committed_offset == 0 || c.committed_offset >= src_size) return false;
    out_offset = c.committed_offset;
    return true;
}

static void write_resume_ckpt(const std::wstring& ckpt_long, uint64_t src_size, uint64_t src_mtime, uint64_t offset) {
    HANDLE h = CreateFileW(ckpt_long.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    ResumeCheckpoint c{kCkptMagic, 1, src_size, src_mtime, offset};
    DWORD wr = 0;
    WriteFile(h, &c, sizeof(c), &wr, nullptr);
    CloseHandle(h);
}

// Per-physical-disk smart scheduler mutexes (with optional "Run Now" override!)
class PhysicalDiskScheduler {
public:
    static PhysicalDiskScheduler& get() {
        static PhysicalDiskScheduler inst;
        return inst;
    }

    struct Guard {
        std::vector<std::unique_lock<std::mutex>> locks;
    };

    Guard acquire(const VolumeTopology& src, const VolumeTopology& dst,
                  std::atomic<bool>* queued_flag, std::atomic<bool>* run_now_flag, std::atomic<bool>* cancel_flag) {
        std::vector<uint64_t> keys;
        if (src.has_disk_number) keys.push_back(src.disk_number);
        if (dst.has_disk_number) keys.push_back(dst.disk_number);
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

        std::vector<std::mutex*> mtxs;
        {
            std::lock_guard<std::mutex> g(map_mtx_);
            for (uint64_t k : keys) {
                auto& ptr = disk_mtxs_[k];
                if (!ptr) ptr = std::make_unique<std::mutex>();
                mtxs.push_back(ptr.get());
            }
        }
        Guard guard;
        for (auto* m : mtxs) {
            std::unique_lock<std::mutex> lk(*m, std::try_to_lock);
            while (!lk.owns_lock()) {
                if (queued_flag) queued_flag->store(true, std::memory_order_relaxed);
                if (run_now_flag && run_now_flag->load(std::memory_order_relaxed)) break; // Manual override
                if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
                Sleep(40);
                (void)lk.try_lock();
            }
            if (lk.owns_lock()) guard.locks.push_back(std::move(lk));
        }
        if (queued_flag) queued_flag->store(false, std::memory_order_relaxed);
        return guard;
    }

private:
    std::mutex map_mtx_;
    std::unordered_map<uint64_t, std::unique_ptr<std::mutex>> disk_mtxs_;
};

// Hardlink deduplication map within a single copy job
struct FileIdKey {
    DWORD vol_serial;
    DWORD idx_hi;
    DWORD idx_lo;
    bool operator==(const FileIdKey& o) const {
        return vol_serial == o.vol_serial && idx_hi == o.idx_hi && idx_lo == o.idx_lo;
    }
};
struct FileIdHash {
    size_t operator()(const FileIdKey& k) const {
        return (static_cast<size_t>(k.vol_serial) * 1315423911u) ^
               (static_cast<size_t>(k.idx_hi) << 17) ^ static_cast<size_t>(k.idx_lo);
    }
};

class HardlinkTable {
public:
    // Checks if a file has >1 hardlinks on source.
    // Returns: 0 = single link (normal copy), 1 = already linked to dst via CreateHardLinkW,
    //          2 = first link of a multi-link group (caller must write synchronously & call mark_ready!)
    int begin_link(const std::wstring& src_long, const std::wstring& dst_long, FileIdKey& out_key) {
        HANDLE h = CreateFileW(src_long.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return 0;
        BY_HANDLE_FILE_INFORMATION bhfi{};
        BOOL ok = GetFileInformationByHandle(h, &bhfi);
        CloseHandle(h);
        if (!ok || bhfi.nNumberOfLinks <= 1) return 0;

        out_key = FileIdKey{bhfi.dwVolumeSerialNumber, bhfi.nFileIndexHigh, bhfi.nFileIndexLow};
        std::unique_lock<std::mutex> lk(mtx_);
        while (true) {
            auto it = map_.find(out_key);
            if (it == map_.end()) {
                map_.emplace(out_key, Entry{dst_long, false});
                return 2; // Caller owns creating the primary target file
            }
            if (!it->second.ready) {
                cv_.wait(lk);
                continue;
            }
            std::wstring target = it->second.dst_path;
            lk.unlock();
            DeleteFileW(dst_long.c_str());
            return CreateHardLinkW(dst_long.c_str(), target.c_str(), nullptr) ? 1 : 0;
        }
    }

    void mark_ready(const FileIdKey& key, bool success) {
        {
            std::lock_guard<std::mutex> g(mtx_);
            auto it = map_.find(key);
            if (it != map_.end()) {
                if (success) it->second.ready = true;
                else map_.erase(it);
            }
        }
        cv_.notify_all();
    }

private:
    struct Entry {
        std::wstring dst_path;
        bool ready{false};
    };
    std::mutex mtx_;
    std::condition_variable cv_;
    std::unordered_map<FileIdKey, Entry, FileIdHash> map_;
};

static void apply_ntfs_extras(const FileTask& t, const CopyOptions& opts) {
    if (opts.preserve_altstream) copy_ntfs_alt_streams(t.src_long, t.dst_long);
    if (opts.preserve_acl) copy_ntfs_acl(t.src_long, t.dst_long);
}

static bool apply_basic_info(HANDLE h, const FileTask& t) {
    DWORD attrs = t.attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                             FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
                             FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
    if (attrs == 0) attrs = FILE_ATTRIBUTE_NORMAL;
    return xp_set_file_basic(h, t.dst_long, t.ctime, t.atime, t.mtime, attrs);
}

static bool clear_readonly_if_exists(const std::wstring& dst_long) {
    DWORD a = GetFileAttributesW(dst_long.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
        SetFileAttributesW(dst_long.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    return true;
}

static bool should_skip_by_mode(const FileTask& t, CopyMode mode, ConflictPolicy conflict = ConflictPolicy::Overwrite) {
    if (conflict == ConflictPolicy::Rename) return false;
    bool eff_noover = (mode == CopyMode::DiffNoOverwrite) || (conflict == ConflictPolicy::Skip);
    bool eff_newer  = (mode == CopyMode::DiffNewer) || (conflict == ConflictPolicy::Newer);
    if (!eff_noover && !eff_newer && (mode == CopyMode::Force || mode == CopyMode::Move)) return false;
    WIN32_FILE_ATTRIBUTE_DATA dst_info{};
    if (!GetFileAttributesExW(t.dst_long.c_str(), GetFileExInfoStandard, &dst_info)) {
        return false; // Destination doesn't exist -> must copy
    }
    if (eff_noover) {
        return true;
    }
    uint64_t dst_size = (static_cast<uint64_t>(dst_info.nFileSizeHigh) << 32) | dst_info.nFileSizeLow;
    uint64_t src_mt = filetime_to_u64(t.mtime);
    uint64_t dst_mt = filetime_to_u64(dst_info.ftLastWriteTime);
    // 2-second tolerance for FAT/exFAT timestamp granularity (20,000,000 * 100ns ticks)
    constexpr uint64_t kTwoSec = 20000000ULL;

    if (eff_newer) {
        return dst_mt + kTwoSec >= src_mt;
    }
    if (mode == CopyMode::DiffSizeDate || mode == CopyMode::Sync) {
        uint64_t diff = (src_mt > dst_mt) ? (src_mt - dst_mt) : (dst_mt - src_mt);
        return (dst_size == t.size) && (diff <= kTwoSec);
    }
    return false;
}

// Compute true on-disk xxHash64 using FILE_FLAG_NO_BUFFERING (bypasses OS RAM cache!)
static bool hash_file_unbuffered(const std::wstring& path_long, uint64_t file_size, DWORD sector_align, uint64_t& out_hash) {
    XxHash64 h;
    if (file_size == 0) {
        out_hash = h.digest();
        return true;
    }
    DWORD flags = FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN;
    HANDLE hf = CreateFileW(path_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, flags, nullptr);
    bool unbuffered = (hf != INVALID_HANDLE_VALUE);
    if (!unbuffered) {
        hf = CreateFileW(path_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return false;
    }

    const size_t buf_sz = 2 * 1024 * 1024;
    void* buf = VirtualAlloc(nullptr, buf_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) { CloseHandle(hf); return false; }

    uint64_t remaining = file_size;
    bool ok = true;
    while (remaining > 0) {
        DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(buf_sz, unbuffered ? align_up(remaining, sector_align) : remaining));
        DWORD got = 0;
        if (!ReadFile(hf, buf, to_read, &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        DWORD valid = static_cast<DWORD>(std::min<uint64_t>(got, remaining));
        h.update(buf, valid);
        remaining -= valid;
    }

    VirtualFree(buf, 0, MEM_RELEASE);
    CloseHandle(hf);
    if (ok && remaining == 0) {
        out_hash = h.digest();
        return true;
    }
    return false;
}

// Pipeline 0: Zero-copy ReFS block clone (FSCTL_DUPLICATE_EXTENTS_TO_FILE) or same-server SMB CopyFile2 offload
static bool try_zero_copy_clone(const FileTask& t, const VolumeTopology& src_topo, const VolumeTopology& dst_topo,
                                CopyStats& stats, bool verify, uint64_t& src_hash_out) {
    if (!same_volume(src_topo, dst_topo)) return false;

    // Case A: ReFS / Dev Drive block cloning (Vista+/Win10+ only)
#ifndef STARCOPY_XP
    if (dst_topo.supports_block_clone && t.size > 0) {
        HANDLE hSrc = CreateFileW(t.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (hSrc == INVALID_HANDLE_VALUE) return false;

        clear_readonly_if_exists(t.dst_long);
        HANDLE hDst = CreateFileW(t.dst_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0,
                                  nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) { CloseHandle(hSrc); return false; }

        bool ok = xp_set_file_eof(hDst, t.size);

        uint64_t cluster = std::max<uint64_t>(dst_topo.cluster_bytes, 4096);
        uint64_t total_aligned = align_up(t.size, cluster);
        constexpr uint64_t kMaxExtent = 1024ULL * 1024ULL * 1024ULL;
        uint64_t offset = 0;
        while (ok && offset < total_aligned) {
            uint64_t chunk = std::min<uint64_t>(kMaxExtent, total_aligned - offset);
            struct ScDuplicateExtentsData {
                HANDLE FileHandle;
                LARGE_INTEGER SourceFileOffset;
                LARGE_INTEGER TargetFileOffset;
                LARGE_INTEGER ByteCount;
            } ded{};
            ded.FileHandle = hSrc;
            ded.SourceFileOffset.QuadPart = static_cast<LONGLONG>(offset);
            ded.TargetFileOffset.QuadPart = static_cast<LONGLONG>(offset);
            ded.ByteCount.QuadPart = static_cast<LONGLONG>(chunk);
            DWORD ret = 0;
#ifndef FSCTL_DUPLICATE_EXTENTS_TO_FILE
            constexpr DWORD kFsctlDupExtents = CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 209, METHOD_BUFFERED, FILE_WRITE_DATA);
#else
            constexpr DWORD kFsctlDupExtents = FSCTL_DUPLICATE_EXTENTS_TO_FILE;
#endif
            if (!DeviceIoControl(hDst, kFsctlDupExtents, &ded, sizeof(ded), nullptr, 0, &ret, nullptr)) {
                ok = false;
                break;
            }
            offset += chunk;
        }
        if (ok) {
            apply_basic_info(hDst, t);
            stats.active_pipeline.store(1, std::memory_order_relaxed);
            stats.count_zerocopy.fetch_add(1, std::memory_order_relaxed);
            stats.bytes_copied.fetch_add(t.size, std::memory_order_relaxed);
        }
        CloseHandle(hDst);
        CloseHandle(hSrc);
        if (ok) {
            if (verify) {
                hash_file_unbuffered(t.src_long, t.size, 4096, src_hash_out);
            }
            return true;
        }
        DeleteFileW(t.dst_long.c_str());
        return false;
    }
#endif

    // Case B: Same-server SMB server-side copy offload via CopyFile2 (dynamically loaded)
    if (dst_topo.is_network && t.size >= 64 * 1024) {
        clear_readonly_if_exists(t.dst_long);
        if (xp_copy_file2_nobuf(t.src_long, t.dst_long)) {
            stats.active_pipeline.store(1, std::memory_order_relaxed);
            stats.count_zerocopy.fetch_add(1, std::memory_order_relaxed);
            stats.bytes_copied.fetch_add(t.size, std::memory_order_relaxed);
            if (verify) hash_file_unbuffered(t.src_long, t.size, 4096, src_hash_out);
            return true;
        }
    }
    return false;
}

// Buffered fallback for single file (also handles 0-byte files cleanly)
static bool copy_file_buffered(const FileTask& t, CopyStats& stats, bool compute_hash,
                               uint64_t& src_hash_out, DWORD& err_out, std::atomic<bool>* cancel,
                               BandwidthThrottle* throttle = nullptr) {
    clear_readonly_if_exists(t.dst_long);
    DWORD backup_flag = FILE_FLAG_BACKUP_SEMANTICS;
    HANDLE hSrc = CreateFileW(t.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | backup_flag, nullptr);
    if (hSrc == INVALID_HANDLE_VALUE) { err_out = GetLastError(); return false; }

    HANDLE hDst = CreateFileW(t.dst_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | backup_flag, nullptr);
    if (hDst == INVALID_HANDLE_VALUE) { err_out = GetLastError(); CloseHandle(hSrc); return false; }

    if (t.size > 0) {
        xp_set_file_eof(hDst, t.size);
        LARGE_INTEGER zero{};
        SetFilePointerEx(hDst, zero, nullptr, FILE_BEGIN);
    }

    XxHash64 hasher;
    bool ok = true;
    if (t.size > 0) {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(t.size, 1024 * 1024));
        std::vector<uint8_t> buf(chunk);
        uint64_t left = t.size;
        while (left > 0) {
            if (cancel && cancel->load(std::memory_order_relaxed)) { err_out = ERROR_CANCELLED; ok = false; break; }
            DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(chunk, left));
            DWORD rd = 0;
            if (!ReadFile(hSrc, buf.data(), to_read, &rd, nullptr)) { err_out = GetLastError(); ok = false; break; }
            if (rd == 0) break;
            if (compute_hash) hasher.update(buf.data(), rd);
            DWORD wr = 0;
            if (!WriteFile(hDst, buf.data(), rd, &wr, nullptr) || wr != rd) { err_out = GetLastError(); ok = false; break; }
            stats.bytes_copied.fetch_add(wr, std::memory_order_relaxed);
            if (throttle) throttle->pace(wr, cancel);
            left -= rd;
        }
    }

    if (ok) {
        apply_basic_info(hDst, t);
        stats.active_pipeline.store(4, std::memory_order_relaxed);
        stats.count_buffered.fetch_add(1, std::memory_order_relaxed);
        if (compute_hash) src_hash_out = hasher.digest();
    }
    CloseHandle(hDst);
    CloseHandle(hSrc);
    if (!ok) DeleteFileW(t.dst_long.c_str());
    return ok;
}

// Pipeline 1: FastCopy-class Unbuffered + Overlapped Ring-Buffer / Slab Copy + Crash-Resumable Checkpoints
static bool copy_large_file_unbuffered(
    const FileTask& t,
    const VolumeTopology& src_topo,
    const VolumeTopology& dst_topo,
    const CopyOptions& opts,
    CopyStats& stats,
    uint64_t& src_hash_out,
    DWORD& err_out,
    std::atomic<bool>* cancel,
    std::atomic<bool>* pause_flag,
    BandwidthThrottle* throttle
) {
    const DWORD sector_align = std::max<DWORD>({src_topo.physical_sector, dst_topo.physical_sector, 4096u});
    const uint64_t aligned_total = align_up(t.size, sector_align);
    const uint64_t src_mtime_u64 = filetime_to_u64(t.mtime);

    // Crash-resumable target: write to .starcopy.part + .starcopy.ckpt when opts.resume is enabled
    const std::wstring part_long = opts.resume ? (t.dst_long + L".starcopy.part") : t.dst_long;
    const std::wstring ckpt_long = opts.resume ? (t.dst_long + L".starcopy.ckpt") : L"";
    uint64_t start_offset = 0;
    bool resuming = false;
    if (opts.resume) {
        uint64_t saved_off = 0;
        if (read_resume_ckpt(ckpt_long, t.size, src_mtime_u64, saved_off) &&
            GetFileAttributesW(part_long.c_str()) != INVALID_FILE_ATTRIBUTES) {
            start_offset = (saved_off / (2ULL * 1024ULL * 1024ULL)) * (2ULL * 1024ULL * 1024ULL);
            resuming = (start_offset > 0 && start_offset < t.size);
        }
    }

    clear_readonly_if_exists(part_long);
    HANDLE hSrc = CreateFileW(
        t.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_BACKUP_SEMANTICS, nullptr
    );
    if (hSrc == INVALID_HANDLE_VALUE) {
        return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
    }

    HANDLE hDst = CreateFileW(
        part_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0, nullptr,
        resuming ? OPEN_EXISTING : CREATE_ALWAYS,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS, nullptr
    );
    if (hDst == INVALID_HANDLE_VALUE) {
        CloseHandle(hSrc);
        return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
    }

    if (!resuming) {
        xp_set_file_eof(hDst, aligned_total);
    } else {
        stats.bytes_copied.fetch_add(start_offset, std::memory_order_relaxed);
        stats.count_resumed.fetch_add(1, std::memory_order_relaxed);
    }

    stats.active_pipeline.store(2, std::memory_order_relaxed);

    const bool same_hdd = same_physical_disk(src_topo, dst_topo) && !dst_topo.is_ssd;
    const uint64_t total_buf_bytes = std::clamp<uint64_t>(static_cast<uint64_t>(opts.buffer_mb) * 1024ULL * 1024ULL,
                                                          8ULL * 1024ULL * 1024ULL, 256ULL * 1024ULL * 1024ULL);

    bool ok = true;
    XxHash64 hasher;
    bool compute_inflight_hash = opts.verify && !resuming;
    uint64_t last_ckpt_off = start_offset;

    if (same_hdd) {
        const uint64_t slab_bytes = align_up(std::min<uint64_t>(total_buf_bytes, aligned_total), sector_align);
        uint8_t* slab = static_cast<uint8_t*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(slab_bytes),
                                                           MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!slab) {
            CloseHandle(hDst); CloseHandle(hSrc);
            return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
        }

        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        constexpr uint64_t kIoStep = 4ULL * 1024ULL * 1024ULL;
        uint64_t file_off = start_offset;

        while (ok && file_off < t.size) {
            while (pause_flag && pause_flag->load(std::memory_order_relaxed) &&
                   !(cancel && cancel->load(std::memory_order_relaxed))) {
                Sleep(30);
            }
            if (cancel && cancel->load(std::memory_order_relaxed)) { err_out = ERROR_CANCELLED; ok = false; break; }
            uint64_t batch_valid = std::min<uint64_t>(slab_bytes, t.size - file_off);
            uint64_t batch_aligned = align_up(batch_valid, sector_align);

            uint64_t off_in_slab = 0;
            while (ok && off_in_slab < batch_aligned) {
                DWORD req = static_cast<DWORD>(std::min<uint64_t>(kIoStep, batch_aligned - off_in_slab));
                OVERLAPPED ov{};
                ov.hEvent = ev;
                uint64_t abs_off = file_off + off_in_slab;
                ov.Offset = static_cast<DWORD>(abs_off & 0xFFFFFFFFULL);
                ov.OffsetHigh = static_cast<DWORD>(abs_off >> 32);
                ResetEvent(ev);
                DWORD got = 0;
                if (!ReadFile(hSrc, slab + off_in_slab, req, &got, &ov)) {
                    DWORD e = GetLastError();
                    if (e == ERROR_IO_PENDING) {
                        if (!GetOverlappedResult(hSrc, &ov, &got, TRUE)) {
                            DWORD e2 = GetLastError();
                            if (e2 != ERROR_HANDLE_EOF) { err_out = e2; ok = false; break; }
                        }
                    } else if (e != ERROR_HANDLE_EOF) {
                        err_out = e; ok = false; break;
                    }
                }
                if (got < req && off_in_slab + got < batch_aligned) {
                    std::memset(slab + off_in_slab + got, 0, static_cast<size_t>(req - got));
                }
                off_in_slab += req;
            }
            if (!ok) break;
            if (compute_inflight_hash) hasher.update(slab, static_cast<size_t>(batch_valid));

            off_in_slab = 0;
            while (ok && off_in_slab < batch_aligned) {
                DWORD req = static_cast<DWORD>(std::min<uint64_t>(kIoStep, batch_aligned - off_in_slab));
                OVERLAPPED ov{};
                ov.hEvent = ev;
                uint64_t abs_off = file_off + off_in_slab;
                ov.Offset = static_cast<DWORD>(abs_off & 0xFFFFFFFFULL);
                ov.OffsetHigh = static_cast<DWORD>(abs_off >> 32);
                ResetEvent(ev);
                DWORD wr = 0;
                if (!WriteFile(hDst, slab + off_in_slab, req, &wr, &ov)) {
                    DWORD e = GetLastError();
                    if (e == ERROR_IO_PENDING) {
                        if (!GetOverlappedResult(hDst, &ov, &wr, TRUE)) { err_out = GetLastError(); ok = false; break; }
                    } else {
                        err_out = e; ok = false; break;
                    }
                }
                uint64_t valid_written = std::min<uint64_t>(wr, (file_off + batch_valid > abs_off) ? (file_off + batch_valid - abs_off) : 0);
                stats.bytes_copied.fetch_add(valid_written, std::memory_order_relaxed);
                if (throttle) throttle->pace(valid_written, cancel);
                off_in_slab += req;
            }
            file_off += batch_valid;
            if (opts.resume && ok && file_off - last_ckpt_off >= 8ULL * 1024ULL * 1024ULL) {
                write_resume_ckpt(ckpt_long, t.size, src_mtime_u64, file_off);
                last_ckpt_off = file_off;
            }
        }
        CloseHandle(ev);
        VirtualFree(slab, 0, MEM_RELEASE);
    } else {
        // Lock-free QD=4..8 IOCP Multi-In-Flight Overlapped Engine
        constexpr ULONG_PTR kKeyRead  = 1;
        constexpr ULONG_PTR kKeyWrite = 2;
        constexpr uint32_t kChunkBytes = 2 * 1024 * 1024;
        const uint32_t qd = (dst_topo.media == MediaKind::NVMe || !same_physical_disk(src_topo, dst_topo)) ? 8u : 4u;

        HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (!iocp ||
            !CreateIoCompletionPort(hSrc, iocp, kKeyRead, 0) ||
            !CreateIoCompletionPort(hDst, iocp, kKeyWrite, 0)) {
            if (iocp) CloseHandle(iocp);
            CloseHandle(hDst); CloseHandle(hSrc);
            return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
        }

        uint8_t* pool_mem = static_cast<uint8_t*>(VirtualAlloc(
            nullptr, static_cast<SIZE_T>(qd) * kChunkBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!pool_mem) {
            CloseHandle(iocp);
            CloseHandle(hDst); CloseHandle(hSrc);
            return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
        }

        struct IoSlot {
            OVERLAPPED ov{};
            uint8_t* ptr{nullptr};
            uint64_t file_offset{0};
            uint32_t valid_bytes{0};
            uint32_t aligned_bytes{0};
            uint64_t seq{0};
            bool hash_ready{false};
        };
        std::vector<IoSlot> slots(qd);
        for (uint32_t i = 0; i < qd; ++i) slots[i].ptr = pool_mem + static_cast<size_t>(i) * kChunkBytes;

        uint64_t next_read_off = start_offset;
        uint64_t next_seq = 0;
        uint64_t next_hash_seq = 0;
        uint32_t inflight_reads = 0;
        uint32_t inflight_writes = 0;
        bool stopping = false;
        uint64_t contig_written_off = start_offset;
        std::unordered_set<uint64_t> done_offsets;

        auto issue_read = [&](IoSlot* s) {
            if (stopping || next_read_off >= t.size) return;
            uint64_t rem = t.size - next_read_off;
            uint32_t valid = static_cast<uint32_t>(std::min<uint64_t>(kChunkBytes, rem));
            uint32_t aligned = static_cast<uint32_t>(align_up(valid, sector_align));

            s->ov = OVERLAPPED{};
            s->ov.Offset = static_cast<DWORD>(next_read_off & 0xFFFFFFFFULL);
            s->ov.OffsetHigh = static_cast<DWORD>(next_read_off >> 32);
            s->file_offset = next_read_off;
            s->valid_bytes = valid;
            s->aligned_bytes = aligned;
            s->seq = next_seq++;
            s->hash_ready = false;
            next_read_off += valid;

            DWORD immediate = 0;
            BOOL r = ReadFile(hSrc, s->ptr, aligned, &immediate, &s->ov);
            if (!r) {
                DWORD e = GetLastError();
                if (e != ERROR_IO_PENDING) {
                    if (err_out == 0) err_out = e;
                    ok = false;
                    stopping = true;
                    return;
                }
            }
            ++inflight_reads;
        };

        auto flush_ordered_hashes = [&]() {
            if (!compute_inflight_hash) return;
            bool advanced = true;
            while (advanced) {
                advanced = false;
                for (auto& sl : slots) {
                    if (sl.hash_ready && sl.seq == next_hash_seq) {
                        hasher.update(sl.ptr, sl.valid_bytes);
                        sl.hash_ready = false;
                        ++next_hash_seq;
                        advanced = true;
                    }
                }
            }
        };

        for (uint32_t i = 0; i < qd && next_read_off < t.size && !stopping; ++i) {
            issue_read(&slots[i]);
        }

        std::vector<bool> write_done_waiting_hash(qd, false);

        while (inflight_reads > 0 || inflight_writes > 0) {
            DWORD bytes = 0;
            ULONG_PTR key = 0;
            LPOVERLAPPED pov = nullptr;
            BOOL gq = GetQueuedCompletionStatus(iocp, &bytes, &key, &pov, INFINITE);
            if (!pov) {
                if (!gq) {
                    if (err_out == 0) err_out = GetLastError();
                    ok = false;
                    stopping = true;
                }
                break;
            }

            IoSlot* s = reinterpret_cast<IoSlot*>(pov);
            size_t s_idx = static_cast<size_t>(s - slots.data());

            if (key == kKeyRead) {
                --inflight_reads;
                if (!gq) {
                    DWORD e = GetLastError();
                    if (e != ERROR_HANDLE_EOF) {
                        if (err_out == 0) err_out = e;
                        ok = false;
                        stopping = true;
                        continue;
                    }
                }
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    if (err_out == 0) err_out = ERROR_CANCELLED;
                    ok = false;
                    stopping = true;
                    continue;
                }
                if (stopping) continue;

                if (s->valid_bytes < s->aligned_bytes) {
                    std::memset(s->ptr + s->valid_bytes, 0, s->aligned_bytes - s->valid_bytes);
                }

                if (compute_inflight_hash) {
                    s->hash_ready = true;
                    flush_ordered_hashes();
                }

                s->ov = OVERLAPPED{};
                s->ov.Offset = static_cast<DWORD>(s->file_offset & 0xFFFFFFFFULL);
                s->ov.OffsetHigh = static_cast<DWORD>(s->file_offset >> 32);
                DWORD wr_imm = 0;
                BOOL w = WriteFile(hDst, s->ptr, s->aligned_bytes, &wr_imm, &s->ov);
                if (!w) {
                    DWORD e = GetLastError();
                    if (e != ERROR_IO_PENDING) {
                        if (err_out == 0) err_out = e;
                        ok = false;
                        stopping = true;
                        continue;
                    }
                }
                ++inflight_writes;
            } else if (key == kKeyWrite) {
                --inflight_writes;
                if (!gq) {
                    if (err_out == 0) err_out = GetLastError();
                    ok = false;
                    stopping = true;
                    continue;
                }
                stats.bytes_copied.fetch_add(s->valid_bytes, std::memory_order_relaxed);
                if (throttle) throttle->pace(s->valid_bytes, cancel);

                if (opts.resume) {
                    done_offsets.insert(s->file_offset);
                    while (done_offsets.erase(contig_written_off) > 0) {
                        contig_written_off = std::min<uint64_t>(t.size, contig_written_off + kChunkBytes);
                    }
                    if (contig_written_off - last_ckpt_off >= 8ULL * 1024ULL * 1024ULL) {
                        write_resume_ckpt(ckpt_long, t.size, src_mtime_u64, contig_written_off);
                        last_ckpt_off = contig_written_off;
                    }
                }

                while (pause_flag && pause_flag->load(std::memory_order_relaxed) &&
                       !(cancel && cancel->load(std::memory_order_relaxed))) {
                    Sleep(30);
                }
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    if (err_out == 0) err_out = ERROR_CANCELLED;
                    ok = false;
                    stopping = true;
                    continue;
                }
                if (stopping) continue;

                if (compute_inflight_hash && s->hash_ready) {
                    write_done_waiting_hash[s_idx] = true;
                } else {
                    issue_read(s);
                }

                if (compute_inflight_hash) {
                    flush_ordered_hashes();
                    for (uint32_t i = 0; i < qd; ++i) {
                        if (write_done_waiting_hash[i] && !slots[i].hash_ready) {
                            write_done_waiting_hash[i] = false;
                            issue_read(&slots[i]);
                        }
                    }
                }
            }
        }

        if (compute_inflight_hash && ok) flush_ordered_hashes();
        if (opts.resume && !ok && contig_written_off > start_offset) {
            write_resume_ckpt(ckpt_long, t.size, src_mtime_u64, contig_written_off);
        }
        CloseHandle(iocp);
        VirtualFree(pool_mem, 0, MEM_RELEASE);
    }

    CloseHandle(hDst);
    CloseHandle(hSrc);

    if (!ok) {
        // Keep .starcopy.part + .starcopy.ckpt when opts.resume is enabled so next run picks up!
        if (!opts.resume) DeleteFileW(part_long.c_str());
        return false;
    }

    // Set exact EOF (trim sector padding) and timestamps/attributes on a lightweight metadata handle
    HANDLE hMeta = CreateFileW(part_long.c_str(), FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hMeta != INVALID_HANDLE_VALUE) {
        if (aligned_total != t.size) {
            xp_set_file_eof(hMeta, t.size);
        }
        apply_basic_info(hMeta, t);
        CloseHandle(hMeta);
    }

    if (opts.resume) {
        clear_readonly_if_exists(t.dst_long);
        MoveFileExW(part_long.c_str(), t.dst_long.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(ckpt_long.c_str());
    }

    apply_ntfs_extras(t, opts);
    stats.count_unbuffered.fetch_add(1, std::memory_order_relaxed);
    if (opts.verify) {
        if (compute_inflight_hash) {
            src_hash_out = hasher.digest();
        } else {
            hash_file_unbuffered(t.src_long, t.size, sector_align, src_hash_out);
        }
    }
    return true;
}

static bool is_transient_net_error(DWORD e) {
    return e == ERROR_NETNAME_DELETED || e == ERROR_SEM_TIMEOUT ||
           e == ERROR_UNEXP_NET_ERR || e == ERROR_NETWORK_BUSY ||
           e == ERROR_BAD_NETPATH || e == ERROR_REQ_NOT_ACCEP ||
           e == ERROR_REM_NOT_LIST;
}

// Pipeline 1B: Multi-in-flight Async Overlapped Network (SMB/UNC <-> Local Disk) Engine
// Uses QD=6 x 2 MB overlapped slabs without NO_BUFFERING sector-alignment stalls on remote SMB,
// with crash-resumable checkpoints (--resume) and automatic retry on transient network drops.
static bool copy_large_file_network_async(
    const FileTask& t,
    const CopyOptions& opts,
    CopyStats& stats,
    uint64_t& src_hash_out,
    DWORD& err_out,
    std::atomic<bool>* cancel,
    std::atomic<bool>* pause_flag,
    BandwidthThrottle* throttle
) {
    const std::wstring part_long = opts.resume ? (t.dst_long + L".starcopy.part") : t.dst_long;
    const std::wstring ckpt_long = t.dst_long + L".starcopy.ckpt";
    const uint64_t src_mtime_u64 = filetime_to_u64(t.mtime);

    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) {
            Sleep(static_cast<DWORD>(400 * attempt));
            if (cancel && cancel->load(std::memory_order_relaxed)) { err_out = ERROR_CANCELLED; return false; }
        }
        err_out = 0;

        uint64_t start_offset = 0;
        bool resuming = false;
        if (opts.resume && read_resume_ckpt(ckpt_long, t.size, src_mtime_u64, start_offset)) {
            WIN32_FILE_ATTRIBUTE_DATA pinfo{};
            if (GetFileAttributesExW(part_long.c_str(), GetFileExInfoStandard, &pinfo)) {
                resuming = true;
            } else {
                start_offset = 0;
            }
        }
        clear_readonly_if_exists(part_long);

        HANDLE hSrc = CreateFileW(
            t.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hSrc == INVALID_HANDLE_VALUE) {
            err_out = GetLastError();
            if (is_transient_net_error(err_out)) continue;
            return false;
        }

        HANDLE hDst = CreateFileW(
            part_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0, nullptr,
            resuming ? OPEN_EXISTING : CREATE_ALWAYS,
            FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) {
            err_out = GetLastError();
            CloseHandle(hSrc);
            if (is_transient_net_error(err_out)) continue;
            return false;
        }

        if (!resuming) xp_set_file_eof(hDst, t.size);
        else {
            stats.bytes_copied.fetch_add(start_offset, std::memory_order_relaxed);
            stats.count_resumed.fetch_add(1, std::memory_order_relaxed);
        }

        stats.active_pipeline.store(2, std::memory_order_relaxed);
        constexpr uint32_t kQd = 6;
        constexpr uint32_t kChunk = 2 * 1024 * 1024;
        constexpr ULONG_PTR kKeyR = 1, kKeyW = 2;

        HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (!iocp || !CreateIoCompletionPort(hSrc, iocp, kKeyR, 0) || !CreateIoCompletionPort(hDst, iocp, kKeyW, 0)) {
            if (iocp) CloseHandle(iocp);
            CloseHandle(hDst); CloseHandle(hSrc);
            return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
        }

        uint8_t* pool = static_cast<uint8_t*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(kQd) * kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!pool) {
            CloseHandle(iocp); CloseHandle(hDst); CloseHandle(hSrc);
            return copy_file_buffered(t, stats, opts.verify, src_hash_out, err_out, cancel, throttle);
        }

        struct NetSlot {
            OVERLAPPED ov{};
            uint8_t* ptr{nullptr};
            uint64_t off{0};
            uint32_t req_len{0};
            uint32_t got_len{0};
            uint64_t seq{0};
            bool hash_ready{false};
        };
        std::vector<NetSlot> slots(kQd);
        for (uint32_t i = 0; i < kQd; ++i) slots[i].ptr = pool + static_cast<size_t>(i) * kChunk;

        uint64_t next_off = start_offset, next_seq = 0, next_hash_seq = 0;
        uint32_t inflight_r = 0, inflight_w = 0;
        bool ok = true, stopping = false;
        uint64_t contig_off = start_offset, last_ckpt = start_offset;
        std::unordered_set<uint64_t> done_offs;
        XxHash64 hasher;
        bool do_hash = opts.verify && !resuming;

        auto issue_r = [&](NetSlot* s) {
            if (stopping || next_off >= t.size) return;
            uint32_t len = static_cast<uint32_t>(std::min<uint64_t>(kChunk, t.size - next_off));
            s->ov = OVERLAPPED{};
            s->ov.Offset = static_cast<DWORD>(next_off & 0xFFFFFFFFULL);
            s->ov.OffsetHigh = static_cast<DWORD>(next_off >> 32);
            s->off = next_off; s->req_len = len; s->got_len = 0; s->seq = next_seq++; s->hash_ready = false;
            next_off += len;
            DWORD imm = 0;
            if (!ReadFile(hSrc, s->ptr, len, &imm, &s->ov)) {
                DWORD e = GetLastError();
                if (e != ERROR_IO_PENDING) { if (err_out == 0) err_out = e; ok = false; stopping = true; return; }
            }
            ++inflight_r;
        };

        auto flush_h = [&]() {
            if (!do_hash) return;
            bool adv = true;
            while (adv) {
                adv = false;
                for (auto& sl : slots) {
                    if (sl.hash_ready && sl.seq == next_hash_seq) {
                        hasher.update(sl.ptr, sl.got_len);
                        sl.hash_ready = false; ++next_hash_seq; adv = true;
                    }
                }
            }
        };

        for (uint32_t i = 0; i < kQd && next_off < t.size && !stopping; ++i) issue_r(&slots[i]);
        std::vector<bool> wait_h(kQd, false);

        while (inflight_r > 0 || inflight_w > 0) {
            DWORD bytes = 0; ULONG_PTR key = 0; LPOVERLAPPED pov = nullptr;
            BOOL gq = GetQueuedCompletionStatus(iocp, &bytes, &key, &pov, INFINITE);
            if (!pov) { if (!gq) { if (err_out == 0) err_out = GetLastError(); ok = false; stopping = true; } break; }
            NetSlot* s = reinterpret_cast<NetSlot*>(pov);
            size_t si = static_cast<size_t>(s - slots.data());

            if (key == kKeyR) {
                --inflight_r;
                if (!gq || bytes == 0) {
                    DWORD e = GetLastError();
                    if (e != ERROR_HANDLE_EOF) { if (err_out == 0) err_out = e; ok = false; stopping = true; }
                    continue;
                }
                if (cancel && cancel->load(std::memory_order_relaxed)) { err_out = ERROR_CANCELLED; ok = false; stopping = true; continue; }
                if (stopping) continue;
                s->got_len = bytes;
                if (do_hash) { s->hash_ready = true; flush_h(); }
                s->ov = OVERLAPPED{};
                s->ov.Offset = static_cast<DWORD>(s->off & 0xFFFFFFFFULL);
                s->ov.OffsetHigh = static_cast<DWORD>(s->off >> 32);
                DWORD imm = 0;
                if (!WriteFile(hDst, s->ptr, s->got_len, &imm, &s->ov)) {
                    DWORD e = GetLastError();
                    if (e != ERROR_IO_PENDING) { if (err_out == 0) err_out = e; ok = false; stopping = true; continue; }
                }
                ++inflight_w;
            } else if (key == kKeyW) {
                --inflight_w;
                if (!gq || bytes != s->got_len) { if (err_out == 0) err_out = GetLastError(); ok = false; stopping = true; continue; }
                stats.bytes_copied.fetch_add(s->got_len, std::memory_order_relaxed);
                if (throttle) throttle->pace(s->got_len, cancel);
                if (opts.resume) {
                    done_offs.insert(s->off);
                    while (done_offs.erase(contig_off) > 0) contig_off = std::min<uint64_t>(t.size, contig_off + kChunk);
                    if (contig_off - last_ckpt >= 8ULL * 1024ULL * 1024ULL) {
                        write_resume_ckpt(ckpt_long, t.size, src_mtime_u64, contig_off);
                        last_ckpt = contig_off;
                    }
                }
                while (pause_flag && pause_flag->load(std::memory_order_relaxed) && !(cancel && cancel->load(std::memory_order_relaxed))) Sleep(30);
                if (cancel && cancel->load(std::memory_order_relaxed)) { err_out = ERROR_CANCELLED; ok = false; stopping = true; continue; }
                if (stopping) continue;
                if (do_hash && s->hash_ready) wait_h[si] = true; else issue_r(s);
                if (do_hash) {
                    flush_h();
                    for (uint32_t i = 0; i < kQd; ++i) {
                        if (wait_h[i] && !slots[i].hash_ready) { wait_h[i] = false; issue_r(&slots[i]); }
                    }
                }
            }
        }
        if (do_hash && ok) flush_h();
        if (opts.resume && !ok && contig_off > start_offset) write_resume_ckpt(ckpt_long, t.size, src_mtime_u64, contig_off);
        CloseHandle(iocp);
        VirtualFree(pool, 0, MEM_RELEASE);
        if (ok) apply_basic_info(hDst, t);
        CloseHandle(hDst);
        CloseHandle(hSrc);

        if (ok) {
            if (opts.resume) {
                clear_readonly_if_exists(t.dst_long);
                MoveFileExW(part_long.c_str(), t.dst_long.c_str(), MOVEFILE_REPLACE_EXISTING);
                DeleteFileW(ckpt_long.c_str());
            }
            apply_ntfs_extras(t, opts);
            stats.count_unbuffered.fetch_add(1, std::memory_order_relaxed);
            if (opts.verify) {
                if (do_hash) src_hash_out = hasher.digest();
                else hash_file_unbuffered(t.src_long, t.size, 4096, src_hash_out);
            }
            return true;
        }
        if (!opts.resume) DeleteFileW(part_long.c_str());
        if (!is_transient_net_error(err_out)) return false;
    }
    return false;
}

// Pipeline 2: Windows 11 IoRing batched small-file copier
// Batches up to 32 small files (<= 256 KB) into single SubmitIoRing read + write kernel transitions!
static void copy_small_batch_ioring(
    const std::vector<FileTask>& batch,
    const CopyOptions& opts,
    CopyStats& stats,
    std::mutex& err_mtx,
    std::vector<CopyErrorItem>& err_list,
    std::atomic<bool>* cancel,
    BandwidthThrottle* throttle,
    HardlinkTable* hardlinks
) {
#ifdef STARCOPY_XP
    for (const auto& t : batch) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;
        if (should_skip_by_mode(t, opts.mode, opts.conflict)) {
            stats.files_skipped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        FileIdKey hl_key{};
        int hl_state = (opts.preserve_hardlinks && hardlinks) ? hardlinks->begin_link(t.src_long, t.dst_long, hl_key) : 0;
        if (hl_state == 1) {
            stats.files_copied.fetch_add(1, std::memory_order_relaxed);
            stats.count_hardlinks.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        uint64_t sh = 0; DWORD err = 0;
        bool ok = copy_file_buffered(t, stats, opts.verify, sh, err, cancel, throttle);
        if (hl_state == 2) hardlinks->mark_ready(hl_key, ok);
        if (ok) {
            apply_ntfs_extras(t, opts);
            stats.files_copied.fetch_add(1, std::memory_order_relaxed);
            if (opts.verify) {
                uint64_t dh = 0;
                if (hash_file_unbuffered(t.dst_long, t.size, 4096, dh) && dh == sh) stats.verified_ok.fetch_add(1, std::memory_order_relaxed);
                else { stats.verified_fail.fetch_add(1, std::memory_order_relaxed); stats.errors.fetch_add(1, std::memory_order_relaxed); }
            }
            if (opts.mode == CopyMode::Move) DeleteFileW(t.src_long.c_str());
        } else {
            stats.errors.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> g(err_mtx);
            err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"XP buffered small-file copy failed"});
        }
    }
    return;
#else
    const auto& io = IoRingApi::get();
    HIORING ring = nullptr;
    bool use_ring = opts.use_ioring && io.available;
    if (use_ring) {
        IORING_CREATE_FLAGS flags{};
        flags.Required = IORING_CREATE_REQUIRED_FLAGS_NONE;
        flags.Advisory = kIoRingSkipBuilderChecks;
        if (FAILED(io.CreateIoRing(io.max_version, flags, 64, 64, &ring))) {
            use_ring = false;
            ring = nullptr;
        }
    }

    constexpr size_t kMaxBatchFiles = 32;
    constexpr uint64_t kIoRingSingleShotLimit = 256 * 1024; // <= 256 KB copied in one batched SQE

    size_t pos = 0;
    while (pos < batch.size()) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;

        // Collect a sub-batch of eligible small non-zero files for IoRing
        struct Slot {
            const FileTask* task{nullptr};
            HANDLE hSrc{INVALID_HANDLE_VALUE};
            HANDLE hDst{INVALID_HANDLE_VALUE};
            std::vector<uint8_t> data;
            uint64_t src_hash{0};
            bool read_ok{false};
            bool write_ok{false};
        };
        std::vector<Slot> ring_slots;
        ring_slots.reserve(kMaxBatchFiles);

        while (pos < batch.size() && ring_slots.size() < kMaxBatchFiles) {
            const FileTask& t = batch[pos++];
            if (should_skip_by_mode(t, opts.mode, opts.conflict)) {
                stats.files_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            FileIdKey hl_key{};
            int hl_state = (opts.preserve_hardlinks && hardlinks) ? hardlinks->begin_link(t.src_long, t.dst_long, hl_key) : 0;
            if (hl_state == 1) {
                stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                stats.count_hardlinks.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (hl_state == 2 || !use_ring || t.size == 0 || t.size > kIoRingSingleShotLimit) {
                uint64_t sh = 0;
                DWORD err = 0;
                bool ok = copy_file_buffered(t, stats, opts.verify, sh, err, cancel, throttle);
                if (hl_state == 2) hardlinks->mark_ready(hl_key, ok);
                if (ok) {
                    apply_ntfs_extras(t, opts);
                    stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                    if (opts.verify) {
                        uint64_t dh = 0;
                        if (hash_file_unbuffered(t.dst_long, t.size, 4096, dh) && dh == sh) {
                            stats.verified_ok.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            stats.verified_fail.fetch_add(1, std::memory_order_relaxed);
                            stats.errors.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    if (opts.mode == CopyMode::Move) DeleteFileW(t.src_long.c_str());
                } else {
                    stats.errors.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> g(err_mtx);
                    err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"Buffered small-file copy failed"});
                }
                continue;
            }

            HANDLE hSrc = CreateFileW(t.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (hSrc == INVALID_HANDLE_VALUE) {
                DWORD err = GetLastError();
                stats.errors.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> g(err_mtx);
                err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"Open source failed"});
                continue;
            }

            Slot s;
            s.task = &t;
            s.hSrc = hSrc;
            s.data.resize(static_cast<size_t>(t.size));
            ring_slots.push_back(std::move(s));
        }

        if (ring_slots.empty()) continue;

        stats.active_pipeline.store(3, std::memory_order_relaxed);

        // Phase 1: Batch-submit ALL reads in a single IoRing syscall!
        UINT32 queued_reads = 0;
        for (size_t i = 0; i < ring_slots.size(); ++i) {
            HRESULT hr = io.BuildIoRingReadFile(
                ring,
                IoRingHandleRefFromHandle(ring_slots[i].hSrc),
                IoRingBufferRefFromPointer(ring_slots[i].data.data()),
                static_cast<UINT32>(ring_slots[i].data.size()),
                0,
                static_cast<UINT_PTR>(i),
                IOSQE_FLAGS_NONE
            );
            if (SUCCEEDED(hr)) ++queued_reads;
        }
        if (queued_reads > 0) {
            UINT32 submitted = 0;
            io.SubmitIoRing(ring, queued_reads, INFINITE, &submitted);
            IORING_CQE cqe{};
            while (io.PopIoRingCompletion(ring, &cqe) == S_OK) {
                size_t idx = static_cast<size_t>(cqe.UserData);
                if (idx < ring_slots.size() && SUCCEEDED(cqe.ResultCode) && cqe.Information == ring_slots[idx].data.size()) {
                    ring_slots[idx].read_ok = true;
                }
            }
        }
        for (auto& s : ring_slots) {
            if (s.hSrc != INVALID_HANDLE_VALUE) { CloseHandle(s.hSrc); s.hSrc = INVALID_HANDLE_VALUE; }
            if (s.read_ok && opts.verify) {
                XxHash64 h;
                h.update(s.data.data(), s.data.size());
                s.src_hash = h.digest();
            }
        }

        // Phase 2: Open destinations + preallocate + batch-submit ALL writes in a single IoRing syscall!
        UINT32 queued_writes = 0;
        for (size_t i = 0; i < ring_slots.size(); ++i) {
            if (!ring_slots[i].read_ok) continue;
            const FileTask& t = *ring_slots[i].task;
            clear_readonly_if_exists(t.dst_long);
            HANDLE hDst = CreateFileW(t.dst_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0,
                                      nullptr, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED, nullptr);
            if (hDst == INVALID_HANDLE_VALUE) {
                DWORD err = GetLastError();
                stats.errors.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> g(err_mtx);
                err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"Create destination failed"});
                continue;
            }
            FILE_END_OF_FILE_INFO eof{};
            eof.EndOfFile.QuadPart = static_cast<LONGLONG>(t.size);
            SetFileInformationByHandle(hDst, FileEndOfFileInfo, &eof, sizeof(eof));
            ring_slots[i].hDst = hDst;

            HRESULT hr = io.BuildIoRingWriteFile(
                ring,
                IoRingHandleRefFromHandle(hDst),
                IoRingBufferRefFromPointer(ring_slots[i].data.data()),
                static_cast<UINT32>(ring_slots[i].data.size()),
                0,
                FILE_WRITE_FLAGS_NONE,
                static_cast<UINT_PTR>(i),
                IOSQE_FLAGS_NONE
            );
            if (SUCCEEDED(hr)) ++queued_writes;
        }
        if (queued_writes > 0) {
            UINT32 submitted = 0;
            io.SubmitIoRing(ring, queued_writes, INFINITE, &submitted);
            IORING_CQE cqe{};
            while (io.PopIoRingCompletion(ring, &cqe) == S_OK) {
                size_t idx = static_cast<size_t>(cqe.UserData);
                if (idx < ring_slots.size() && SUCCEEDED(cqe.ResultCode) && cqe.Information == ring_slots[idx].data.size()) {
                    ring_slots[idx].write_ok = true;
                }
            }
        }

        // Phase 3: Apply timestamps/attributes on open handles & close
        for (auto& s : ring_slots) {
            const FileTask& t = *s.task;
            if (s.hDst != INVALID_HANDLE_VALUE) {
                if (s.write_ok) apply_basic_info(s.hDst, t);
                CloseHandle(s.hDst);
                s.hDst = INVALID_HANDLE_VALUE;
            }
            if (s.write_ok) {
                apply_ntfs_extras(t, opts);
                stats.count_ioring.fetch_add(1, std::memory_order_relaxed);
                stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                stats.bytes_copied.fetch_add(t.size, std::memory_order_relaxed);
                if (throttle) throttle->pace(t.size, cancel);
                if (opts.verify) {
                    uint64_t dh = 0;
                    if (hash_file_unbuffered(t.dst_long, t.size, 4096, dh) && dh == s.src_hash) {
                        stats.verified_ok.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        stats.verified_fail.fetch_add(1, std::memory_order_relaxed);
                        stats.errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (opts.mode == CopyMode::Move) DeleteFileW(t.src_long.c_str());
            } else {
                uint64_t sh = 0;
                DWORD err = 0;
                if (copy_file_buffered(t, stats, opts.verify, sh, err, cancel, throttle)) {
                    apply_ntfs_extras(t, opts);
                    stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                    if (opts.verify) {
                        uint64_t dh = 0;
                        if (hash_file_unbuffered(t.dst_long, t.size, 4096, dh) && dh == sh) {
                            stats.verified_ok.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            stats.verified_fail.fetch_add(1, std::memory_order_relaxed);
                            stats.errors.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    if (opts.mode == CopyMode::Move) DeleteFileW(t.src_long.c_str());
                } else {
                    stats.errors.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> g(err_mtx);
                    err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"IoRing + fallback copy failed"});
                }
            }
        }
    }

    if (ring) io.CloseIoRing(ring);
#endif
}

static bool delete_tree_fast(const std::wstring& path_long, CopyStats& stats, std::mutex& err_mtx, std::vector<CopyErrorItem>& err_list) {
    DWORD attr = GetFileAttributesW(path_long.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return true;

    if (attr & FILE_ATTRIBUTE_READONLY) {
        SetFileAttributesW(path_long.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    // Never recurse into directory junctions/symlinks; unlink the link directly
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            if (!RemoveDirectoryW(path_long.c_str())) {
                stats.errors.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        } else if (!DeleteFileW(path_long.c_str())) {
            stats.errors.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        stats.files_copied.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        WIN32_FIND_DATAW fd{};
        std::wstring pat = join_path(path_long, L"*");
        HANDLE hf = xp_find_first_file(pat, fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                delete_tree_fast(join_path(path_long, fd.cFileName), stats, err_mtx, err_list);
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        if (!RemoveDirectoryW(path_long.c_str())) {
            DWORD e = GetLastError();
            stats.errors.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> g(err_mtx);
            err_list.push_back({strip_long_prefix(path_long), L"", e, L"RemoveDirectory failed"});
            return false;
        }
        return true;
    }

    if (!DeleteFileW(path_long.c_str())) {
        DWORD e = GetLastError();
        stats.errors.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(err_mtx);
        err_list.push_back({strip_long_prefix(path_long), L"", e, L"DeleteFile failed"});
        return false;
    }
    stats.files_copied.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace

CopyResult CopyEngine::execute(
    const std::vector<std::wstring>& sources,
    const std::wstring& destination,
    const std::vector<std::wstring>& dest_names,
    const CopyOptions& opts,
    ProgressCallback on_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<bool>* pause_flag,
    LiveProgressCallback on_live_progress,
    std::atomic<uint32_t>* live_limit_mbps,
    std::atomic<bool>* run_now_flag
) {
    CopyResult res;
    auto t0 = std::chrono::steady_clock::now();

    if (sources.empty()) {
        res.hr = E_INVALIDARG;
        return res;
    }

    CopyStats stats;
    std::mutex err_mtx;
    std::vector<CopyErrorItem> err_list;

    // Optional TrustedInstaller / SeBackupPrivilege elevation
    TrustedInstallerContext ti_ctx;
    if (opts.trusted_installer) {
        ti_ctx.acquire(res.elevation_status);
    } else if (is_process_elevated()) {
        enable_backup_restore_privileges();
    }
    TrustedInstallerContext::ThreadGuard main_ti_guard(&ti_ctx);

    // Delete mode
    if (opts.mode == CopyMode::Delete) {
        for (const auto& s : sources) {
            delete_tree_fast(to_long_path(s), stats, err_mtx, err_list);
        }
        auto t1 = std::chrono::steady_clock::now();
        res.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
        res.files_copied = stats.files_copied.load();
        res.errors = stats.errors.load();
        res.error_list = std::move(err_list);
        res.hr = (res.errors == 0) ? S_OK : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        return res;
    }

    res.src_topo = probe_volume_topology(sources[0]);
    res.dst_topo = probe_volume_topology(destination);

    std::atomic<bool> queued_waiting{false};
    std::mutex cur_file_mtx;
    std::wstring current_file_name;
    uint64_t current_file_total = 0;
    uint64_t current_file_base = 0;
    auto set_current_file = [&](const std::wstring& long_path, uint64_t fsize) {
        std::lock_guard<std::mutex> g(cur_file_mtx);
        current_file_name = base_name(long_path);
        current_file_total = fsize;
        current_file_base = stats.bytes_copied.load(std::memory_order_relaxed);
    };

    // Start progress reporter BEFORE acquiring disk scheduler so UI can display "Queued behind Disk X" + Run Now!
    std::atomic<bool> stop_progress{false};
    std::thread progress_thread;
    if (on_progress || on_live_progress) {
        progress_thread = std::thread([&]() {
            while (!stop_progress.load(std::memory_order_relaxed)) {
                Sleep(50);
                auto now = std::chrono::steady_clock::now();
                uint64_t ems = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
                double sec = static_cast<double>(ems) / 1000.0;
                uint64_t bdone = stats.bytes_copied.load(std::memory_order_relaxed);
                ProgressPayload p{};
                p.files_done = stats.files_copied.load(std::memory_order_relaxed) + stats.files_skipped.load(std::memory_order_relaxed);
                p.files_total = stats.files_discovered.load(std::memory_order_relaxed);
                p.bytes_done = bdone;
                p.bytes_total = stats.bytes_discovered.load(std::memory_order_relaxed);
                p.speed_bps = (sec > 0.05) ? static_cast<uint64_t>(static_cast<double>(bdone) / sec) : 0;
                p.active_pipeline = stats.active_pipeline.load(std::memory_order_relaxed);
                if (on_progress) on_progress(p);
                if (on_live_progress) {
                    LiveProgress lp;
                    lp.wire = p;
                    lp.elapsed_ms = ems;
                    lp.queued_waiting = queued_waiting.load(std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> g(cur_file_mtx);
                        lp.current_file = lp.queued_waiting ? L"Waiting for busy physical disk..." : current_file_name;
                        lp.file_bytes_total = current_file_total;
                        uint64_t delta = (bdone >= current_file_base) ? (bdone - current_file_base) : 0;
                        lp.file_bytes_done = (current_file_total > 0) ? std::min<uint64_t>(delta, current_file_total) : 0;
                    }
                    double mbps = static_cast<double>(p.speed_bps) / (1024.0 * 1024.0);
                    lp.bottleneck_hint = lp.queued_waiting
                        ? L"Queued on shared physical disk (click Run Now to override)"
                        : diagnose_bottleneck_hint(res.src_topo, res.dst_topo, (ems > 300) ? mbps : -1.0);
                    on_live_progress(lp);
                }
            }
        });
    }

    // Acquire per-physical-disk smart scheduler locks (serializes overlapping jobs on same disk, overridable via Run Now)
    auto disk_guard = PhysicalDiskScheduler::get().acquire(res.src_topo, res.dst_topo, &queued_waiting, run_now_flag, cancel_flag);
    BandwidthThrottle throttle(opts.limit_mbps, live_limit_mbps);
    HardlinkTable hardlinks;

    std::wstring dst_root_long = to_long_path(destination);
    bool dst_exists_as_dir = false;
    {
        DWORD da = GetFileAttributesW(dst_root_long.c_str());
        if (da != INVALID_FILE_ATTRIBUTES && (da & FILE_ATTRIBUTE_DIRECTORY)) {
            dst_exists_as_dir = true;
        }
    }
    bool dst_is_dir = dst_exists_as_dir || (sources.size() > 1) ||
                      (!destination.empty() && (destination.back() == L'\\' || destination.back() == L'/'));
    if (dst_is_dir) {
        ensure_directories(dst_root_long);
    } else {
        ensure_directories(parent_dir(dst_root_long));
    }

    // Fast same-volume Move shortcut (instant metadata rename)
    if (opts.mode == CopyMode::Move && opts.conflict == ConflictPolicy::Overwrite &&
        same_volume(res.src_topo, res.dst_topo) && !opts.verify &&
        opts.include_patterns.empty() && opts.exclude_patterns.empty()) {
        bool all_moved = true;
        for (size_t i = 0; i < sources.size(); ++i) {
            std::wstring s_long = to_long_path(sources[i]);
            std::wstring target = dst_is_dir
                ? join_path(dst_root_long, (i < dest_names.size() && !dest_names[i].empty()) ? dest_names[i] : base_name(s_long))
                : dst_root_long;
            if (MoveFileExW(s_long.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                stats.count_zerocopy.fetch_add(1, std::memory_order_relaxed);
            } else {
                all_moved = false;
                break;
            }
        }
        if (all_moved) {
            stop_progress.store(true, std::memory_order_relaxed);
            if (progress_thread.joinable()) progress_thread.join();
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
            res.files_copied = stats.files_copied.load();
            res.count_zerocopy = stats.count_zerocopy.load();
            res.bottleneck_hint = L"Instant same-volume metadata rename";
            return res;
        }
    }

    // Concurrent streaming queues: small files -> IoRing worker pool; large files -> unbuffered ring pipeline
    std::mutex small_mtx, large_mtx, dir_mtx;
    std::condition_variable small_cv, large_cv;
    std::deque<FileTask> small_q, large_q;
    std::vector<DirTimeRecord> dir_times;
    std::vector<std::wstring> move_src_dirs;
    std::atomic<bool> enum_done{false};

    // Determine small-file worker count based on media & CPU
    uint32_t hw = std::max(2u, std::thread::hardware_concurrency());
    uint32_t small_workers = opts.threads;
    if (small_workers == 0) {
        if (res.src_topo.is_network || res.dst_topo.is_network) {
            small_workers = 8; // Hide SMB/UNC network RTT latency with parallel workers!
        } else if (!res.dst_topo.is_ssd || !res.src_topo.is_ssd) {
            small_workers = 2; // Don't thrash HDDs
        } else if (res.src_topo.media == MediaKind::UsbSsd || res.dst_topo.media == MediaKind::UsbSsd) {
            small_workers = 4;
        } else {
            small_workers = std::clamp(hw, 4u, 8u);
        }
    }

    // Launch small-file IoRing worker pool (starts copying immediately as enumerator streams files!)
    std::vector<std::thread> small_pool;
    for (uint32_t w = 0; w < small_workers; ++w) {
        small_pool.emplace_back([&]() {
            TrustedInstallerContext::ThreadGuard worker_ti(&ti_ctx);
            std::vector<FileTask> local_batch;
            local_batch.reserve(32);
            while (true) {
                local_batch.clear();
                {
                    std::unique_lock<std::mutex> lk(small_mtx);
                    small_cv.wait(lk, [&]() { return !small_q.empty() || enum_done.load(std::memory_order_relaxed); });
                    if (small_q.empty() && enum_done.load(std::memory_order_relaxed)) break;
                    while (!small_q.empty() && local_batch.size() < 32) {
                        local_batch.push_back(std::move(small_q.front()));
                        small_q.pop_front();
                    }
                }
                if (!local_batch.empty()) {
                    set_current_file(local_batch.front().src_long, local_batch.front().size);
                    while (pause_flag && pause_flag->load(std::memory_order_relaxed) &&
                           !(cancel_flag && cancel_flag->load(std::memory_order_relaxed))) {
                        Sleep(30);
                    }
                    copy_small_batch_ioring(local_batch, opts, stats, err_mtx, err_list, cancel_flag, &throttle, &hardlinks);
                }
            }
        });
    }

    // Launch dedicated large-file pipeline worker (1 at a time to maximize sequential throughput & ring buffer size)
    std::thread large_worker([&]() {
        TrustedInstallerContext::ThreadGuard worker_ti(&ti_ctx);
        const DWORD verify_align = std::max<DWORD>({res.dst_topo.physical_sector, 4096u});
        while (true) {
            FileTask t;
            {
                std::unique_lock<std::mutex> lk(large_mtx);
                large_cv.wait(lk, [&]() { return !large_q.empty() || enum_done.load(std::memory_order_relaxed); });
                if (large_q.empty() && enum_done.load(std::memory_order_relaxed)) break;
                t = std::move(large_q.front());
                large_q.pop_front();
            }
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
            set_current_file(t.src_long, t.size);
            if (should_skip_by_mode(t, opts.mode, opts.conflict)) {
                stats.files_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            uint64_t src_hash = 0;
            DWORD err = 0;
            bool ok = false;

            FileIdKey hl_key{};
            int hl_state = opts.preserve_hardlinks ? hardlinks.begin_link(t.src_long, t.dst_long, hl_key) : 0;
            if (hl_state == 1) {
                stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                stats.count_hardlinks.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (opts.preserve_sparse && (t.attrs & FILE_ATTRIBUTE_SPARSE_FILE)) {
                uint64_t sp_bytes = 0;
                if (copy_ntfs_sparse_file(t.src_long, t.dst_long, t.size, sp_bytes, err)) {
                    HANDLE hm = CreateFileW(t.dst_long.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, 0, nullptr);
                    if (hm != INVALID_HANDLE_VALUE) { apply_basic_info(hm, t); CloseHandle(hm); }
                    apply_ntfs_extras(t, opts);
                    stats.bytes_copied.fetch_add(sp_bytes, std::memory_order_relaxed);
                    stats.count_sparse.fetch_add(1, std::memory_order_relaxed);
                    if (opts.verify) hash_file_unbuffered(t.src_long, t.size, verify_align, src_hash);
                    ok = true;
                }
            }
            if (!ok) {
                if (opts.use_zerocopy && !opts.resume && try_zero_copy_clone(t, res.src_topo, res.dst_topo, stats, opts.verify, src_hash)) {
                    apply_ntfs_extras(t, opts);
                    ok = true;
                } else if (res.src_topo.is_network || res.dst_topo.is_network) {
                    ok = copy_large_file_network_async(t, opts, stats, src_hash, err, cancel_flag, pause_flag, &throttle);
                } else if (opts.use_unbuffered) {
                    ok = copy_large_file_unbuffered(t, res.src_topo, res.dst_topo, opts, stats, src_hash, err, cancel_flag, pause_flag, &throttle);
                } else {
                    ok = copy_file_buffered(t, stats, opts.verify, src_hash, err, cancel_flag, &throttle);
                    if (ok) apply_ntfs_extras(t, opts);
                }
            }
            if (hl_state == 2) hardlinks.mark_ready(hl_key, ok);

            if (ok) {
                stats.files_copied.fetch_add(1, std::memory_order_relaxed);
                if (opts.verify) {
                    uint64_t dst_hash = 0;
                    if (hash_file_unbuffered(t.dst_long, t.size, verify_align, dst_hash) && dst_hash == src_hash) {
                        stats.verified_ok.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        stats.verified_fail.fetch_add(1, std::memory_order_relaxed);
                        stats.errors.fetch_add(1, std::memory_order_relaxed);
                        std::lock_guard<std::mutex> g(err_mtx);
                        err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), ERROR_CRC, L"Unbuffered verification hash mismatch"});
                    }
                }
                if (opts.mode == CopyMode::Move) DeleteFileW(t.src_long.c_str());
            } else {
                stats.errors.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> g(err_mtx);
                err_list.push_back({strip_long_prefix(t.src_long), strip_long_prefix(t.dst_long), err, L"Large-file copy failed"});
            }
        }
    });

    // Streaming recursive directory enumerator (FIND_FIRST_EX_LARGE_FETCH)
    std::function<void(const std::wstring&, const std::wstring&)> walk_dir =
        [&](const std::wstring& s_dir, const std::wstring& d_dir) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) return;
            ensure_directories(d_dir);
            stats.dirs_created.fetch_add(1, std::memory_order_relaxed);

            std::unordered_set<std::wstring> seen_names_lower;
            WIN32_FIND_DATAW fd{};
            std::wstring pat = join_path(s_dir, L"*");
            HANDLE hf = xp_find_first_file(pat, fd);
            if (hf == INVALID_HANDLE_VALUE) {
                DWORD err = GetLastError();
                stats.errors.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> g(err_mtx);
                err_list.push_back({strip_long_prefix(s_dir), strip_long_prefix(d_dir), err, L"Directory enumeration failed"});
                return;
            }

            do {
                if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

                if (opts.mode == CopyMode::Sync) {
                    std::wstring low = fd.cFileName;
                    for (auto& c : low) c = static_cast<wchar_t>(std::towlower(c));
                    seen_names_lower.insert(std::move(low));
                }

                std::wstring child_s = join_path(s_dir, fd.cFileName);
                std::wstring child_d = join_path(d_dir, fd.cFileName);
                bool is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (is_reparse) continue;
                    // Exclude directory names matching --exclude (e.g. "node_modules", ".git")
                    if (!opts.exclude_patterns.empty() && !matches_filters(fd.cFileName, {}, opts.exclude_patterns)) {
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> g(dir_mtx);
                        dir_times.push_back({child_d, fd.ftCreationTime, fd.ftLastAccessTime, fd.ftLastWriteTime, fd.dwFileAttributes});
                    }
                    walk_dir(child_s, child_d);
                    if (opts.mode == CopyMode::Move) move_src_dirs.push_back(child_s);
                } else {
                    if ((!opts.include_patterns.empty() || !opts.exclude_patterns.empty()) &&
                        !matches_filters(fd.cFileName, opts.include_patterns, opts.exclude_patterns)) {
                        continue;
                    }
                    FileTask ft;
                    ft.src_long = std::move(child_s);
                    ft.dst_long = (opts.conflict == ConflictPolicy::Rename)
                        ? resolve_unique_rename_path(child_d)
                        : std::move(child_d);
                    ft.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    ft.attrs = fd.dwFileAttributes;
                    ft.ctime = fd.ftCreationTime;
                    ft.atime = fd.ftLastAccessTime;
                    ft.mtime = fd.ftLastWriteTime;
                    ft.is_reparse = is_reparse;

                    stats.files_discovered.fetch_add(1, std::memory_order_relaxed);
                    stats.bytes_discovered.fetch_add(ft.size, std::memory_order_relaxed);

                    if (ft.size >= opts.large_file_threshold) {
                        {
                            std::lock_guard<std::mutex> lk(large_mtx);
                            large_q.push_back(std::move(ft));
                        }
                        large_cv.notify_one();
                    } else {
                        {
                            std::lock_guard<std::mutex> lk(small_mtx);
                            small_q.push_back(std::move(ft));
                        }
                        small_cv.notify_one();
                    }
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);

            // Sync mode: remove extraneous destination entries not present in source
            if (opts.mode == CopyMode::Sync && !(cancel_flag && cancel_flag->load(std::memory_order_relaxed))) {
                WIN32_FIND_DATAW dfd{};
                std::wstring dpat = join_path(d_dir, L"*");
                HANDLE dhf = xp_find_first_file(dpat, dfd);
                if (dhf != INVALID_HANDLE_VALUE) {
                    do {
                        if (wcscmp(dfd.cFileName, L".") == 0 || wcscmp(dfd.cFileName, L"..") == 0) continue;
                        std::wstring low = dfd.cFileName;
                        for (auto& c : low) c = static_cast<wchar_t>(std::towlower(c));
                        if (seen_names_lower.find(low) == seen_names_lower.end()) {
                            delete_tree_fast(join_path(d_dir, dfd.cFileName), stats, err_mtx, err_list);
                        }
                    } while (FindNextFileW(dhf, &dfd));
                    FindClose(dhf);
                }
            }
        };

    // Enqueue all top-level sources
    for (size_t i = 0; i < sources.size(); ++i) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        std::wstring s_long = to_long_path(sources[i]);
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(s_long.c_str(), GetFileExInfoStandard, &info)) {
            DWORD err = GetLastError();
            stats.errors.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> g(err_mtx);
            err_list.push_back({strip_long_prefix(s_long), L"", err, L"Source not found"});
            continue;
        }

        std::wstring name_override = (i < dest_names.size() && !dest_names[i].empty()) ? dest_names[i] : base_name(s_long);
        if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            bool dst_has_trailing_slash = !destination.empty() && (destination.back() == L'\\' || destination.back() == L'/');
            bool mirror_in_place = (opts.mode == CopyMode::Sync) && (sources.size() == 1) && !dst_has_trailing_slash;
            std::wstring target_dir = (dst_is_dir && !mirror_in_place) ? join_path(dst_root_long, name_override) : dst_root_long;
            {
                std::lock_guard<std::mutex> g(dir_mtx);
                dir_times.push_back({target_dir, info.ftCreationTime, info.ftLastAccessTime, info.ftLastWriteTime, info.dwFileAttributes});
            }
            walk_dir(s_long, target_dir);
            if (opts.mode == CopyMode::Move) move_src_dirs.push_back(s_long);
        } else {
            FileTask ft;
            ft.src_long = s_long;
            std::wstring raw_dst = dst_is_dir ? join_path(dst_root_long, name_override) : dst_root_long;
            ft.dst_long = (opts.conflict == ConflictPolicy::Rename) ? resolve_unique_rename_path(raw_dst) : std::move(raw_dst);
            ft.size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            ft.attrs = info.dwFileAttributes;
            ft.ctime = info.ftCreationTime;
            ft.atime = info.ftLastAccessTime;
            ft.mtime = info.ftLastWriteTime;
            ft.is_reparse = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

            stats.files_discovered.fetch_add(1, std::memory_order_relaxed);
            stats.bytes_discovered.fetch_add(ft.size, std::memory_order_relaxed);

            if (ft.size >= opts.large_file_threshold) {
                {
                    std::lock_guard<std::mutex> lk(large_mtx);
                    large_q.push_back(std::move(ft));
                }
                large_cv.notify_one();
            } else {
                {
                    std::lock_guard<std::mutex> lk(small_mtx);
                    small_q.push_back(std::move(ft));
                }
                small_cv.notify_one();
            }
        }
    }

    enum_done.store(true, std::memory_order_relaxed);
    small_cv.notify_all();
    large_cv.notify_all();

    for (auto& th : small_pool) th.join();
    large_worker.join();

    // Restore directory timestamps post-order (deepest first so parent writes don't clobber mtime)
    for (auto it = dir_times.rbegin(); it != dir_times.rend(); ++it) {
        HANDLE hd = CreateFileW(it->dst_long.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (hd != INVALID_HANDLE_VALUE) {
            DWORD attrs = it->attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
            xp_set_file_basic(hd, it->dst_long, it->ctime, it->atime, it->mtime, attrs);
            CloseHandle(hd);
        }
    }

    // Move mode: clean up now-empty source directories if zero errors
    if (opts.mode == CopyMode::Move && stats.errors.load() == 0) {
        for (const auto& d : move_src_dirs) {
            RemoveDirectoryW(d.c_str());
        }
    }

    stop_progress.store(true, std::memory_order_relaxed);
    if (progress_thread.joinable()) progress_thread.join();

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    res.files_copied     = stats.files_copied.load();
    res.files_skipped    = stats.files_skipped.load();
    res.dirs_created     = stats.dirs_created.load();
    res.bytes_copied     = stats.bytes_copied.load();
    res.errors           = stats.errors.load();
    res.verified_ok      = stats.verified_ok.load();
    res.verified_fail    = stats.verified_fail.load();
    res.count_zerocopy   = stats.count_zerocopy.load();
    res.count_unbuffered = stats.count_unbuffered.load();
    res.count_ioring     = stats.count_ioring.load();
    res.count_buffered   = stats.count_buffered.load();
    res.count_resumed    = stats.count_resumed.load();
    res.count_hardlinks  = stats.count_hardlinks.load();
    res.count_sparse     = stats.count_sparse.load();
    res.error_list       = std::move(err_list);

    double sec = static_cast<double>(std::max<uint64_t>(res.elapsed_ms, 1)) / 1000.0;
    double mbps = (static_cast<double>(res.bytes_copied) / (1024.0 * 1024.0)) / sec;
    res.bottleneck_hint = diagnose_bottleneck_hint(res.src_topo, res.dst_topo, mbps);

    if (cancel_flag && cancel_flag->load()) {
        res.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
    } else if (res.errors > 0) {
        res.hr = HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    } else {
        res.hr = S_OK;
    }
    return res;
}

} // namespace sc
