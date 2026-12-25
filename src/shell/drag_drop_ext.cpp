#include "drag_drop_ext.h"
#include "file_op_proxy.h"
#include <shellapi.h>
#include <thread>

namespace sc {

namespace {
constexpr UINT kCmdCopyHere = 0;
constexpr UINT kCmdMoveHere = 1;
constexpr UINT kCmdCount    = 2;
}

CStarDragDropExt::CStarDragDropExt() {
    g_dll_refs.fetch_add(1, std::memory_order_relaxed);
}

CStarDragDropExt::~CStarDragDropExt() {
    g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
}

HRESULT STDMETHODCALLTYPE CStarDragDropExt::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IShellExtInit) {
        *ppv = static_cast<IShellExtInit*>(this);
        AddRef();
        return S_OK;
    }
    if (riid == IID_IContextMenu) {
        *ppv = static_cast<IContextMenu*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE CStarDragDropExt::AddRef() {
    return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
}

ULONG STDMETHODCALLTYPE CStarDragDropExt::Release() {
    long c = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (c == 0) delete this;
    return static_cast<ULONG>(c);
}

HRESULT STDMETHODCALLTYPE CStarDragDropExt::Initialize(PCIDLIST_ABSOLUTE pidlFolder, IDataObject* pdtobj, HKEY) {
    dst_folder_.clear();
    sources_.clear();
    if (!pidlFolder || !pdtobj) return E_INVALIDARG;

    wchar_t dst[MAX_PATH] = {};
    if (!SHGetPathFromIDListW(pidlFolder, dst) || dst[0] == L'\0') return E_FAIL;
    dst_folder_ = dst;

    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (FAILED(pdtobj->GetData(&fmt, &stg))) return E_FAIL;

    HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
    if (hDrop) {
        UINT n = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
            std::wstring s(len + 1, L'\0');
            DragQueryFileW(hDrop, i, s.data(), len + 1);
            s.resize(len);
            sources_.push_back(std::move(s));
        }
        GlobalUnlock(stg.hGlobal);
    }
    ReleaseStgMedium(&stg);
    return sources_.empty() ? E_FAIL : S_OK;
}

HRESULT STDMETHODCALLTYPE CStarDragDropExt::QueryContextMenu(HMENU hmenu, UINT indexMenu, UINT idCmdFirst, UINT, UINT uFlags) {
    if (uFlags & CMF_DEFAULTONLY) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
    InsertMenuW(hmenu, indexMenu, MF_STRING | MF_BYPOSITION, idCmdFirst + kCmdCopyHere, L"StarCopy Here");
    InsertMenuW(hmenu, indexMenu + 1, MF_STRING | MF_BYPOSITION, idCmdFirst + kCmdMoveHere, L"StarMove Here");
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, kCmdCount);
}

HRESULT STDMETHODCALLTYPE CStarDragDropExt::InvokeCommand(CMINVOKECOMMANDINFO* pici) {
    if (!pici || HIWORD(pici->lpVerb) != 0) return E_INVALIDARG;
    UINT cmd = LOWORD(pici->lpVerb);
    if (cmd != kCmdCopyHere && cmd != kCmdMoveHere) return E_INVALIDARG;

    WireJobRequest req;
    req.mode = (cmd == kCmdMoveHere) ? CopyMode::Move : CopyMode::Force;
    req.flags = kFlagNone;
    req.destination = dst_folder_;
    req.sources = sources_;

    // Dispatch asynchronously so Explorer's UI thread never stalls
    std::thread([req = std::move(req)]() {
        CompletePayload done{};
        dispatch_job_to_daemon(req, done, nullptr, 0);
    }).detach();

    return S_OK;
}

HRESULT STDMETHODCALLTYPE CStarDragDropExt::GetCommandString(UINT_PTR idCmd, UINT uType, UINT*, CHAR* pszName, UINT cchMax) {
    if (uType == GCS_HELPTEXTW && cchMax > 0) {
        const wchar_t* msg = (idCmd == kCmdMoveHere)
            ? L"Move items using StarCopy fast engine"
            : L"Copy items using StarCopy fast engine";
        wcsncpy(reinterpret_cast<wchar_t*>(pszName), msg, cchMax - 1);
        reinterpret_cast<wchar_t*>(pszName)[cchMax - 1] = L'\0';
        return S_OK;
    }
    return E_NOTIMPL;
}

} // namespace sc
