#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <unknwn.h>
#include <atomic>
#include "file_op_proxy.h"
#include "drag_drop_ext.h"
#include "iat_hook.h"

namespace sc {

std::atomic<long> g_dll_refs{0};

class CStarClassFactory final : public IClassFactory {
public:
    explicit CStarClassFactory(bool is_drag_drop) : is_drag_drop_(is_drag_drop) {
        g_dll_refs.fetch_add(1, std::memory_order_relaxed);
    }
    ~CStarClassFactory() {
        g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        long c = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) delete this;
        return static_cast<ULONG>(c);
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        if (is_drag_drop_) {
            auto* obj = new CStarDragDropExt();
            HRESULT hr = obj->QueryInterface(riid, ppv);
            obj->Release();
            return hr;
        }

        auto* obj = new CStarFileOperation();
        obj->initialize_inner(); // Best-effort load of real windows.storage.dll fallback
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_dll_refs.fetch_add(1, std::memory_order_relaxed);
        else g_dll_refs.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<long> ref_{1};
    bool is_drag_drop_{false};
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
    if (rclsid == sc::kGuidFileOperation) {
        auto* cf = new sc::CStarClassFactory(false);
        HRESULT hr = cf->QueryInterface(riid, ppv);
        cf->Release();
        return hr;
    }
    if (rclsid == sc::kGuidStarDragDrop) {
        auto* cf = new sc::CStarClassFactory(true);
        HRESULT hr = cf->QueryInterface(riid, ppv);
        cf->Release();
        return hr;
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow() {
    return (sc::g_dll_refs.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}
