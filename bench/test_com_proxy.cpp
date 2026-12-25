#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <atomic>
#include <cstdio>
#include <string>

static const GUID kClsidFileOp =
    {0x3ad05575, 0x8857, 0x4850, {0x92, 0x77, 0x11, 0xb8, 0x5b, 0xdb, 0x8e, 0x09}};

class TestProgressSink final : public IFileOperationProgressSink {
public:
    std::atomic<int> start_calls{0};
    std::atomic<int> progress_calls{0};
    std::atomic<int> finish_calls{0};
    HRESULT finish_hr{E_FAIL};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink) {
            *ppv = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(--ref_);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override { start_calls++; return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT hrResult) override { finish_calls++; finish_hr = hrResult; return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem*, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { progress_calls++; return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

private:
    std::atomic<long> ref_{1};
};

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        fwprintf(stderr, L"Usage: test_com_proxy.exe <src_file_or_dir> <dst_dir>\n");
        return 2;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        fwprintf(stderr, L"CoInitializeEx failed\n");
        return 1;
    }

    IFileOperation* fop = nullptr;
    HRESULT hr = CoCreateInstance(kClsidFileOp, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOperation, reinterpret_cast<void**>(&fop));
    if (FAILED(hr) || !fop) {
        fwprintf(stderr, L"CoCreateInstance(CLSID_FileOperation) failed: 0x%08lx\n", hr);
        CoUninitialize();
        return 1;
    }

    HMODULE hShellProxy = GetModuleHandleW(L"StarCopyShell.dll");
    wprintf(L"[COM Test] StarCopyShell.dll loaded in process: %ls\n", hShellProxy ? L"YES (intercepted!)" : L"NO (stock Windows)");

    auto* sink = new TestProgressSink();
    DWORD cookie = 0;
    fop->Advise(sink, &cookie);
    fop->SetOperationFlags(FOF_NO_UI | FOF_SILENT | FOF_NOCONFIRMATION);

    IShellItem* srcItem = nullptr;
    IShellItem* dstItem = nullptr;
    hr = SHCreateItemFromParsingName(argv[1], nullptr, IID_IShellItem, reinterpret_cast<void**>(&srcItem));
    if (SUCCEEDED(hr)) {
        hr = SHCreateItemFromParsingName(argv[2], nullptr, IID_IShellItem, reinterpret_cast<void**>(&dstItem));
    }
    if (FAILED(hr) || !srcItem || !dstItem) {
        fwprintf(stderr, L"SHCreateItemFromParsingName failed: 0x%08lx\n", hr);
        if (srcItem) srcItem->Release();
        if (dstItem) dstItem->Release();
        fop->Unadvise(cookie);
        sink->Release();
        fop->Release();
        CoUninitialize();
        return 1;
    }

    hr = fop->CopyItem(srcItem, dstItem, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        hr = fop->PerformOperations();
    }

    wprintf(L"[COM Test] PerformOperations hr=0x%08lx | Start=%d Progress=%d Finish=%d (finish_hr=0x%08lx)\n",
            hr, sink->start_calls.load(), sink->progress_calls.load(), sink->finish_calls.load(), sink->finish_hr);

    srcItem->Release();
    dstItem->Release();
    fop->Unadvise(cookie);
    sink->Release();
    fop->Release();
    CoUninitialize();
    return (SUCCEEDED(hr) && hShellProxy != nullptr) ? 0 : 1;
}
