#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shobjidl.h>
#include <atomic>
#include <string>
#include <vector>
#include "../common/protocol.h"

namespace sc {

extern std::atomic<long> g_dll_refs;

// {3ad05575-8857-4850-9277-11b85bdb8e09}
static constexpr GUID kGuidFileOperation =
    {0x3ad05575, 0x8857, 0x4850, {0x92, 0x77, 0x11, 0xb8, 0x5b, 0xdb, 0x8e, 0x09}};

// {9E7C4B12-6A31-4D85-9C2F-54A18B7D3E01}
static constexpr GUID kGuidStarDragDrop =
    {0x9e7c4b12, 0x6a31, 0x4d85, {0x9c, 0x2f, 0x54, 0xa1, 0x8b, 0x7d, 0x3e, 0x01}};

// Helper shared by COM proxy & DragDrop handler to send a job to StarCopy.exe daemon
// (auto-launching StarCopy.exe --daemon --silent if needed).
bool dispatch_job_to_daemon(
    const WireJobRequest& req,
    CompletePayload& out_done,
    IFileOperationProgressSink* const* sinks,
    size_t sink_count
);

class CStarFileOperation final : public IFileOperation {
public:
    CStarFileOperation();
    ~CStarFileOperation();

    HRESULT initialize_inner();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // IFileOperation
    HRESULT STDMETHODCALLTYPE Advise(IFileOperationProgressSink* pfops, DWORD* pdwCookie) override;
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD dwCookie) override;
    HRESULT STDMETHODCALLTYPE SetOperationFlags(DWORD dwOperationFlags) override;
    HRESULT STDMETHODCALLTYPE SetProgressMessage(LPCWSTR pszMessage) override;
    HRESULT STDMETHODCALLTYPE SetProgressDialog(IOperationsProgressDialog* popd) override;
    HRESULT STDMETHODCALLTYPE SetProperties(IPropertyChangeArray* pproparray) override;
    HRESULT STDMETHODCALLTYPE SetOwnerWindow(HWND hwndOwner) override;
    HRESULT STDMETHODCALLTYPE ApplyPropertiesToItem(IShellItem* psiItem) override;
    HRESULT STDMETHODCALLTYPE ApplyPropertiesToItems(IUnknown* punkItems) override;
    HRESULT STDMETHODCALLTYPE RenameItem(IShellItem* psiItem, LPCWSTR pszNewName, IFileOperationProgressSink* pfopsItem) override;
    HRESULT STDMETHODCALLTYPE RenameItems(IUnknown* pUnkItems, LPCWSTR pszNewName) override;
    HRESULT STDMETHODCALLTYPE MoveItem(IShellItem* psiItem, IShellItem* psiDestinationFolder, LPCWSTR pszNewName, IFileOperationProgressSink* pfopsItem) override;
    HRESULT STDMETHODCALLTYPE MoveItems(IUnknown* punkItems, IShellItem* psiDestinationFolder) override;
    HRESULT STDMETHODCALLTYPE CopyItem(IShellItem* psiItem, IShellItem* psiDestinationFolder, LPCWSTR pszCopyName, IFileOperationProgressSink* pfopsItem) override;
    HRESULT STDMETHODCALLTYPE CopyItems(IUnknown* punkItems, IShellItem* psiDestinationFolder) override;
    HRESULT STDMETHODCALLTYPE DeleteItem(IShellItem* psiItem, IFileOperationProgressSink* pfopsItem) override;
    HRESULT STDMETHODCALLTYPE DeleteItems(IUnknown* punkItems) override;
    HRESULT STDMETHODCALLTYPE NewItem(IShellItem* psiDestinationFolder, DWORD dwFileAttributes, LPCWSTR pszName, LPCWSTR pszTemplateName, IFileOperationProgressSink* pfopsItem) override;
    HRESULT STDMETHODCALLTYPE PerformOperations() override;
    HRESULT STDMETHODCALLTYPE GetAnyOperationsAborted(WINBOOL* pfAnyOperationsAborted) override;

private:
    struct QueuedOp {
        CopyMode mode;
        std::wstring src;
        std::wstring dst_folder;
        std::wstring new_name;
    };

    struct SinkEntry {
        DWORD cookie;
        IFileOperationProgressSink* sink;
    };

    bool extract_fs_path(IShellItem* item, std::wstring& out);
    bool extract_items_paths(IUnknown* punkItems, std::vector<std::wstring>& out);
    bool is_enabled_in_registry();

    std::atomic<long> ref_{1};
    IFileOperation* inner_{nullptr};
    DWORD op_flags_{0};
    bool can_accelerate_{true};
    bool any_aborted_{false};
    std::vector<QueuedOp> queued_;
    std::vector<SinkEntry> sinks_;
    DWORD next_cookie_{1000};
};

} // namespace sc
