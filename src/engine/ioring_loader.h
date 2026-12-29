#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifdef STARCOPY_XP
namespace sc {
struct IoRingApi {
    bool available{false};
    static const IoRingApi& get() { static IoRingApi inst; return inst; }
};
} // namespace sc
#else
#include <ioringapi.h>

namespace sc {

// MinGW-w64 11 headers predate Win11 22H2 IoRing v3 enum constants (300 & advisory bit 1)
static constexpr int kIoRingVersion3Value = 300;
static constexpr IORING_CREATE_ADVISORY_FLAGS kIoRingSkipBuilderChecks =
    static_cast<IORING_CREATE_ADVISORY_FLAGS>(1);

// Dynamically loads Windows 11 IoRing APIs from kernelbase.dll so the same binary
// runs with IoRing acceleration on Win11 22H2/24H2 and gracefully falls back on Win10.
struct IoRingApi {
    using FnQueryCaps = HRESULT(WINAPI*)(IORING_CAPABILITIES*);
    using FnCreate = HRESULT(WINAPI*)(IORING_VERSION, IORING_CREATE_FLAGS, UINT32, UINT32, HIORING*);
    using FnClose = HRESULT(WINAPI*)(HIORING);
    using FnSubmit = HRESULT(WINAPI*)(HIORING, UINT32, UINT32, UINT32*);
    using FnPop = HRESULT(WINAPI*)(HIORING, IORING_CQE*);
    using FnBuildRead = HRESULT(WINAPI*)(HIORING, IORING_HANDLE_REF, IORING_BUFFER_REF, UINT32, UINT64, UINT_PTR, IORING_SQE_FLAGS);
    using FnBuildWrite = HRESULT(WINAPI*)(HIORING, IORING_HANDLE_REF, IORING_BUFFER_REF, UINT32, UINT64, FILE_WRITE_FLAGS, UINT_PTR, IORING_SQE_FLAGS);

    FnQueryCaps  QueryIoRingCapabilities{nullptr};
    FnCreate     CreateIoRing{nullptr};
    FnClose      CloseIoRing{nullptr};
    FnSubmit     SubmitIoRing{nullptr};
    FnPop        PopIoRingCompletion{nullptr};
    FnBuildRead  BuildIoRingReadFile{nullptr};
    FnBuildWrite BuildIoRingWriteFile{nullptr};

    IORING_VERSION max_version{IORING_VERSION_INVALID};
    bool available{false};

    static const IoRingApi& get() {
        static IoRingApi instance = load();
        return instance;
    }

private:
    static IoRingApi load() {
        IoRingApi api;
        HMODULE h = GetModuleHandleW(L"kernelbase.dll");
        if (!h) h = LoadLibraryW(L"kernelbase.dll");
        if (!h) return api;

        auto load_fn = [h](const char* name) -> void* {
            return reinterpret_cast<void*>(GetProcAddress(h, name));
        };
        api.QueryIoRingCapabilities = reinterpret_cast<FnQueryCaps>(load_fn("QueryIoRingCapabilities"));
        api.CreateIoRing            = reinterpret_cast<FnCreate>(load_fn("CreateIoRing"));
        api.CloseIoRing             = reinterpret_cast<FnClose>(load_fn("CloseIoRing"));
        api.SubmitIoRing            = reinterpret_cast<FnSubmit>(load_fn("SubmitIoRing"));
        api.PopIoRingCompletion     = reinterpret_cast<FnPop>(load_fn("PopIoRingCompletion"));
        api.BuildIoRingReadFile     = reinterpret_cast<FnBuildRead>(load_fn("BuildIoRingReadFile"));
        api.BuildIoRingWriteFile    = reinterpret_cast<FnBuildWrite>(load_fn("BuildIoRingWriteFile"));

        if (api.QueryIoRingCapabilities && api.CreateIoRing && api.CloseIoRing &&
            api.SubmitIoRing && api.PopIoRingCompletion &&
            api.BuildIoRingReadFile && api.BuildIoRingWriteFile) {
            IORING_CAPABILITIES caps{};
            if (SUCCEEDED(api.QueryIoRingCapabilities(&caps)) && static_cast<int>(caps.MaxVersion) >= kIoRingVersion3Value) {
                api.max_version = caps.MaxVersion;
                api.available = true;
            }
        }
        return api;
    }
};

} // namespace sc
#endif
