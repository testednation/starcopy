#include "mtp_device.h"
#include "features.h"
#include "topology.h"
#include "../common/hash_xxh.h"
#include "../common/win_paths.h"
#include "../common/xp_compat.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwctype>

#if !defined(STARCOPY_XP) && __has_include(<portabledeviceapi.h>)
#define STARCOPY_HAS_WPD 1
#include <initguid.h>
#include <objbase.h>
#include <portabledeviceapi.h>
#include <portabledevice.h>
#include <portabledevicetypes.h>
#endif

namespace sc {

namespace {

std::wstring to_lower_w(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

#ifdef STARCOPY_HAS_WPD
std::vector<std::wstring> split_mtp_path(const std::wstring& p) {
    std::vector<std::wstring> parts;
    std::wstring cur;
    for (wchar_t c : p) {
        if (c == L'/' || c == L'\\') {
            if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

std::wstring sanitize_filename(std::wstring s) {
    for (wchar_t& c : s) {
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*') {
            c = L'_';
        }
    }
    return s;
}
#endif

std::wstring fmt_gb(uint64_t b) {
    wchar_t buf[64];
    double gb = static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0);
    swprintf(buf, 64, L"%.1f GB", gb);
    return buf;
}

} // namespace

bool parse_mtp_url(const std::wstring& s, MtpTarget& out) {
    out = {};
    if (s.size() < 7) return false;
    std::wstring prefix = to_lower_w(s.substr(0, 6));
    if (prefix != L"mtp://") return false;
    std::wstring rest = s.substr(6);
    while (!rest.empty() && (rest[0] == L'/' || rest[0] == L'\\')) rest.erase(rest.begin());
    if (rest.empty()) return false;
    size_t slash = rest.find_first_of(L"/\\");
    if (slash == std::wstring::npos) {
        out.device_spec = rest;
        out.sub_path.clear();
    } else {
        out.device_spec = rest.substr(0, slash);
        out.sub_path = rest.substr(slash + 1);
    }
    return !out.device_spec.empty();
}

std::vector<DiskDeviceInfo> enumerate_disk_devices() {
    std::vector<DiskDeviceInfo> list;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        UINT dt = GetDriveTypeW(root);
        if (dt == DRIVE_UNKNOWN || dt == DRIVE_NO_ROOT_DIR) continue;

        DiskDeviceInfo d;
        d.root = root;
        d.drive_type = dt;
        d.is_network = (dt == DRIVE_REMOTE);

        wchar_t vol[128] = {}, fs[64] = {};
        if (GetVolumeInformationW(root, vol, 128, nullptr, nullptr, nullptr, fs, 64)) {
            d.label = vol;
            d.fs_name = fs;
        }
        auto topo = probe_volume_topology(root);
        d.media_label = topo.media_label();
        d.total_bytes = topo.total_bytes;
        d.free_bytes  = topo.free_bytes;
        if (d.fs_name.empty()) d.fs_name = topo.fs_name;
        d.is_removable_or_ext = (dt == DRIVE_REMOVABLE || topo.media == MediaKind::UsbSsd);
        list.push_back(std::move(d));
    }
    return list;
}

#ifndef STARCOPY_HAS_WPD

std::vector<MtpDeviceInfo> enumerate_mtp_devices() {
    return {};
}

int list_mtp_directory(const MtpTarget&) {
    fwprintf(stderr, L"[StarCopy XP] WPD/MTP protocol requires Windows Vista or newer.\n"
                     L"  On Windows XP, use USB Mass Storage drive letters (see --devices) or LAN Peer (starcopy://).\n");
    return 1;
}

CopyResult mtp_pull_to_disk(const MtpTarget&, const std::wstring&, const CopyOptions&,
                            LiveProgressCallback, std::atomic<bool>*, std::atomic<uint32_t>*) {
    CopyResult r;
    r.errors = 1;
    r.hr = E_NOTIMPL;
    r.bottleneck_hint = L"MTP/WPD requires Windows Vista or newer";
    return r;
}

CopyResult mtp_push_from_disk(const std::vector<std::wstring>&, const MtpTarget&, const CopyOptions&,
                              LiveProgressCallback, std::atomic<bool>*, std::atomic<uint32_t>*) {
    CopyResult r;
    r.errors = 1;
    r.hr = E_NOTIMPL;
    r.bottleneck_hint = L"MTP/WPD requires Windows Vista or newer";
    return r;
}

#else

namespace {

struct ComScope {
    bool ok{false};
    ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
    ~ComScope() { if (ok) CoUninitialize(); }
};

bool create_client_info(IPortableDeviceValues** ppInfo) {
    *ppInfo = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IPortableDeviceValues, reinterpret_cast<void**>(ppInfo))) || !*ppInfo) {
        return false;
    }
    (*ppInfo)->SetStringValue(WPD_CLIENT_NAME, L"StarCopy");
    (*ppInfo)->SetUnsignedIntegerValue(WPD_CLIENT_MAJOR_VERSION, 0);
    (*ppInfo)->SetUnsignedIntegerValue(WPD_CLIENT_MINOR_VERSION, 6);
    (*ppInfo)->SetUnsignedIntegerValue(WPD_CLIENT_REVISION, 0);
    (*ppInfo)->SetUnsignedIntegerValue(WPD_CLIENT_SECURITY_QUALITY_OF_SERVICE, SECURITY_IMPERSONATION);
    return true;
}

bool open_wpd_device(const std::wstring& device_id, IPortableDevice** ppDev, bool write_access) {
    *ppDev = nullptr;
    IPortableDeviceValues* client = nullptr;
    if (!create_client_info(&client)) return false;
    client->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, write_access ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ);

    HRESULT hr = CoCreateInstance(CLSID_PortableDeviceFTM, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IPortableDevice, reinterpret_cast<void**>(ppDev));
    if (FAILED(hr) || !*ppDev) {
        hr = CoCreateInstance(CLSID_PortableDevice, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IPortableDevice, reinterpret_cast<void**>(ppDev));
    }
    if (SUCCEEDED(hr) && *ppDev) {
        hr = (*ppDev)->Open(device_id.c_str(), client);
        if (FAILED(hr)) {
            (*ppDev)->Release();
            *ppDev = nullptr;
        }
    }
    client->Release();
    return (*ppDev != nullptr);
}

struct MtpObjMeta {
    std::wstring id;
    std::wstring name;
    uint64_t size{0};
    bool is_folder{false};
    bool is_storage{false};
    FILETIME mtime{};
    bool has_mtime{false};
};

bool read_obj_meta(IPortableDeviceProperties* props, const std::wstring& obj_id, MtpObjMeta& out) {
    out = {};
    out.id = obj_id;

    IPortableDeviceKeyCollection* keys = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceKeyCollection, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IPortableDeviceKeyCollection, reinterpret_cast<void**>(&keys))) || !keys) {
        return false;
    }
    keys->Add(WPD_OBJECT_NAME);
    keys->Add(WPD_OBJECT_ORIGINAL_FILE_NAME);
    keys->Add(WPD_OBJECT_SIZE);
    keys->Add(WPD_OBJECT_CONTENT_TYPE);
    keys->Add(WPD_OBJECT_DATE_MODIFIED);

    IPortableDeviceValues* vals = nullptr;
    HRESULT hr = props->GetValues(obj_id.c_str(), keys, &vals);
    keys->Release();
    if (FAILED(hr) || !vals) return false;

    PWSTR str = nullptr;
    if (SUCCEEDED(vals->GetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, &str)) && str && str[0] != L'\0') {
        out.name = str;
        CoTaskMemFree(str);
    } else {
        if (str) CoTaskMemFree(str);
        str = nullptr;
        if (SUCCEEDED(vals->GetStringValue(WPD_OBJECT_NAME, &str)) && str) {
            out.name = str;
            CoTaskMemFree(str);
        }
    }
    if (out.name.empty()) out.name = obj_id;

    ULONGLONG sz = 0;
    if (SUCCEEDED(vals->GetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, &sz))) out.size = sz;

    GUID ct{};
    if (SUCCEEDED(vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &ct))) {
        if (IsEqualGUID(ct, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT)) {
            out.is_storage = true;
            out.is_folder = true;
        } else if (IsEqualGUID(ct, WPD_CONTENT_TYPE_FOLDER)) {
            out.is_folder = true;
        }
    }

    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(vals->GetValue(WPD_OBJECT_DATE_MODIFIED, &pv))) {
        if (pv.vt == VT_DATE) {
            SYSTEMTIME st{};
            if (VariantTimeToSystemTime(pv.date, &st)) {
                SystemTimeToFileTime(&st, &out.mtime);
                out.has_mtime = true;
            }
        }
        PropVariantClear(&pv);
    }

    vals->Release();
    return true;
}

std::vector<MtpObjMeta> list_children_wpd(IPortableDeviceContent* content, IPortableDeviceProperties* props, const std::wstring& parent_id) {
    std::vector<MtpObjMeta> items;
    IEnumPortableDeviceObjectIDs* penum = nullptr;
    if (FAILED(content->EnumObjects(0, parent_id.c_str(), nullptr, &penum)) || !penum) return items;

    PWSTR batch[32] = {};
    DWORD fetched = 0;
    while (SUCCEEDED(penum->Next(32, batch, &fetched)) && fetched > 0) {
        for (DWORD i = 0; i < fetched; ++i) {
            if (batch[i]) {
                MtpObjMeta m;
                if (read_obj_meta(props, batch[i], m)) items.push_back(std::move(m));
                CoTaskMemFree(batch[i]);
                batch[i] = nullptr;
            }
        }
    }
    penum->Release();
    return items;
}

bool resolve_device_id(const std::wstring& spec, MtpDeviceInfo& out_dev) {
    auto devs = enumerate_mtp_devices();
    if (devs.empty()) return false;

    // 1. Numeric index ("0", "1", ...)
    bool all_digits = !spec.empty();
    for (wchar_t c : spec) if (!std::iswdigit(c)) { all_digits = false; break; }
    if (all_digits) {
        uint32_t idx = static_cast<uint32_t>(_wtoi(spec.c_str()));
        if (idx < devs.size()) { out_dev = devs[idx]; return true; }
    }
    // 2. Exact device ID or case-insensitive friendly-name substring match
    std::wstring low = to_lower_w(spec);
    for (const auto& d : devs) {
        if (to_lower_w(d.device_id) == low || to_lower_w(d.friendly_name).find(low) != std::wstring::npos) {
            out_dev = d;
            return true;
        }
    }
    return false;
}

bool resolve_mtp_object(IPortableDeviceContent* content, IPortableDeviceProperties* props,
                        const std::wstring& sub_path, MtpObjMeta& out_meta) {
    out_meta = {};
    out_meta.id = WPD_DEVICE_OBJECT_ID;
    out_meta.name = L"DEVICE";
    out_meta.is_folder = true;

    auto parts = split_mtp_path(sub_path);
    for (const auto& seg : parts) {
        auto children = list_children_wpd(content, props, out_meta.id);
        std::wstring want = to_lower_w(seg);
        bool found = false;
        for (const auto& ch : children) {
            if (to_lower_w(ch.name) == want || to_lower_w(ch.id) == want) {
                out_meta = ch;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

bool ensure_mtp_folder(IPortableDeviceContent* content, IPortableDeviceProperties* props,
                       const std::wstring& parent_id, const std::wstring& name, std::wstring& out_id) {
    auto children = list_children_wpd(content, props, parent_id);
    std::wstring want = to_lower_w(name);
    for (const auto& ch : children) {
        if (ch.is_folder && to_lower_w(ch.name) == want) {
            out_id = ch.id;
            return true;
        }
    }

    IPortableDeviceValues* vals = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IPortableDeviceValues, reinterpret_cast<void**>(&vals))) || !vals) {
        return false;
    }
    vals->SetStringValue(WPD_OBJECT_PARENT_ID, parent_id.c_str());
    vals->SetStringValue(WPD_OBJECT_NAME, name.c_str());
    vals->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, name.c_str());
    vals->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, WPD_CONTENT_TYPE_FOLDER);

    PWSTR new_id = nullptr;
    HRESULT hr = content->CreateObjectWithPropertiesOnly(vals, &new_id);
    vals->Release();
    if (SUCCEEDED(hr) && new_id) {
        out_id = new_id;
        CoTaskMemFree(new_id);
        return true;
    }
    return false;
}

} // namespace

std::vector<MtpDeviceInfo> enumerate_mtp_devices() {
    ComScope com;
    std::vector<MtpDeviceInfo> list;
    IPortableDeviceManager* mgr = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceManager, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IPortableDeviceManager, reinterpret_cast<void**>(&mgr))) || !mgr) {
        return list;
    }

    DWORD count = 0;
    if (SUCCEEDED(mgr->GetDevices(nullptr, &count)) && count > 0) {
        std::vector<PWSTR> ids(count, nullptr);
        if (SUCCEEDED(mgr->GetDevices(ids.data(), &count))) {
            for (DWORD i = 0; i < count; ++i) {
                if (!ids[i]) continue;
                MtpDeviceInfo info;
                info.index = i;
                info.device_id = ids[i];

                auto get_str = [&](auto method) -> std::wstring {
                    DWORD len = 0;
                    if (SUCCEEDED((mgr->*method)(ids[i], nullptr, &len)) && len > 0) {
                        std::wstring s(len, L'\0');
                        if (SUCCEEDED((mgr->*method)(ids[i], s.data(), &len))) {
                            size_t nul = s.find(L'\0');
                            if (nul != std::wstring::npos) s.resize(nul);
                            return s;
                        }
                    }
                    return L"";
                };
                info.friendly_name = get_str(&IPortableDeviceManager::GetDeviceFriendlyName);
                info.manufacturer  = get_str(&IPortableDeviceManager::GetDeviceManufacturer);
                info.description   = get_str(&IPortableDeviceManager::GetDeviceDescription);
                if (info.friendly_name.empty()) info.friendly_name = info.description;

                // Probe top-level storage names (e.g. "Internal shared storage", "SD card")
                IPortableDevice* dev = nullptr;
                if (open_wpd_device(info.device_id, &dev, false)) {
                    IPortableDeviceContent* content = nullptr;
                    IPortableDeviceProperties* props = nullptr;
                    if (SUCCEEDED(dev->Content(&content)) && content) {
                        if (SUCCEEDED(content->Properties(&props)) && props) {
                            auto kids = list_children_wpd(content, props, WPD_DEVICE_OBJECT_ID);
                            for (const auto& k : kids) info.storages.push_back(k.name);
                            props->Release();
                        }
                        content->Release();
                    }
                    dev->Close();
                    dev->Release();
                }

                list.push_back(std::move(info));
                CoTaskMemFree(ids[i]);
            }
        }
    }
    mgr->Release();
    return list;
}

int list_mtp_directory(const MtpTarget& target) {
    ComScope com;
    MtpDeviceInfo dev_info;
    if (!resolve_device_id(target.device_spec, dev_info)) {
        fwprintf(stderr, L"[StarCopy MTP] Device not found: '%ls' (run --devices to list connected MTP devices)\n", target.device_spec.c_str());
        return 1;
    }

    IPortableDevice* dev = nullptr;
    if (!open_wpd_device(dev_info.device_id, &dev, false)) {
        fwprintf(stderr, L"[StarCopy MTP] Failed to open '%ls' (ensure phone is unlocked & set to File Transfer/MTP)\n", dev_info.friendly_name.c_str());
        return 1;
    }
    IPortableDeviceContent* content = nullptr;
    IPortableDeviceProperties* props = nullptr;
    int rc = 1;
    if (SUCCEEDED(dev->Content(&content)) && content && SUCCEEDED(content->Properties(&props)) && props) {
        MtpObjMeta root_meta;
        if (!resolve_mtp_object(content, props, target.sub_path, root_meta)) {
            fwprintf(stderr, L"[StarCopy MTP] Path not found on '%ls': %ls\n", dev_info.friendly_name.c_str(), target.sub_path.c_str());
        } else {
            auto kids = list_children_wpd(content, props, root_meta.id);
            wprintf(L"[StarCopy MTP] %ls / %ls (%zu entries):\n",
                    dev_info.friendly_name.c_str(), target.sub_path.c_str(), kids.size());
            for (const auto& k : kids) {
                wprintf(L"  %-6ls  %12llu  %ls\n", k.is_folder ? L"<DIR>" : L"FILE", k.size, k.name.c_str());
            }
            rc = 0;
        }
    }
    if (props) props->Release();
    if (content) content->Release();
    dev->Close();
    dev->Release();
    return rc;
}

CopyResult mtp_pull_to_disk(
    const MtpTarget& src_target,
    const std::wstring& local_dest,
    const CopyOptions& opts,
    LiveProgressCallback on_live_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<uint32_t>* live_limit_mbps
) {
    ComScope com;
    CopyResult res;
    auto t0 = std::chrono::steady_clock::now();
    res.dst_topo = probe_volume_topology(local_dest);
    res.bottleneck_hint = L"MTP/WPD Device -> Local Disk (optimal WPD stream)";

    MtpDeviceInfo dev_info;
    if (!resolve_device_id(src_target.device_spec, dev_info)) {
        res.errors = 1;
        res.hr = HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST);
        res.error_list.push_back({L"mtp://" + src_target.device_spec, local_dest, ERROR_DEV_NOT_EXIST, L"MTP device not found"});
        return res;
    }

    IPortableDevice* dev = nullptr;
    if (!open_wpd_device(dev_info.device_id, &dev, false)) {
        res.errors = 1;
        res.hr = E_ACCESSDENIED;
        res.error_list.push_back({dev_info.friendly_name, local_dest, ERROR_ACCESS_DENIED, L"Cannot open MTP device (unlock phone / enable File Transfer)"});
        return res;
    }

    IPortableDeviceContent* content = nullptr;
    IPortableDeviceProperties* props = nullptr;
    IPortableDeviceResources* resources = nullptr;
    if (FAILED(dev->Content(&content)) || !content ||
        FAILED(content->Properties(&props)) || !props ||
        FAILED(content->Transfer(&resources)) || !resources) {
        if (resources) resources->Release();
        if (props) props->Release();
        if (content) content->Release();
        dev->Close(); dev->Release();
        res.errors = 1;
        res.hr = E_FAIL;
        return res;
    }

    MtpObjMeta root_meta;
    if (!resolve_mtp_object(content, props, src_target.sub_path, root_meta)) {
        resources->Release(); props->Release(); content->Release(); dev->Close(); dev->Release();
        res.errors = 1;
        res.hr = HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        res.error_list.push_back({L"mtp://" + src_target.device_spec + L"/" + src_target.sub_path, local_dest, ERROR_PATH_NOT_FOUND, L"MTP path not found"});
        return res;
    }

    struct PullItem {
        MtpObjMeta meta;
        std::wstring local_path_long;
    };
    std::vector<PullItem> items;
    uint64_t total_bytes = 0;

    std::wstring dst_long = to_long_path(local_dest);
    ensure_directories(dst_long);

    std::function<void(const MtpObjMeta&, const std::wstring&)> walk =
        [&](const MtpObjMeta& node, const std::wstring& cur_local_dir) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) return;
            if (!node.is_folder) {
                if ((!opts.include_patterns.empty() || !opts.exclude_patterns.empty()) &&
                    !matches_filters(node.name, opts.include_patterns, opts.exclude_patterns)) {
                    return;
                }
                items.push_back({node, join_path(cur_local_dir, sanitize_filename(node.name))});
                total_bytes += node.size;
                return;
            }
            ensure_directories(cur_local_dir);
            auto kids = list_children_wpd(content, props, node.id);
            for (const auto& k : kids) {
                if (k.is_folder) {
                    if (!opts.exclude_patterns.empty() && !matches_filters(k.name, {}, opts.exclude_patterns)) continue;
                    walk(k, join_path(cur_local_dir, sanitize_filename(k.name)));
                } else {
                    walk(k, cur_local_dir);
                }
            }
        };

    if (root_meta.is_folder) {
        std::wstring base_dir = (root_meta.id == WPD_DEVICE_OBJECT_ID) ? dst_long : join_path(dst_long, sanitize_filename(root_meta.name));
        walk(root_meta, base_dir);
    } else {
        walk(root_meta, dst_long);
    }

    std::vector<uint8_t> buf;
    for (size_t i = 0; i < items.size(); ++i) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
            res.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
            break;
        }
        const auto& it = items[i];

        // Support DiffNoOverwrite / DiffSizeDate incremental phone offload!
        if (opts.mode == CopyMode::DiffNoOverwrite || opts.mode == CopyMode::DiffSizeDate || opts.mode == CopyMode::Sync) {
            WIN32_FILE_ATTRIBUTE_DATA dinfo{};
            if (GetFileAttributesExW(it.local_path_long.c_str(), GetFileExInfoStandard, &dinfo)) {
                uint64_t dsz = (static_cast<uint64_t>(dinfo.nFileSizeHigh) << 32) | dinfo.nFileSizeLow;
                if (opts.mode == CopyMode::DiffNoOverwrite || dsz == it.meta.size) {
                    res.files_skipped++;
                    continue;
                }
            }
        }

        IStream* pStream = nullptr;
        DWORD optimal_buf = 0;
        HRESULT hr = resources->GetStream(it.meta.id.c_str(), WPD_RESOURCE_DEFAULT, STGM_READ, &optimal_buf, &pStream);
        if (FAILED(hr) || !pStream) {
            res.errors++;
            res.error_list.push_back({it.meta.name, strip_long_prefix(it.local_path_long), static_cast<DWORD>(hr), L"WPD GetStream failed"});
            continue;
        }

        ensure_directories(parent_dir(it.local_path_long));
        HANDLE hDst = CreateFileW(it.local_path_long.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hDst == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            pStream->Release();
            res.errors++;
            res.error_list.push_back({it.meta.name, strip_long_prefix(it.local_path_long), e, L"Create local file failed"});
            continue;
        }
        if (it.meta.size > 0) xp_set_file_eof(hDst, it.meta.size);

        DWORD chunk_sz = std::max<DWORD>(optimal_buf, 512u * 1024u);
        if (buf.size() < chunk_sz) buf.resize(chunk_sz);

        XxHash64 src_hash;
        bool ok = true;
        while (true) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) { ok = false; break; }
            ULONG got = 0;
            HRESULT rhr = pStream->Read(buf.data(), chunk_sz, &got);
            if (FAILED(rhr)) { ok = false; break; }
            if (got == 0) break;

            DWORD wr = 0;
            if (!WriteFile(hDst, buf.data(), got, &wr, nullptr) || wr != got) { ok = false; break; }
            if (opts.verify) src_hash.update(buf.data(), got);
            res.bytes_copied += got;

            if (live_limit_mbps) {
                uint32_t lim = live_limit_mbps->load(std::memory_order_relaxed);
                if (lim > 0) {
                    auto now = std::chrono::steady_clock::now();
                    double sec = std::chrono::duration<double>(now - t0).count();
                    double want = static_cast<double>(res.bytes_copied) / (static_cast<double>(lim) * 1024.0 * 1024.0);
                    if (want > sec + 0.01) Sleep(static_cast<DWORD>((want - sec) * 1000.0));
                }
            }
            if (on_live_progress) {
                auto now = std::chrono::steady_clock::now();
                uint64_t ems = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
                LiveProgress lp;
                lp.elapsed_ms = ems;
                lp.current_file = it.meta.name;
                lp.wire.files_done = res.files_copied + res.files_skipped;
                lp.wire.files_total = items.size();
                lp.wire.bytes_done = res.bytes_copied;
                lp.wire.bytes_total = total_bytes;
                lp.wire.speed_bps = (ems > 50) ? (res.bytes_copied * 1000ULL / ems) : 0;
                lp.wire.active_pipeline = 4;
                lp.bottleneck_hint = L"MTP/WPD (" + dev_info.friendly_name + L") -> Local Disk";
                on_live_progress(lp);
            }
            if (rhr == S_FALSE) break;
        }
        if (ok && it.meta.has_mtime) {
            xp_set_file_basic(hDst, it.local_path_long, it.meta.mtime, it.meta.mtime, it.meta.mtime, FILE_ATTRIBUTE_ARCHIVE);
        }
        CloseHandle(hDst);
        pStream->Release();

        if (!ok) {
            DeleteFileW(it.local_path_long.c_str());
            res.errors++;
            res.error_list.push_back({it.meta.name, strip_long_prefix(it.local_path_long), ERROR_READ_FAULT, L"MTP stream interrupted"});
            continue;
        }

        if (opts.verify) {
            std::wstring disk_hex;
            if (compute_file_xxh64_hex(it.local_path_long, disk_hex)) {
                wchar_t exp_hex[32];
                swprintf(exp_hex, 32, L"%016llx", src_hash.digest());
                if (disk_hex == exp_hex) res.verified_ok++;
                else { res.verified_fail++; res.errors++; }
            }
        }
        res.files_copied++;
        res.count_buffered++;
    }

    resources->Release();
    props->Release();
    content->Release();
    dev->Close();
    dev->Release();

    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    res.hr = (res.errors == 0 && res.verified_fail == 0) ? S_OK : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    return res;
}

CopyResult mtp_push_from_disk(
    const std::vector<std::wstring>& local_sources,
    const MtpTarget& dst_target,
    const CopyOptions& opts,
    LiveProgressCallback on_live_progress,
    std::atomic<bool>* cancel_flag,
    std::atomic<uint32_t>* live_limit_mbps
) {
    ComScope com;
    CopyResult res;
    auto t0 = std::chrono::steady_clock::now();
    if (!local_sources.empty()) res.src_topo = probe_volume_topology(local_sources[0]);
    res.bottleneck_hint = L"Local Disk -> MTP/WPD Device";

    MtpDeviceInfo dev_info;
    if (!resolve_device_id(dst_target.device_spec, dev_info)) {
        res.errors = 1;
        res.hr = HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST);
        res.error_list.push_back({L"mtp://" + dst_target.device_spec, L"", ERROR_DEV_NOT_EXIST, L"MTP device not found"});
        return res;
    }

    IPortableDevice* dev = nullptr;
    if (!open_wpd_device(dev_info.device_id, &dev, true)) {
        res.errors = 1;
        res.hr = E_ACCESSDENIED;
        res.error_list.push_back({dev_info.friendly_name, L"", ERROR_ACCESS_DENIED, L"Cannot open MTP device for writing"});
        return res;
    }

    IPortableDeviceContent* content = nullptr;
    IPortableDeviceProperties* props = nullptr;
    if (FAILED(dev->Content(&content)) || !content || FAILED(content->Properties(&props)) || !props) {
        if (props) props->Release();
        if (content) content->Release();
        dev->Close(); dev->Release();
        res.errors = 1;
        res.hr = E_FAIL;
        return res;
    }

    // Resolve destination folder (creating intermediate subfolders if needed)
    auto segs = split_mtp_path(dst_target.sub_path);
    std::wstring cur_parent = WPD_DEVICE_OBJECT_ID;
    for (size_t s = 0; s < segs.size(); ++s) {
        std::wstring next_id;
        if (s == 0) {
            auto kids = list_children_wpd(content, props, cur_parent);
            std::wstring want = to_lower_w(segs[s]);
            for (const auto& k : kids) {
                if (to_lower_w(k.name) == want || to_lower_w(k.id) == want) { next_id = k.id; break; }
            }
            if (next_id.empty()) {
                res.errors = 1;
                res.error_list.push_back({segs[s], L"", ERROR_PATH_NOT_FOUND, L"MTP storage not found"});
                props->Release(); content->Release(); dev->Close(); dev->Release();
                return res;
            }
        } else {
            if (!ensure_mtp_folder(content, props, cur_parent, segs[s], next_id)) {
                res.errors = 1;
                res.error_list.push_back({segs[s], L"", ERROR_CANNOT_MAKE, L"Cannot create MTP folder"});
                props->Release(); content->Release(); dev->Close(); dev->Release();
                return res;
            }
        }
        cur_parent = next_id;
    }

    std::vector<uint8_t> buf;
    std::function<void(const std::wstring&, const std::wstring&)> push_path =
        [&](const std::wstring& lp, const std::wstring& parent_obj) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) return;
            WIN32_FILE_ATTRIBUTE_DATA info{};
            if (!GetFileAttributesExW(lp.c_str(), GetFileExInfoStandard, &info)) { res.errors++; return; }
            std::wstring name = base_name(lp);
            if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!opts.exclude_patterns.empty() && !matches_filters(name, {}, opts.exclude_patterns)) return;
                std::wstring sub_id;
                if (!ensure_mtp_folder(content, props, parent_obj, name, sub_id)) { res.errors++; return; }
                WIN32_FIND_DATAW fd{};
                HANDLE hf = xp_find_first_file(join_path(lp, L"*"), fd);
                if (hf != INVALID_HANDLE_VALUE) {
                    do {
                        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                        push_path(join_path(lp, fd.cFileName), sub_id);
                    } while (FindNextFileW(hf, &fd));
                    FindClose(hf);
                }
                return;
            }
            if ((!opts.include_patterns.empty() || !opts.exclude_patterns.empty()) &&
                !matches_filters(name, opts.include_patterns, opts.exclude_patterns)) return;

            uint64_t fsz = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            HANDLE hSrc = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (hSrc == INVALID_HANDLE_VALUE) { res.errors++; return; }

            IPortableDeviceValues* meta = nullptr;
            if (FAILED(CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_IPortableDeviceValues, reinterpret_cast<void**>(&meta))) || !meta) {
                CloseHandle(hSrc); res.errors++; return;
            }
            meta->SetStringValue(WPD_OBJECT_PARENT_ID, parent_obj.c_str());
            meta->SetStringValue(WPD_OBJECT_NAME, name.c_str());
            meta->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, name.c_str());
            meta->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, fsz);
            meta->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, WPD_CONTENT_TYPE_GENERIC_FILE);

            IStream* dst_stream = nullptr;
            DWORD opt_sz = 0;
            HRESULT hr = content->CreateObjectWithPropertiesAndData(meta, &dst_stream, &opt_sz, nullptr);
            meta->Release();
            if (FAILED(hr) || !dst_stream) {
                CloseHandle(hSrc);
                res.errors++;
                res.error_list.push_back({strip_long_prefix(lp), name, static_cast<DWORD>(hr), L"WPD CreateObjectWithPropertiesAndData failed"});
                return;
            }

            DWORD chunk = std::max<DWORD>(opt_sz, 512u * 1024u);
            if (buf.size() < chunk) buf.resize(chunk);
            bool ok = true;
            while (true) {
                if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) { ok = false; break; }
                DWORD rd = 0;
                if (!ReadFile(hSrc, buf.data(), chunk, &rd, nullptr)) { ok = false; break; }
                if (rd == 0) break;
                ULONG wr = 0;
                if (FAILED(dst_stream->Write(buf.data(), rd, &wr)) || wr != rd) { ok = false; break; }
                res.bytes_copied += wr;
                if (live_limit_mbps) {
                    uint32_t lim = live_limit_mbps->load(std::memory_order_relaxed);
                    if (lim > 0) {
                        auto now = std::chrono::steady_clock::now();
                        double sec = std::chrono::duration<double>(now - t0).count();
                        double want = static_cast<double>(res.bytes_copied) / (static_cast<double>(lim) * 1024.0 * 1024.0);
                        if (want > sec + 0.01) Sleep(static_cast<DWORD>((want - sec) * 1000.0));
                    }
                }
                if (on_live_progress) {
                    auto now = std::chrono::steady_clock::now();
                    uint64_t ems = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count());
                    LiveProgress lp_ui;
                    lp_ui.elapsed_ms = ems;
                    lp_ui.current_file = name;
                    lp_ui.wire.files_done = res.files_copied;
                    lp_ui.wire.bytes_done = res.bytes_copied;
                    lp_ui.wire.speed_bps = (ems > 50) ? (res.bytes_copied * 1000ULL / ems) : 0;
                    lp_ui.wire.active_pipeline = 4;
                    lp_ui.bottleneck_hint = L"Local Disk -> MTP/WPD (" + dev_info.friendly_name + L")";
                    on_live_progress(lp_ui);
                }
            }
            if (ok && FAILED(dst_stream->Commit(STGC_DEFAULT))) ok = false;
            dst_stream->Release();
            CloseHandle(hSrc);
            if (ok) { res.files_copied++; res.count_buffered++; }
            else { res.errors++; }
        };

    for (const auto& s : local_sources) push_path(to_long_path(s), cur_parent);

    props->Release();
    content->Release();
    dev->Close();
    dev->Release();
    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
    res.hr = (res.errors == 0) ? S_OK : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    return res;
}

#endif

int print_connected_devices() {
    auto disks = enumerate_disk_devices();
    wprintf(L"[StarCopy Connected Disks & Network Shares] (%zu found)\n", disks.size());
    for (const auto& d : disks) {
        const wchar_t* tag = d.is_network ? L"NETWORK" : (d.is_removable_or_ext ? L"EXT/USB" : L"LOCAL  ");
        wprintf(L"  [%ls] %-4ls  %-18ls  %-10ls  %-6ls  Free %ls / %ls\n",
                tag, d.root.c_str(),
                d.label.empty() ? L"(No Label)" : d.label.c_str(),
                d.media_label.c_str(),
                d.fs_name.empty() ? L"-" : d.fs_name.c_str(),
                fmt_gb(d.free_bytes).c_str(), fmt_gb(d.total_bytes).c_str());
    }

    auto mtps = enumerate_mtp_devices();
    wprintf(L"\n[StarCopy MTP / WPD Portable Devices] (%zu found)\n", mtps.size());
    if (mtps.empty()) {
        wprintf(L"  (none connected - plug in a phone/camera in File Transfer/MTP mode)\n");
    } else {
        for (const auto& m : mtps) {
            wprintf(L"  mtp://%u/  %ls (%ls)\n", m.index, m.friendly_name.c_str(), m.manufacturer.c_str());
            for (const auto& st : m.storages) {
                wprintf(L"    -> mtp://%u/%ls/\n", m.index, st.c_str());
            }
        }
    }
    return 0;
}

} // namespace sc
