#include "peer_net.h"
#include "../common/hash_xxh.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <thread>

namespace sc {

namespace {

constexpr uint32_t kPeerMagic = 0x53435052; // 'SCPR'
constexpr uint32_t kBlockSize = 2 * 1024 * 1024; // 2 MB delta/compression block
constexpr uint32_t kPeerFlagPull = 1u; // Client pulls remote file/directory -> local disk

enum BlockKind : uint8_t {
    kBlockSkip       = 0, // Block hash matches receiver -> 0 payload bytes!
    kBlockRaw        = 1, // Uncompressed raw bytes (incompressible data)
    kBlockCompressed = 2, // Fast LZ-compressed bytes
};

#pragma pack(push, 1)
struct PeerFileReq {
    uint32_t magic;
    uint32_t path_utf8_len;
    uint64_t file_size;
    uint32_t block_size;
    uint32_t flags;
};

struct PeerBlockFrame {
    uint8_t  kind;
    uint8_t  reserved[3];
    uint32_t raw_len;
    uint32_t wire_len;
    uint64_t block_hash;
};

struct PeerFileAck {
    uint32_t ok;
    uint32_t reserved;
    uint64_t file_hash;
};
#pragma pack(pop)

void ensure_winsock() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
    });
}

void tune_socket(SOCKET s) {
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int buf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
}

bool send_all(SOCKET s, const void* buf, size_t len) {
    const char* p = static_cast<const char*>(buf);
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, p + sent, static_cast<int>(std::min<size_t>(len - sent, 1 << 20)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_all(SOCKET s, void* buf, size_t len) {
    char* p = static_cast<char*>(buf);
    size_t got = 0;
    while (got < len) {
        int n = recv(s, p + got, static_cast<int>(std::min<size_t>(len - got, 1 << 20)), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

// Ultra-fast zero-dependency LZ4-style hash-table block compressor/decompressor
// Format: sequence of tokens:
//   0x00..0x7F -> literal run of (tok + 1) bytes
//   0x80..0xFF -> match of length ((tok & 0x7F) + 4) at 16-bit LE distance (1..65535)
bool fast_lz_compress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out) {
    out.clear();
    if (src_len < 64) return false;
    // Quick entropy probe on first 4 KB: bail early for incompressible media/archives!
    size_t max_out = (src_len * 9) / 10; // Require >= 10% savings
    out.reserve(max_out + 64);

    constexpr int kHashBits = 14;
    constexpr int kHashSize = 1 << kHashBits;
    std::vector<int32_t> table(kHashSize, -1);

    auto hash4 = [](const uint8_t* p) -> uint32_t {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return (v * 2654435761u) >> (32 - kHashBits);
    };

    size_t i = 0;
    size_t lit_start = 0;
    auto flush_lits = [&](size_t end) {
        while (lit_start < end) {
            size_t run = std::min<size_t>(128, end - lit_start);
            out.push_back(static_cast<uint8_t>(run - 1));
            out.insert(out.end(), src + lit_start, src + lit_start + run);
            lit_start += run;
        }
    };

    while (i + 4 <= src_len) {
        uint32_t h = hash4(src + i);
        int32_t prev = table[h];
        table[h] = static_cast<int32_t>(i);

        if (prev >= 0 && (i - static_cast<size_t>(prev)) <= 65535 &&
            std::memcmp(src + prev, src + i, 4) == 0) {
            size_t dist = i - static_cast<size_t>(prev);
            size_t max_len = std::min<size_t>(131, src_len - i);
            size_t mlen = 4;
            while (mlen < max_len && src[prev + mlen] == src[i + mlen]) ++mlen;

            flush_lits(i);
            out.push_back(static_cast<uint8_t>(0x80u | (mlen - 4)));
            out.push_back(static_cast<uint8_t>(dist & 0xFF));
            out.push_back(static_cast<uint8_t>((dist >> 8) & 0xFF));
            i += mlen;
            lit_start = i;
        } else {
            ++i;
        }

        if (out.size() > max_out) return false;
        if (i == 4096 && out.size() > 3800) return false; // Fast skip on incompressible files!
    }
    flush_lits(src_len);
    return out.size() <= max_out;
}

bool fast_lz_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t expected_len) {
    size_t si = 0, di = 0;
    while (si < src_len) {
        uint8_t tok = src[si++];
        if ((tok & 0x80u) == 0) {
            size_t run = static_cast<size_t>(tok) + 1;
            if (si + run > src_len || di + run > expected_len) return false;
            std::memcpy(dst + di, src + si, run);
            si += run;
            di += run;
        } else {
            size_t mlen = static_cast<size_t>(tok & 0x7Fu) + 4;
            if (si + 2 > src_len) return false;
            size_t dist = static_cast<size_t>(src[si]) | (static_cast<size_t>(src[si + 1]) << 8);
            si += 2;
            if (dist == 0 || dist > di || di + mlen > expected_len) return false;
            for (size_t k = 0; k < mlen; ++k) {
                dst[di + k] = dst[di - dist + k];
            }
            di += mlen;
        }
    }
    return di == expected_len;
}

void handle_peer_client(SOCKET cs) {
    tune_socket(cs);
    std::vector<uint8_t> raw_buf(kBlockSize);
    std::vector<uint8_t> wire_buf;

    while (true) {
        PeerFileReq req{};
        if (!recv_all(cs, &req, sizeof(req)) || req.magic != kPeerMagic) break;
        if (req.path_utf8_len == 0 || req.path_utf8_len > 32768 || req.block_size == 0 || req.block_size > 16 * 1024 * 1024) break;

        std::string path_u8(req.path_utf8_len, '\0');
        if (!recv_all(cs, path_u8.data(), req.path_utf8_len)) break;

        // Bidirectional PULL mode: client requests remote file or directory -> local disk!
        if ((req.flags & kPeerFlagPull) != 0) {
            std::wstring src_root = to_long_path(utf8_to_wide(path_u8));
            struct PullEntry { std::wstring full_long; std::string rel_u8; uint64_t size; };
            std::vector<PullEntry> list;

            std::function<void(const std::wstring&, const std::wstring&)> walk_pull =
                [&](const std::wstring& dir_long, const std::wstring& rel_prefix) {
                    WIN32_FIND_DATAW fd{};
                    HANDLE hf = xp_find_first_file(join_path(dir_long, L"*"), fd);
                    if (hf == INVALID_HANDLE_VALUE) return;
                    do {
                        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                        std::wstring ch = join_path(dir_long, fd.cFileName);
                        std::wstring rel = rel_prefix.empty() ? std::wstring(fd.cFileName) : (rel_prefix + L"\\" + fd.cFileName);
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) walk_pull(ch, rel);
                        } else {
                            uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                            list.push_back({ch, wide_to_utf8(rel), sz});
                        }
                    } while (FindNextFileW(hf, &fd));
                    FindClose(hf);
                };

            WIN32_FILE_ATTRIBUTE_DATA info{};
            if (GetFileAttributesExW(src_root.c_str(), GetFileExInfoStandard, &info)) {
                if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    walk_pull(src_root, L"");
                } else {
                    uint64_t sz = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
                    list.push_back({src_root, wide_to_utf8(base_name(src_root)), sz});
                }
            }

            uint32_t file_count = static_cast<uint32_t>(list.size());
            if (!send_all(cs, &file_count, sizeof(file_count))) break;

            std::vector<uint8_t> comp_buf;
            if (raw_buf.size() < req.block_size) raw_buf.resize(req.block_size);
            bool pull_ok = true;
            for (const auto& item : list) {
                uint32_t rlen = static_cast<uint32_t>(item.rel_u8.size());
                if (!send_all(cs, &rlen, sizeof(rlen)) ||
                    !send_all(cs, item.rel_u8.data(), rlen) ||
                    !send_all(cs, &item.size, sizeof(item.size))) { pull_ok = false; break; }

                // Receive client's existing block hashes for delta sync on pull!
                uint32_t c_hash_cnt = 0;
                if (!recv_all(cs, &c_hash_cnt, sizeof(c_hash_cnt))) { pull_ok = false; break; }
                std::vector<uint64_t> c_hashes(c_hash_cnt);
                if (c_hash_cnt > 0 && !recv_all(cs, c_hashes.data(), c_hash_cnt * sizeof(uint64_t))) { pull_ok = false; break; }

                HANDLE hSrc = CreateFileW(item.full_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (hSrc == INVALID_HANDLE_VALUE) { pull_ok = false; break; }

                XxHash64 full_h;
                uint64_t nblk = (item.size == 0) ? 0 : ((item.size + req.block_size - 1) / req.block_size);
                for (uint64_t b = 0; b < nblk; ++b) {
                    DWORD to_rd = static_cast<DWORD>(std::min<uint64_t>(req.block_size, item.size - b * req.block_size));
                    DWORD rd = 0;
                    if (!ReadFile(hSrc, raw_buf.data(), to_rd, &rd, nullptr) || rd != to_rd) { pull_ok = false; break; }
                    full_h.update(raw_buf.data(), rd);
                    XxHash64 bh; bh.update(raw_buf.data(), rd);
                    uint64_t bhash = bh.digest();

                    if (b < c_hashes.size() && c_hashes[static_cast<size_t>(b)] == bhash) {
                        PeerBlockFrame bf{kBlockSkip, {0, 0, 0}, rd, 0, bhash};
                        if (!send_all(cs, &bf, sizeof(bf))) { pull_ok = false; break; }
                    } else if (fast_lz_compress(raw_buf.data(), rd, comp_buf)) {
                        PeerBlockFrame bf{kBlockCompressed, {0, 0, 0}, rd, static_cast<uint32_t>(comp_buf.size()), bhash};
                        if (!send_all(cs, &bf, sizeof(bf)) || !send_all(cs, comp_buf.data(), comp_buf.size())) { pull_ok = false; break; }
                    } else {
                        PeerBlockFrame bf{kBlockRaw, {0, 0, 0}, rd, rd, bhash};
                        if (!send_all(cs, &bf, sizeof(bf)) || !send_all(cs, raw_buf.data(), rd)) { pull_ok = false; break; }
                    }
                }
                CloseHandle(hSrc);
                if (!pull_ok) break;
                PeerFileAck ack{1, 0, full_h.digest()};
                if (!send_all(cs, &ack, sizeof(ack))) { pull_ok = false; break; }
            }
            if (!pull_ok) break;
            continue;
        }

        std::wstring dst_long = to_long_path(utf8_to_wide(path_u8));
        ensure_directories(parent_dir(dst_long));

        uint64_t num_blocks = (req.file_size == 0) ? 0 : ((req.file_size + req.block_size - 1) / req.block_size);

        // Compute existing remote block hashes for block-level delta sync!
        std::vector<uint64_t> existing_hashes;
        HANDLE hExist = CreateFileW(dst_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hExist != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER esz{};
            if (GetFileSizeEx(hExist, &esz) && esz.QuadPart > 0) {
                uint64_t eb = (static_cast<uint64_t>(esz.QuadPart) + req.block_size - 1) / req.block_size;
                uint64_t count = std::min<uint64_t>(eb, num_blocks);
                existing_hashes.resize(static_cast<size_t>(count), 0);
                if (raw_buf.size() < req.block_size) raw_buf.resize(req.block_size);
                for (uint64_t b = 0; b < count; ++b) {
                    DWORD rd = 0;
                    if (!ReadFile(hExist, raw_buf.data(), req.block_size, &rd, nullptr) || rd == 0) break;
                    XxHash64 h;
                    h.update(raw_buf.data(), rd);
                    existing_hashes[static_cast<size_t>(b)] = h.digest();
                }
            }
            CloseHandle(hExist);
        }

        uint32_t hash_count = static_cast<uint32_t>(existing_hashes.size());
        if (!send_all(cs, &hash_count, sizeof(hash_count))) break;
        if (hash_count > 0 && !send_all(cs, existing_hashes.data(), hash_count * sizeof(uint64_t))) break;

        // Open destination for writing (keep existing blocks intact when delta-syncing!)
        DWORD open_disp = (hash_count > 0) ? OPEN_ALWAYS : CREATE_ALWAYS;
        HANDLE hDst = CreateFileW(dst_long.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, open_disp, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) {
            PeerFileAck ack{0, 0, 0};
            send_all(cs, &ack, sizeof(ack));
            break;
        }

        bool ok = true;
        if (raw_buf.size() < req.block_size) raw_buf.resize(req.block_size);

        for (uint64_t b = 0; b < num_blocks; ++b) {
            PeerBlockFrame bf{};
            if (!recv_all(cs, &bf, sizeof(bf))) { ok = false; break; }
            if (bf.raw_len > req.block_size) { ok = false; break; }

            if (bf.kind == kBlockSkip) {
                continue; // Existing block already matches!
            }
            if (bf.wire_len > req.block_size + 65536) { ok = false; break; }
            wire_buf.resize(bf.wire_len);
            if (!recv_all(cs, wire_buf.data(), bf.wire_len)) { ok = false; break; }

            const uint8_t* write_ptr = nullptr;
            if (bf.kind == kBlockRaw) {
                if (bf.wire_len != bf.raw_len) { ok = false; break; }
                write_ptr = wire_buf.data();
            } else if (bf.kind == kBlockCompressed) {
                if (!fast_lz_decompress(wire_buf.data(), bf.wire_len, raw_buf.data(), bf.raw_len)) { ok = false; break; }
                write_ptr = raw_buf.data();
            } else {
                ok = false; break;
            }

            // Verify block hash before writing
            XxHash64 bh;
            bh.update(write_ptr, bf.raw_len);
            if (bh.digest() != bf.block_hash) { ok = false; break; }

            LARGE_INTEGER off{};
            off.QuadPart = static_cast<LONGLONG>(b * req.block_size);
            SetFilePointerEx(hDst, off, nullptr, FILE_BEGIN);
            DWORD wr = 0;
            if (!WriteFile(hDst, write_ptr, bf.raw_len, &wr, nullptr) || wr != bf.raw_len) { ok = false; break; }
        }

        if (ok) {
            xp_set_file_eof(hDst, req.file_size);
        }

        // Compute final full-file xxHash64 to confirm end-to-end integrity
        uint64_t final_hash = 0;
        if (ok) {
            LARGE_INTEGER zero{};
            SetFilePointerEx(hDst, zero, nullptr, FILE_BEGIN);
            XxHash64 fh;
            uint64_t rem = req.file_size;
            while (rem > 0) {
                DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, raw_buf.size()));
                DWORD rd = 0;
                if (!ReadFile(hDst, raw_buf.data(), chunk, &rd, nullptr) || rd == 0) { ok = false; break; }
                fh.update(raw_buf.data(), rd);
                rem -= rd;
            }
            final_hash = fh.digest();
        }
        CloseHandle(hDst);

        PeerFileAck ack{ok ? 1u : 0u, 0, final_hash};
        if (!send_all(cs, &ack, sizeof(ack))) break;
    }

    closesocket(cs);
}

void run_udp_beacon(uint16_t tcp_port, std::atomic<bool>* stop_flag) {
    SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (us == INVALID_SOCKET) return;
    int reuse = 1;
    setsockopt(us, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    DWORD tv = 250;
    setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    bind_addr.sin_port = htons(kPeerDiscPort);
    if (bind(us, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        closesocket(us);
        return;
    }

    char host[128] = "WindowsPC";
    gethostname(host, sizeof(host) - 1);
    char reply[256];
    int rlen = snprintf(reply, sizeof(reply), "STARCOPY_PEER_V1|%s|%u", host, tcp_port);

    char buf[128];
    while (!(stop_flag && stop_flag->load(std::memory_order_relaxed))) {
        sockaddr_in from{};
        int flen = sizeof(from);
        int n = recvfrom(us, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n > 0) {
            buf[n] = '\0';
            if (strncmp(buf, "STARCOPY_DISCOVER_V1", 20) == 0) {
                sendto(us, reply, rlen, 0, reinterpret_cast<sockaddr*>(&from), flen);
            }
        }
    }
    closesocket(us);
}

} // namespace

bool parse_peer_url(const std::wstring& s, PeerTarget& out) {
    const std::wstring prefix = L"starcopy://";
    if (s.size() <= prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(s[i]) != prefix[i]) return false;
    }
    std::wstring rest = s.substr(prefix.size());
    size_t slash = rest.find(L'/');
    if (slash == std::wstring::npos || slash == 0) return false;

    std::wstring hostport = rest.substr(0, slash);
    out.remote_path = rest.substr(slash + 1);
    for (auto& c : out.remote_path) { if (c == L'/') c = L'\\'; }

    size_t colon = hostport.rfind(L':');
    if (colon != std::wstring::npos) {
        out.host = hostport.substr(0, colon);
        out.port = static_cast<uint16_t>(_wtoi(hostport.substr(colon + 1).c_str()));
        if (out.port == 0) out.port = kPeerTcpPort;
    } else {
        out.host = hostport;
        out.port = kPeerTcpPort;
    }
    return !out.host.empty() && !out.remote_path.empty();
}

std::vector<DiscoveredPeer> discover_lan_peers(uint32_t timeout_ms) {
    ensure_winsock();
    std::vector<DiscoveredPeer> peers;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return peers;

    int bcast = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    DWORD tv = 150;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

    const char* msg = "STARCOPY_DISCOVER_V1";
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(kPeerDiscPort);

    // Send to LAN broadcast + localhost
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(s, msg, static_cast<int>(strlen(msg)), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    xp_ipv4_from_str("127.0.0.1", dst.sin_addr);
    sendto(s, msg, static_cast<int>(strlen(msg)), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[256];
    while (std::chrono::steady_clock::now() < deadline) {
        sockaddr_in from{};
        int flen = sizeof(from);
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n <= 0) continue;
        buf[n] = '\0';
        if (strncmp(buf, "STARCOPY_PEER_V1|", 17) != 0) continue;
        std::string ip_s = xp_ipv4_to_str(from.sin_addr);

        std::string payload(buf + 17);
        size_t bar = payload.find('|');
        std::string hname = (bar == std::string::npos) ? payload : payload.substr(0, bar);
        uint16_t port = (bar == std::string::npos) ? kPeerTcpPort : static_cast<uint16_t>(atoi(payload.c_str() + bar + 1));

        std::wstring wip = utf8_to_wide(ip_s);
        bool dup = false;
        for (const auto& p : peers) {
            if (p.ip == wip && p.port == port) { dup = true; break; }
        }
        if (!dup) peers.push_back({wip, utf8_to_wide(hname), port});
    }

    closesocket(s);
    return peers;
}

int run_peer_server(uint16_t port, bool quiet, std::atomic<bool>* stop_flag) {
    ensure_winsock();
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return 1;

    int reuse = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, SOMAXCONN) != 0) {
        closesocket(ls);
        return 1;
    }

    std::thread beacon(run_udp_beacon, port, stop_flag);
    beacon.detach();

    if (!quiet) {
        wprintf(L"[StarCopy] LAN Peer Server listening on TCP:%u + UDP:%u discovery\n", port, kPeerDiscPort);
        fflush(stdout);
    }

    while (!(stop_flag && stop_flag->load(std::memory_order_relaxed))) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(ls, &fds);
        timeval tv{0, 250000};
        if (select(0, &fds, nullptr, nullptr, &tv) > 0) {
            SOCKET cs = accept(ls, nullptr, nullptr);
            if (cs != INVALID_SOCKET) {
                std::thread(handle_peer_client, cs).detach();
            }
        }
    }

    closesocket(ls);
    return 0;
}

PeerTransferStats push_to_peer(
    const std::vector<std::wstring>& local_sources,
    const PeerTarget& target,
    LiveProgressCallback on_live_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<uint32_t>* live_limit_mbps
) {
    ensure_winsock();
    PeerTransferStats st{};
    auto t0 = std::chrono::steady_clock::now();

    // Collect local files -> (src_long, remote_dest_path, size)
    struct Item { std::wstring src_long; std::wstring remote_dst; uint64_t size; };
    std::vector<Item> items;
    uint64_t total_bytes = 0;

    std::function<void(const std::wstring&, const std::wstring&)> walk =
        [&](const std::wstring& s_dir, const std::wstring& r_dir) {
            WIN32_FIND_DATAW fd{};
            HANDLE hf = xp_find_first_file(join_path(s_dir, L"*"), fd);
            if (hf == INVALID_HANDLE_VALUE) return;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring cs = join_path(s_dir, fd.cFileName);
                std::wstring cr = join_path(r_dir, fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) walk(cs, cr);
                } else {
                    uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    items.push_back({cs, cr, sz});
                    total_bytes += sz;
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        };

    bool remote_is_dir = (local_sources.size() > 1) ||
                         (!target.remote_path.empty() && (target.remote_path.back() == L'\\' || target.remote_path.back() == L'/'));
    for (const auto& src : local_sources) {
        std::wstring lp = to_long_path(src);
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(lp.c_str(), GetFileExInfoStandard, &info)) { st.errors++; continue; }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            walk(lp, remote_is_dir ? join_path(target.remote_path, base_name(lp)) : target.remote_path);
        } else {
            uint64_t sz = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            items.push_back({lp, remote_is_dir ? join_path(target.remote_path, base_name(lp)) : target.remote_path, sz});
            total_bytes += sz;
        }
    }

    // Connect to remote StarCopy peer
    addrinfo hints{}, *ai = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    std::string host_u8 = wide_to_utf8(target.host);
    std::string port_s = std::to_string(target.port);
    if (getaddrinfo(host_u8.c_str(), port_s.c_str(), &hints, &ai) != 0 || !ai) {
        st.errors++;
        return st;
    }

    SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == INVALID_SOCKET || connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0) {
        if (s != INVALID_SOCKET) closesocket(s);
        freeaddrinfo(ai);
        st.errors++;
        return st;
    }
    freeaddrinfo(ai);
    tune_socket(s);

    std::vector<uint8_t> raw_buf(kBlockSize);
    std::vector<uint8_t> comp_buf;

    for (size_t idx = 0; idx < items.size(); ++idx) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        const auto& it = items[idx];

        HANDLE hf = CreateFileW(it.src_long.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) { st.errors++; continue; }

        std::string rpath_u8 = wide_to_utf8(it.remote_dst);
        PeerFileReq req{kPeerMagic, static_cast<uint32_t>(rpath_u8.size()), it.size, kBlockSize, 0};
        if (!send_all(s, &req, sizeof(req)) || !send_all(s, rpath_u8.data(), rpath_u8.size())) {
            CloseHandle(hf); st.errors++; break;
        }

        // Receive existing block hashes for delta sync
        uint32_t existing_count = 0;
        if (!recv_all(s, &existing_count, sizeof(existing_count))) { CloseHandle(hf); st.errors++; break; }
        std::vector<uint64_t> existing_hashes(existing_count);
        if (existing_count > 0 && !recv_all(s, existing_hashes.data(), existing_count * sizeof(uint64_t))) {
            CloseHandle(hf); st.errors++; break;
        }

        XxHash64 full_hash;
        uint64_t num_blocks = (it.size == 0) ? 0 : ((it.size + kBlockSize - 1) / kBlockSize);
        bool ok = true;

        for (uint64_t b = 0; b < num_blocks; ++b) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) { ok = false; break; }
            DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(kBlockSize, it.size - b * kBlockSize));
            DWORD rd = 0;
            if (!ReadFile(hf, raw_buf.data(), to_read, &rd, nullptr) || rd != to_read) { ok = false; break; }

            full_hash.update(raw_buf.data(), rd);
            XxHash64 bh;
            bh.update(raw_buf.data(), rd);
            uint64_t bhash = bh.digest();

            if (b < existing_hashes.size() && existing_hashes[static_cast<size_t>(b)] == bhash) {
                PeerBlockFrame bf{kBlockSkip, {0, 0, 0}, rd, 0, bhash};
                if (!send_all(s, &bf, sizeof(bf))) { ok = false; break; }
                st.blocks_skipped_delta++;
                st.bytes_wire += sizeof(bf);
            } else if (fast_lz_compress(raw_buf.data(), rd, comp_buf)) {
                PeerBlockFrame bf{kBlockCompressed, {0, 0, 0}, rd, static_cast<uint32_t>(comp_buf.size()), bhash};
                if (!send_all(s, &bf, sizeof(bf)) || !send_all(s, comp_buf.data(), comp_buf.size())) { ok = false; break; }
                st.blocks_compressed++;
                st.bytes_wire += sizeof(bf) + comp_buf.size();
            } else {
                PeerBlockFrame bf{kBlockRaw, {0, 0, 0}, rd, rd, bhash};
                if (!send_all(s, &bf, sizeof(bf)) || !send_all(s, raw_buf.data(), rd)) { ok = false; break; }
                st.bytes_wire += sizeof(bf) + rd;
            }
            st.bytes_logical += rd;

            if (live_limit_mbps) {
                uint32_t lim = live_limit_mbps->load(std::memory_order_relaxed);
                if (lim > 0) {
                    auto now = std::chrono::steady_clock::now();
                    double sec = std::chrono::duration<double>(now - t0).count();
                    double want = static_cast<double>(st.bytes_wire) / (static_cast<double>(lim) * 1024.0 * 1024.0);
                    if (want > sec + 0.01) Sleep(static_cast<DWORD>((want - sec) * 1000.0));
                }
            }

            if (on_live_progress) {
                auto now = std::chrono::steady_clock::now();
                uint64_t ems = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
                LiveProgress lp;
                lp.elapsed_ms = ems;
                lp.current_file = base_name(it.src_long);
                lp.wire.files_done = st.files_sent;
                lp.wire.files_total = items.size();
                lp.wire.bytes_done = st.bytes_logical;
                lp.wire.bytes_total = total_bytes;
                lp.wire.speed_bps = (ems > 50) ? (st.bytes_logical * 1000ULL / ems) : 0;
                lp.wire.active_pipeline = 1;
                lp.bottleneck_hint = L"StarCopy LAN Peer (delta + LZ compression)";
                on_live_progress(lp);
            }
        }
        CloseHandle(hf);

        if (!ok) { st.errors++; break; }
        PeerFileAck ack{};
        if (!recv_all(s, &ack, sizeof(ack)) || ack.ok != 1 || ack.file_hash != full_hash.digest()) {
            st.errors++;
            break;
        }
        st.files_sent++;
    }

    closesocket(s);
    auto t1 = std::chrono::steady_clock::now();
    st.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    return st;
}

PeerTransferStats pull_from_peer(
    const PeerTarget& source_target,
    const std::wstring& local_dest,
    LiveProgressCallback on_live_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<uint32_t>* live_limit_mbps
) {
    ensure_winsock();
    PeerTransferStats st{};
    auto t0 = std::chrono::steady_clock::now();

    addrinfo hints{}, *ai = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    std::string host_u8 = wide_to_utf8(source_target.host);
    std::string port_s = std::to_string(source_target.port);
    if (getaddrinfo(host_u8.c_str(), port_s.c_str(), &hints, &ai) != 0 || !ai) {
        st.errors++;
        return st;
    }

    SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == INVALID_SOCKET || connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0) {
        if (s != INVALID_SOCKET) closesocket(s);
        freeaddrinfo(ai);
        st.errors++;
        return st;
    }
    freeaddrinfo(ai);
    tune_socket(s);

    std::string rpath_u8 = wide_to_utf8(source_target.remote_path);
    PeerFileReq req{kPeerMagic, static_cast<uint32_t>(rpath_u8.size()), 0, kBlockSize, kPeerFlagPull};
    if (!send_all(s, &req, sizeof(req)) || !send_all(s, rpath_u8.data(), rpath_u8.size())) {
        closesocket(s);
        st.errors++;
        return st;
    }

    uint32_t file_count = 0;
    if (!recv_all(s, &file_count, sizeof(file_count))) {
        closesocket(s);
        st.errors++;
        return st;
    }

    std::wstring dst_root = to_long_path(local_dest);
    bool dst_is_dir = (file_count > 1) ||
                      (!local_dest.empty() && (local_dest.back() == L'\\' || local_dest.back() == L'/'));
    DWORD dattr = GetFileAttributesW(dst_root.c_str());
    if (dattr != INVALID_FILE_ATTRIBUTES && (dattr & FILE_ATTRIBUTE_DIRECTORY)) dst_is_dir = true;
    if (dst_is_dir) ensure_directories(dst_root);

    std::vector<uint8_t> raw_buf(kBlockSize);
    std::vector<uint8_t> wire_buf;

    for (uint32_t idx = 0; idx < file_count; ++idx) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        uint32_t rlen = 0;
        uint64_t fsz = 0;
        if (!recv_all(s, &rlen, sizeof(rlen)) || rlen == 0 || rlen > 32768) { st.errors++; break; }
        std::string rel_u8(rlen, '\0');
        if (!recv_all(s, rel_u8.data(), rlen) || !recv_all(s, &fsz, sizeof(fsz))) { st.errors++; break; }

        std::wstring rel_w = utf8_to_wide(rel_u8);
        std::wstring dst_file = dst_is_dir ? join_path(dst_root, rel_w) : dst_root;
        ensure_directories(parent_dir(dst_file));

        uint64_t nblk = (fsz == 0) ? 0 : ((fsz + kBlockSize - 1) / kBlockSize);

        // Compute existing local block hashes for delta sync!
        std::vector<uint64_t> local_hashes;
        HANDLE hExist = CreateFileW(dst_file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hExist != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER esz{};
            if (GetFileSizeEx(hExist, &esz) && esz.QuadPart > 0) {
                uint64_t eb = (static_cast<uint64_t>(esz.QuadPart) + kBlockSize - 1) / kBlockSize;
                uint64_t cnt = std::min<uint64_t>(eb, nblk);
                local_hashes.resize(static_cast<size_t>(cnt), 0);
                for (uint64_t b = 0; b < cnt; ++b) {
                    DWORD rd = 0;
                    if (!ReadFile(hExist, raw_buf.data(), kBlockSize, &rd, nullptr) || rd == 0) break;
                    XxHash64 h; h.update(raw_buf.data(), rd);
                    local_hashes[static_cast<size_t>(b)] = h.digest();
                }
            }
            CloseHandle(hExist);
        }

        uint32_t lh_cnt = static_cast<uint32_t>(local_hashes.size());
        if (!send_all(s, &lh_cnt, sizeof(lh_cnt))) { st.errors++; break; }
        if (lh_cnt > 0 && !send_all(s, local_hashes.data(), lh_cnt * sizeof(uint64_t))) { st.errors++; break; }

        DWORD disp = (lh_cnt > 0) ? OPEN_ALWAYS : CREATE_ALWAYS;
        HANDLE hDst = CreateFileW(dst_file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) { st.errors++; break; }

        bool ok = true;
        for (uint64_t b = 0; b < nblk; ++b) {
            PeerBlockFrame bf{};
            if (!recv_all(s, &bf, sizeof(bf)) || bf.raw_len > kBlockSize) { ok = false; break; }
            if (bf.kind == kBlockSkip) {
                st.blocks_skipped_delta++;
                st.bytes_wire += sizeof(bf);
                st.bytes_logical += bf.raw_len;
            } else {
                if (bf.wire_len > kBlockSize + 65536) { ok = false; break; }
                wire_buf.resize(bf.wire_len);
                if (!recv_all(s, wire_buf.data(), bf.wire_len)) { ok = false; break; }

                const uint8_t* ptr = nullptr;
                if (bf.kind == kBlockRaw) {
                    if (bf.wire_len != bf.raw_len) { ok = false; break; }
                    ptr = wire_buf.data();
                } else if (bf.kind == kBlockCompressed) {
                    if (!fast_lz_decompress(wire_buf.data(), bf.wire_len, raw_buf.data(), bf.raw_len)) { ok = false; break; }
                    ptr = raw_buf.data();
                    st.blocks_compressed++;
                } else {
                    ok = false; break;
                }

                LARGE_INTEGER off{};
                off.QuadPart = static_cast<LONGLONG>(b * kBlockSize);
                DWORD wr = 0;
                if (!SetFilePointerEx(hDst, off, nullptr, FILE_BEGIN) ||
                    !WriteFile(hDst, ptr, bf.raw_len, &wr, nullptr) || wr != bf.raw_len) {
                    ok = false; break;
                }
                st.bytes_wire += sizeof(bf) + bf.wire_len;
                st.bytes_logical += bf.raw_len;
            }

            if (live_limit_mbps) {
                uint32_t lim = live_limit_mbps->load(std::memory_order_relaxed);
                if (lim > 0) {
                    auto now = std::chrono::steady_clock::now();
                    double sec = std::chrono::duration<double>(now - t0).count();
                    double want = static_cast<double>(st.bytes_wire) / (static_cast<double>(lim) * 1024.0 * 1024.0);
                    if (want > sec + 0.01) Sleep(static_cast<DWORD>((want - sec) * 1000.0));
                }
            }
            if (on_live_progress) {
                auto now = std::chrono::steady_clock::now();
                uint64_t ems = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
                LiveProgress lp;
                lp.elapsed_ms = ems;
                lp.current_file = base_name(dst_file);
                lp.wire.files_done = st.files_sent;
                lp.wire.files_total = file_count;
                lp.wire.bytes_done = st.bytes_logical;
                lp.wire.bytes_total = std::max(st.bytes_logical, fsz);
                lp.wire.speed_bps = (ems > 50) ? (st.bytes_logical * 1000ULL / ems) : 0;
                lp.wire.active_pipeline = 1;
                lp.bottleneck_hint = L"StarCopy LAN Peer Pull (delta + LZ compression)";
                on_live_progress(lp);
            }
        }

        if (ok) xp_set_file_eof(hDst, fsz);

        PeerFileAck ack{};
        if (ok && (!recv_all(s, &ack, sizeof(ack)) || ack.ok != 1)) ok = false;

        if (ok) {
            // Verify full-file xxHash64 matches sender's digest!
            LARGE_INTEGER zero{};
            SetFilePointerEx(hDst, zero, nullptr, FILE_BEGIN);
            XxHash64 vh;
            uint64_t rem = fsz;
            while (rem > 0) {
                DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, kBlockSize));
                DWORD rd = 0;
                if (!ReadFile(hDst, raw_buf.data(), chunk, &rd, nullptr) || rd == 0) { ok = false; break; }
                vh.update(raw_buf.data(), rd);
                rem -= rd;
            }
            if (vh.digest() != ack.file_hash) ok = false;
        }
        CloseHandle(hDst);

        if (!ok) { st.errors++; break; }
        st.files_sent++;
    }

    closesocket(s);
    auto t1 = std::chrono::steady_clock::now();
    st.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    return st;
}

} // namespace sc
