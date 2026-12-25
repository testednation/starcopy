#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace sc {

static constexpr const wchar_t* kPipeName = L"\\\\.\\pipe\\StarCopy.v1";
static constexpr uint32_t kProtocolMagic = 0x53544350; // 'STCP'
static constexpr uint32_t kProtocolVersion = 1;

enum class CopyMode : uint32_t {
    Force = 0,
    DiffNoOverwrite = 1,
    DiffSizeDate = 2,
    DiffNewer = 3,
    Sync = 4,
    Move = 5,
    Delete = 6,
};

enum JobFlags : uint32_t {
    kFlagNone          = 0,
    kFlagVerify        = 1u << 0,
    kFlagSilent        = 1u << 1,
    kFlagNoUnbuffered  = 1u << 2,
    kFlagNoIoRing      = 1u << 3,
    kFlagNoZeroCopy    = 1u << 4,
    kFlagPreserveAcl   = 1u << 5,
};

enum class MsgType : uint32_t {
    SubmitJob = 1,
    Progress  = 2,
    Complete  = 3,
    Ping      = 4,
    Pong      = 5,
};

#pragma pack(push, 1)
struct MsgHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t type;
    uint32_t payload_bytes;
};

struct ProgressPayload {
    uint64_t files_done;
    uint64_t files_total;
    uint64_t bytes_done;
    uint64_t bytes_total;
    uint64_t speed_bps;
    uint32_t active_pipeline; // 0=init, 1=zerocopy, 2=unbuffered, 3=ioring, 4=buffered
    uint32_t reserved;
};

struct CompletePayload {
    int32_t  hresult;
    uint32_t errors;
    uint64_t files_copied;
    uint64_t files_skipped;
    uint64_t bytes_copied;
    uint64_t elapsed_ms;
    uint32_t verified_ok;
    uint32_t verified_fail;
};
#pragma pack(pop)

inline bool write_all(HANDLE h, const void* buf, uint32_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    uint32_t sent = 0;
    while (sent < len) {
        DWORD wr = 0;
        if (!WriteFile(h, p + sent, len - sent, &wr, nullptr) || wr == 0) return false;
        sent += wr;
    }
    return true;
}

inline bool read_all(HANDLE h, void* buf, uint32_t len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    uint32_t got = 0;
    while (got < len) {
        DWORD rd = 0;
        if (!ReadFile(h, p + got, len - got, &rd, nullptr) || rd == 0) return false;
        got += rd;
    }
    return true;
}

inline void append_u32(std::vector<uint8_t>& out, uint32_t v) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), b, b + sizeof(v));
}

inline void append_wstr(std::vector<uint8_t>& out, const std::wstring& s) {
    uint32_t chars = static_cast<uint32_t>(s.size());
    append_u32(out, chars);
    if (chars > 0) {
        const uint8_t* b = reinterpret_cast<const uint8_t*>(s.data());
        out.insert(out.end(), b, b + chars * sizeof(wchar_t));
    }
}

inline bool parse_u32(const uint8_t* data, size_t len, size_t& off, uint32_t& v) {
    if (off + sizeof(uint32_t) > len) return false;
    std::memcpy(&v, data + off, sizeof(uint32_t));
    off += sizeof(uint32_t);
    return true;
}

inline bool parse_wstr(const uint8_t* data, size_t len, size_t& off, std::wstring& out) {
    uint32_t chars = 0;
    if (!parse_u32(data, len, off, chars)) return false;
    size_t bytes = static_cast<size_t>(chars) * sizeof(wchar_t);
    if (off + bytes > len) return false;
    out.assign(reinterpret_cast<const wchar_t*>(data + off), chars);
    off += bytes;
    return true;
}

struct WireJobRequest {
    CopyMode mode{CopyMode::Force};
    uint32_t flags{kFlagNone};
    std::wstring destination;
    std::vector<std::wstring> sources;
    std::vector<std::wstring> dest_names; // optional per-source target filename override

    std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> buf;
        append_u32(buf, static_cast<uint32_t>(mode));
        append_u32(buf, flags);
        append_wstr(buf, destination);
        append_u32(buf, static_cast<uint32_t>(sources.size()));
        for (size_t i = 0; i < sources.size(); ++i) {
            append_wstr(buf, sources[i]);
            append_wstr(buf, (i < dest_names.size()) ? dest_names[i] : L"");
        }
        return buf;
    }

    bool deserialize(const uint8_t* data, size_t len) {
        size_t off = 0;
        uint32_t m = 0, count = 0;
        if (!parse_u32(data, len, off, m)) return false;
        if (!parse_u32(data, len, off, flags)) return false;
        if (!parse_wstr(data, len, off, destination)) return false;
        if (!parse_u32(data, len, off, count)) return false;
        mode = static_cast<CopyMode>(m);
        sources.clear();
        dest_names.clear();
        sources.reserve(count);
        dest_names.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            std::wstring s, n;
            if (!parse_wstr(data, len, off, s)) return false;
            if (!parse_wstr(data, len, off, n)) return false;
            sources.push_back(std::move(s));
            dest_names.push_back(std::move(n));
        }
        return true;
    }
};

} // namespace sc
