// StarCopy Windows XP SP3+ Shell Extension & SHFileOperationW In-Memory Hook DLL
// Zero Vista+ PE imports (verified via objdump -p, Subsystem 5.01).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <unknwn.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "../common/protocol.h"
#include "../common/xp_compat.h"
#include "iat_hook.h"

namespace sc {

static const GUID kGuidStarDragDropXp = {
    0x9e7c4b12, 0x6a31, 0x4d85, {0x9c, 0x2f, 0x54, 0xa1, 0x8b, 0x7d, 0x3e, 0x01}
};

std::atomic<long> g_xp_dll_refs{0};

class CStarXpDragDrop final : public IShellExtInit, public IContextMenu {
public:
    CStarXpDragDrop() { g_xp_dll_refs.fetch_add(1, std::memory_order_relaxed); }
    ~CStarXpDragDrop() { g_xp_dll_refs.fetch_sub(1, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IShellExtInit) {
            *ppv = static_cast<IShellExtInit*>(this); AddRef(); return S_OK;
        }
        if (riid == IID_IContextMenu) {
            *ppv = static_cast<IContextMenu*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        long c = ref_.fetch_sub(1) - 1;
        if (c == 0) delete this;
        return static_cast<ULONG>(c);
    }

    HRESULT STDMETHODCALLTYPE Initialize(LPCITEMIDLIST pidlFolder, IDataObject* pdtobj, HKEY) override {
        dst_.clear(); srcs_.clear();
        if (!pidlFolder || !pdtobj) return E_INVALIDARG;
        wchar_t dst[MAX_PATH] = {};
        if (!SHGetPathFromIDListW(pidlFolder, dst) || dst[0] == L'\0') return E_FAIL;
        dst_ = dst;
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
                srcs_.push_back(std::move(s));
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
        return srcs_.empty() ? E_FAIL : S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryContextMenu(HMENU hmenu, UINT idx, UINT idFirst, UINT, UINT uFlags) override {
        if (uFlags & CMF_DEFAULTONLY) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
        InsertMenuW(hmenu, idx, MF_STRING | MF_BYPOSITION, idFirst, L"StarCopy Here");
        InsertMenuW(hmenu, idx + 1, MF_STRING | MF_BYPOSITION, idFirst + 1, L"StarMove Here");
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 2);
    }

    HRESULT STDMETHODCALLTYPE InvokeCommand(CMINVOKECOMMANDINFO* pici) override {
        if (!pici || HIWORD(pici->lpVerb) != 0) return E_INVALIDARG;
        UINT cmd = LOWORD(pici->lpVerb);
        if (cmd > 1) return E_INVALIDARG;
        SHFILEOPSTRUCTW op{};
        op.wFunc = (cmd == 1) ? FO_MOVE : FO_COPY;
        std::wstring from_zz;
        for (const auto& s : srcs_) { from_zz += s; from_zz.push_back(L'\0'); }
        from_zz.push_back(L'\0');
        std::wstring to_zz = dst_; to_zz.push_back(L'\0'); to_zz.push_back(L'\0');
        std::thread([f = std::move(from_zz), t = std::move(to_zz), func = op.wFunc]() {
            SHFILEOPSTRUCTW run_op{};
            run_op.wFunc = func;
            run_op.pFrom = f.c_str();
            run_op.pTo = t.c_str();
            StarCopy_SHFileOperationW(&run_op);
        }).detach();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCommandString(UINT_PTR idCmd, UINT uType, UINT*, CHAR* pszName, UINT cchMax) override {
        if (uType == GCS_HELPTEXTW && cchMax > 0) {
            const wchar_t* msg = (idCmd == 1) ? L"Move with StarCopy" : L"Copy with StarCopy";
            wcsncpy(reinterpret_cast<wchar_t*>(pszName), msg, cchMax - 1);
            reinterpret_cast<wchar_t*>(pszName)[cchMax - 1] = L'\0';
            return S_OK;
        }
        return E_NOTIMPL;
    }

private:
    std::atomic<long> ref_{1};
    std::wstring dst_;
    std::vector<std::wstring> srcs_;
};

class CStarXpClassFactory final : public IClassFactory {
public:
    CStarXpClassFactory() { g_xp_dll_refs.fetch_add(1, std::memory_order_relaxed); }
    ~CStarXpClassFactory() { g_xp_dll_refs.fetch_sub(1, std::memory_order_relaxed); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        long c = ref_.fetch_sub(1) - 1;
        if (c == 0) delete this;
        return static_cast<ULONG>(c);
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pOuter) return CLASS_E_NOAGGREGATION;
        auto* obj = new CStarXpDragDrop();
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_xp_dll_refs.fetch_add(1); else g_xp_dll_refs.fetch_sub(1);
        return S_OK;
    }
private:
    std::atomic<long> ref_{1};
};

} // namespace sc

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hInst);
        sc::install_shfileop_iat_hook(false);
    } else if (reason == DLL_PROCESS_DETACH) {
        sc::uninstall_shfileop_iat_hook();
    }
    return TRUE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid == sc::kGuidStarDragDropXp) {
        auto* cf = new sc::CStarXpClassFactory();
        HRESULT hr = cf->QueryInterface(riid, ppv);
        cf->Release();
        return hr;
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow() {
    return (sc::g_xp_dll_refs.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}
