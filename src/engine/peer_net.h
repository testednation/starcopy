#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "copy_engine.h"

namespace sc {

static constexpr uint16_t kPeerTcpPort  = 47920;
static constexpr uint16_t kPeerDiscPort = 47921;

struct DiscoveredPeer {
    std::wstring ip;
    std::wstring hostname;
    uint16_t port{kPeerTcpPort};
};

struct PeerTarget {
    std::wstring host;
    uint16_t port{kPeerTcpPort};
    std::wstring remote_path;
};

bool parse_peer_url(const std::wstring& s, PeerTarget& out);
std::vector<DiscoveredPeer> discover_lan_peers(uint32_t timeout_ms = 600);

// Starts UDP discovery beacon + bidirectional TCP peer server (PUSH + PULL!)
int run_peer_server(uint16_t port, bool quiet, std::atomic<bool>* stop_flag = nullptr);

struct PeerTransferStats {
    uint64_t files_sent{0};
    uint64_t bytes_logical{0};
    uint64_t bytes_wire{0};
    uint64_t blocks_skipped_delta{0};
    uint64_t blocks_compressed{0};
    uint64_t elapsed_ms{0};
    uint32_t errors{0};
};

// PUSH: Local Disk -> starcopy://<host>[:port]/<remote_path> (LZ compression + 2 MB xxHash64 delta sync)
PeerTransferStats push_to_peer(
    const std::vector<std::wstring>& local_sources,
    const PeerTarget& target,
    LiveProgressCallback on_live_progress = nullptr,
    std::atomic<bool>* cancel_flag = nullptr,
    std::atomic<uint32_t>* live_limit_mbps = nullptr
);

// PULL: starcopy://<host>[:port]/<remote_path> -> Local Disk (LZ compression + 2 MB xxHash64 delta sync)
PeerTransferStats pull_from_peer(
    const PeerTarget& source_target,
    const std::wstring& local_dest,
    LiveProgressCallback on_live_progress = nullptr,
    std::atomic<bool>* cancel_flag = nullptr,
    std::atomic<uint32_t>* live_limit_mbps = nullptr
);

} // namespace sc
