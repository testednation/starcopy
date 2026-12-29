#include "file_op_proxy.h"
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>

namespace sc {

namespace {

std::wstring get_engine_exe_path() {
    wchar_t buf[MAX_PATH] = {};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\StarCopy", L"EnginePath",
                     RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS && buf[0] != L'\0') {
        return std::wstring(buf);
    }
    // Fallback: look for StarCopy.exe next to StarCopyShell.dll
    HMODULE hm = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&get_engine_exe_path), &hm)) {
        if (GetModuleFileNameW(hm, buf, MAX_PATH)) {
            std::wstring p(buf);
            size_t pos = p.find_last_of(L"\\/");
            if (pos != std::wstring::npos) {
                return p.substr(0, pos + 1) + L"StarCopy.exe";
            }
        }
    }
    return L"StarCopy.exe";
}

HANDLE connect_or_launch_daemon() {
    auto try_open = []() -> HANDLE {
        HANDLE h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
            if (WaitNamedPipeW(kPipeName, 1500)) {
                h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            }
        }
        return h;
    };

    HANDLE h = try_open();
    if (h != INVALID_HANDLE_VALUE) return h;

    // Auto-launch StarCopy.exe --daemon --silent --hide-console
    std::wstring exe = get_engine_exe_path();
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
        for (int attempt = 0; attempt < 25; ++attempt) {
            Sleep(40);
            h = try_open();
            if (h != INVALID_HANDLE_VALUE) return h;
        }
    }
    return INVALID_HANDLE_VALUE;
}

using FnDllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

HRESULT create_real_windows_file_operation(IFileOperation** ppOut) {
    static HMODULE hStorage = LoadLibraryExW(L"windows.storage.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hStorage) return HRESULT_FROM_WIN32(GetLastError());
    static auto fn = reinterpret_cast<FnDllGetClassObject>(
        reinterpret_cast<void*>(GetProcAddress(hStorage, "DllGetClassObject")));
    if (!fn) return E_FAIL;

    IClassFactory* cf = nullptr;
    HRESULT hr = fn(kGuidFileOperation, IID_IClassFactory, reinterpret_cast<void**>(&cf));
    if (FAILED(hr) || !cf) return FAILED(hr) ? hr : E_FAIL;
    hr = cf->CreateInstance(nullptr, IID_IFileOperation, reinterpret_cast<void**>(ppOut));
    cf->Release();
    return hr;
}

} // namespace

bool dispatch_job_to_daemon(
    const WireJobRequest& req,
    CompletePayload& out_done,
    IFileOperationProgressSink* const* sinks,
    size_t sink_count
) {
    HANDLE hPipe = connect_or_launch_daemon();
    if (hPipe == INVALID_HANDLE_VALUE) return false;

    std::vector<uint8_t> payload = req.serialize();
    MsgHeader hdr{kProtocolMagic, kProtocolVersion, static_cast<uint32_t>(MsgType::SubmitJob),
                  static_cast<uint32_t>(payload.size())};
    if (!write_all(hPipe, &hdr, sizeof(hdr)) || !write_all(hPipe, payload.data(), static_cast<uint32_t>(payload.size()))) {
        CloseHandle(hPipe);
        return false;
    }

    for (size_t i = 0; i < sink_count; ++i) {
        if (sinks[i]) sinks[i]->StartOperations();
    }

    bool got_complete = false;
    while (true) {
        MsgHeader rh{};
        if (!read_all(hPipe, &rh, sizeof(rh)) || rh.magic != kProtocolMagic) break;

        if (rh.type == static_cast<uint32_t>(MsgType::Progress) && rh.payload_bytes == sizeof(ProgressPayload)) {
            ProgressPayload prog{};
            if (!read_all(hPipe, &prog, sizeof(prog))) break;
            UINT total_work = (prog.bytes_total > 0) ? 1000 : static_cast<UINT>(std::max<uint64_t>(prog.files_total, 1));
            UINT so_far = (prog.bytes_total > 0)
                ? static_cast<UINT>(std::min<uint64_t>(1000, (prog.bytes_done * 1000ULL) / prog.bytes_total))
                : static_cast<UINT>(prog.files_done);
            for (size_t i = 0; i < sink_count; ++i) {
                if (sinks[i]) sinks[i]->UpdateProgress(total_work, so_far);
            }
        } else if (rh.type == static_cast<uint32_t>(MsgType::Complete) && rh.payload_bytes == sizeof(CompletePayload)) {
            if (read_all(hPipe, &out_done, sizeof(out_done))) {
                got_complete = true;
            }
            break;
        } else {
            break;
        }
    }

    CloseHandle(hPipe);
    if (got_complete) {
        for (size_t i = 0; i < sink_count; ++i) {
            if (sinks[i]) sinks[i]->FinishOperations(static_cast<HRESULT>(out_done.hresult));
        }
    }
    return got_complete;
}

CStarFileOperation::CStarFileOperation() {
    g_dll_refs.fetch_add(1, std::memory_order_relaxed);
}

CStarFileOperation::~CStarFileOperation() {
    for (auto& s : sinks_) {
        if (s.sink) s.sink->Release();
    }
    if (inner_) inner_->Release();
    g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
}

HRESULT CStarFileOperation::initialize_inner() {
    return create_real_windows_file_operation(&inner_);
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IFileOperation) {
        *ppv = static_cast<IFileOperation*>(this);
        AddRef();
        return S_OK;
    }
    // Delegate unknown/internal Windows interfaces directly to the real windows.storage.dll object
    if (inner_) return inner_->QueryInterface(riid, ppv);
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE CStarFileOperation::AddRef() {
    return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
}

ULONG STDMETHODCALLTYPE CStarFileOperation::Release() {
    long c = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0) delete this;
    return static_cast<ULONG>(c);
}

bool CStarFileOperation::is_enabled_in_registry() {
    wchar_t buf[16] = {};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\StarCopy", L"Enabled",
                     RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) {
        return buf[0] != L'0';
    }
    return true;
}

bool CStarFileOperation::extract_fs_path(IShellItem* item, std::wstring& out) {
    if (!item) return false;
    PWSTR psz = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) || !psz) {
        return false; // Virtual item (MTP, ZIP, Control Panel, etc.) -> fallback!
    }
    out.assign(psz);
    CoTaskMemFree(psz);
    return !out.empty();
}

bool CStarFileOperation::extract_items_paths(IUnknown* punkItems, std::vector<std::wstring>& out) {
    if (!punkItems) return false;

    // 1. Try IShellItemArray
    IShellItemArray* arr = nullptr;
    if (SUCCEEDED(punkItems->QueryInterface(IID_IShellItemArray, reinterpret_cast<void**>(&arr))) && arr) {
        DWORD count = 0;
        bool ok = SUCCEEDED(arr->GetCount(&count));
        for (DWORD i = 0; ok && i < count; ++i) {
            IShellItem* it = nullptr;
            if (SUCCEEDED(arr->GetItemAt(i, &it)) && it) {
                std::wstring p;
                ok = extract_fs_path(it, p);
                it->Release();
                if (ok) out.push_back(std::move(p));
            } else {
                ok = false;
            }
        }
        arr->Release();
        return ok && !out.empty();
    }

    // 2. Try IDataObject (CF_HDROP)
    IDataObject* dobj = nullptr;
    if (SUCCEEDED(punkItems->QueryInterface(IID_IDataObject, reinterpret_cast<void**>(&dobj))) && dobj) {
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        bool ok = false;
        if (SUCCEEDED(dobj->GetData(&fmt, &stg))) {
            HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
            if (hDrop) {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                ok = (count > 0);
                for (UINT i = 0; i < count; ++i) {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    std::wstring p(len + 1, L'\0');
                    DragQueryFileW(hDrop, i, p.data(), len + 1);
                    p.resize(len);
                    out.push_back(std::move(p));
                }
                GlobalUnlock(stg.hGlobal);
            }
            ReleaseStgMedium(&stg);
        }
        dobj->Release();
        return ok;
    }

    // 3. Try single IShellItem
    IShellItem* single = nullptr;
    if (SUCCEEDED(punkItems->QueryInterface(IID_IShellItem, reinterpret_cast<void**>(&single))) && single) {
        std::wstring p;
        bool ok = extract_fs_path(single, p);
        single->Release();
        if (ok) out.push_back(std::move(p));
        return ok;
    }

    return false;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::Advise(IFileOperationProgressSink* pfops, DWORD* pdwCookie) {
    if (!pfops || !pdwCookie) return E_POINTER;
    DWORD inner_cookie = 0;
    HRESULT hr = inner_ ? inner_->Advise(pfops, &inner_cookie) : S_OK;
    if (SUCCEEDED(hr)) {
        DWORD c = inner_ ? inner_cookie : next_cookie_++;
        pfops->AddRef();
        sinks_.push_back({c, pfops});
        *pdwCookie = c;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::Unadvise(DWORD dwCookie) {
    for (auto it = sinks_.begin(); it != sinks_.end(); ++it) {
        if (it->cookie == dwCookie) {
            if (it->sink) it->sink->Release();
            sinks_.erase(it);
            break;
        }
    }
    return inner_ ? inner_->Unadvise(dwCookie) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::SetOperationFlags(DWORD dwOperationFlags) {
    op_flags_ = dwOperationFlags;
    return inner_ ? inner_->SetOperationFlags(dwOperationFlags) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::SetProgressMessage(LPCWSTR pszMessage) {
    return inner_ ? inner_->SetProgressMessage(pszMessage) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::SetProgressDialog(IOperationsProgressDialog* popd) {
    return inner_ ? inner_->SetProgressDialog(popd) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::SetProperties(IPropertyChangeArray* pproparray) {
    can_accelerate_ = false;
    return inner_ ? inner_->SetProperties(pproparray) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::SetOwnerWindow(HWND hwndOwner) {
    return inner_ ? inner_->SetOwnerWindow(hwndOwner) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::ApplyPropertiesToItem(IShellItem* psiItem) {
    can_accelerate_ = false;
    return inner_ ? inner_->ApplyPropertiesToItem(psiItem) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::ApplyPropertiesToItems(IUnknown* punkItems) {
    can_accelerate_ = false;
    return inner_ ? inner_->ApplyPropertiesToItems(punkItems) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::RenameItem(IShellItem* psiItem, LPCWSTR pszNewName, IFileOperationProgressSink* pfopsItem) {
    can_accelerate_ = false;
    return inner_ ? inner_->RenameItem(psiItem, pszNewName, pfopsItem) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::RenameItems(IUnknown* pUnkItems, LPCWSTR pszNewName) {
    can_accelerate_ = false;
    return inner_ ? inner_->RenameItems(pUnkItems, pszNewName) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::MoveItem(IShellItem* psiItem, IShellItem* psiDestinationFolder,
                                                        LPCWSTR pszNewName, IFileOperationProgressSink* pfopsItem) {
    std::wstring s, d;
    if (can_accelerate_ && extract_fs_path(psiItem, s) && extract_fs_path(psiDestinationFolder, d)) {
        queued_.push_back({CopyMode::Move, std::move(s), std::move(d), pszNewName ? std::wstring(pszNewName) : L""});
    } else {
        can_accelerate_ = false;
    }
    return inner_ ? inner_->MoveItem(psiItem, psiDestinationFolder, pszNewName, pfopsItem) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::MoveItems(IUnknown* punkItems, IShellItem* psiDestinationFolder) {
    std::vector<std::wstring> srcs;
    std::wstring d;
    if (can_accelerate_ && extract_items_paths(punkItems, srcs) && extract_fs_path(psiDestinationFolder, d)) {
        for (auto& s : srcs) queued_.push_back({CopyMode::Move, std::move(s), d, L""});
    } else {
        can_accelerate_ = false;
    }
    return inner_ ? inner_->MoveItems(punkItems, psiDestinationFolder) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::CopyItem(IShellItem* psiItem, IShellItem* psiDestinationFolder,
                                                        LPCWSTR pszCopyName, IFileOperationProgressSink* pfopsItem) {
    std::wstring s, d;
    if (can_accelerate_ && extract_fs_path(psiItem, s) && extract_fs_path(psiDestinationFolder, d)) {
        queued_.push_back({CopyMode::Force, std::move(s), std::move(d), pszCopyName ? std::wstring(pszCopyName) : L""});
    } else {
        can_accelerate_ = false;
    }
    return inner_ ? inner_->CopyItem(psiItem, psiDestinationFolder, pszCopyName, pfopsItem) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::CopyItems(IUnknown* punkItems, IShellItem* psiDestinationFolder) {
    std::vector<std::wstring> srcs;
    std::wstring d;
    if (can_accelerate_ && extract_items_paths(punkItems, srcs) && extract_fs_path(psiDestinationFolder, d)) {
        for (auto& s : srcs) queued_.push_back({CopyMode::Force, std::move(s), d, L""});
    } else {
        can_accelerate_ = false;
    }
    return inner_ ? inner_->CopyItems(punkItems, psiDestinationFolder) : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::DeleteItem(IShellItem* psiItem, IFileOperationProgressSink* pfopsItem) {
    // Delegate Recycle Bin deletes (FOF_ALLOWUNDO) to Windows Shell so Recycle Bin metadata stays intact
    can_accelerate_ = false;
    return inner_ ? inner_->DeleteItem(psiItem, pfopsItem) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::DeleteItems(IUnknown* punkItems) {
    can_accelerate_ = false;
    return inner_ ? inner_->DeleteItems(punkItems) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::NewItem(IShellItem* psiDestinationFolder, DWORD dwFileAttributes,
                                                       LPCWSTR pszName, LPCWSTR pszTemplateName, IFileOperationProgressSink* pfopsItem) {
    can_accelerate_ = false;
    return inner_ ? inner_->NewItem(psiDestinationFolder, dwFileAttributes, pszName, pszTemplateName, pfopsItem) : E_NOTIMPL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::PerformOperations() {
    any_aborted_ = false;

    // Only accelerate when: enabled, all queued items are real FS paths, same mode & destination, and not rename-on-collision
    bool rename_on_collision = (op_flags_ & FOF_RENAMEONCOLLISION) != 0;
    if (can_accelerate_ && !queued_.empty() && !rename_on_collision && is_enabled_in_registry()) {
        CopyMode batch_mode = queued_[0].mode;
        std::wstring batch_dst = queued_[0].dst_folder;
        bool uniform = true;
        for (const auto& q : queued_) {
            if (q.mode != batch_mode || q.dst_folder != batch_dst) {
                uniform = false;
                break;
            }
        }

        if (uniform) {
            WireJobRequest req;
            req.mode = batch_mode;
            req.flags = ((op_flags_ & (FOF_SILENT | FOF_NO_UI)) != 0) ? kFlagSilent : kFlagNone;
            req.destination = batch_dst;
            for (const auto& q : queued_) {
                req.sources.push_back(q.src);
                req.dest_names.push_back(q.new_name);
            }

            std::vector<IFileOperationProgressSink*> raw_sinks;
            raw_sinks.reserve(sinks_.size());
            for (const auto& s : sinks_) raw_sinks.push_back(s.sink);

            CompletePayload done{};
            if (dispatch_job_to_daemon(req, done, raw_sinks.data(), raw_sinks.size())) {
                queued_.clear();
                HRESULT hr = static_cast<HRESULT>(done.hresult);
                if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) any_aborted_ = true;
                return hr;
            }
        }
    }

    // Transparent fallback to real windows.storage.dll!
    queued_.clear();
    return inner_ ? inner_->PerformOperations() : E_FAIL;
}

HRESULT STDMETHODCALLTYPE CStarFileOperation::GetAnyOperationsAborted(WINBOOL* pfAnyOperationsAborted) {
    if (!pfAnyOperationsAborted) return E_POINTER;
    if (any_aborted_) {
        *pfAnyOperationsAborted = TRUE;
        return S_OK;
    }
    if (inner_) return inner_->GetAnyOperationsAborted(pfAnyOperationsAborted);
    *pfAnyOperationsAborted = FALSE;
    return S_OK;
}

} // namespace sc
