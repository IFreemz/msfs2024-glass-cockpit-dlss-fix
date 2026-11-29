// Fixture stand-in for the driver's _nvngx.dll: "DLSS" that leaves the output untouched and reports success.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d12.h>
#include "../src/ngx_interface.hpp"

static unsigned calls = 0;
extern "C" __declspec(dllexport) unsigned FakeNgxCalls() { return calls; }

// The work itself, separate from the export so that a test can redirect the export (--hotpatch) and still reach it.
extern "C" __declspec(dllexport) __declspec(noinline) NVSDK_NGX_Result FakeEvaluateBody(
    ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback) {
    ++calls;
    return NVSDK_NGX_Result_Success;
}
// A new handle (or, for a test of a handle's memory used again, the one passed in).
extern "C" __declspec(noinline) NVSDK_NGX_Result FakeCreateFeature(ID3D12GraphicsCommandList*, int feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** handle) {
    static char handles[16];
    static unsigned made = 0;
    if (feature <= 0 || made >= 16) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    if (!*handle) *handle = reinterpret_cast<NVSDK_NGX_Handle*>(&handles[made++]); // opaque: nothing may read it
    return NVSDK_NGX_Result_Success;
}
extern "C" NVSDK_NGX_Result FakeEvaluate(
    ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, PFN_NVSDK_NGX_ProgressCallback progress) {
    return FakeEvaluateBody(list, handle, parameters, progress);
}
extern "C" NVSDK_NGX_Result FakeEvaluateC(
    ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C) {
    ++calls;
    return NVSDK_NGX_Result_Success;
}
