#include "iat_hook.h"
#include "../common/protocol.h"
#include "../common/xp_compat.h"

#include <atomic>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace sc {

namespace {

using FnSHFileOperationW = int(WINAPI*)(LPSHFILEOPSTRUCTW);

std::atomic<void*> g_orig_shfileop{nullptr};
std::atomic<void**> g_iat_slot{nullptr};

bool is_explorer_host() {
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    std::wstring s(exe);
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    size_t pos = s.find_last_of(L"\\/");
    std::wstring base = (pos == std::wstring::npos) ? s : s.substr(pos + 1);
    return base == L"explorer.exe";
}

bool is_starcopy_enabled() {
    std::wstring val;
    if (xp_reg_get_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"Enabled", val)) {
        return val.empty() || val[0] != L'0';
    }
    return true;
}

std::wstring find_engine_exe_xp_safe() {
    std::wstring reg;
    if (xp_reg_get_sz(HKEY_CURRENT_USER, L"Software\\StarCopy", L"EnginePath", reg) && !reg.empty()) {
        return reg;
    }
    wchar_t buf[MAX_PATH] = {};
    HMODULE hm = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&find_engine_exe_xp_safe), &hm) &&
        GetModuleFileNameW(hm, buf, MAX_PATH)) {
        std::wstring p(buf);
        size_t pos = p.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
            std::wstring dir = p.substr(0, pos + 1);
            std::wstring c1 = dir + L"StarCopy.exe";
            if (GetFileAttributesW(c1.c_str()) != INVALID_FILE_ATTRIBUTES) return c1;
            std::wstring c2 = dir + L"StarCopy-xp.exe";
            if (GetFileAttributesW(c2.c_str()) != INVALID_FILE_ATTRIBUTES) return c2;
        }
    }
    return L"StarCopy.exe";
}

HANDLE connect_or_start_daemon_xp_safe() {
    auto try_open = []() -> HANDLE {
        HANDLE h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
            if (WaitNamedPipeW(kPipeName, 1200)) {
                h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            }
        }
        return h;
    };

    HANDLE h = try_open();
    if (h != INVALID_HANDLE_VALUE) return h;

    std::wstring exe = find_engine_exe_xp_safe();
    std::wstring cmd = L"\"" + exe + L"\" --daemon --silent --hide-console";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        for (int i = 0; i < 20; ++i) {
            Sleep(40);
            h = try_open();
            if (h != INVALID_HANDLE_VALUE) return h;
        }
    }
    return INVALID_HANDLE_VALUE;
}

bool dispatch_shfileop_to_daemon(const WireJobRequest& req, CompletePayload& out_done) {
    HANDLE hPipe = connect_or_start_daemon_xp_safe();
    if (hPipe == INVALID_HANDLE_VALUE) return false;

    std::vector<uint8_t> payload = req.serialize();
    MsgHeader hdr{kProtocolMagic, kProtocolVersion, static_cast<uint32_t>(MsgType::SubmitJob),
                  static_cast<uint32_t>(payload.size())};
    if (!write_all(hPipe, &hdr, sizeof(hdr)) || !write_all(hPipe, payload.data(), static_cast<uint32_t>(payload.size()))) {
        CloseHandle(hPipe);
        return false;
    }

    bool got_complete = false;
    while (true) {
        MsgHeader rh{};
        if (!read_all(hPipe, &rh, sizeof(rh)) || rh.magic != kProtocolMagic) break;
        if (rh.type == static_cast<uint32_t>(MsgType::Progress) && rh.payload_bytes == sizeof(ProgressPayload)) {
            ProgressPayload prog{};
            if (!read_all(hPipe, &prog, sizeof(prog))) break;
        } else if (rh.type == static_cast<uint32_t>(MsgType::Complete) && rh.payload_bytes == sizeof(CompletePayload)) {
            if (read_all(hPipe, &out_done, sizeof(out_done))) got_complete = true;
            break;
        } else {
            break;
        }
    }
    CloseHandle(hPipe);
    return got_complete;
}

bool parse_double_null_list(PCWSTR zz, std::vector<std::wstring>& out) {
    out.clear();
    if (!zz) return false;
    const wchar_t* p = zz;
    while (*p != L'\0') {
        size_t len = wcslen(p);
        std::wstring item(p, len);
        // Wildcards or virtual shell paths -> fall back to stock SHFileOperationW
        if (item.find_first_of(L"*?") != std::wstring::npos) return false;
        if (item.size() < 3 || (item[1] != L':' && !(item[0] == L'\\' && item[1] == L'\\'))) return false;
        out.push_back(std::move(item));
        p += len + 1;
    }
    return !out.empty();
}

bool patch_iat_entry(HMODULE mod, const char* dll_name, const char* fn_name, void* new_fn, void** out_orig, void*** out_slot) {
    if (!mod) return false;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0 || imp_dir.Size == 0) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imp_dir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* cur_dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(cur_dll, dll_name) != 0) continue;

        auto* orig_thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iat_thunk  = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);

        for (; orig_thunk->u1.AddressOfData != 0; ++orig_thunk, ++iat_thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig_thunk->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(ibn->Name), fn_name) != 0) continue;

            void** slot = reinterpret_cast<void**>(&iat_thunk->u1.Function);
            DWORD old_prot = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
            *out_orig = *slot;
            *out_slot = slot;
            *slot = new_fn;
            VirtualProtect(slot, sizeof(void*), old_prot, &old_prot);
            return true;
        }
    }
    return false;
}

} // namespace

bool install_shfileop_iat_hook(bool force_any_process) {
    if (g_iat_slot.load(std::memory_order_acquire) != nullptr) return true;
    if (!force_any_process && !is_explorer_host()) return false;

    HMODULE host = GetModuleHandleW(nullptr);
    void* orig = nullptr;
    void** slot = nullptr;
    if (patch_iat_entry(host, "shell32.dll", "SHFileOperationW",
                        reinterpret_cast<void*>(&StarCopy_SHFileOperationW), &orig, &slot)) {
        g_orig_shfileop.store(orig, std::memory_order_release);
        g_iat_slot.store(slot, std::memory_order_release);
        return true;
    }
    return false;
}

void uninstall_shfileop_iat_hook() {
    void** slot = g_iat_slot.exchange(nullptr, std::memory_order_acq_rel);
    void* orig = g_orig_shfileop.exchange(nullptr, std::memory_order_acq_rel);
    if (slot && orig) {
        DWORD old_prot = 0;
        if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            *slot = orig;
            VirtualProtect(slot, sizeof(void*), old_prot, &old_prot);
        }
    }
}

} // namespace sc

extern "C" int WINAPI StarCopy_SHFileOperationW(LPSHFILEOPSTRUCTW lpFileOp) {
    using FnSHFileOperationW = int(WINAPI*)(LPSHFILEOPSTRUCTW);
    auto call_orig = [&]() -> int {
        void* p = sc::g_orig_shfileop.load(std::memory_order_acquire);
        if (!p) {
            HMODULE hSh = GetModuleHandleW(L"shell32.dll");
            if (hSh) p = reinterpret_cast<void*>(GetProcAddress(hSh, "SHFileOperationW"));
        }
        auto fn = reinterpret_cast<FnSHFileOperationW>(p);
        return fn ? fn(lpFileOp) : ERROR_FILE_NOT_FOUND;
    };

    if (!lpFileOp || !sc::is_starcopy_enabled()) return call_orig();

    // Only intercept clean filesystem COPY / MOVE without rename-on-collision or multi-dest
    bool is_copy = (lpFileOp->wFunc == FO_COPY);
    bool is_move = (lpFileOp->wFunc == FO_MOVE);
    if ((!is_copy && !is_move) ||
        (lpFileOp->fFlags & (FOF_RENAMEONCOLLISION | FOF_MULTIDESTFILES)) != 0) {
        return call_orig();
    }

    std::vector<std::wstring> srcs, dsts;
    if (!sc::parse_double_null_list(lpFileOp->pFrom, srcs) ||
        !sc::parse_double_null_list(lpFileOp->pTo, dsts) || dsts.size() != 1) {
        return call_orig();
    }

    sc::WireJobRequest req;
    req.mode = is_move ? sc::CopyMode::Move : sc::CopyMode::Force;
    req.flags = ((lpFileOp->fFlags & FOF_SILENT) != 0) ? sc::kFlagSilent : sc::kFlagNone;
    req.sources = std::move(srcs);
    req.destination = dsts[0];
    if (!req.destination.empty() && req.destination.back() != L'\\') req.destination.push_back(L'\\');
    req.dest_names.resize(req.sources.size());

    sc::CompletePayload done{};
    if (sc::dispatch_shfileop_to_daemon(req, done)) {
        lpFileOp->fAnyOperationsAborted = (done.hresult == static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_CANCELLED))) ? TRUE : FALSE;
        return (done.errors == 0) ? 0 : ERROR_GEN_FAILURE;
    }
    return call_orig();
}
