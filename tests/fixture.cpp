// Offline test of the Glass Cockpit DLSS Fix inside a fake FlightSimulator2024.exe, which loads the fix as its dxgi.dll
// (from its own folder, as the sim does), or, with the add-on next to it, a real ReShade that loads the add-on.
// A perspective display quad (captured cockpit VS) samples a detailed 768x768 texture at 1280x720 with per-frame
// jitter; scene colour = gain * linear(texture) + offset. A fake _nvngx.dll "evaluate" leaves the 1920x1080 output
// magenta, so after the hook every display pixel must come from the overlay. The result is compared with an
// unjittered 1920x1080 reference render of the same quad. With --fsr the frames go through a fake
// amd_fidelityfx_dx12.dll ffxDispatch instead, with the colour input left in a pixel-shader-only state. With --vr
// the display is drawn like the sim's VR mode: one instanced draw, one eye per instance into 2-layer targets, then
// one upscaler call per eye (each eye's layer copied to the colour input) checked against that eye's reference. Like
// the sim with foveated rendering, the eyes are upscaled out of layer order (eye 1 first) and each result is then
// copied into its layer of a final layered image, from which the add-on learns the order.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wincodec.h>
#include <Psapi.h>
#include "../src/ngx_interface.hpp"
#include "../src/ffx_interface.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

static HRESULT save_png(const std::filesystem::path& path, UINT width, UINT height, UINT pitch, BYTE* data) {
    const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT result = S_OK;
    {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICFormatConverter> converter;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(result)) result = factory->CreateStream(&stream);
        if (SUCCEEDED(result)) result = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
        if (SUCCEEDED(result)) result = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (SUCCEEDED(result)) result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(result)) result = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(result)) result = frame->Initialize(nullptr);
        if (SUCCEEDED(result)) result = frame->SetSize(width, height);
        if (SUCCEEDED(result)) result = frame->SetPixelFormat(&format);
        if (SUCCEEDED(result)) result = factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppRGBA,
            pitch, pitch * height, data, &bitmap);
        if (SUCCEEDED(result)) result = factory->CreateFormatConverter(&converter);
        if (SUCCEEDED(result)) result = converter->Initialize(bitmap.Get(), format, WICBitmapDitherTypeNone, nullptr, 0,
            WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(result)) result = frame->WriteSource(converter.Get(), nullptr);
        if (SUCCEEDED(result)) result = frame->Commit();
        if (SUCCEEDED(result)) result = encoder->Commit();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}

static void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
static void check(HRESULT hr, int line = __builtin_LINE()) {
    if (FAILED(hr)) { std::printf("line=%d hr=0x%08lx\n", line, static_cast<unsigned long>(hr)); throw std::runtime_error("D3D12 call failed"); }
}
static std::vector<char> load(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "file missing");
    return {std::istreambuf_iterator<char>(input), {}};
}

constexpr UINT render_w = 1280, render_h = 720, output_w = 1920, output_h = 1080;
const std::array<float, 3> gain{1.6f, 1.2f, 0.9f}, offset{0.02f, 0.01f, 0.03f};

struct Params final : NVSDK_NGX_Parameter {
    ID3D12Resource *colour = nullptr, *output = nullptr, *depth = nullptr;
    float jitter_x = 0, jitter_y = 0;
    UINT w = render_w, h = render_h;
    void Set(const char*, unsigned long long) override {}
    void Set(const char*, float) override {}
    void Set(const char*, double) override {}
    void Set(const char*, unsigned int) override {}
    void Set(const char*, int) override {}
    void Set(const char*, ID3D11Resource*) override {}
    void Set(const char*, ID3D12Resource*) override {}
    void Set(const char*, void*) override {}
    void Reset() override {}
    NVSDK_NGX_Result Get(const char*, unsigned long long*) const override { return NVSDK_NGX_Result_FAIL_InvalidParameter; }
    NVSDK_NGX_Result Get(const char* key, float* value) const override {
        if (!std::strcmp(key, NVSDK_NGX_Parameter_Jitter_Offset_X)) { *value = jitter_x; return NVSDK_NGX_Result_Success; }
        if (!std::strcmp(key, NVSDK_NGX_Parameter_Jitter_Offset_Y)) { *value = jitter_y; return NVSDK_NGX_Result_Success; }
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    NVSDK_NGX_Result Get(const char*, double*) const override { return NVSDK_NGX_Result_FAIL_InvalidParameter; }
    NVSDK_NGX_Result Get(const char*, int*) const override { return NVSDK_NGX_Result_FAIL_InvalidParameter; }
    NVSDK_NGX_Result Get(const char*, ID3D11Resource**) const override { return NVSDK_NGX_Result_FAIL_InvalidParameter; }
    NVSDK_NGX_Result Get(const char* key, unsigned int* value) const override {
        if (!std::strcmp(key, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width)) *value = w;
        else if (!std::strcmp(key, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height)) *value = h;
        else *value = 0;
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result Get(const char* key, ID3D12Resource** value) const override {
        *value = !std::strcmp(key, NVSDK_NGX_Parameter_Color) ? colour : !std::strcmp(key, NVSDK_NGX_Parameter_Output) ? output
            : !std::strcmp(key, NVSDK_NGX_Parameter_Depth) ? depth : nullptr;
        return *value ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    NVSDK_NGX_Result Get(const char* key, void** value) const override {
        ID3D12Resource* r = nullptr; const auto result = Get(key, &r); *value = r; return result;
    }
};

struct Vertex { float position[4], tangent[4], normal[3], uv[4], color[4]; };
struct Constants {
    std::array<std::array<float, 4>, 300> global{}; // b0: row-major view-projection in the first four rows
    std::array<std::array<float, 4>, 192> world{};
    std::array<std::array<float, 4>, 17> object{};
};
// Display quad turned 35 degrees around Y, 2 units in front of a 60-degree 16:9 camera (perspective-correct UVs).
static Constants constants(float shift, float scale = 1.0f) {
    using M = std::array<std::array<float, 4>, 4>;
    auto multiply = [](const M& a, const M& b) {
        M r{};
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) r[i][j] += a[i][k] * b[k][j];
        return r;
    };
    const float angle = 0.61f, c = std::cos(angle), sn = std::sin(angle);
    const M world{{{c * scale, 0, -sn * scale, 0}, {0, scale, 0, 0}, {sn, 0, c, 0}, {shift * scale, 0, 2.0f, 1}}};
    const float ys = 1.0f / std::tan(0.5236f), xs = ys / (16.0f / 9.0f), zn = 0.1f, zf = 100.0f;
    const M projection{{{xs, 0, 0, 0}, {0, ys, 0, 0}, {0, 0, zf / (zf - zn), 1}, {0, 0, -zn * zf / (zf - zn), 0}}};
    const auto view_projection = multiply(world, projection);
    Constants result;
    for (int i = 0; i < 4; ++i) result.global[i] = view_projection[i];
    return result;
}

static ComPtr<ID3D12Resource> buffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES heap{type};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ComPtr<ID3D12Resource> r;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r)));
    return r;
}
static void upload(ID3D12Resource* destination, const void* source, size_t bytes) {
    void* data = nullptr; D3D12_RANGE none{};
    check(destination->Map(0, &none, &data)); std::memcpy(data, source, bytes); destination->Unmap(0, nullptr);
}
static ComPtr<ID3D12Resource> texture(ID3D12Device* device, UINT w, UINT h, UINT16 mips, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear = nullptr, UINT16 layers = 1, int line = __builtin_LINE()) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, layers, mips, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> r;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear, IID_PPV_ARGS(&r)), line); // the caller's line
    return r;
}
static void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &b);
}
struct Readback { ComPtr<ID3D12Resource> buffer; D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT64 bytes = 0; };
static Readback readback(ID3D12Device* device, ID3D12Resource* source) {
    Readback r; const auto desc = source->GetDesc();
    device->GetCopyableFootprints(&desc, 0, 1, 0, &r.footprint, nullptr, nullptr, &r.bytes);
    r.buffer = buffer(device, r.bytes, D3D12_HEAP_TYPE_READBACK);
    return r;
}
static void copy(ID3D12GraphicsCommandList* list, ID3D12Resource* source, const Readback& r) {
    D3D12_TEXTURE_COPY_LOCATION from{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{r.buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint = r.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
}
static float f11(uint32_t bits, int mantissa_bits) {
    const uint32_t mantissa = bits & ((1u << mantissa_bits) - 1), exponent = bits >> mantissa_bits;
    if (exponent == 0) return std::ldexp(float(mantissa), -14 - mantissa_bits);
    if (exponent == 31) return INFINITY;
    return std::ldexp(1.0f + float(mantissa) / float(1u << mantissa_bits), int(exponent) - 15);
}
static uint32_t encode_float(float v, int mantissa_bits) {
    if (!(v > 0)) return 0;
    int exponent = 0;
    const float m = std::frexp(v, &exponent); // v = m * 2^exponent, m in [0.5, 1)
    int e = exponent - 1 + 15;
    if (e <= 0) return uint32_t(std::lround(std::ldexp(v, 14 + mantissa_bits))) & ((1u << mantissa_bits) - 1);
    if (e >= 31) return (30u << mantissa_bits) | ((1u << mantissa_bits) - 1);
    uint32_t mantissa = uint32_t(std::lround((m * 2 - 1) * (1 << mantissa_bits)));
    if (mantissa == (1u << mantissa_bits)) { mantissa = 0; ++e; }
    return (uint32_t(e) << mantissa_bits) | mantissa;
}
static uint32_t encode_r11g11b10(std::array<float, 3> c) { return encode_float(c[0], 6) | (encode_float(c[1], 6) << 11) | (encode_float(c[2], 5) << 22); }
// --bright: the scene this many times brighter (the sim's picture with FSR on AMD GPUs reaches thousands).
float scene_scale = 1;
static std::array<float, 3> r11g11b10(uint32_t v) { return {f11(v & 0x7ff, 6), f11((v >> 11) & 0x7ff, 6), f11(v >> 22, 5)}; }

// PFD-like content: black background, thin white/green/magenta lines and blocky "glyphs".
static bool sparse_pattern = false; // --zoom-out: black but for thin strokes, like the Fenix A320's upper ECAM
static std::array<uint8_t, 4> pattern(UINT x, UINT y) {
    if (sparse_pattern) {
        const UINT cx = x / 24, cy = y / 32, gx = x % 24, gy = y % 32;
        const bool text = (cx * 5 + cy * 3) % 7 < 3 && cy % 3 != 2;
        if (!text) return {0, 0, 0, 255};
        const bool stroke = (gy >= 6 && gy < 24 && (gx >= 5 && gx < 8)) || (gx >= 5 && gx < 18 && ((cx + cy) % 2 ? gy >= 6 && gy < 9 : gy >= 14 && gy < 17)) || ((cx * cy) % 3 == 1 && gx >= 15 && gx < 18 && gy >= 6 && gy < 24);
        if (!stroke) return {0, 0, 0, 255};
        return cy % 5 == 0 ? std::array<uint8_t, 4>{0, 255, 0, 255} : cy % 5 == 3 ? std::array<uint8_t, 4>{255, 160, 0, 255} : std::array<uint8_t, 4>{255, 255, 255, 255};
    }
    if (y % 48 < 3) return {255, 255, 255, 255};
    if (x % 96 < 2) return {0, 255, 0, 255};
    if ((x / 12 + y / 16) % 7 == 0 && (y % 48) > 10 && (y % 48) < 30) return {255, 0, 255, 255};
    if (((x * 7 + y * 3) / 5) % 23 == 0) return {200, 200, 200, 255};
    return {0, 0, 0, 255};
}

// --hotpatch: another mod (the RTX 40 MFG unlock) redirects DLSS evaluate before the fix hooks it: a two-byte jump back
// over the export's first bytes to a jump placed just before it, which leads (through a nearby jump to absolute) to
// that mod's handler, which calls the real work itself. The fix can't hook such a function directly.
static NgxEvaluate fake_body = nullptr;
static unsigned mfg_handler_calls = 0;
static NVSDK_NGX_Result mfg_handler(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters,
    PFN_NVSDK_NGX_ProgressCallback progress) {
    ++mfg_handler_calls;
    return fake_body(list, handle, parameters, progress);
}
static void redirect_evaluate_like_mfg_unlock() {
    const auto ngx = GetModuleHandleW(L"_nvngx.dll");
    auto* export_address = reinterpret_cast<uint8_t*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    fake_body = reinterpret_cast<NgxEvaluate>(GetProcAddress(ngx, "FakeEvaluateBody"));
    require(export_address && fake_body, "fake NGX exports missing");
    for (int i = 1; i <= 5; ++i) require(export_address[-i] == 0xcc || export_address[-i] == 0x90, "no padding before the fake evaluate");
    // A page within 2 GB of the export for the absolute jump to the handler.
    uint8_t* page = nullptr;
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(export_address) & ~uintptr_t(0xffff)) - 0x10000; !page && at > 0x10000; at -= 0x10000)
        page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    require(page != nullptr, "no page near the fake NGX");
    const auto handler = reinterpret_cast<uint64_t>(&mfg_handler);
    page[0] = 0xff; page[1] = 0x25; std::memset(page + 2, 0, 4); std::memcpy(page + 6, &handler, 8);
    DWORD old = 0;
    require(VirtualProtect(export_address - 5, 16, PAGE_EXECUTE_READWRITE, &old), "VirtualProtect failed");
    const int32_t rel = int32_t(page - export_address);
    export_address[-5] = 0xe9; std::memcpy(export_address - 4, &rel, 4);
    // The rest of the old first instruction (mov [rsp+8], rbx) stays, as in the real DLSS runtime with that mod.
    const uint8_t patched[5]{0xeb, 0xf9, 0x5c, 0x24, 0x08};
    std::memcpy(export_address, patched, sizeof(patched));
    VirtualProtect(export_address - 5, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), export_address - 5, 16);
    std::printf("DLSS evaluate redirected like the RTX 40 MFG unlock\n");
}

int main(int argc, char** argv) {
    try {
        const auto here = std::filesystem::path(argv[0]).parent_path();
        require(LoadLibraryW((here / L"_nvngx.dll").c_str()) != nullptr, "fake _nvngx.dll missing");
        bool fsr = false, vr = false, screen_t0 = false, warp = false, track = false, reload = false, hotpatch = false, bench = false, nested = false, churn = false, zoom_out = false, sizes = false, performance = false, late = false, optiscaler_fsr = false,
            ngx_proxy = false, extra_pass = false, motion = false, fg_repeat = false, fg_calls = false, fg_unknown = false, painted = false, depthless = false, rov = false, gauge_source = false, alpha_only = false, recreate = false, strong_sun = false, mild_sun = false, amber = false, gated = false, occluder_test = false;
        for (int i = 1; i < argc; ++i) {
            fsr |= !std::strcmp(argv[i], "--fsr"); vr |= !std::strcmp(argv[i], "--vr"); screen_t0 |= !std::strcmp(argv[i], "--screen-t0");
            reload |= !std::strcmp(argv[i], "--reload"); warp |= !std::strcmp(argv[i], "--warp"); track |= !std::strcmp(argv[i], "--track"); hotpatch |= !std::strcmp(argv[i], "--hotpatch"); bench |= !std::strcmp(argv[i], "--bench");
            nested |= !std::strcmp(argv[i], "--nested"); churn |= !std::strcmp(argv[i], "--churn"); zoom_out |= !std::strcmp(argv[i], "--zoom-out"); sizes |= !std::strcmp(argv[i], "--sizes"); performance |= !std::strcmp(argv[i], "--performance"); late |= !std::strcmp(argv[i], "--late");
            extra_pass |= !std::strcmp(argv[i], "--extra-pass");
            fg_repeat |= !std::strcmp(argv[i], "--fg-repeat");
            fg_calls |= !std::strcmp(argv[i], "--fg-calls"); fg_unknown |= !std::strcmp(argv[i], "--fg-unknown");
            if (!std::strcmp(argv[i], "--bright")) scene_scale = 2000;
            optiscaler_fsr |= !std::strcmp(argv[i], "--optiscaler-fsr");
            ngx_proxy |= !std::strcmp(argv[i], "--ngx-proxy");
            motion |= !std::strcmp(argv[i], "--motion");
            painted |= !std::strcmp(argv[i], "--painted");
            depthless |= !std::strcmp(argv[i], "--depthless");
            rov |= !std::strcmp(argv[i], "--rov");
            gauge_source |= !std::strcmp(argv[i], "--source");
            alpha_only |= !std::strcmp(argv[i], "--alpha");
            recreate |= !std::strcmp(argv[i], "--recreate");
            strong_sun |= !std::strcmp(argv[i], "--sun");
            mild_sun |= !std::strcmp(argv[i], "--mild-sun");
            gated |= !std::strcmp(argv[i], "--gated");
            amber |= !std::strcmp(argv[i], "--amber");
            occluder_test |= !std::strcmp(argv[i], "--occluder");
        }
        if (hotpatch) redirect_evaluate_like_mfg_unlock();
        if (screen_t0) std::printf("display: variant with the screen texture in t0\n");
        // --painted: like the Fenix A320's readouts with "FCU readouts: New", a translucent material (blended, a pixel shader
        // the fix doesn't know) draws a virtual painting (a render target with a full mip chain) from t0.
        require(!painted || (!vr && !screen_t0), "--painted is flat only, with its own shader");
        require(!depthless || painted, "--depthless is for --painted");
        // --rov (with --painted): like the sim's geometry decals (the Fenix A320's readouts), no render target: the colour
        // goes into the scene through a rasterizer-ordered UAV.
        require(!rov || painted, "--rov is for --painted");
        // --source (with --rov): the painting is drawn every frame from an intermediate texture copied from a gauge texture (as
        // the sim's HTML renderer draws the Fenix's readouts painting from the gauge's live view), and both are black again
        // before the upscaler runs: the fix must copy the painting while the decal reads it.
        require(!gauge_source || rov, "--source is for --painted --rov");
        if (gauge_source) std::printf("display: the painting drawn from a gauge texture each frame, black again before the upscaler\n");
        // --alpha (with --source): the painting holds the gauge's picture in alpha only, its colour black (the Fenix A320's
        // readouts painting): the alpha is black laid over the lit backing (1 - grey), so the fix must read 1 - alpha. On
        // the first frame it holds the picture in colour instead (a painting the sim has just made can hold anything): the
        // fix must not take that for good.
        require(!alpha_only || gauge_source, "--alpha is for --painted --rov --source");
        if (alpha_only) std::printf("display: the painting's picture in alpha only\n");
        // --recreate (with --alpha): the sim makes the painting anew near the end, its views too (the Fenix A320 does so with
        // its readouts every few seconds to a minute): the fix must read the new one as it read the last, at once. On the
        // first frame of the new painting the fix's copy still holds the old one's picture (the barrier that tells its state
        // came before the fix knew it), so only the frames after are checked.
        require(!recreate || alpha_only, "--recreate is for --painted --rov --source --alpha");
        if (recreate) std::printf("display: the painting made anew near the end\n");
        // --sun (with --alpha): the sun comes out on the readout after it was matched in the shade and stays (the Fenix
        // A320's FCU and clock in the sun): the panel under it sunlit beyond a soft shadow edge, brighter than the lit digits
        // in the shade, the digits there whiter and brighter, and a glint that wobbles from frame to frame. The upscaler's
        // picture is the ideal one, so a frame the fix leaves to it is right: any frame it draws must be about as good, and
        // it must not keep switching between drawing the readout and leaving it to the upscaler.
        // --mild-sun: the same at a sixth of the strength, where the readout still matches well enough to be drawn (the
        // Fenix's FCU and clock in part sun, matched at 0.55 to 0.75, their shadows shimmering when its glass was taken
        // afresh every frame): a frame the fix draws may flicker at most a little more than the upscaler's picture.
        strong_sun |= mild_sun;
        // --gated: the fix draws a painted readout only where its content changed lately and leaves it to the upscaler once
        // that has caught up (the other painted runs draw it in every frame, to test how it is drawn).
        require(!gated || (alpha_only && !recreate && !strong_sun), "--gated is for --painted --rov --source --alpha");
        if (gated) std::printf("display: drawn only where its content changed lately\n");
        require(!strong_sun || (alpha_only && !recreate), "--sun is for --painted --rov --source --alpha");
        if (strong_sun) std::printf(mild_sun ? "display: mild sun on the readout\n" : "display: strong sun on the readout\n");
        // --amber (with --alpha): the readout's material tints its grey picture amber, as the Fenix A320's does (its gains
        // were about 1.85, 0.70 and 0.04): one gain for all channels explains at most about 0.55 of that picture.
        require(!amber || alpha_only, "--amber is for --painted --rov --source --alpha");
        if (amber) std::printf("display: the readout tinted amber\n");
        // --occluder: something in front of the screen (a hand, the yoke), drawn into colour and depth after it; in VR at
        // another spot in each eye (the eyes see it from a few centimetres apart). The fix must leave it to the upscaler in
        // every eye. DLSS gets the depth as the sim gives it in VR: the first call of a frame both eyes' depth in one
        // texture, that call's eye first, the second call its eye's depth alone.
        require(!occluder_test || (!painted && !screen_t0 && !fsr && !ngx_proxy && !optiscaler_fsr && !motion), "--occluder is for DLSS on the display shader");
        if (occluder_test) std::printf("display: an occluder in front of the screen%s\n", vr ? ", at its own spot in each eye" : "");
        if (painted) std::printf("display: painted screen (%s, virtual painting in t0%s)\n", rov ? "decal through a rasterizer-ordered UAV" : "translucent material",
            depthless ? ", no depth test" : "");
        const UINT views = vr ? 2 : 1;
        if (vr) std::printf("display: VR (instanced stereo, %u eyes)\n", views);
        FfxDispatch ffx_dispatch = nullptr;
        // --ngx-proxy: the sim's DLSS goes to "OptiScaler", which answers with FSR from its own FidelityFX file.
        NgxEvaluate proxy_evaluate = nullptr;
        void (*proxy_answer_with_fsr)(FfxDispatch, ffxDispatchDescUpscale*) = nullptr;
        if (ngx_proxy) {
            const auto proxy = LoadLibraryW((here / L"OptiScaler.asi").c_str());
            const auto upscaler = LoadLibraryW((here / L"OptiScaler" / L"amd_fidelityfx_upscaler_dx12.dll").c_str());
            require(proxy && upscaler, "fake OptiScaler missing");
            proxy_evaluate = reinterpret_cast<NgxEvaluate>(GetProcAddress(proxy, "NVSDK_NGX_D3D12_EvaluateFeature"));
            proxy_answer_with_fsr = reinterpret_cast<decltype(proxy_answer_with_fsr)>(GetProcAddress(proxy, "FakeProxyAnswerWithFsr"));
            // Like OptiScaler: its FSR runs through its own trampoline to the original code, past the add-on's ffxDispatch hooks.
            const auto upscaler_dispatch = reinterpret_cast<FfxDispatch>(GetProcAddress(upscaler, "FakeFfxDispatchBody"));
            require(proxy_evaluate && proxy_answer_with_fsr && upscaler_dispatch, "fake OptiScaler exports missing");
            ffx_dispatch = upscaler_dispatch;
            std::printf("upscaler: DLSS answered by OptiScaler with FSR from its own files\n");
        }
        void (*ffx_run_dlss_inside)(NgxEvaluate, const NVSDK_NGX_Parameter*) = nullptr;
        if (fsr) {
            // --optiscaler-fsr: FSR from another mod's FidelityFX upscaler file in its own folder (OptiScaler), not the sim's.
            const auto ffx = LoadLibraryW((optiscaler_fsr ? here / L"OptiScaler" / L"amd_fidelityfx_upscaler_dx12.dll" : here / L"amd_fidelityfx_dx12.dll").c_str());
            require(ffx != nullptr, "fake amd_fidelityfx_dx12.dll missing");
            if (optiscaler_fsr) std::printf("upscaler: FSR from OptiScaler\\amd_fidelityfx_upscaler_dx12.dll\n");
            ffx_dispatch = reinterpret_cast<FfxDispatch>(GetProcAddress(ffx, "ffxDispatch"));
            require(ffx_dispatch != nullptr, "ffxDispatch missing");
            std::printf("upscaler: FSR (fake ffxDispatch)\n");
            if (nested) {
                ffx_run_dlss_inside = reinterpret_cast<decltype(ffx_run_dlss_inside)>(GetProcAddress(ffx, "FakeFfxRunDlssInside"));
                require(ffx_run_dlss_inside != nullptr, "FakeFfxRunDlssInside missing");
                std::printf("upscaler: FSR answered with DLSS inside its dispatch (like OptiScaler)\n");
            }
        }
        // build\test-winmm: the standalone installed as winmm.dll instead of dxgi.dll (the sim loads winmm.dll from its folder at
        // start too); this host's dxgi.dll is then the system's.
        const bool as_winmm = std::filesystem::exists(here / L"winmm.dll");
        if (as_winmm) {
            require(LoadLibraryW((here / L"winmm.dll").c_str()) != nullptr, "the fix (winmm.dll next to the test host) could not be loaded");
            std::printf("the fix: standalone as winmm.dll\n");
        }
        // build\test-addon: the fix as ReShade's add-on, loaded by a real ReShade when the device is created.
        const bool reshade = std::filesystem::exists(here / L"glass-cockpit-dlss-fix.addon64");
        if (reshade) {
            if (!LoadLibraryW((here / L"ReShade64.asi").c_str())) { std::printf("LoadLibrary(ReShade64.asi) failed, error %lu\n", GetLastError()); return 2; }
            std::printf("the fix: ReShade add-on\n");
        }
        const auto vs = load(here / (vr ? "fixture_vr_vs.cso" : "fixture_vs.cso"));
        const std::string kind = std::string(vr ? "_vr" : "") + (screen_t0 ? "_t0" : "") + (painted ? "_painted" : "") + (alpha_only ? "_alpha" : "");
        const auto ps = load(here / ("fixture" + kind + (rov ? "_rov" : "") + "_ps.cso")), reference_ps = load(here / ("reference" + kind + "_ps.cso"));
        const auto reference_vs = vr ? load(here / "reference_vr_vs_eye0.cso") : vs, reference_vs_eye1 = vr ? load(here / "reference_vr_vs_eye1.cso") : vs;

        ComPtr<IDXGIFactory6> factory; check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        ComPtr<IDXGIAdapter1> adapter;
        // --warp: Windows' software GPU. Its descriptors are 64 bytes, like Intel's newer GPUs' (32 on NVIDIA and AMD).
        check(warp ? factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)) : factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
        if (reload) { // like OptiScaler at startup: a device created and released before the sim's own
            ComPtr<ID3D12Device> early; check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&early)));
            early.Reset();
            std::printf("early device created and released\n");
        }
        ComPtr<ID3D12Device> device; check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
        const auto addon = reshade ? GetModuleHandleW(L"glass-cockpit-dlss-fix.addon64") : GetModuleHandleW((here / (as_winmm ? L"winmm.dll" : L"dxgi.dll")).c_str());
        require(addon != nullptr, reshade ? "the add-on was not loaded by ReShade" : "the fix (dxgi.dll next to the test host) was not loaded");
        const auto set_jitter = reinterpret_cast<void (*)(bool)>(GetProcAddress(addon, "GlassFixJitterPositive"));
        const auto evaluate = reinterpret_cast<NgxEvaluate>(GetProcAddress(GetModuleHandleW(L"_nvngx.dll"), "NVSDK_NGX_D3D12_EvaluateFeature"));
        require(set_jitter && evaluate, "exports missing");
        // Painted readouts drawn in every frame (debug bit 21), unless --gated.
        const auto set_debug_flags = reinterpret_cast<void (*)(uint32_t)>(GetProcAddress(addon, "GlassFixDebugFlags"));
        require(set_debug_flags != nullptr, "exports missing");
        // --sun (strong) is gated too: the readout scrolls in the sun, drawn where it changed.
        const uint32_t painted_debug = painted && !gated && !(strong_sun && !mild_sun) ? 1u << 21 : 0;
        set_debug_flags(painted_debug);
        // The reference is the game's own sharp sampling; smooth lines deliberately differ from it.
        const auto set_smooth = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixLineSmoothing"));
        require(set_smooth != nullptr, "exports missing");
        set_smooth(0);
        // --painted: the screen probe runs over the whole test, so its painted probe logs the painted screen's draw.
        if (painted) {
            const auto screen_probe = reinterpret_cast<void (*)()>(GetProcAddress(addon, "GlassFixScreenProbe"));
            require(screen_probe != nullptr, "exports missing");
            screen_probe();
        }
        // --source: what the add-on's copy of the painting held, read back (it decides how the add-on reads the copy).
        const auto painting_readbacks = reinterpret_cast<void (*)()>(GetProcAddress(addon, "GlassFixPaintingReadbacks"));
        require(!gauge_source || painting_readbacks, "exports missing");

        ComPtr<ID3D12CommandQueue> queue; D3D12_COMMAND_QUEUE_DESC qd{};
        check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
        ComPtr<ID3D12CommandAllocator> allocator; check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        ComPtr<ID3D12GraphicsCommandList> list;
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
        ComPtr<ID3D12Fence> fence; check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        UINT64 fence_value = 0;
        const auto cost_tick = reinterpret_cast<void (*)(ID3D12CommandQueue*)>(GetProcAddress(addon, "GlassFixCostTick"));
        require(cost_tick != nullptr, "exports missing");
        auto submit = [&] {
            check(list->Close()); ID3D12CommandList* lists[]{list.Get()}; queue->ExecuteCommandLists(1, lists);
            check(queue->Signal(fence.Get(), ++fence_value));
            const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            check(fence->SetEventOnCompletion(fence_value, e)); require(WaitForSingleObject(e, 10000) == WAIT_OBJECT_0, "GPU timeout"); CloseHandle(e);
            require(device->GetDeviceRemovedReason() == S_OK, "device removed");
            check(allocator->Reset()); check(list->Reset(allocator.Get(), nullptr));
            cost_tick(queue.Get()); // stands in for the present event: drives the add-on's cost measurement
        };

        // Root signature shaped like the game's: VS b0-b2 (b2 also PS: per-instance brightness), PS b1/b3, SRV table t0-t1, static s1.
        // --rov: and a UAV table u0 (the decal writes the scene through it).
        std::array<D3D12_ROOT_PARAMETER, 7> params{};
        for (UINT i = 0; i < 5; ++i) {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].ShaderVisibility = i == 2 ? D3D12_SHADER_VISIBILITY_ALL : i < 3 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
            params[i].Descriptor.ShaderRegister = i < 3 ? i : i == 3 ? 1 : screen_t0 ? 4 : 3; // variant: material in b4
        }
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, uav_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[5].DescriptorTable = {1, &range};
        params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[6].DescriptorTable = {1, &uav_range};
        D3D12_STATIC_SAMPLER_DESC sampler{D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0, 1, D3D12_COMPARISON_FUNC_NEVER, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK, 0, D3D12_FLOAT32_MAX, 1, 0,
            D3D12_SHADER_VISIBILITY_PIXEL};
        D3D12_ROOT_SIGNATURE_DESC rsd{rov ? 7u : 6u, params.data(), 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        ComPtr<ID3DBlob> blob, blob_error;
        check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &blob_error));
        ComPtr<ID3D12RootSignature> rs; check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)));

        const D3D12_INPUT_ELEMENT_DESC layout[]{
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TANGENT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 8, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 60, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get(); pd.VS = {vs.data(), vs.size()}; pd.PS = {ps.data(), ps.size()};
        pd.InputLayout = {layout, UINT(std::size(layout))};
        pd.SampleMask = UINT_MAX; pd.SampleDesc.Count = 1; pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT; pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE}; pd.RasterizerState.DepthClipEnable = TRUE;
        for (auto& b : pd.BlendState.RenderTarget) {
            b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
            b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD; b.LogicOp = D3D12_LOGIC_OP_NOOP; b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        pd.DepthStencilState.DepthEnable = TRUE; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        pd.BlendState.RenderTarget[0].BlendEnable = painted && !rov; // translucent (ONE, ZERO: the same picture)
        if (depthless) { pd.DepthStencilState.DepthEnable = FALSE; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } // one quad: the same picture
        if (rov) { pd.NumRenderTargets = 0; pd.RTVFormats[0] = DXGI_FORMAT_UNKNOWN; pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } // a decal
        ComPtr<ID3D12PipelineState> game_pso; check(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&game_pso)));
        auto rd = pd; rd.VS = {reference_vs.data(), reference_vs.size()}; rd.PS = {reference_ps.data(), reference_ps.size()}; rd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rd.NumRenderTargets = 1;
        rd.BlendState.RenderTarget[0].BlendEnable = FALSE;
        rd.DepthStencilState.DepthEnable = TRUE; rd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        ComPtr<ID3D12PipelineState> reference_pso; check(device->CreateGraphicsPipelineState(&rd, IID_PPV_ARGS(&reference_pso)));
        rd.VS = {reference_vs_eye1.data(), reference_vs_eye1.size()};
        ComPtr<ID3D12PipelineState> reference_pso_eye1; check(device->CreateGraphicsPipelineState(&rd, IID_PPV_ARGS(&reference_pso_eye1)));
        // --motion: the reference drawn 16 times at sub-pixel offsets and summed (the screen filtered over each pixel's area).
        auto sum_desc = rd; sum_desc.VS = {reference_vs.data(), reference_vs.size()}; sum_desc.DepthStencilState.DepthEnable = FALSE;
        for (auto& b : sum_desc.BlendState.RenderTarget) { b.BlendEnable = TRUE; b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ONE; }
        ComPtr<ID3D12PipelineState> accumulate_pso; check(device->CreateGraphicsPipelineState(&sum_desc, IID_PPV_ARGS(&accumulate_pso)));
        // --source: the HTML renderer stand-in (gauge in t0 drawn over a whole mip of the painting); with --alpha, also the
        // colour one for the first frame.
        ComPtr<ID3D12PipelineState> blit_pso, blit_colour_pso;
        if (gauge_source) {
            const auto blit_vs = load(here / "fixture_blit_vs.cso"), blit_ps = load(here / (alpha_only ? "fixture_blit_alpha_ps.cso" : "fixture_blit_ps.cso"));
            const auto blit_colour_ps = load(here / "fixture_blit_ps.cso");
            D3D12_GRAPHICS_PIPELINE_STATE_DESC bd{};
            bd.pRootSignature = rs.Get(); bd.VS = {blit_vs.data(), blit_vs.size()}; bd.PS = {blit_ps.data(), blit_ps.size()};
            bd.SampleMask = UINT_MAX; bd.SampleDesc.Count = 1; bd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            bd.NumRenderTargets = 1; bd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            bd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE}; bd.RasterizerState.DepthClipEnable = TRUE;
            bd.BlendState = pd.BlendState; bd.BlendState.RenderTarget[0].BlendEnable = FALSE;
            check(device->CreateGraphicsPipelineState(&bd, IID_PPV_ARGS(&blit_pso)));
            bd.PS = {blit_colour_ps.data(), blit_colour_ps.size()};
            check(device->CreateGraphicsPipelineState(&bd, IID_PPV_ARGS(&blit_colour_pso)));
        }

        // Mesh, constants.
        // Vertices 1-6: the display quad; 7-12 and 13-18: its top and bottom halves, each showing a whole texture (join test).
        std::array<Vertex, 85> vertices{};
        const float positions[6][2]{{-0.7f, 0.7f}, {0.7f, 0.7f}, {-0.7f, -0.7f}, {-0.7f, -0.7f}, {0.7f, 0.7f}, {0.7f, -0.7f}};
        for (size_t half = 0; half < 3; ++half)
            for (size_t i = 0; i < 6; ++i) {
                auto& v = vertices[half * 6 + i + 1];
                const float top = half == 2 ? 0.0f : 0.7f, bottom = half == 1 ? 0.0f : -0.7f;
                const float y = positions[i][1] > 0 ? top : bottom;
                v.position[0] = positions[i][0]; v.position[1] = y; v.position[2] = 0.4f; v.position[3] = 1;
                v.tangent[0] = v.tangent[3] = v.normal[2] = 1;
                v.uv[0] = (positions[i][0] + 0.7f) / 1.4f; v.uv[1] = (top - y) / (top - bottom);
                std::fill(std::begin(v.color), std::end(v.color), 1.0f);
            }
        // Inset test: the quad showing only part of its texture, its edges in the middle of the texture (like the E-Jet
        // clock's windows, cut-outs of one texture): vertices 31-36.
        for (size_t i = 0; i < 6; ++i) {
            auto& v = vertices[31 + i];
            v = vertices[1 + i];
            v.uv[0] = 0.0371f + v.uv[0] * 0.9213f; v.uv[1] = 0.0529f + v.uv[1] * 0.8871f;
        }
        // Atlas test: four screens cut from one texture (2 x 2, with gaps between them on the monitor), like the A220,
        // A340 and A380, whose displays share one texture: every screen edge runs into texture another screen shows.
        // Vertices 37-60.
        for (size_t q = 0; q < 4; ++q)
            for (size_t i = 0; i < 6; ++i) {
                auto& v = vertices[37 + q * 6 + i];
                const bool right = q & 1, lower = q >> 1;
                const float x0 = right ? 0.05f : -0.7f, x1 = right ? 0.7f : -0.05f, y0 = lower ? -0.7f : 0.05f, y1 = lower ? -0.05f : 0.7f;
                const float x = positions[i][0] > 0 ? x1 : x0, y = positions[i][1] > 0 ? y1 : y0;
                v.position[0] = x; v.position[1] = y; v.position[2] = 0.4f; v.position[3] = 1;
                v.tangent[0] = v.tangent[3] = v.normal[2] = 1;
                v.uv[0] = (right ? 0.5f : 0.0f) + 0.5f * (x - x0) / (x1 - x0); v.uv[1] = (lower ? 0.5f : 0.0f) + 0.5f * (y1 - y) / (y1 - y0);
                std::fill(std::begin(v.color), std::end(v.color), 1.0f);
            }
        // Band test: a strip at the top edge (about two render pixels) whose texture coordinates all point at one spot.
        constexpr float band_bottom = 0.692f;
        for (size_t part = 0; part < 2; ++part)
            for (size_t i = 0; i < 6; ++i) {
                auto& v = vertices[19 + part * 6 + i];
                const float top = part == 0 ? 0.7f : band_bottom, bottom = part == 0 ? band_bottom : -0.7f;
                const float y = positions[i][1] > 0 ? top : bottom;
                v.position[0] = positions[i][0]; v.position[1] = y; v.position[2] = 0.4f; v.position[3] = 1;
                v.tangent[0] = v.tangent[3] = v.normal[2] = 1;
                if (part == 0) { v.uv[0] = 0.004f; v.uv[1] = 0.06f; }
                else { v.uv[0] = (positions[i][0] + 0.7f) / 1.4f; v.uv[1] = (top - y) / (top - bottom); }
                std::fill(std::begin(v.color), std::end(v.color), 1.0f);
            }
        // Windows test: four windows over most of the screen, drawn with the screen's texture but their texture
        // coordinates (almost) on one spot, and a brighter material (like the iFly 737's radio windows: their digits come from
        // elsewhere). Vertices 61-84.
        for (size_t q = 0; q < 4; ++q)
            for (size_t i = 0; i < 6; ++i) {
                auto& v = vertices[61 + q * 6 + i];
                const bool right = q & 1, lower = q >> 1;
                const float x0 = right ? 0.08f : -0.62f, x1 = right ? 0.62f : -0.08f, y0 = lower ? -0.62f : 0.08f, y1 = lower ? -0.08f : 0.62f;
                v.position[0] = positions[i][0] > 0 ? x1 : x0; v.position[1] = positions[i][1] > 0 ? y1 : y0; v.position[2] = 0.399f; v.position[3] = 1;
                v.tangent[0] = v.tangent[3] = v.normal[2] = 1;
                // Almost one spot: less than half a texel across the whole window (as on the iFly, not exactly constant).
                v.uv[0] = 0.004f + (positions[i][0] > 0 ? 0.0005f : 0.0f); v.uv[1] = 0.06f + (positions[i][1] > 0 ? 0.0f : 0.0005f);
                std::fill(std::begin(v.color), std::end(v.color), 1.0f);
            }
        auto vb = buffer(device.Get(), sizeof(vertices), D3D12_HEAP_TYPE_UPLOAD); upload(vb.Get(), vertices.data(), sizeof(vertices));
        constexpr UINT16 indices[]{0, 1, 2, 3, 4, 5};
        auto ib = buffer(device.Get(), sizeof(indices), D3D12_HEAP_TYPE_UPLOAD); upload(ib.Get(), indices, sizeof(indices));
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(vertices), sizeof(Vertex)};
        const D3D12_INDEX_BUFFER_VIEW ibv{ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
        sparse_pattern = zoom_out;
        std::array<ComPtr<ID3D12Resource>, 2> globals, worlds, objects;
        ComPtr<ID3D12Resource> objects_dim, objects_off; // per-instance brightness 0.35 (dim modes), 0 (power-on mode)
        ComPtr<ID3D12Resource> objects_faint, material_faint; // mixed modes: brightness 0.02 with a 50x gain, so it shows as bright as 1
        for (int k = 0; k < 2; ++k) {
            auto c = zoom_out ? constants(0, k ? 0.28f : 1.25f) : constants(k ? 0.25f : 0.0f);
            c.object[0] = {1, 1, 1, 1}; // instance 0's brightness (the display shader multiplies its output by row 0's rgb)
            globals[k] = buffer(device.Get(), sizeof(c.global), D3D12_HEAP_TYPE_UPLOAD); upload(globals[k].Get(), c.global.data(), sizeof(c.global));
            worlds[k] = buffer(device.Get(), sizeof(c.world), D3D12_HEAP_TYPE_UPLOAD); upload(worlds[k].Get(), c.world.data(), sizeof(c.world));
            objects[k] = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(objects[k].Get(), c.object.data(), sizeof(c.object));
            if (!k) {
                c.object[0] = {0.35f, 0.35f, 0.35f, 1};
                objects_dim = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(objects_dim.Get(), c.object.data(), sizeof(c.object));
                c.object[0] = {0, 0, 0, 1};
                objects_off = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(objects_off.Get(), c.object.data(), sizeof(c.object));
                c.object[0] = {0.02f, 0.02f, 0.02f, 1};
                objects_faint = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(objects_faint.Get(), c.object.data(), sizeof(c.object));
            }
        }
        auto render_cb = buffer(device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD);
        const float threshold[4]{0, 0, 0, 0}; upload(render_cb.Get(), threshold, sizeof(threshold));
        std::array<std::array<float, 4>, 17> material{};
        material[1][3] = 1;
        material[2] = {gain[0] * scene_scale, gain[1] * scene_scale, gain[2] * scene_scale, 0};
        material[3] = {offset[0] * scene_scale, offset[1] * scene_scale, offset[2] * scene_scale, 0};
        std::array<ComPtr<ID3D12Resource>, 2> materials;
        for (int glare = 0; glare < 2; ++glare) {
            // Sun glare: a soft bright spot on one corner of the display (uv 0.25,0.3, radius 0.15).
            material[4] = glare ? std::array<float, 4>{0.25f, 0.3f, 0.15f, 0.8f * scene_scale} : std::array<float, 4>{};
            materials[glare] = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(materials[glare].Get(), material.data(), sizeof(material));
        }
        material[4] = {};
        material[2] = {gain[0] * 50 * scene_scale, gain[1] * 50 * scene_scale, gain[2] * 50 * scene_scale, 0};
        material_faint = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD); upload(material_faint.Get(), material.data(), sizeof(material));
        material[2] = {gain[0] * scene_scale, gain[1] * scene_scale, gain[2] * scene_scale, 0};

        // Textures: 2x1 alpha texture (t0) and a 768x768 5-mip render-target display texture (t1). A virtual painting
        // (--painted) has the full chain of 10 mip levels.
        const UINT16 display_mips = painted && !gauge_source ? 10 : 5;
        auto alpha = texture(device.Get(), 2, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        // --source: the painting the decal reads, drawn every frame from an intermediate texture of one mip level that is
        // itself copied from the display texture, the gauge (the sim's HTML renderer goes through such a surface).
        auto painting = gauge_source ? texture(device.Get(), 768, 768, 10, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) : nullptr;
        auto intermediate = gauge_source ? texture(device.Get(), 768, 768, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) : nullptr;
        auto display = texture(device.Get(), 768, 768, display_mips, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        auto display2 = texture(device.Get(), 768, 768, display_mips, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        // The display texture is rewritten whenever its content scrolls (like the sim's instrument renderer does).
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 10> display_fp{}; UINT64 display_total = 0;
        { const auto dd = display->GetDesc(); device->GetCopyableFootprints(&dd, 0, display_mips, 0, display_fp.data(), nullptr, nullptr, &display_total); }
        auto display_staging = buffer(device.Get(), display_total, D3D12_HEAP_TYPE_UPLOAD);
        bool display_initialised = false, display2_initialised = false;
        // second = the join test's bottom texture: the pattern's lower half, black in its top rows; the top texture then
        // has a bright line along its bottom rows (as the E-Jet PFD's halves meet: brown, a light line, black).
        bool cursor = false; // band test: a parked mouse cursor over the band's texture spot
        bool blank = false; // blank test: the screen's picture is all black (no contrast to match the brightness on)
        auto upload_display = [&](UINT scroll, bool join = false, bool second = false) {
            ID3D12Resource* const target = second ? display2.Get() : display.Get();
            bool& initialised = second ? display2_initialised : display_initialised;
            std::vector<uint8_t> bytes(size_t(display_total), 0);
            std::vector<std::array<float, 4>> level(768 * 768);
            for (UINT y = 0; y < 768; ++y) for (UINT x = 0; x < 768; ++x) {
                auto p = pattern(x, (y + scroll + (second ? 384 : 0)) % 768);
                if (blank) p = {0, 0, 0, 255};
                if (join && !second && y >= 764) p = {230, 230, 230, 255};
                if (join && !second && y >= 700 && y < 764 && p[0] + p[1] + p[2] == 0) p = {90, 50, 25, 255}; // brown above the join
                if (join && second && y < 4) p = {0, 0, 0, 255};
                if (cursor && !second && x < 14 && y >= 38 && y < 56) p = (x + (y - 38)) % 5 < 3 && x <= (y - 38) ? std::array<uint8_t, 4>{255, 255, 255, 255} : std::array<uint8_t, 4>{0, 0, 0, 255};
                level[y * 768 + x] = {float(p[0]), float(p[1]), float(p[2]), float(p[3])};
            }
            UINT size = 768;
            for (UINT m = 0; m < display_mips; ++m) {
                for (UINT y = 0; y < size; ++y) for (UINT x = 0; x < size; ++x)
                    for (int c = 0; c < 4; ++c) bytes[size_t(display_fp[m].Offset + y * display_fp[m].Footprint.RowPitch + x * 4 + c)] = uint8_t(std::lround(level[y * size + x][c]));
                const UINT next = size / 2;
                std::vector<std::array<float, 4>> down(size_t(next) * next);
                for (UINT y = 0; y < next; ++y) for (UINT x = 0; x < next; ++x) for (int c = 0; c < 4; ++c)
                    down[y * next + x][c] = 0.25f * (level[(2 * y) * size + 2 * x][c] + level[(2 * y) * size + 2 * x + 1][c] + level[(2 * y + 1) * size + 2 * x][c] + level[(2 * y + 1) * size + 2 * x + 1][c]);
                level = std::move(down); size = next;
            }
            upload(display_staging.Get(), bytes.data(), bytes.size());
            constexpr auto readable = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (initialised) transition(list.Get(), target, readable, D3D12_RESOURCE_STATE_COPY_DEST);
            for (UINT m = 0; m < display_mips; ++m) {
                D3D12_TEXTURE_COPY_LOCATION to{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{display_staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                to.SubresourceIndex = m; from.PlacedFootprint = display_fp[m];
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
            transition(list.Get(), target, D3D12_RESOURCE_STATE_COPY_DEST, readable);
            initialised = true;
            submit();
        };
        upload_display(0);
        upload_display(0, false, true);
        {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT afp{}; UINT64 atotal = 0; const auto ad = alpha->GetDesc();
            device->GetCopyableFootprints(&ad, 0, 1, 0, &afp, nullptr, nullptr, &atotal);
            std::vector<uint8_t> abytes(size_t(atotal), 255);
            auto astaging = buffer(device.Get(), atotal, D3D12_HEAP_TYPE_UPLOAD); upload(astaging.Get(), abytes.data(), abytes.size());
            D3D12_TEXTURE_COPY_LOCATION ato{alpha.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, afrom{astaging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            afrom.PlacedFootprint = afp; list->CopyTextureRegion(&ato, 0, 0, 0, &afrom, nullptr);
            transition(list.Get(), alpha.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            submit();
        }
        // Descriptors created in a CPU heap and copied into the shader-visible heap, like the game.
        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ComPtr<ID3D12DescriptorHeap> cpu_heap, gpu_heap;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&cpu_heap)));
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE; check(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&gpu_heap)));
        auto cpu0 = cpu_heap->GetCPUDescriptorHandleForHeapStart(), gpu0 = gpu_heap->GetCPUDescriptorHandleForHeapStart();
        auto cpu1 = cpu0; cpu1.ptr += inc;
        // Variant and painted screen: the screen sits in t0 (first descriptor of the table).
        const bool screen_first = screen_t0 || painted;
        device->CreateShaderResourceView(screen_first ? (gauge_source ? painting.Get() : display.Get()) : alpha.Get(), nullptr, cpu0);
        device->CreateShaderResourceView(screen_first ? alpha.Get() : display.Get(), nullptr, cpu1);
        // Views the sim creates that the add-on must leave alone: a depth-stencil texture read as depth (plane 0)
        // and as stencil (plane 1), plus a plain sampled RGBA8 texture and an HDR UAV texture.
        D3D12_CLEAR_VALUE stencil_clear{DXGI_FORMAT_D24_UNORM_S8_UINT}; stencil_clear.DepthStencil.Depth = 1;
        auto depth_stencil = texture(device.Get(), 256, 256, 1, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &stencil_clear);
        auto sampled = texture(device.Get(), 512, 512, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        auto hdr = texture(device.Get(), 256, 256, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        {
            auto spare = cpu0; spare.ptr += 2 * inc;
            D3D12_SHADER_RESOURCE_VIEW_DESC v{DXGI_FORMAT_R24_UNORM_X8_TYPELESS, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(depth_stencil.Get(), &v, spare);
            v.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT; v.Texture2D.PlaneSlice = 1;
            device->CreateShaderResourceView(depth_stencil.Get(), &v, spare);
            device->CreateShaderResourceView(sampled.Get(), nullptr, spare);
            device->CreateShaderResourceView(hdr.Get(), nullptr, spare);
        }
        // Render targets with a full mip chain that are no screen, each viewed one mip level at a time (the sim fills the
        // smaller levels of such textures this way, many of them while still in the menu): 280 views that must not crowd
        // out a virtual painting's own (--painted).
        std::vector<ComPtr<ID3D12Resource>> decoys;
        for (int i = 0; i < 40; ++i) {
            decoys.push_back(texture(device.Get(), 64, 64, 7, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON));
            auto spare = cpu0; spare.ptr += 3 * inc;
            for (UINT mip = 0; mip < 7; ++mip) {
                D3D12_SHADER_RESOURCE_VIEW_DESC v{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
                v.Texture2D.MostDetailedMip = mip; v.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(decoys.back().Get(), &v, spare);
            }
        }
        auto gpu_slot = gpu0; gpu_slot.ptr += 4 * inc; // table at slot 4
        device->CopyDescriptorsSimple(2, gpu_slot, cpu0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto table = gpu_heap->GetGPUDescriptorHandleForHeapStart(); table.ptr += 4 * inc;
        {
            // Join test: the same table with the second display texture, at slots 6-7.
            auto cpu6 = cpu0; cpu6.ptr += 6 * inc;
            auto cpu7 = cpu0; cpu7.ptr += 7 * inc;
            device->CreateShaderResourceView(screen_first ? display2.Get() : alpha.Get(), nullptr, cpu6);
            device->CreateShaderResourceView(screen_first ? alpha.Get() : display2.Get(), nullptr, cpu7);
            auto gpu6 = gpu0; gpu6.ptr += 6 * inc;
            device->CopyDescriptorsSimple(2, gpu6, cpu6, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        auto table2 = table; table2.ptr += 2 * inc;
        // --source: the gauge's own table at slots 0-1 (t0 = the gauge, t1 = alpha): what the reference shows; the
        // intermediate texture's at slots 8-9: what the HTML renderer stand-in draws the painting from. Plus one RTV per mip
        // of the painting and one for the intermediate texture.
        const auto gauge_table = gpu_heap->GetGPUDescriptorHandleForHeapStart();
        auto intermediate_table = gauge_table; intermediate_table.ptr += 8 * inc;
        ComPtr<ID3D12DescriptorHeap> painting_rtvs;
        const UINT rinc_painting = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (gauge_source) {
            auto gpu1 = gpu0; gpu1.ptr += inc;
            device->CreateShaderResourceView(display.Get(), nullptr, gpu0);
            device->CreateShaderResourceView(alpha.Get(), nullptr, gpu1);
            auto gpu8 = gpu0; gpu8.ptr += 8 * inc;
            auto gpu9 = gpu0; gpu9.ptr += 9 * inc;
            device->CreateShaderResourceView(intermediate.Get(), nullptr, gpu8);
            device->CreateShaderResourceView(alpha.Get(), nullptr, gpu9);
            D3D12_DESCRIPTOR_HEAP_DESC ph{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 11, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            check(device->CreateDescriptorHeap(&ph, IID_PPV_ARGS(&painting_rtvs)));
            for (UINT m = 0; m < 10; ++m) {
                D3D12_RENDER_TARGET_VIEW_DESC v{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
                v.Texture2D.MipSlice = m;
                auto at = painting_rtvs->GetCPUDescriptorHandleForHeapStart(); at.ptr += m * rinc_painting;
                device->CreateRenderTargetView(painting.Get(), &v, at);
            }
            auto at = painting_rtvs->GetCPUDescriptorHandleForHeapStart(); at.ptr += 10 * rinc_painting;
            device->CreateRenderTargetView(intermediate.Get(), nullptr, at);
        }
        // --source: the gauge copied into the intermediate texture and the painting drawn from that (paint = true; colour:
        // in colour even with --alpha), or both emptied to black (paint = false).
        auto paint = [&](bool from_gauge, bool colour = false) {
            constexpr auto readable = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            auto intermediate_rtv = painting_rtvs->GetCPUDescriptorHandleForHeapStart(); intermediate_rtv.ptr += 10 * rinc_painting;
            if (from_gauge) {
                transition(list.Get(), display.Get(), readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(list.Get(), intermediate.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION to{intermediate.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{display.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                transition(list.Get(), intermediate.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                transition(list.Get(), display.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
            } else {
                transition(list.Get(), intermediate.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const float black_rgba[4]{}; list->ClearRenderTargetView(intermediate_rtv, black_rgba, 0, nullptr);
                transition(list.Get(), intermediate.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            transition(list.Get(), painting.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (from_gauge) {
                list->SetGraphicsRootSignature(rs.Get());
                ID3D12DescriptorHeap* heaps[]{gpu_heap.Get()}; list->SetDescriptorHeaps(1, heaps);
                list->SetPipelineState(colour ? blit_colour_pso.Get() : blit_pso.Get());
                list->SetGraphicsRootDescriptorTable(5, intermediate_table);
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            for (UINT m = 0; m < 10; ++m) {
                auto at = painting_rtvs->GetCPUDescriptorHandleForHeapStart(); at.ptr += m * rinc_painting;
                if (!from_gauge) { const float black_rgba[4]{}; list->ClearRenderTargetView(at, black_rgba, 0, nullptr); continue; }
                const float size = float(std::max(768u >> m, 1u));
                const D3D12_VIEWPORT vp{0, 0, size, size, 0, 1}; const D3D12_RECT sc{0, 0, LONG(size), LONG(size)};
                list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
                list->OMSetRenderTargets(1, &at, FALSE, nullptr);
                list->DrawInstanced(3, 1, 0, 0);
            }
            transition(list.Get(), painting.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        };
        // --recreate: the painting destroyed and made anew, with its views (the GPU is done with it: each frame waits).
        auto recreate_painting = [&] {
            painting.Reset();
            painting = texture(device.Get(), 768, 768, 10, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            device->CreateShaderResourceView(painting.Get(), nullptr, cpu0);
            device->CopyDescriptorsSimple(2, gpu_slot, cpu0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (UINT m = 0; m < 10; ++m) {
                D3D12_RENDER_TARGET_VIEW_DESC v{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
                v.Texture2D.MipSlice = m;
                auto at = painting_rtvs->GetCPUDescriptorHandleForHeapStart(); at.ptr += m * rinc_painting;
                device->CreateRenderTargetView(painting.Get(), &v, at);
            }
            std::printf("painting made anew\n");
        };
        if (bench) {
            // The sim makes millions of descriptor copies per second from several threads; with descriptor tracking
            // (--track) each goes through the add-on. Time them: 4 threads, 1M single-descriptor copies each, from a
            // CPU heap with screen views into a big shader-visible heap.
            constexpr UINT threads = 4, calls = 1000000, sources = 4096, targets = 262144;
            ComPtr<ID3D12DescriptorHeap> bench_cpu, bench_gpu;
            D3D12_DESCRIPTOR_HEAP_DESC bd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, sources, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            check(device->CreateDescriptorHeap(&bd, IID_PPV_ARGS(&bench_cpu)));
            bd.NumDescriptors = targets; bd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            check(device->CreateDescriptorHeap(&bd, IID_PPV_ARGS(&bench_gpu)));
            const auto src0 = bench_cpu->GetCPUDescriptorHandleForHeapStart(), dst0 = bench_gpu->GetCPUDescriptorHandleForHeapStart();
            for (UINT i = 0; i < sources; ++i) {
                auto at = src0; at.ptr += SIZE_T(i) * inc;
                device->CreateShaderResourceView(i % 64 == 0 ? display.Get() : sampled.Get(), nullptr, at); // some screen views
            }
            LARGE_INTEGER frequency, begin, end;
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&begin);
            std::vector<std::thread> workers;
            for (UINT t = 0; t < threads; ++t)
                workers.emplace_back([&, t] {
                    for (UINT i = 0; i < calls; ++i) {
                        auto from = src0; from.ptr += SIZE_T((i * 7 + t) % sources) * inc;
                        auto to = dst0; to.ptr += SIZE_T((t * (targets / threads)) + i % (targets / threads)) * inc;
                        device->CopyDescriptorsSimple(1, to, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                });
            for (auto& w : workers) w.join();
            QueryPerformanceCounter(&end);
            const double seconds = double(end.QuadPart - begin.QuadPart) / frequency.QuadPart;
            std::printf("bench: %u threads x %u descriptor copies: %.1f ms, %.1f ns per copy (wall clock / all copies)\n", threads, calls,
                seconds * 1000, seconds * 1e9 / (double(threads) * calls));
            return 0;
        }

        if (churn) {
            // A long session: heaps and screen-like textures come and go (with --track a destroyed heap's mirror must go
            // too, while other threads copy descriptors), then the frames run as always. Prints what it cost.
            const auto working_set = [] {
                PROCESS_MEMORY_COUNTERS_EX m{};
                m.cb = sizeof(m);
                K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m));
                return double(m.PrivateUsage) / (1 << 20);
            };
            const auto since = [](LARGE_INTEGER begin) {
                LARGE_INTEGER now, frequency;
                QueryPerformanceCounter(&now); QueryPerformanceFrequency(&frequency);
                return double(now.QuadPart - begin.QuadPart) * 1000 / double(frequency.QuadPart);
            };
            ComPtr<ID3D12DescriptorHeap> lasting_cpu, lasting_gpu;
            D3D12_DESCRIPTOR_HEAP_DESC cd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            check(device->CreateDescriptorHeap(&cd, IID_PPV_ARGS(&lasting_cpu)));
            cd.NumDescriptors = 65536; cd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            check(device->CreateDescriptorHeap(&cd, IID_PPV_ARGS(&lasting_gpu)));
            const auto from0 = lasting_cpu->GetCPUDescriptorHandleForHeapStart(), to0 = lasting_gpu->GetCPUDescriptorHandleForHeapStart();
            for (UINT i = 0; i < 1024; ++i) { auto at = from0; at.ptr += SIZE_T(i) * inc; device->CreateShaderResourceView(display.Get(), nullptr, at); }
            std::atomic<bool> stop{false};
            std::atomic<uint64_t> copies{0};
            std::vector<std::thread> workers;
            for (UINT t = 0; t < 4; ++t)
                workers.emplace_back([&, t] {
                    for (UINT i = 0; !stop; ++i) {
                        auto from = from0; from.ptr += SIZE_T((i * 7 + t) % 1024) * inc;
                        auto to = to0; to.ptr += SIZE_T(t * 16384 + i % 16384) * inc;
                        device->CopyDescriptorsSimple(1, to, from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        copies.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            const double before = working_set();
            // Heaps of all sizes, 64 alive at a time, each used as a copy's source and destination.
            uint32_t random = 12345;
            const auto next = [&] { random = random * 1664525u + 1013904223u; return random >> 8; };
            std::vector<ComPtr<ID3D12DescriptorHeap>> alive(64);
            LARGE_INTEGER begin;
            double first = 0, last = 0;
            constexpr int heap_rounds = 20000, part = 2000;
            QueryPerformanceCounter(&begin);
            for (int i = 0; i < heap_rounds; ++i) {
                auto& heap = alive[next() % alive.size()];
                heap.Reset();
                D3D12_DESCRIPTOR_HEAP_DESC one{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1 + next() % 2048, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                check(device->CreateDescriptorHeap(&one, IID_PPV_ARGS(&heap)));
                const auto at = heap->GetCPUDescriptorHandleForHeapStart();
                device->CopyDescriptorsSimple(1, at, from0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                device->CopyDescriptorsSimple(1, to0, at, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if ((i + 1) % part == 0) { last = since(begin); if (!first) first = last; QueryPerformanceCounter(&begin); }
            }
            std::printf("churn: heaps made and destroyed: first %d in %.1f ms, last %d in %.1f ms, memory %.0f -> %.0f MB\n", part, first, part, last, before, working_set());
            const double middle = working_set();
            // Screen-like textures: 2000 that stay, then 6000 made, viewed and destroyed.
            ComPtr<ID3D12DescriptorHeap> views_heap;
            D3D12_DESCRIPTOR_HEAP_DESC vd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            check(device->CreateDescriptorHeap(&vd, IID_PPV_ARGS(&views_heap)));
            const auto view_at = views_heap->GetCPUDescriptorHandleForHeapStart();
            std::vector<ComPtr<ID3D12Resource>> staying;
            const auto screen_like = [&] {
                auto t = texture(device.Get(), 64, 64, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                device->CreateShaderResourceView(t.Get(), nullptr, view_at);
                return t;
            };
            for (int i = 0; i < 2000; ++i) staying.push_back(screen_like());
            QueryPerformanceCounter(&begin);
            for (int i = 0; i < 6000; ++i) screen_like().Reset();
            std::printf("churn: 6000 screen textures made, viewed and destroyed in %.1f ms, memory %.0f -> %.0f MB\n", since(begin), middle, working_set());
            staying.clear();
            if (track) { // destroyed heaps' mirrors are freed ten seconds later, when the next heap is made or destroyed
                alive.clear();
                std::this_thread::sleep_for(std::chrono::seconds(11));
                alive.resize(1);
                check(device->CreateDescriptorHeap(&vd, IID_PPV_ARGS(&alive[0])));
                std::printf("churn: all heaps destroyed, 11 s later: memory %.0f MB\n", working_set());
            }
            stop = true;
            for (auto& w : workers) w.join();
            std::printf("churn: %llu descriptor copies on four threads meanwhile\n", static_cast<unsigned long long>(copies.load()));
            std::fflush(stdout);
        }

        // Targets.
        D3D12_CLEAR_VALUE black{DXGI_FORMAT_R11G11B10_FLOAT, {}};
        auto scene = texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R11G11B10_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | (rov ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE), D3D12_RESOURCE_STATE_RENDER_TARGET, &black, UINT16(views));
        // --rov: the decal's UAV of the scene, in the shader-visible heap (slot 2).
        auto uav_table = gpu_heap->GetGPUDescriptorHandleForHeapStart(); uav_table.ptr += 2 * inc;
        if (rov) { auto gpu2 = gpu0; gpu2.ptr += 2 * inc; device->CreateUnorderedAccessView(scene.Get(), nullptr, nullptr, gpu2); }
        // VR: each eye's layer is copied here before its upscaler call (the sim's per-view colour input).
        auto eye_colour = vr ? texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST) : nullptr;
        auto final_views = vr ? texture(device.Get(), output_w, output_h, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, UINT16(views)) : nullptr;
        D3D12_CLEAR_VALUE depth_clear{DXGI_FORMAT_D32_FLOAT}; depth_clear.DepthStencil.Depth = 1;
        auto depth = texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear, UINT16(views));
        // --occluder in VR: the depth inputs of the two upscaler calls (see --occluder): both eyes', the first call's eye first, and one.
        auto call_depth = occluder_test && vr ? texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, UINT16(views)) : nullptr;
        auto eye_depth = occluder_test && vr ? texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST) : nullptr;
        const float magenta[4]{1, 0, 1, 1};
        D3D12_CLEAR_VALUE magenta_clear{DXGI_FORMAT_R11G11B10_FLOAT, {1, 0, 1, 1}};
        auto output = texture(device.Get(), output_w, output_h, 1, DXGI_FORMAT_R11G11B10_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET, &magenta_clear);
        // --extra-pass: another mod's DLSS pass at the same render size with a render-size output, before the sim's own.
        auto extra_output = texture(device.Get(), render_w, render_h, 1, DXGI_FORMAT_R11G11B10_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &magenta_clear);
        D3D12_CLEAR_VALUE ref_clear{DXGI_FORMAT_R32G32B32A32_FLOAT, {}};
        auto reference = texture(device.Get(), output_w, output_h, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &ref_clear);
        auto ref_depth = texture(device.Get(), output_w, output_h, 1, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear);
        ComPtr<ID3D12DescriptorHeap> rtv_heap, dsv_heap;
        D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0}, dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_heap))); check(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsv_heap)));
        const UINT rinc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), dinc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        auto rtv = [&](UINT i) { auto h = rtv_heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * rinc; return h; };
        auto dsv = [&](UINT i) { auto h = dsv_heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * dinc; return h; };
        if (vr) {
            D3D12_RENDER_TARGET_VIEW_DESC layered{DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
            layered.Texture2DArray = {0, 0, views, 0};
            device->CreateRenderTargetView(scene.Get(), &layered, rtv(0));
        } else device->CreateRenderTargetView(scene.Get(), nullptr, rtv(0));
        device->CreateRenderTargetView(output.Get(), nullptr, rtv(1));
        device->CreateRenderTargetView(reference.Get(), nullptr, rtv(2));
        if (vr) {
            D3D12_DEPTH_STENCIL_VIEW_DESC layered{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
            layered.Texture2DArray = {0, 0, views};
            device->CreateDepthStencilView(depth.Get(), &layered, dsv(0));
        } else {
            D3D12_DEPTH_STENCIL_VIEW_DESC plain{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
            device->CreateDepthStencilView(depth.Get(), &plain, dsv(0));
        }
        device->CreateDepthStencilView(ref_depth.Get(), nullptr, dsv(1));
        if (vr) // each eye's layer on its own (--occluder draws into it)
            for (UINT e = 0; e < views; ++e) {
                D3D12_RENDER_TARGET_VIEW_DESC one{DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
                one.Texture2DArray = {0, e, 1, 0};
                device->CreateRenderTargetView(scene.Get(), &one, rtv(3 + e));
                D3D12_DEPTH_STENCIL_VIEW_DESC layer{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
                layer.Texture2DArray = {0, e, 1};
                device->CreateDepthStencilView(depth.Get(), &layer, dsv(2 + e));
            }

        auto bind = [&](ID3D12PipelineState* pso, int variant) {
            const int camera = variant == 1 ? 1 : 0;
            list->SetGraphicsRootSignature(rs.Get());
            ID3D12DescriptorHeap* heaps[]{gpu_heap.Get()}; list->SetDescriptorHeaps(1, heaps);
            list->SetPipelineState(pso);
            list->SetGraphicsRootConstantBufferView(0, globals[camera]->GetGPUVirtualAddress());
            list->SetGraphicsRootConstantBufferView(1, worlds[camera]->GetGPUVirtualAddress());
            list->SetGraphicsRootConstantBufferView(2, objects[camera]->GetGPUVirtualAddress());
            list->SetGraphicsRootConstantBufferView(3, render_cb->GetGPUVirtualAddress());
            list->SetGraphicsRootConstantBufferView(4, materials[0]->GetGPUVirtualAddress());
            list->SetGraphicsRootDescriptorTable(5, table);
            if (rov) list->SetGraphicsRootDescriptorTable(6, uav_table);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); list->IASetVertexBuffers(0, 1, &vbv); list->IASetIndexBuffer(&ibv);
        };

        // Per-frame scene description. Material is rewritten every frame (each frame waits for the GPU).
        struct Frame {
            const char* name; int camera; bool draw, jitter_positive; float jx, jy;
            UINT scroll; float dirt, shadow_u; bool glare;
            enum Prefill { magenta, perfect, previous } prefill; // what the fake DLSS leaves in the output
            enum Check { info, quality, untouched } check;
            float sun = 0; // --sun: how strong the sun is on the readout (0: none)
        };
        std::vector<Frame> frames{
            {"warmup", 0, true, true, 0.25f, -0.17f, 0, 0.06f, 0.6f, false, Frame::perfect, Frame::info},
            {"warmup2", 0, true, true, -0.33f, 0.41f, 0, 0.06f, 0.6f, false, Frame::perfect, Frame::info},
            {"static_a", 0, true, true, 0.25f, -0.17f, 0, 0.06f, 0.6f, false, Frame::perfect, Frame::quality},
            {"static_b", 0, true, true, -0.33f, 0.41f, 0, 0.06f, 0.6f, false, Frame::perfect, Frame::quality},
            {"flipped", 0, true, false, 0.45f, 0.30f, 0, 0.06f, 0.6f, false, Frame::perfect, Frame::info},
            {"no_dlss_info", 0, true, true, 0.45f, 0.30f, 0, 0.06f, 0.6f, false, Frame::magenta, Frame::info},
            {"no_display", 0, false, true, 0.1f, 0.1f, 0, 0.06f, 0.6f, false, Frame::magenta, Frame::untouched},
            // Scrolling tape with dirt, glare and a hard shadow edge; the fake DLSS shows the previous frame (worst-case ghost).
            {"scroll_1", 0, true, true, 0.3f, 0.2f, 8, 0.06f, 0.6f, true, Frame::previous, Frame::info},
            {"scroll_2", 0, true, true, -0.1f, 0.35f, 16, 0.06f, 0.6f, true, Frame::previous, Frame::info},
            {"scroll_3", 0, true, true, 0.2f, -0.3f, 24, 0.06f, 0.6f, true, Frame::previous, Frame::quality},
            {"scroll_4", 0, true, true, -0.4f, 0.1f, 32, 0.06f, 0.6f, true, Frame::previous, Frame::quality},
            {"scroll_5", 0, true, true, 0.05f, 0.45f, 40, 0.06f, 0.6f, true, Frame::previous, Frame::quality},
            {"moved", 1, true, true, -0.2f, -0.4f, 40, 0.06f, 0.6f, true, Frame::previous, Frame::quality},
        };
        // --recreate: three frames more, the painting made anew before the first (the same content as the frame before, so
        // the copy the fix still holds then is right), the screen back where it was and scrolling on.
        if (recreate) {
            frames.push_back({"recreated", 0, true, true, 0.3f, 0.2f, 40, 0.06f, 0.6f, true, Frame::previous, Frame::info});
            frames.push_back({"recreated_2", 0, true, true, -0.1f, 0.35f, 48, 0.06f, 0.6f, true, Frame::previous, Frame::quality});
            frames.push_back({"recreated_3", 0, true, true, 0.2f, -0.3f, 56, 0.06f, 0.6f, true, Frame::previous, Frame::quality});
        }
        // --sun: 24 frames in the sun, the content still (scrolled as in the last frames), the sun's strength wobbling by
        // about a tenth from frame to frame (the sim's glare does), the jitter going round its 8 positions.
        static const char* const sun_names[24]{"sun_1", "sun_2", "sun_3", "sun_4", "sun_5", "sun_6", "sun_7", "sun_8", "sun_9", "sun_10", "sun_11", "sun_12",
            "sun_13", "sun_14", "sun_15", "sun_16", "sun_17", "sun_18", "sun_19", "sun_20", "sun_21", "sun_22", "sun_23", "sun_24"};
        static const float sun_jitters[8][2]{{0.0f, -0.1667f}, {-0.25f, 0.1667f}, {0.25f, -0.3889f}, {-0.375f, -0.0556f},
            {0.125f, 0.2778f}, {-0.125f, -0.2778f}, {0.375f, 0.0556f}, {-0.4375f, 0.3889f}};
        // Strength 3: the sunlit panel under the readout over three times as bright as the lit digits in the shade, the match
        // falling to under 0.3 (in the sun the Fenix's FCU scored 0.01 to 0.25, its clock 0.4 to 0.6).
        // GLASS_FIXTURE_SUN_LEVEL: another strength, to look at milder sun (where the match stays around 0.5 to 0.8).
        char sun_level_text[32] = "";
        const float sun_level = GetEnvironmentVariableA("GLASS_FIXTURE_SUN_LEVEL", sun_level_text, sizeof(sun_level_text)) ? float(std::atof(sun_level_text)) : mild_sun ? 0.5f : 3.0f;
        if (strong_sun && sun_level != (mild_sun ? 0.5f : 3.0f)) std::printf("display: sun strength %.2f\n", sun_level);
        if (strong_sun)
            for (int k = 0; k < 24; ++k)
                // --sun (strong): the tape scrolls on in the sun and the fake upscaler trails it (the previous frame); --mild-sun:
                // it stands still and the upscaler's picture is the ideal one.
                frames.push_back({sun_names[k], 0, true, true, sun_jitters[k % 8][0], sun_jitters[k % 8][1], mild_sun ? 40u : UINT(48 + 8 * k), 0.06f, 0.6f, true,
                    mild_sun ? Frame::perfect : Frame::previous, k < 4 ? Frame::info : Frame::quality, sun_level * (1 + 0.1f * std::sin(k * 2.9f))});
        // --late: the fix's passes aren't compiled yet in the first two frames, with the screen elsewhere: both stay the upscaler's,
        // and nothing of them may show once the passes are ready (the fix draws from the third frame on).
        if (late) {
            for (int k = 0; k < 2; ++k) { frames[size_t(k)].camera = 1; frames[size_t(k)].check = Frame::untouched; }
            frames[2].prefill = frames[3].prefill = Frame::magenta;
        }
        // --zoom-out: the screen large for a while, then small: light on its glass far stronger than its thin text (the share of
        // the picture the text explains falls from about a quarter to a few percent), which must not lose it. The upscaler's
        // picture is magenta, so every pixel drawn counts.
        static std::vector<std::string> zoom_names;
        if (zoom_out) {
            frames.clear();
            for (int k = 1; k <= 96; ++k) zoom_names.push_back((k <= 32 ? "large_" : k <= 64 ? "small_" : "again_") + std::to_string((k - 1) % 32 + 1));
            for (int k = 1; k <= 96; ++k)
                frames.push_back({zoom_names[k - 1].c_str(), k > 32 && k <= 64 ? 1 : 0, true, true, sun_jitters[k % 8][0], sun_jitters[k % 8][1], 0, 0, 0, true,
                    Frame::magenta, (k - 1) % 32 < 24 ? Frame::info : Frame::quality});
        }
        auto set_material = [&](const Frame& f) {
            material[4] = f.glare ? std::array<float, 4>{0.25f, 0.3f, 0.15f, 0.8f} : std::array<float, 4>{};
            material[5] = {0, 0, f.dirt, f.shadow_u};
            // --sun: the sunlit panel under the readout (rgb) and how much whiter and brighter the digits are there (w), and
            // the glint: brighter and on the sunlit side.
            material[6] = f.sun > 0 ? std::array<float, 4>{0.9f * f.sun, 0.85f * f.sun, 0.8f * f.sun, f.sun} : std::array<float, 4>{};
            if (f.sun > 0) material[4] = {0.45f, 0.25f, 0.1f, 2.0f * f.sun};
            // As the Fenix's: light on the whole glass and a broad brighter part, wobbling a little from frame to frame.
            static char glare_text[32] = "";
            static const float glare_level = GetEnvironmentVariableA("GLASS_FIXTURE_GLARE", glare_text, sizeof(glare_text)) ? float(std::atof(glare_text)) : 1.0f; // 1.5 and up: never matched
            static int wobble = 0;
            if (zoom_out) material[4] = {0.35f, 0.4f, 0.4f, glare_level * (1 + 0.03f * std::sin(wobble++ * 2.9f))};
            upload(materials[0].Get(), material.data(), sizeof(material));
        };
        auto render_reference = [&](int camera, UINT eye) {
            const float zero[4]{};
            list->ClearRenderTargetView(rtv(2), zero, 0, nullptr);
            list->ClearDepthStencilView(dsv(1), D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
            bind(eye ? reference_pso_eye1.Get() : reference_pso.Get(), camera);
            if (gauge_source) list->SetGraphicsRootDescriptorTable(5, gauge_table); // the picture is the gauge's
            const D3D12_VIEWPORT vp{0, 0, float(output_w), float(output_h), 0, 1}; const D3D12_RECT sc{0, 0, LONG(output_w), LONG(output_h)};
            list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
            auto r2 = rtv(2), d1 = dsv(1); list->OMSetRenderTargets(1, &r2, FALSE, &d1);
            list->DrawIndexedInstanced(6, views, 0, 1, 0);
            transition(list.Get(), reference.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            auto rb = readback(device.Get(), reference.Get()); copy(list.Get(), reference.Get(), rb);
            transition(list.Get(), reference.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            submit();
            std::vector<std::array<float, 4>> result(size_t(output_w) * output_h);
            void* mapped = nullptr; check(rb.buffer->Map(0, nullptr, &mapped));
            for (UINT y = 0; y < output_h; ++y)
                std::memcpy(&result[size_t(y) * output_w], static_cast<uint8_t*>(mapped) + rb.footprint.Offset + size_t(y) * rb.footprint.Footprint.RowPitch, size_t(output_w) * 16);
            rb.buffer->Unmap(0, nullptr);
            return result;
        };

        ID3D12Resource* const colour = vr ? eye_colour.Get() : scene.Get();
        Params ngx; ngx.colour = colour; ngx.output = output.Get();
        ffxDispatchDescUpscale proxy_fsr{};
        if (proxy_answer_with_fsr) {
            proxy_fsr.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            proxy_fsr.color = {colour, {}, FFX_API_RESOURCE_STATE_COMPUTE_READ};
            proxy_fsr.output = {output.Get(), {}, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS};
            proxy_fsr.renderSize = {render_w, render_h};
            proxy_fsr.upscaleSize = {output_w, output_h};
            proxy_fsr.preExposure = 1;
            proxy_answer_with_fsr(ffx_dispatch, &proxy_fsr);
        }
        if (ffx_run_dlss_inside) ffx_run_dlss_inside(evaluate, &ngx);
        auto out_rb = readback(device.Get(), output.Get());
        auto prefill_upload = buffer(device.Get(), out_rb.bytes, D3D12_HEAP_TYPE_UPLOAD);
        std::array<std::vector<std::array<float, 4>>, 2> previous_refs;
        std::array<std::vector<std::array<float, 3>>, 2> previous_outs, previous_prefills; // --sun: last frame's, for the flicker
        std::vector<uint32_t> prefill(size_t(output_w) * output_h);
        bool all_passed = true;
        if (motion) {
            // Shimmer and trails with the camera panning slowly (~1/3 output pixel per frame) over a screen with thin lines,
            // and a content change (the picture scrolls 8 texels) at frame 30. Compared with the screen filtered over each
            // pixel's area (16 sub-pixel reference renders): "error" = how far from that, "flicker" = how much more the
            // picture changes from frame to frame than that ideal picture does (shimmer), "after change" = error on the
            // 3 frames after the content change (trails would show here).
            const auto set_temporal = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixTemporal"));
            require(set_temporal != nullptr, "exports missing");
            using Image = std::vector<std::array<float, 4>>;
            bool join = false;
            // The display as drawn: one quad, or (join) its two halves with their own textures.
            bool band = false, inset = false, atlas = false, windows = false, dim = false, unpowered = false, mixed = false, faint = false;
            auto window_material = buffer(device.Get(), 512, D3D12_HEAP_TYPE_UPLOAD);
            auto draw_display = [&] {
                if (windows) {
                    list->DrawIndexedInstanced(6, 1, 0, 1, 0);
                    list->SetGraphicsRootConstantBufferView(4, window_material->GetGPUVirtualAddress());
                    for (int q = 0; q < 4; ++q) list->DrawIndexedInstanced(6, 1, 0, 61 + q * 6, 0);
                    list->SetGraphicsRootConstantBufferView(4, materials[0]->GetGPUVirtualAddress());
                    return;
                }
                if (band) { list->DrawIndexedInstanced(6, 1, 0, 19, 0); list->DrawIndexedInstanced(6, 1, 0, 25, 0); return; }
                if (inset) { list->DrawIndexedInstanced(6, 1, 0, 31, 0); return; }
                if (unpowered) list->SetGraphicsRootConstantBufferView(2, objects_off->GetGPUVirtualAddress());
                if (atlas && mixed) {
                    for (int q = 0; q < 4; ++q) {
                        list->SetGraphicsRootConstantBufferView(2, (q == 2 ? objects[0] : objects_faint)->GetGPUVirtualAddress());
                        list->SetGraphicsRootConstantBufferView(4, (q == 2 ? materials[0] : material_faint)->GetGPUVirtualAddress());
                        list->DrawIndexedInstanced(6, 1, 0, 37 + q * 6, 0);
                    }
                    list->SetGraphicsRootConstantBufferView(2, objects[0]->GetGPUVirtualAddress());
                    list->SetGraphicsRootConstantBufferView(4, materials[0]->GetGPUVirtualAddress());
                    return;
                }
                if (atlas) {
                    for (int q = 0; q < 4; ++q) {
                        // Dim: the third quad at its own brightness (like the Fenix A320's readouts on one texture).
                        if (dim && q == 2) list->SetGraphicsRootConstantBufferView(2, (unpowered ? objects_off : objects_dim)->GetGPUVirtualAddress());
                        list->DrawIndexedInstanced(6, 1, 0, 37 + q * 6, 0);
                        if (dim && q == 2) list->SetGraphicsRootConstantBufferView(2, (unpowered ? objects_off : objects[0])->GetGPUVirtualAddress());
                    }
                    if (unpowered) list->SetGraphicsRootConstantBufferView(2, objects[0]->GetGPUVirtualAddress());
                    return;
                }
                if (faint) {
                    list->SetGraphicsRootConstantBufferView(2, objects_faint->GetGPUVirtualAddress());
                    list->SetGraphicsRootConstantBufferView(4, material_faint->GetGPUVirtualAddress());
                    list->DrawIndexedInstanced(6, 1, 0, 1, 0);
                    list->SetGraphicsRootConstantBufferView(2, objects[0]->GetGPUVirtualAddress());
                    list->SetGraphicsRootConstantBufferView(4, materials[0]->GetGPUVirtualAddress());
                    return;
                }
                if (!join) { list->DrawIndexedInstanced(6, 1, 0, 1, 0); return; }
                list->SetGraphicsRootDescriptorTable(5, table);
                list->DrawIndexedInstanced(6, 1, 0, 7, 0);
                list->SetGraphicsRootDescriptorTable(5, table2);
                list->DrawIndexedInstanced(6, 1, 0, 13, 0);
                list->SetGraphicsRootDescriptorTable(5, table);
            };
            auto truth = [&] {
                const float zero[4]{};
                list->ClearRenderTargetView(rtv(2), zero, 0, nullptr);
                bind(accumulate_pso.Get(), 0);
                auto r2 = rtv(2); list->OMSetRenderTargets(1, &r2, FALSE, nullptr);
                const D3D12_RECT sc{0, 0, LONG(output_w), LONG(output_h)}; list->RSSetScissorRects(1, &sc);
                for (int k = 0; k < 16; ++k) {
                    const D3D12_VIEWPORT vp{(k % 4 + 0.5f) / 4 - 0.5f, (k / 4 + 0.5f) / 4 - 0.5f, float(output_w), float(output_h), 0, 1};
                    list->RSSetViewports(1, &vp);
                    draw_display();
                }
                transition(list.Get(), reference.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                auto rb = readback(device.Get(), reference.Get()); copy(list.Get(), reference.Get(), rb);
                transition(list.Get(), reference.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                submit();
                Image result(size_t(output_w) * output_h);
                void* mapped = nullptr; check(rb.buffer->Map(0, nullptr, &mapped));
                for (UINT y = 0; y < output_h; ++y)
                    std::memcpy(&result[size_t(y) * output_w], static_cast<uint8_t*>(mapped) + rb.footprint.Offset + size_t(y) * rb.footprint.Footprint.RowPitch, size_t(output_w) * 16);
                rb.buffer->Unmap(0, nullptr);
                for (auto& v : result) { for (int c = 0; c < 3; ++c) v[c] /= 16; v[3] /= 8; } // w: share of the pixel on the screen
                return result;
            };
            float dlss_shift[2]{};
            bool dlss_magenta = false; // trim test: the fake DLSS output is magenta (shows which pixels the fix left alone)
            // Occlusion test: something in front of the screen (a sidestick), drawn after it into colour and depth (render
            // pixels; the same spot at output size is in the ideal picture). The upscaler gets the depth buffer.
            D3D12_RECT occluder{};
            const float occluder_colour[4]{0.2f, 0.12f, 0.05f, 1};
            ngx.depth = depth.Get();
            auto run = [&](const Image& ideal, float jx, float jy) {
                list->ClearRenderTargetView(rtv(0), black.Color, 0, nullptr);
                list->ClearDepthStencilView(dsv(0), D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
                bind(game_pso.Get(), 0);
                const D3D12_VIEWPORT vp{jx, jy, float(render_w), float(render_h), 0, 1}; const D3D12_RECT sc{0, 0, LONG(render_w), LONG(render_h)};
                list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
                auto r0 = rtv(0), d0 = dsv(0); list->OMSetRenderTargets(1, &r0, FALSE, &d0);
                draw_display();
                if (occluder.right > occluder.left) {
                    list->ClearDepthStencilView(dsv(0), D3D12_CLEAR_FLAG_DEPTH, 0, 0, 1, &occluder);
                    list->ClearRenderTargetView(rtv(0), occluder_colour, 1, &occluder);
                }
                transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                submit();
                // The fake DLSS output: the ideal picture (no ghost); the fix redraws the screen over it.
                for (size_t i = 0; i < prefill.size(); ++i) prefill[i] = encode_r11g11b10(dlss_magenta && !(occluder.right > occluder.left && ideal[i][3] <= 0) ? std::array<float, 3>{1, 0, 1} : std::array<float, 3>{ideal[i][0], ideal[i][1], ideal[i][2]});
                if (dlss_shift[0] != 0 || dlss_shift[1] != 0)
                    for (UINT y = 1; y + 1 < output_h; ++y) for (UINT x = 1; x + 1 < output_w; ++x) {
                        const float sx = x + dlss_shift[0], sy = y + dlss_shift[1];
                        const UINT x0 = std::min(UINT(std::max(sx, 0.0f)), output_w - 2), y0 = std::min(UINT(std::max(sy, 0.0f)), output_h - 2);
                        const float fx = std::clamp(sx - x0, 0.0f, 1.0f), fy = std::clamp(sy - y0, 0.0f, 1.0f);
                        std::array<float, 3> v{};
                        for (int k = 0; k < 3; ++k) {
                            const auto at = [&](UINT xx, UINT yy) { return ideal[size_t(yy) * output_w + xx][k]; };
                            v[k] = (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
                        }
                        prefill[size_t(y) * output_w + x] = encode_r11g11b10(v);
                    }
                {
                    void* data = nullptr; check(prefill_upload->Map(0, nullptr, &data));
                    for (UINT y = 0; y < output_h; ++y)
                        std::memcpy(static_cast<uint8_t*>(data) + out_rb.footprint.Offset + size_t(y) * out_rb.footprint.Footprint.RowPitch, &prefill[size_t(y) * output_w], size_t(output_w) * 4);
                    prefill_upload->Unmap(0, nullptr);
                }
                transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION to{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{prefill_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                from.PlacedFootprint = out_rb.footprint;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ngx.jitter_x = jx; ngx.jitter_y = jy;
                require(evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate failed");
                // --fg-repeat: two more upscaler runs for the frame (see the main loop).
                for (int again = 0; fg_repeat && again < 2; ++again) {
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION again_to{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, again_from{prefill_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    again_from.PlacedFootprint = out_rb.footprint;
                    list->CopyTextureRegion(&again_to, 0, 0, 0, &again_from, nullptr);
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    require(evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate (repeat) failed");
                }
                transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copy(list.Get(), output.Get(), out_rb);
                transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                submit();
                Image result(size_t(output_w) * output_h);
                void* mapped = nullptr; check(out_rb.buffer->Map(0, nullptr, &mapped));
                for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x) {
                    const auto c = r11g11b10(*reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(mapped) + out_rb.footprint.Offset + size_t(y) * out_rb.footprint.Footprint.RowPitch + x * 4));
                    result[size_t(y) * output_w + x] = {c[0], c[1], c[2], 1};
                }
                out_rb.buffer->Unmap(0, nullptr);
                return result;
            };
            auto save = [&](const Image& image, const std::string& name) {
                std::vector<BYTE> png(size_t(output_w) * output_h * 4);
                for (size_t i = 0; i < image.size(); ++i) { for (int k = 0; k < 3; ++k) png[i * 4 + k] = BYTE(std::clamp(image[i][k], 0.0f, 1.0f) * 255); png[i * 4 + 3] = 255; }
                save_png(here / ("motion-" + name + ".png"), output_w, output_h, output_w * 4, png.data());
            };
            struct Mode { const char* name; int smoothing, temporal; float speed = 0.0007f; int gaussian = 0; int stable = 1; int glass = 0; uint32_t debug = 0; int full_size = 1; bool join = false; bool sun = false; int calm = 1; bool band = false; float scale = 1; bool inset = false; bool atlas = false; bool swap = false; int trim = 0; bool occluder = false; int occlusion = 0; bool blank = false; bool windows = false; bool dim = false; bool power_on = false; };
            const Mode modes[]{{"still-glass", 35, 0, 0, 0, 1, 100}, {"still-glass-smooth", 35, 0, 0, 0, 1, 100, 2048}, {"still-glass-fullsize-off", 35, 0, 0, 0, 1, 100, 0, 0},
                {"glass", 35, 0, 0.0007f, 0, 1, 100}, {"still-no-glass", 35, 0, 0, 0, 1, 0},
                {"still-edges-off", 35, 0, 0, 0, 0}, {"still-edges-on", 35, 0, 0, 0, 1}, {"edges-off", 35, 0, 0.0007f, 0, 0}, {"edges-on", 35, 0, 0.0007f, 0, 1},
                {"off-ls35", 35, 0}, {"gauss-ls35", 35, 0, 0.0007f, 1}, {"taa-ls0", 0, 1},
                // Two screen textures meeting within one display (FSS E-Jet PFD): "join" = error and flicker along the join.
                {"still-join", 35, 0, 0, 0, 1, 0, 0, 1, true}, {"join", 35, 0, 0.0007f, 0, 1, 0, 0, 1, true},
                {"still-join-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, true}, {"join-edges-off", 35, 0, 0.0007f, 0, 0, 0, 0, 1, true},
                {"join-glass", 35, 0, 0.0007f, 0, 1, 100, 0, 1, true},
                {"sun", 35, 0, 0, 0, 1, 100, 0, 1, false, true}, {"sun-smooth-only", 35, 0, 0, 0, 1, 100, 2048, 1, false, true},
                {"sun-no-glass", 35, 0, 0, 0, 1, 0, 0, 1, false, true},
                {"sun-moving", 35, 0, 0.0007f, 0, 1, 100, 0, 1, false, true},
                {"sun-sharp", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 0}, {"sun-moving-sharp", 35, 0, 0.0007f, 0, 1, 100, 0, 1, false, true, 0},
                {"sun-test12", 35, 0, 0, 0, 1, 100, 8192, 1, false, true, 0}, {"sun-moving-test12", 35, 0, 0.0007f, 0, 1, 100, 8192, 1, false, true, 0},
                {"glass-test12", 35, 0, 0.0007f, 0, 1, 100, 8192, 1, false, false, 0}, {"still-glass-test12", 35, 0, 0, 0, 1, 100, 8192, 1, false, false, 0},
                {"glass-sharp", 35, 0, 0.0007f, 0, 1, 100, 0, 1, false, false, 0}, {"still-glass-sharp", 35, 0, 0, 0, 1, 100, 0, 1, false, false, 0},
                // Bezel band with a parked cursor over its texture spot (FSS E-Jet ND): "band" = error and flicker on it.
                {"still-band", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, true}, {"band", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, true},
                // Small, distant screen (about 70 render pixels across, like the E-Jet clock).
                {"still-small", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 0.12f}, {"small", 35, 0, 0.0002f, 0, 1, 0, 0, 1, false, false, 0, false, 0.12f},
                {"still-small-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 0.12f}, {"small-edges-off", 35, 0, 0.0002f, 0, 0, 0, 0, 1, false, false, 0, false, 0.12f},
                // Screen edges in the middle of the texture (cut-outs), small and full size.
                {"still-inset-small", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 0.12f, true}, {"inset-small", 35, 0, 0.0002f, 0, 1, 0, 0, 1, false, false, 0, false, 0.12f, true},
                {"still-inset-small-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 0.12f, true}, {"inset-small-edges-off", 35, 0, 0.0002f, 0, 0, 0, 0, 1, false, false, 0, false, 0.12f, true},
                {"still-inset", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, true}, {"inset", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, true},
                {"inset-edges-off", 35, 0, 0.0007f, 0, 0, 0, 0, 1, false, false, 0, false, 1, true},
                // Screens sharing one texture (A220, A340, A380).
                {"still-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true}, {"atlas", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true},
                // One texture, four meshes, one of them dimmer (per-instance brightness): each must keep its own brightness.
                {"still-dim-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 0, false, 0, false, false, true},
                {"dim-atlas", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 0, false, 0, false, false, true},
                // The same, unpowered (drawn black) for the first 10 frames: the brightness reference must not stay at "off".
                {"still-dim-atlas-power-on", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 0, false, 0, false, false, true, true},
                {"still-atlas-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 1, false, true}, {"atlas-edges-off", 35, 0, 0.0007f, 0, 0, 0, 0, 1, false, false, 0, false, 1, false, true},
                // The sim recycling screen textures (A220): every 12 frames the screen texture is destroyed and a new one
                // made (it takes the same slot), shown at another brightness. "swap" = error on the 2 frames after each swap.
                {"still-swap", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, true},
                // The same with dirt and the glass layer on, at the same brightness (the iniBuilds A380 swaps a screen's texture
                // every few seconds): swap_curve = the error on the frame of a swap and each frame after it.
                {"still-glass-swap", 35, 0, 0, 0, 1, 100, 0, 1, false, false, 0, false, 1, false, false, true},
                // The same with the screen going between meshes 50x apart in brightness, looking the same (the A380's textures go
                // between meshes at 1, 360 and more). "-upscaler": the fake DLSS output is magenta, so a frame left to it shows.
                {"still-glass-swap-level", 35, 0, 0, 0, 1, 100, 0, 1, false, false, 0, false, 1, false, false, true},
                {"still-glass-swap-level-upscaler", 35, 0, 0, 0, 1, 100, 0, 1, false, false, 0, false, 1, false, false, true},
                // Swapping a texture shared by meshes at different brightness.
                {"still-glass-swap-dim", 35, 0, 0, 0, 1, 100, 0, 1, false, false, 0, false, 1, false, true, true, 0, false, 0, false, false, true},
                // The same in the sun, one screen on one mesh at one brightness (the Fenix A320's displays, whose textures it
                // swaps several times a minute). The glare lowers the fit score, and a matched screen whose swap frame scored
                // 0.5 or less was left to the upscaler for that frame. "-upscaler": the fake DLSS output is magenta, so such a
                // frame shows. "mild", "medium", "harsh": a wider, brighter glare spot (the harsh one scores about 0.14, so
                // the screen is left to the upscaler nearly all the time: a swap must not bring it back without its glare).
                {"still-sun-swap-upscaler", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                {"still-mild-sun-swap-upscaler", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                {"still-medium-sun-swap-upscaler", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                {"still-harsh-sun-swap-upscaler", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                // The same two with the upscaler's own (slightly shifted) picture: a swap frame the fix draws must look like the
                // frames around it, not only beat a magenta upscaler output.
                {"still-mild-sun-swap", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                {"still-medium-sun-swap", 35, 0, 0, 0, 1, 100, 0, 1, false, true, 1, false, 1, false, false, true},
                // Edge trim: the fake DLSS output is magenta, so the trimmed band shows. "trim" = flicker of the pixels near the
                // screen's edge (the band must not crawl with the jitter) and the share of them left to the upscaler.
                {"still-trim-0", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0},
                {"still-trim", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 200},
                {"trim", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 200},
                {"still-trim-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 1, false, false, false, 200},
                {"trim-0", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0},
                {"still-trim-0-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0},
                {"still-trim-0-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 0},
                {"still-trim-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 200},
                {"still-trim-join", 35, 0, 0, 0, 1, 0, 0, 1, true, false, 0, false, 1, false, false, false, 200},
                // Something in front of the screen (A380 sidestick over the EFB): "occluder" = error on it (the fix must leave
                // it alone). "-check-off" shows the problem without the occlusion check.
                {"still-occluder-check-off", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, true, 0},
                {"still-occluder", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, true, 1},
                {"occluder", 35, 0, 0.0007f, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, true, 1},
                {"still-occluder-edges-off", 35, 0, 0, 0, 0, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, true, 1},
                {"still-occluder-trim", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 200, true, 1},
                {"still-occluder-trim-0", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, true, 1},
                {"still-occluder-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true, false, 0, true, 1},
                // The screen's picture goes blank (all black) after it was matched (A380 EFB: only its blank side in view).
                // The fake DLSS output is magenta: "blank_dropped" = share of the screen left to the upscaler afterwards.
                {"still-blank", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, false, 0, true},
                // Windows over most of the screen pointing at one texture spot, brighter (iFly 737 radio windows): the fake
                // DLSS output is magenta, "screen_dropped" = share of the rest of the screen left to the upscaler.
                {"still-windows", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, false, false, 0, false, 0, false, true},
                // One texture whose meshes' brightness doesn't explain the picture (A400M: the pedestal readouts share the
                // glareshield's texture but not its knob): each mesh must end up with a match of its own. Last, because the
                // texture keeps its separate matches, and with warm-up runs, because they only start after a readback.
                {"mixed-warmup-1", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true}, {"mixed-warmup-2", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true},
                {"mixed-warmup-3", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true}, {"mixed-warmup-5", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true}, {"mixed-warmup-4", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true},
                {"still-mixed-atlas", 35, 0, 0, 0, 1, 0, 0, 1, false, false, 0, false, 1, false, true},};
            const auto set_stable = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixStableEdges"));
            require(set_stable != nullptr, "exports missing");
            const auto set_gaussian = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixGaussian"));
            require(set_gaussian != nullptr, "exports missing");
            const float jitters[8][2]{{0.0f, -0.1667f}, {-0.25f, 0.1667f}, {0.25f, -0.3889f}, {-0.375f, -0.0556f},
                {0.125f, 0.2778f}, {-0.125f, -0.2778f}, {0.375f, 0.0556f}, {-0.4375f, 0.3889f}};
            constexpr int frame_count = 52, change_at = 46, measure_from = 26;
            // Screen content only: no dirt, glare or shadow, glass layer off (the fake DLSS output is the ideal picture,
            // which the glass layer would otherwise pass through).
            const auto set_glass = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixGlassStrength"));
            const auto set_full_size = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixFullSize"));
            const auto set_debug = reinterpret_cast<void (*)(uint32_t)>(GetProcAddress(addon, "GlassFixDebugFlags"));
            const auto set_calm = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixCalmGlass"));
            const auto set_trim = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixEdgeTrim"));
            const auto set_occlusion = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixOcclusionCheck"));
            require(set_glass && set_full_size && set_debug && set_calm && set_trim && set_occlusion, "exports missing");
            bool occlusion_everywhere = false; // --occlusion: the check on in every mode (it must change nothing without an occluder)
            for (int i = 1; i < argc; ++i) if (!std::strcmp(argv[i], "--occlusion")) occlusion_everywhere = true;
            Sleep(1500); // let the background PSO compile finish
            const char* only = nullptr; // --only <text>: just the modes whose name contains it
            for (int i = 1; i + 1 < argc; ++i) if (!std::strcmp(argv[i], "--only")) only = argv[i + 1];
            for (const auto& m : modes) {
                if (only && !std::strstr(m.name, only)) continue;
                set_smooth(m.smoothing);
                set_gaussian(m.gaussian);
                set_stable(m.stable);
                // Glass modes: dirt on the screen and the glass layer on (the fake DLSS output still the ideal picture).
                set_material({"motion", 0, true, true, 0, 0, 0, m.glass || m.sun ? 0.06f : 0.0f, m.sun ? 0.55f : 0.0f, m.sun, Frame::perfect, Frame::info});
                set_glass(m.glass);
                set_debug(m.debug | painted_debug);
                set_calm(m.calm);
                set_trim(m.trim);
                set_occlusion(m.occlusion || occlusion_everywhere);
                occluder = {};
                double occluder_error = 0, ring_trimmed = 0, blank_dropped = 0; uint64_t occluder_n = 0, ring_n = 0, blank_n = 0;
                dlss_magenta = std::strstr(m.name, "trim") != nullptr || std::strstr(m.name, "upscaler") != nullptr || m.blank || m.windows;
                // Sun modes: the glare spot (centre uv, radius, intensity), wider and brighter in the sun swap modes.
                const std::array<float, 4> sun_glare = std::strstr(m.name, "harsh") ? std::array<float, 4>{0.3f, 0.35f, 0.45f, 2.5f}
                    : std::strstr(m.name, "medium") ? std::array<float, 4>{0.3f, 0.35f, 0.35f, 1.6f}
                    : std::strstr(m.name, "mild") ? std::array<float, 4>{0.3f, 0.35f, 0.3f, 1.2f} : std::array<float, 4>{0.25f, 0.3f, 0.15f, 0.8f};
                set_full_size(m.full_size);
                set_temporal(0);
                join = m.join; band = m.band; cursor = m.band; inset = m.inset; atlas = m.atlas; windows = m.windows; dim = m.dim; mixed = std::strstr(m.name, "mixed") != nullptr;
                if (m.windows) {
                    auto bright = material; bright[2] = {}; bright[3] = {1.5f, 1.3f, 1.0f, 0}; // the windows' own light (lit digits)
                    upload(window_material.Get(), bright.data(), sizeof(bright));
                }
                double screen_dropped = 0; uint64_t screen_n = 0;
                upload_display(0, join);
                upload_display(0, join, true);
                Image previous_out, previous_ideal;
                std::vector<float> flicker_map(size_t(output_w) * output_h, 0.0f); // per pixel: summed frame-to-frame change beyond the ideal's
                int swapped_at = -100;
                double swap_error = 0; uint64_t swap_n = 0;
                std::array<double, 6> swap_curve{}; std::array<uint64_t, 6> swap_curve_n{};
                double trim_flicker = 0, trimmed = 0; uint64_t trim_n = 0, trim_flicker_n = 0;
                std::vector<uint8_t> trim_zone; // pixels on the screen within 8 output pixels of its edge
                double error = 0, flicker = 0, after_change = 0, edge_error = 0, edge_flicker = 0, join_error = 0, join_flicker = 0;
                uint64_t error_n = 0, flicker_n = 0, change_n = 0, edge_n = 0, edge_flicker_n = 0, join_n = 0, join_flicker_n = 0;
                for (int t = 0; t < frame_count; ++t) {
                    unpowered = m.power_on && t < 10;
                    if (t == 1) set_temporal(m.temporal); // the first frame without history (like switching it on)
                    if (t == change_at) { upload_display(8, join); upload_display(8, join, true); }
                    if (m.blank && t == measure_from) { blank = true; upload_display(0, join); blank = false; }
                    if (m.swap && t > 0 && t % 12 == 0) {
                        // A new screen texture (the old one destroyed first, so the new one gets its slot), at another brightness.
                        display = nullptr;
                        display = texture(device.Get(), 768, 768, 5, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
                        display_initialised = false;
                        upload_display(0, join);
                        device->CreateShaderResourceView(screen_t0 ? display.Get() : alpha.Get(), nullptr, cpu0);
                        device->CreateShaderResourceView(screen_t0 ? alpha.Get() : display.Get(), nullptr, cpu1);
                        device->CopyDescriptorsSimple(2, gpu_slot, cpu0, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        const float k = (t / 12) % 2 && !m.glass ? 0.35f : 1.0f;
                        material[2] = {gain[0] * k, gain[1] * k, gain[2] * k, 0};
                        upload(materials[0].Get(), material.data(), sizeof(material));
                        faint = std::strstr(m.name, "swap-level") != nullptr && (t / 12) % 2;
                        if (faint) {
                            auto bright = material;
                            for (int c = 0; c < 3; ++c) bright[2][c] = gain[c] * 50;
                            upload(material_faint.Get(), bright.data(), sizeof(bright));
                        }
                        swapped_at = t;
                    }
                    const auto c = constants(m.speed * t, m.scale);
                    upload(globals[0].Get(), c.global.data(), sizeof(c.global));
                    // Sun modes: the ideal picture with the steady sun (what DLSS shows), the sim's frame with this frame's.
                    if (m.sun) {
                        material[4] = sun_glare; material[5] = {0, 0, 0.06f, 0.55f};
                        upload(materials[0].Get(), material.data(), sizeof(material));
                    }
                    auto ideal = truth();
                    if (m.occluder) {
                        if (t == 0) {
                            // A bar over the middle third of the screen, 40 render pixels wide.
                            UINT x0 = output_w, y0 = output_h, x1 = 0, y1 = 0;
                            for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x)
                                if (ideal[size_t(y) * output_w + x][3] >= 0.999f) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
                            const LONG cx = LONG((x0 + x1) / 3), cy0 = LONG(y0 + (y1 - y0) / 3), cy1 = LONG(y1 - (y1 - y0) / 6);
                            occluder = {cx - 20, cy0 * 2 / 3, cx + 20, cy1 * 2 / 3};
                        }
                        for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x)
                            if ((x + 0.5f) / 1.5f >= occluder.left && (x + 0.5f) / 1.5f < occluder.right && (y + 0.5f) / 1.5f >= occluder.top && (y + 0.5f) / 1.5f < occluder.bottom)
                                ideal[size_t(y) * output_w + x] = {occluder_colour[0], occluder_colour[1], occluder_colour[2], 0};
                    }
                    if (m.sun) {
                        material[4] = {sun_glare[0] + 0.004f * std::sin(t * 2.1f), sun_glare[1], sun_glare[2], sun_glare[3] * (1 + 0.08f * std::sin(t * 2.9f))};
                        material[5] = {0, 0, 0.06f, 0.55f + 0.0015f * std::sin(t * 1.7f)};
                        upload(materials[0].Get(), material.data(), sizeof(material));
                    }
                    dlss_shift[0] = m.sun && !dlss_magenta ? 0.3f * std::sin(t * 1.3f) : 0.0f; dlss_shift[1] = m.sun && !dlss_magenta ? 0.3f * std::cos(t * 1.9f) : 0.0f;
                    const auto out = run(ideal, jitters[t % 8][0], jitters[t % 8][1]);
                    // The join's two ends on the monitor (output pixels).
                    float ends[2][2]{};
                    for (int e = 0; e < 2; ++e) {
                        const float p[4]{e ? 0.7f : -0.7f, 0, 0.4f, 1};
                        float clip[4]{};
                        for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) clip[j] += p[k] * c.global[k][j];
                        ends[e][0] = (clip[0] / clip[3] + 1) * 0.5f * output_w;
                        ends[e][1] = (1 - clip[1] / clip[3]) * 0.5f * output_h;
                    }
                    if (band)
                        for (int e = 0; e < 2; ++e) {
                            const float p[4]{e ? 0.7f : -0.7f, 0.696f, 0.4f, 1};
                            float clip[4]{};
                            for (int j = 0; j < 4; ++j) for (int k = 0; k < 4; ++k) clip[j] += p[k] * c.global[k][j];
                            ends[e][0] = (clip[0] / clip[3] + 1) * 0.5f * output_w;
                            ends[e][1] = (1 - clip[1] / clip[3]) * 0.5f * output_h;
                        }
                    if (m.windows && t >= measure_from)
                        // The screen itself (not the windows: those are the one bright flat colour).
                        for (size_t i = 0; i < out.size(); ++i)
                            if (ideal[i][3] >= 0.999f && ideal[i][0] < 0.3f) { screen_dropped += std::clamp(out[i][0], 0.0f, 1.0f) > 0.9f ? 1 : 0; ++screen_n; }
                    if (m.blank && t >= measure_from + 10)
                        for (size_t i = 0; i < out.size(); ++i)
                            if (ideal[i][3] >= 0.999f) { blank_dropped += std::clamp(out[i][0], 0.0f, 1.0f); ++blank_n; }
                    if (m.occluder && t >= measure_from && t < change_at)
                        // Inside the occluder, 3 output pixels in from its edge (the jitter moves the fix's view of it).
                        for (LONG y = occluder.top * 3 / 2 + 3; y < occluder.bottom * 3 / 2 - 3; ++y) for (LONG x = occluder.left * 3 / 2 + 3; x < occluder.right * 3 / 2 - 3; ++x) {
                            const size_t i = size_t(y) * output_w + x;
                            for (int k = 0; k < 3; ++k) occluder_error += std::abs(double(out[i][k]) - occluder_colour[k]) / 3;
                            ++occluder_n;
                        }
                    const float jx_ = ends[1][0] - ends[0][0], jy_ = ends[1][1] - ends[0][1], jlen = std::sqrt(jx_ * jx_ + jy_ * jy_);
                    if (m.occluder && dlss_magenta && t >= measure_from && t < change_at)
                        // Screen pixels 3-10 output pixels around the occluder: edge trim must not cut there (the occluder isn't
                        // the screen's edge). Share left to the (magenta) upscaler.
                        for (LONG y = occluder.top * 3 / 2 - 10; y < occluder.bottom * 3 / 2 + 10; ++y) for (LONG x = occluder.left * 3 / 2 - 10; x < occluder.right * 3 / 2 + 10; ++x) {
                            const LONG ox = std::max({occluder.left * 3 / 2 - x, x - (occluder.right * 3 / 2 - 1), 0L}), oy = std::max({occluder.top * 3 / 2 - y, y - (occluder.bottom * 3 / 2 - 1), 0L});
                            if (std::max(ox, oy) < 3) continue;
                            const size_t i = size_t(y) * output_w + x;
                            if (ideal[i][3] < 0.999f || ideal[i][1] <= 0.05f) continue;
                            ring_trimmed += std::clamp(1 - out[i][1] / ideal[i][1], 0.0f, 1.0f); ++ring_n;
                        }
                    if (dlss_magenta && t == measure_from) {
                        trim_zone.assign(out.size(), 0);
                        for (UINT y = 8; y + 8 < output_h; ++y) for (UINT x = 8; x + 8 < output_w; ++x) {
                            const size_t i = size_t(y) * output_w + x;
                            if (ideal[i][3] < 0.999f) continue;
                            bool near_edge = false;
                            for (int dy = -8; dy <= 8 && !near_edge; ++dy) for (int dx = -8; dx <= 8 && !near_edge; ++dx)
                                near_edge = ideal[i + dy * int(output_w) + dx][3] < 0.001f;
                            trim_zone[i] = near_edge;
                        }
                    }
                    if (dlss_magenta && t >= measure_from && t < change_at)
                        for (size_t i = 0; i < out.size(); ++i) {
                            if (!trim_zone[i]) continue;
                            // Share of the pixel left to the upscaler: how far towards magenta (green 0, the screen's green up).
                            const float g = ideal[i][1] > 0.05f ? std::clamp(1 - out[i][1] / ideal[i][1], 0.0f, 1.0f) : 0.0f;
                            trimmed += g; ++trim_n;
                            if (!previous_out.empty()) {
                                double f = 0;
                                for (int k = 0; k < 3; ++k) f += std::abs((double(out[i][k]) - previous_out[i][k]) - (double(ideal[i][k]) - previous_ideal[i][k]));
                                trim_flicker += f / 3; ++trim_flicker_n;
                            }
                        }
                    for (UINT y = 3; y + 3 < output_h; ++y) for (UINT x = 3; x + 3 < output_w; ++x) {
                        const size_t i = size_t(y) * output_w + x;
                        if ((join || band) && t >= measure_from && t < change_at && (band || ideal[i][3] >= 0.999f)) {
                            const float px = x + 0.5f - ends[0][0], py = y + 0.5f - ends[0][1];
                            if (std::abs(px * jy_ - py * jx_) / jlen <= (band ? 3.0f : 2.0f) && px > 0.15f * jlen && px < 0.85f * jlen) {
                                double e = 0, f = 0;
                                for (int k = 0; k < 3; ++k) {
                                    e += std::abs(double(out[i][k]) - ideal[i][k]);
                                    if (!previous_out.empty()) f += std::abs((double(out[i][k]) - previous_out[i][k]) - (double(ideal[i][k]) - previous_ideal[i][k]));
                                }
                                join_error += e / 3; ++join_n;
                                if (!previous_out.empty()) { join_flicker += f / 3; ++join_flicker_n; }
                            }
                        }
                        if (ideal[i][3] > 0.001f && ideal[i][3] < 0.999f && t >= measure_from && t < change_at) {
                            // Screen edge: the pixel is partly on the screen.
                            double e = 0, f = 0;
                            for (int k = 0; k < 3; ++k) {
                                e += std::abs(double(out[i][k]) - ideal[i][k]);
                                if (!previous_out.empty()) f += std::abs((double(out[i][k]) - previous_out[i][k]) - (double(ideal[i][k]) - previous_ideal[i][k]));
                            }
                            edge_error += e / 3; ++edge_n;
                            if (!previous_out.empty()) { edge_flicker += f / 3; ++edge_flicker_n; }
                        }
                        bool inner = true;
                        for (int dy = -3; dy <= 3 && inner; dy += 3) for (int dx = -3; dx <= 3 && inner; dx += 3) inner = ideal[i + dy * int(output_w) + dx][3] >= 0.999f;
                        if (!inner) continue;
                        double e = 0, f = 0;
                        for (int k = 0; k < 3; ++k) {
                            e += std::abs(double(out[i][k]) - ideal[i][k]);
                            if (!previous_out.empty()) f += std::abs((double(out[i][k]) - previous_out[i][k]) - (double(ideal[i][k]) - previous_ideal[i][k]));
                        }
                        if (t >= measure_from && t < change_at) flicker_map[i] += float(f / 3);
                        if (t >= measure_from && t < change_at) { error += e / 3; ++error_n; if (!previous_out.empty()) { flicker += f / 3; ++flicker_n; } }
                        if (t >= change_at && t < change_at + 3) { after_change += e / 3; ++change_n; }
                        if (m.swap && t >= swapped_at && t < swapped_at + 2) { swap_error += e / 3; ++swap_n; }
                        if (m.swap && t >= measure_from && t - swapped_at >= 0 && t - swapped_at < int(swap_curve.size())) { swap_curve[size_t(t - swapped_at)] += e / 3; ++swap_curve_n[size_t(t - swapped_at)]; }
                    }
                    if (t == change_at - 1) {
                        save(out, std::string(m.name));
                        Image heat(out.size());
                        for (size_t i = 0; i < heat.size(); ++i) { const float v = flicker_map[i] * 4; heat[i] = {v, v, v, 1}; }
                        save(heat, std::string(m.name) + "-flicker");
                    }
                    if (t == change_at) save(out, std::string(m.name) + "-changed");
                    previous_out = out; previous_ideal = ideal;
                }
                std::printf("%-16s error=%.4f flicker=%.4f after_change=%.4f edge_error=%.4f edge_flicker=%.4f", m.name, error / std::max<uint64_t>(error_n, 1),
                    flicker / std::max<uint64_t>(flicker_n, 1), after_change / std::max<uint64_t>(change_n, 1), edge_error / std::max<uint64_t>(edge_n, 1),
                    edge_flicker / std::max<uint64_t>(edge_flicker_n, 1));
                if (m.swap) {
                    std::printf(" swap_error=%.4f swap_curve=", swap_error / std::max<uint64_t>(swap_n, 1));
                    for (size_t k = 0; k < swap_curve.size(); ++k) std::printf("%s%.4f", k ? "," : "", swap_curve[k] / std::max<uint64_t>(swap_curve_n[k], 1));
                    material[2] = {gain[0], gain[1], gain[2], 0};
                    upload(materials[0].Get(), material.data(), sizeof(material));
                    faint = false;
                }
                if (m.occluder) std::printf(" occluder_error=%.4f", occluder_error / std::max<uint64_t>(occluder_n, 1));
                if (m.occluder && dlss_magenta) std::printf(" ring_trimmed=%.3f", ring_trimmed / std::max<uint64_t>(ring_n, 1));
                if (m.windows) std::printf(" screen_dropped=%.3f (%llu px)", screen_dropped / std::max<uint64_t>(screen_n, 1), (unsigned long long)(screen_n / std::max(1, change_at - measure_from + 6)));
                if (m.blank) {
                    std::printf(" blank_dropped=%.3f", blank_dropped / std::max<uint64_t>(blank_n, 1));
                    upload_display(0, join);
                }
                if (dlss_magenta) std::printf(" trim_flicker=%.4f trimmed=%.3f", trim_flicker / std::max<uint64_t>(trim_flicker_n, 1), trimmed / std::max<uint64_t>(trim_n, 1));
                if (m.join || m.band) std::printf(" %s_error=%.4f %s_flicker=%.4f", m.band ? "band" : "join", join_error / std::max<uint64_t>(join_n, 1), m.band ? "band" : "join", join_flicker / std::max<uint64_t>(join_flicker_n, 1));
                std::printf("\n");
            }
            // --capture: the screen capture tool writes its pictures, including what the brightness match read.
            bool capture_test = false;
            for (int i = 1; i < argc; ++i) if (!std::strcmp(argv[i], "--capture")) capture_test = true;
            if (capture_test) {
                const auto capture = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixCaptureTest"));
                const auto pixel_probe = reinterpret_cast<int (*)(int)>(GetProcAddress(addon, "GlassFixPixelProbe"));
                require(capture != nullptr && pixel_probe != nullptr, "exports missing");
                const auto started = std::filesystem::file_time_type::clock::now();
                capture(1);
                pixel_probe(1); // the screen covers the middle of the view: its draw must reach that pixel
                for (int t = 0; t < 40; ++t) {
                    const auto c = constants(0, 1);
                    upload(globals[0].Get(), c.global.data(), sizeof(c.global));
                    run(truth(), jitters[t % 8][0], jitters[t % 8][1]);
                    capture(0);
                }
                std::filesystem::path folder;
                for (int wait = 0; wait < 100 && folder.empty(); ++wait) {
                    Sleep(100);
                    for (const auto& entry : std::filesystem::directory_iterator(here))
                        if (entry.is_directory() && entry.path().filename().wstring().rfind(L"glass-capture-", 0) == 0 && entry.last_write_time() >= started - std::chrono::seconds(2) &&
                            std::filesystem::exists(entry.path().parent_path() / (entry.path().filename().wstring() + L".zip")))
                            folder = entry.path();
                }
                require(!folder.empty(), "capture not written");
                std::ifstream summary_file(folder / L"summary.txt");
                const std::string summary((std::istreambuf_iterator<char>(summary_file)), std::istreambuf_iterator<char>());
                const bool fit_saved = summary.find("fit-input: ") != std::string::npos && summary.find("fit-input: 1280x720") != std::string::npos &&
                    std::filesystem::exists(folder / L"frame0-fit-input.png");
                const bool map_saved = summary.find("screen slot") != std::string::npos;
                const bool draw_saved = summary.find("draw-input: 1280x720") != std::string::npos && std::filesystem::exists(folder / L"frame0-draw-input.png") && std::filesystem::exists(folder / L"frame3-draw-input.png");
                const int probe = pixel_probe(0);
                std::printf("capture %s: fit_input=%s draw_input=%s map_screens=%s pixel_probe hits=%d screen_hits=%d\n", folder.filename().string().c_str(),
                    fit_saved ? "saved" : "MISSING", draw_saved ? "saved" : "MISSING", map_saved ? "yes" : "NO", probe < 0 ? -1 : probe & 0xffff, probe < 0 ? -1 : probe >> 16);
                require(fit_saved && draw_saved && map_saved, "capture incomplete");
                require(probe > 0 && (probe >> 16) >= 1, "pixel probe found no screen draw at the middle pixel");
            }
            set_temporal(0); set_smooth(0);
            return 0;
        }
        if (amber) material[2] = {1.85f, 0.70f, 0.04f, 0};
        // --gated: the still frames before the tape scrolls are the upscaler's (nothing changed); the scrolling frames are
        // drawn; "moved" is left out (the fake upscaler doesn't follow the camera, the real one does); then the tape stands
        // still: drawn for the hold (24 frames), faded out over the next 24, the upscaler's from then.
        // The same for --sun (strong), which is gated too.
        if (gated || (strong_sun && !mild_sun))
            for (auto& f : frames) {
                if (!std::strcmp(f.name, "static_a") || !std::strcmp(f.name, "static_b")) f.check = Frame::untouched;
                if (!std::strcmp(f.name, "moved")) f.check = Frame::info;
            }
        if (gated) {
            static std::vector<std::string> still_names;
            for (int k = 1; k <= 56; ++k) still_names.push_back("still_" + std::to_string(k));
            for (int k = 1; k <= 56; ++k)
                frames.push_back({still_names[k - 1].c_str(), 0, true, true, (k % 2 ? 0.2f : -0.3f), (k % 3 ? -0.25f : 0.35f), 40, 0.06f, 0.6f, true,
                    Frame::perfect, k <= 20 ? Frame::quality : k >= 52 ? Frame::untouched : Frame::info});
        }
        const auto hold_passes = reinterpret_cast<void (*)(int)>(GetProcAddress(addon, "GlassFixHoldPasses"));
        require(hold_passes != nullptr, "exports missing");
        // --fg-calls: DLSS Frame Generation as Streamline runs it: two calls per frame (3x) with the upscaler's parameter object
        // as it is left, another handle and a command list of their own, when the frame is shown (in every third frame again with
        // the next one's screens already recorded). The fix must leave the output alone there (it holds the upscaler's picture again), and draw
        // every frame as without them. Handles made before the fix could see it: --fg-unknown. From "flipped" on the upscaler has
        // Frame Generation's old handle (made anew at the same address).
        const auto create_feature = reinterpret_cast<NgxCreate>(GetProcAddress(GetModuleHandleW(L"_nvngx.dll"), "NVSDK_NGX_D3D12_CreateFeature"));
        require(create_feature != nullptr, "fake _nvngx.dll has no CreateFeature");
        require(!fg_calls || (!vr && !fsr && !painted && !ngx_proxy && !fg_repeat), "--fg-calls is flat DLSS on the display shader");
        require(scene_scale == 1 || (!motion && !painted && !occluder_test && !zoom_out), "--bright is the main test, flat or VR, DLSS or FSR");
        static char unknown_handle_memory[3];
        const auto unknown_handle = [](int i) { return reinterpret_cast<NVSDK_NGX_Handle*>(&unknown_handle_memory[i]); };
        NVSDK_NGX_Handle *upscaler_handle = nullptr, *generation_handle = nullptr;
        ComPtr<ID3D12CommandAllocator> fg_allocator; ComPtr<ID3D12GraphicsCommandList> fg_list;
        uint64_t fg_made = 0, fg_drawn = 0;
        if (fg_calls) {
            if (fg_unknown) { upscaler_handle = unknown_handle(0); generation_handle = unknown_handle(1); }
            else {
                require(create_feature(list.Get(), NVSDK_NGX_Feature_SuperSampling, &ngx, &upscaler_handle) == NVSDK_NGX_Result_Success, "CreateFeature failed");
                require(create_feature(list.Get(), NVSDK_NGX_Feature_FrameGeneration, &ngx, &generation_handle) == NVSDK_NGX_Result_Success, "CreateFeature failed");
            }
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&fg_allocator)));
            check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, fg_allocator.Get(), nullptr, IID_PPV_ARGS(&fg_list)));
        }
        auto fg_rb = readback(device.Get(), output.Get());
        const auto generate_frames = [&] {
            transition(fg_list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION to{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{prefill_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.PlacedFootprint = out_rb.footprint;
            fg_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            transition(fg_list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            for (int k = 0; k < 2; ++k) require(evaluate(fg_list.Get(), generation_handle, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate (frame generation) failed");
            transition(fg_list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy(fg_list.Get(), output.Get(), fg_rb);
            transition(fg_list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            check(fg_list->Close()); ID3D12CommandList* lists[]{fg_list.Get()}; queue->ExecuteCommandLists(1, lists);
            check(queue->Signal(fence.Get(), ++fence_value));
            const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            check(fence->SetEventOnCompletion(fence_value, e)); require(WaitForSingleObject(e, 10000) == WAIT_OBJECT_0, "GPU timeout"); CloseHandle(e);
            check(fg_allocator->Reset()); check(fg_list->Reset(fg_allocator.Get(), nullptr));
            void* mapped = nullptr; check(fg_rb.buffer->Map(0, nullptr, &mapped));
            uint64_t drawn = 0;
            for (UINT y = 0; y < output_h; ++y)
                for (UINT x = 0; x < output_w; ++x)
                    drawn += *reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(mapped) + fg_rb.footprint.Offset + size_t(y) * fg_rb.footprint.Footprint.RowPitch + x * 4) != prefill[size_t(y) * output_w + x];
            fg_rb.buffer->Unmap(0, nullptr);
            fg_made += 2; fg_drawn += drawn > 0;
        };
        // --sizes: the render size changes 16 times, 700 presents apart (DLSS modes tried one after another): first eight sizes
        // whose screens get their upscaler call, then eight whose call never comes (the size changed in between, or no
        // upscaler ran). The fix must have room for each, and for the first size again in the frames after.
        const auto change_sizes = [&] {
            const auto presents = reinterpret_cast<void (*)(unsigned)>(GetProcAddress(addon, "GlassFixPresents"));
            require(presents != nullptr, "exports missing");
            require(!vr && !fsr && !painted, "--sizes is flat DLSS on the display shader");
            presents(700); // the first size unused meanwhile
            ComPtr<ID3D12DescriptorHeap> size_rtvs, size_dsvs;
            D3D12_DESCRIPTOR_HEAP_DESC srh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0}, sdh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            check(device->CreateDescriptorHeap(&srh, IID_PPV_ARGS(&size_rtvs))); check(device->CreateDescriptorHeap(&sdh, IID_PPV_ARGS(&size_dsvs)));
            for (UINT k = 0; k < 16; ++k) {
                const UINT w = 656 + 64 * k, h = 368 + 36 * k;
                auto target = texture(device.Get(), w, h, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &black);
                auto target_depth = texture(device.Get(), w, h, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear);
                auto r = size_rtvs->GetCPUDescriptorHandleForHeapStart(); r.ptr += k * rinc;
                auto d = size_dsvs->GetCPUDescriptorHandleForHeapStart(); d.ptr += k * dinc;
                device->CreateRenderTargetView(target.Get(), nullptr, r);
                const D3D12_DEPTH_STENCIL_VIEW_DESC depth_view{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
                device->CreateDepthStencilView(target_depth.Get(), &depth_view, d);
                list->ClearRenderTargetView(r, black.Color, 0, nullptr);
                list->ClearDepthStencilView(d, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
                bind(game_pso.Get(), 0);
                const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1}; const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
                list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
                list->OMSetRenderTargets(1, &r, FALSE, &d);
                list->DrawIndexedInstanced(6, 1, 0, 1, 0);
                if (k < 8) {
                    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    Params at = ngx; at.w = w; at.h = h; at.colour = target.Get(); at.depth = nullptr; at.jitter_x = at.jitter_y = 0;
                    require(evaluate(list.Get(), nullptr, &at, nullptr) == NVSDK_NGX_Result_Success, "evaluate failed");
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET);
                }
                submit();
                presents(700);
            }
        };
        for (const auto& f : frames) {
            if (sizes && !std::strcmp(f.name, "static_b")) change_sizes();
            if (fg_calls && &f != &frames[0]) generate_frames(); // the frame before is shown, the next one not begun
            if (late) hold_passes(&f < &frames[2]);
            set_jitter(f.jitter_positive);
            if (!std::strcmp(f.name, "warmup2")) Sleep(1500); // let the background PSO compile finish
            if (gauge_source) painting_readbacks(); // the copies of the frames before (the GPU is done with them: no presents here)
            if (recreate && !std::strcmp(f.name, "recreated")) recreate_painting();
            set_material(f);
            static UINT current_scroll = 0;
            if (f.scroll != current_scroll) { upload_display(f.scroll); current_scroll = f.scroll; }
            const int variant = f.camera == 1 ? 1 : (f.glare ? 2 : 0);
            std::array<std::vector<std::array<float, 4>>, 2> refs;
            for (UINT eye = 0; eye < views; ++eye) {
                refs[eye] = render_reference(variant, eye);
                if (scene_scale != 1) for (auto& v : refs[eye]) for (int c = 0; c < 3; ++c) v[c] /= scene_scale; // --bright: compared at the usual scale
            }
            // --occluder: where it is in each eye (render pixels): 60 wide over the middle half of the screen's height, a
            // quarter of the way across the screen in one eye and half way in the other. The ideal picture shows it, not the
            // screen (and the fake DLSS output there is magenta, like everything that isn't screen).
            const float occluder_colour[4]{0.2f, 0.12f, 0.05f, 1};
            std::array<D3D12_RECT, 2> occluders{};
            if (occluder_test && f.draw)
                for (UINT eye = 0; eye < views; ++eye) {
                    UINT x0 = output_w, y0 = output_h, x1 = 0, y1 = 0; // the screen (the reference's alpha is half its coverage)
                    for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x)
                        if (refs[eye][size_t(y) * output_w + x][3] > 0.25f) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
                    const float scale = float(output_w) / render_w;
                    const LONG left = LONG((x0 + (x1 - x0) * (eye ? 0.5f : 0.25f)) / scale);
                    occluders[eye] = {left, LONG((y0 + (y1 - y0) / 4) / scale), left + 60, LONG((y1 - (y1 - y0) / 4) / scale)};
                    for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x) {
                        const float rx = (x + 0.5f) / scale, ry = (y + 0.5f) / scale;
                        if (rx >= occluders[eye].left && rx < occluders[eye].right && ry >= occluders[eye].top && ry < occluders[eye].bottom)
                            refs[eye][size_t(y) * output_w + x] = {occluder_colour[0], occluder_colour[1], occluder_colour[2], 0};
                    }
                }
            if (gauge_source) paint(true, &f == &frames[0]); // the HTML renderer draws the painting from the gauge (first: in colour)
            list->ClearRenderTargetView(rtv(0), black.Color, 0, nullptr);
            list->ClearDepthStencilView(dsv(0), D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
            if (f.draw) {
                bind(game_pso.Get(), variant);
                // Jitter: geometry displaced by +J render pixels (y down). VR: one instance per eye.
                const D3D12_VIEWPORT vp{f.jx, f.jy, float(render_w), float(render_h), 0, 1}; const D3D12_RECT sc{0, 0, LONG(render_w), LONG(render_h)};
                list->RSSetViewports(1, &vp); list->RSSetScissorRects(1, &sc);
                auto r0 = rtv(0), d0 = dsv(0);
                if (rov) { // a decal: no render target, the scene written through its UAV
                    transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    list->OMSetRenderTargets(0, nullptr, FALSE, &d0);
                } else list->OMSetRenderTargets(1, &r0, FALSE, &d0);
                list->DrawIndexedInstanced(6, views, 0, 1, 0);
                if (rov) transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
            if (occluder_test && f.draw)
                for (UINT eye = 0; eye < views; ++eye) { // after the screen, in front of it
                    list->ClearDepthStencilView(vr ? dsv(2 + eye) : dsv(0), D3D12_CLEAR_FLAG_DEPTH, 0, 0, 1, &occluders[eye]);
                    list->ClearRenderTargetView(vr ? rtv(3 + eye) : rtv(0), occluder_colour, 1, &occluders[eye]);
                }
            if (gauge_source) paint(false); // and empties it again before the upscaler runs
            if (fg_calls && &f != &frames[0]) {
                if ((&f - &frames[0]) % 3 == 2) generate_frames(); // again, with the next one's screens recorded already
                if (!std::strcmp(f.name, "flipped")) {
                    upscaler_handle = generation_handle; generation_handle = nullptr;
                    if (fg_unknown) generation_handle = unknown_handle(2);
                    else {
                        require(create_feature(list.Get(), NVSDK_NGX_Feature_SuperSampling, &ngx, &upscaler_handle) == NVSDK_NGX_Result_Success, "CreateFeature failed");
                        require(create_feature(list.Get(), NVSDK_NGX_Feature_FrameGeneration, &ngx, &generation_handle) == NVSDK_NGX_Result_Success, "CreateFeature failed");
                    }
                }
            }
            transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, vr ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (occluder_test) {
                // The upscaler's depth input (see --occluder). VR: the first call (the second eye's: the calls go out of layer
                // order, below) gets both eyes' depth with its eye first, the second call the first eye's alone.
                transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, vr ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (vr) {
                    const auto copy_layer = [&](ID3D12Resource* to_texture, UINT to_layer, UINT from_layer) {
                        D3D12_TEXTURE_COPY_LOCATION to{to_texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                        to.SubresourceIndex = to_layer; from.SubresourceIndex = from_layer;
                        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                    };
                    copy_layer(call_depth.Get(), 0, 1); copy_layer(call_depth.Get(), 1, 0); copy_layer(eye_depth.Get(), 0, 0);
                    transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    transition(list.Get(), call_depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    transition(list.Get(), eye_depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
            submit();
          for (UINT call = 0; call < views; ++call) {
            const UINT eye = views - 1 - call; // out of layer order
            const auto& ref = refs[eye];
            auto& previous_ref = previous_refs[eye];
            // Fake DLSS output: the current unjittered image (perfect), the previous frame's (ghost) or magenta.
            const auto& source = f.prefill == Frame::perfect ? ref : previous_ref.empty() ? ref : previous_ref;
            for (size_t i = 0; i < prefill.size(); ++i)
                prefill[i] = f.prefill == Frame::magenta || source[i][3] <= 0 ? encode_r11g11b10({scene_scale, 0, scene_scale})
                    : encode_r11g11b10({source[i][0] * scene_scale, source[i][1] * scene_scale, source[i][2] * scene_scale});
            {
                void* data = nullptr; check(prefill_upload->Map(0, nullptr, &data));
                for (UINT y = 0; y < output_h; ++y)
                    std::memcpy(static_cast<uint8_t*>(data) + out_rb.footprint.Offset + size_t(y) * out_rb.footprint.Footprint.RowPitch, &prefill[size_t(y) * output_w], size_t(output_w) * 4);
                prefill_upload->Unmap(0, nullptr);
            }
            if (vr) {
                // This eye's layer becomes the upscaler's colour input.
                D3D12_TEXTURE_COPY_LOCATION to{eye_colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{scene.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                from.SubresourceIndex = eye;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                transition(list.Get(), eye_colour.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            {
                D3D12_TEXTURE_COPY_LOCATION to{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{prefill_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                from.PlacedFootprint = out_rb.footprint;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
            transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (occluder_test) ngx.depth = !vr ? depth.Get() : call == 0 ? call_depth.Get() : eye_depth.Get();
            ngx.jitter_x = f.jx; ngx.jitter_y = f.jy;
            if (fsr) {
                transition(list.Get(), colour, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                ffxDispatchDescUpscale desc{};
                desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                desc.commandList = list.Get();
                desc.color = {colour, {}, FFX_API_RESOURCE_STATE_PIXEL_READ};
                desc.output = {output.Get(), {}, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS};
                desc.jitterOffset = {f.jx, f.jy};
                desc.renderSize = {render_w, render_h};
                desc.upscaleSize = {output_w, output_h};
                desc.preExposure = 1;
                require(ffx_dispatch(nullptr, &desc.header) == FFX_API_RETURN_OK, "ffxDispatch failed");
                transition(list.Get(), colour, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            } else if (proxy_evaluate) {
                proxy_fsr.jitterOffset = {f.jx, f.jy};
                require(proxy_evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate (OptiScaler) failed");
            } else {
                if (extra_pass) {
                    Params extra = ngx; extra.output = extra_output.Get();
                    require(evaluate(list.Get(), nullptr, &extra, nullptr) == NVSDK_NGX_Result_Success, "evaluate (extra pass) failed");
                }
                require(evaluate(list.Get(), upscaler_handle, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate failed");
                // --fg-repeat: two more upscaler runs for the same frame into the same output (not DLSS Frame Generation, whose
                // calls look like that and aren't: see --fg-calls), each replacing the picture (the fix must end up on the last one).
                for (int again = 0; fg_repeat && again < 2; ++again) {
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION to{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{prefill_upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    from.PlacedFootprint = out_rb.footprint;
                    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    require(evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate (repeat) failed");
                }
            }
            transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            copy(list.Get(), output.Get(), out_rb);
            if (vr) {
                D3D12_TEXTURE_COPY_LOCATION to{final_views.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                to.SubresourceIndex = eye;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
            transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (vr) transition(list.Get(), eye_colour.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            if (call + 1 == views) transition(list.Get(), scene.Get(), vr ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (warp && &f != &frames[0]) { // the software GPU takes very long over the composite pass: whether the screens are found and drawn is enough, before it runs
                std::string text; // with the add-on and the standalone both there, the second one's log has the process ID in its name
                for (const auto& name : {std::string("glass-cockpit-dlss-fix.log"), "glass-cockpit-dlss-fix-" + std::to_string(GetCurrentProcessId()) + ".log"}) {
                    std::ifstream log_file(here / name, std::ios::binary);
                    text.append(std::istreambuf_iterator<char>(log_file), {});
                }
                const bool tracked = text.find("milestone screen texture found through descriptor tracking") != std::string::npos;
                const bool found = text.find("descriptor_size=64") != std::string::npos && text.find("milestone first cockpit screen recorded") != std::string::npos &&
                    text.find("milestone first overlay frame drawn") != std::string::npos && (!track || tracked);
                std::printf("64-byte descriptors: screens %s\n%s\n", found ? "found and drawn" : "NOT found", found ? "ALL PASSED" : "FAILED");
                std::fflush(stdout);
                TerminateProcess(GetCurrentProcess(), found ? 0 : 1);
            }
            submit();

            // Compare with the current reference; "ghost" = what the fake DLSS output alone would show.
            void* mapped = nullptr; check(out_rb.buffer->Map(0, nullptr, &mapped));
            uint64_t covered = 0, replaced = 0, stray = 0, interior = 0, occluder_n = 0, occluder_changed = 0;
            double error = 0, ghost = 0, max_error = 0, flicker = 0, dlss_flicker = 0;
            uint64_t flicker_n = 0, inner_replaced = 0;
            auto& previous_out = previous_outs[eye];
            auto& previous_prefill = previous_prefills[eye];
            const bool sun_flicker = f.sun > 0 && previous_out.size() == size_t(output_w) * output_h && !previous_ref.empty();
            std::vector<std::array<float, 3>> outs(size_t(output_w) * output_h), prefills(size_t(output_w) * output_h);
            std::vector<BYTE> png(size_t(output_w) * output_h * 4);
            char dump_text[8] = "";
            const bool dump_sun = GetEnvironmentVariableA("GLASS_FIXTURE_DUMP", dump_text, sizeof(dump_text)) > 0;
            std::vector<BYTE> png_ref(dump_sun ? png.size() : 0), png_err(dump_sun ? png.size() : 0);
            for (UINT y = 0; y < output_h; ++y) for (UINT x = 0; x < output_w; ++x) {
                const size_t i = size_t(y) * output_w + x;
                const uint32_t bits = *reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(mapped) + out_rb.footprint.Offset + size_t(y) * out_rb.footprint.Footprint.RowPitch + x * 4);
                auto c = r11g11b10(bits), before = r11g11b10(prefill[i]);
                for (int k = 0; k < 3; ++k) { c[k] /= scene_scale; before[k] /= scene_scale; }
                const bool changed = bits != prefill[i];
                const bool in_ref = ref[i][3] > 0;
                bool inner = in_ref;
                for (int dy = -3; dy <= 3 && inner; ++dy) for (int dx = -3; dx <= 3 && inner; ++dx) {
                    const int xx = int(x) + dx, yy = int(y) + dy;
                    inner = xx >= 0 && yy >= 0 && xx < int(output_w) && yy < int(output_h) && ref[size_t(yy) * output_w + xx][3] > 0;
                }
                covered += in_ref; replaced += changed;
                if (changed && !in_ref) ++stray;
                if (occluder_test && f.draw) { // inside the occluder, 2 render pixels in from its edge (the jitter moves the fix's view of it)
                    const auto& o = occluders[eye];
                    const float rx = (x + 0.5f) * render_w / output_w, ry = (y + 0.5f) * render_h / output_h;
                    if (rx >= o.left + 2 && rx < o.right - 2 && ry >= o.top + 2 && ry < o.bottom - 2) { ++occluder_n; occluder_changed += changed; }
                }
                if (inner && f.draw) {
                    ++interior;
                    double e = 0, g = 0;
                    for (int k = 0; k < 3; ++k) { e += std::abs(double(c[k]) - ref[i][k]); g += std::abs(double(before[k]) - ref[i][k]); }
                    error += e / 3; ghost += g / 3; max_error = std::max(max_error, e / 3);
                    inner_replaced += changed;
                    if (sun_flicker) { // beyond what the ideal picture changes (the sun wobbles)
                        double k = 0, kd = 0;
                        for (int ch = 0; ch < 3; ++ch) {
                            k += std::max(0.0, std::abs(double(c[ch]) - previous_out[i][ch]) - std::abs(double(ref[i][ch]) - previous_ref[i][ch]));
                            kd += std::max(0.0, std::abs(double(before[ch]) - previous_prefill[i][ch]) - std::abs(double(ref[i][ch]) - previous_ref[i][ch]));
                        }
                        flicker += k / 3; dlss_flicker += kd / 3; ++flicker_n;
                    }
                }
                outs[i] = {c[0], c[1], c[2]}; prefills[i] = {before[0], before[1], before[2]};
                auto p = png.data() + i * 4;
                for (int k = 0; k < 3; ++k) p[k] = BYTE(std::clamp(c[k], 0.0f, 1.0f) * 255);
                p[3] = 255;
                if (dump_sun && f.sun > 0) { // GLASS_FIXTURE_DUMP: the ideal picture and the error x30 (signed: grey 128 = none)
                    auto r = png_ref.data() + i * 4, e = png_err.data() + i * 4;
                    for (int k = 0; k < 3; ++k) { r[k] = BYTE(std::clamp(ref[i][k], 0.0f, 1.0f) * 255); e[k] = BYTE(std::clamp(128 + 30 * 255 * (c[k] - ref[i][k]), 0.0f, 255.0f)); }
                    r[3] = e[3] = 255;
                }
            }
            out_rb.buffer->Unmap(0, nullptr);
            const std::string name = vr ? std::string(f.name) + "/eye" + std::to_string(eye) : f.name;
            save_png(here / ("overlay-" + (vr ? std::string(f.name) + "-eye" + std::to_string(eye) : name) + ".png"), output_w, output_h, output_w * 4, png.data());
            if (dump_sun && f.sun > 0 && !vr) {
                save_png(here / ("ref-" + name + ".png"), output_w, output_h, output_w * 4, png_ref.data());
                save_png(here / ("err-" + name + ".png"), output_w, output_h, output_w * 4, png_err.data());
            }
            const double mean = interior ? error / interior : 0, ghost_mean = interior ? ghost / interior : 0;
            bool pass = true;
            if (f.check == Frame::quality) pass = interior > 10000 && mean < 0.02 && stray < covered / 50;
            if (zoom_out && f.check == Frame::quality) pass = interior > 5000 && inner_replaced * 50 > interior * 49 && mean < 0.05 && stray < covered / 20;
            // --occluder: the fix must have left it alone (all but a few pixels at most).
            if (f.check == Frame::quality && occluder_test) pass = pass && occluder_n > 1000 && occluder_changed * 50 <= occluder_n;
            char occluder_text[48] = "";
            if (occluder_test && f.draw) std::snprintf(occluder_text, sizeof(occluder_text), " occluder_changed=%.3f", double(occluder_changed) / std::max<uint64_t>(occluder_n, 1));
            if (f.check == Frame::untouched) pass = replaced == 0;
            // --gated: in the hold after the tape stopped, the fix must still draw it (the upscaler may not have caught up).
            if (gated && f.check == Frame::quality && !std::strncmp(f.name, "still_", 6)) pass = pass && replaced > 10000;
            // --sun: a frame the fix draws must be about as good as the upscaler's (ideal) picture, and not flicker.
            // The upscaler's own error and flicker there come from its output format (11 and 10 bit floats), large on a
            // readout this bright.
            const double drawn_share = interior ? double(inner_replaced) / interior : 0, flicker_mean = flicker_n ? flicker / flicker_n : 0,
                dlss_flicker_mean = flicker_n ? dlss_flicker / flicker_n : 0;
            if (f.sun > 0 && f.check == Frame::quality)
                pass = interior > 10000 && stray < covered / 50 && (mild_sun
                    ? mean <= std::max(0.02, 2 * ghost_mean) && flicker_mean <= 2.5 * dlss_flicker_mean + 0.0005
                    : replaced > 10000 && mean <= 0.3 * ghost_mean); // strong: far better than the upscaler's trail
            char sun_text[80] = "";
            if (f.sun > 0) std::snprintf(sun_text, sizeof(sun_text), " drawn=%.2f flicker=%.4f (dlss_alone=%.4f)", drawn_share, flicker_mean, dlss_flicker_mean);
            previous_out = std::move(outs); previous_prefill = std::move(prefills);
            std::printf("%-12s covered=%llu replaced=%llu stray=%llu error=%.4f (dlss_alone=%.4f) max=%.3f%s%s %s\n", name.c_str(), covered, replaced, stray,
                mean, ghost_mean, max_error, occluder_text, sun_text, f.check == Frame::info ? "(info)" : pass ? "PASS" : "FAIL");
            all_passed &= pass;
            previous_ref = ref;
          }
            if (occluder_test) {
                if (vr) {
                    transition(list.Get(), call_depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                    transition(list.Get(), eye_depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                } else transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                submit();
            }
        }
        if (hotpatch) {
            std::printf("redirected DLSS: the other mod's handler ran %u times\n", mfg_handler_calls);
            all_passed = all_passed && mfg_handler_calls > 0;
        }
        if (fg_calls) {
            int told = 0, kept = 0, upscales = 0;
            for (const auto& name : {std::string("glass-cockpit-dlss-fix.log"), "glass-cockpit-dlss-fix-" + std::to_string(GetCurrentProcessId()) + ".log"}) {
                std::ifstream log(here / name);
                for (std::string l; std::getline(log, l);) {
                    told += l.find(fg_unknown ? "Frame Generation calls told from the upscaler's by their parameters" : "Frame Generation calls told from the upscaler's by what their handle was created as") != std::string::npos;
                    kept += l.find("repeated calls: the output after the fix kept for them") != std::string::npos;
                    upscales += l.find("repeated DLSS call for the same frame") != std::string::npos;
                }
            }
            std::printf("frame generation: %llu calls, the fix drew on %llu pairs of them, recognised %d, output copies kept %d, taken for repeats %d\n",
                fg_made, fg_drawn, told, kept, upscales);
            all_passed = all_passed && !fg_drawn && told >= 1 && !kept && !upscales; // both copies say so when both are installed
        }
        if (sizes) { // the log's lines: every size got its map (the first one twice, before and after), none was refused
            int created = 0, retired = 0, waiting = 0, refused = 0;
            for (const auto& name : {std::string("glass-cockpit-dlss-fix.log"), "glass-cockpit-dlss-fix-" + std::to_string(GetCurrentProcessId()) + ".log"}) {
                std::ifstream log(here / name);
                for (std::string l; std::getline(log, l);) {
                    created += l.find("map_created ") != std::string::npos;
                    const bool is_retired = l.find("map_retired ") != std::string::npos;
                    retired += is_retired;
                    waiting += is_retired && l.find(", 1 views still waiting") != std::string::npos;
                    refused += l.find("map_allocation") != std::string::npos;
                }
            }
            std::printf("render size changes: %d maps made (18 expected), %d retired (12 expected), %d of them with views still waiting, %s\n",
                created, retired, waiting, refused ? "sizes REFUSED" : "none refused");
            all_passed = all_passed && created == 18 && retired == 12 && waiting >= 3 && !refused;
        }
        // --performance: the performance test with short phases, over upscaler calls with a new jitter each (real frames),
        // every third one repeated (frame generation).
        if (performance) {
            require(!vr && !fsr, "--performance is flat DLSS only");
            const auto test = reinterpret_cast<const char* (*)(int, int)>(GetProcAddress(addon, "GlassFixPerformanceTest"));
            require(test != nullptr, "exports missing");
            transition(list.Get(), scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            submit();
            test(200, 500);
            std::string text;
            const ULONGLONG from = GetTickCount64();
            for (int k = 0; GetTickCount64() - from < 30000; ++k) {
                ngx.jitter_x = 0.013f * float(k % 17) - 0.1f; ngx.jitter_y = 0.011f * float(k % 13) - 0.07f;
                require(evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate failed");
                if (k % 3 == 0) require(evaluate(list.Get(), nullptr, &ngx, nullptr) == NVSDK_NGX_Result_Success, "evaluate (repeat) failed");
                submit();
                Sleep(4);
                text = test(0, 0);
                if (text.starts_with("Performance test done") || text.starts_with("Performance test stopped")) break;
            }
            // Its lines in the log: six measured parts with about 4 upscaler calls per 3 frames, and the result.
            // (The add-on's has a number in its name when the standalone, installed too, holds the usual one.)
            int parts = 0, results = 0, plausible = 0;
            for (const auto& name : {std::string("glass-cockpit-dlss-fix.log"), "glass-cockpit-dlss-fix-" + std::to_string(GetCurrentProcessId()) + ".log"}) {
                std::ifstream log(here / name);
                for (std::string l; std::getline(log, l);) {
                    parts += l.find("performance test ") != std::string::npos && l.find("/6 fix=") != std::string::npos;
                    results += l.find("performance test result:") != std::string::npos;
                    double calls = 0;
                    if (const auto at = l.find("upscaler_calls_per_frame="); at != std::string::npos && sscanf_s(l.c_str() + at, "upscaler_calls_per_frame=%lf", &calls) == 1)
                        plausible += calls > 1.25 && calls < 1.42;
                }
            }
            std::printf("performance test: \"%s\", in the log %d parts (%d with the right calls per frame) and %d results\n", text.c_str(), parts, plausible, results);
            all_passed = all_passed && text.starts_with("Performance test done") && parts == 6 && plausible == 6 && results == 1;
        }
        std::printf(all_passed ? "ALL PASSED\n" : "FAILED\n");
        return all_passed ? 0 : 1;
    } catch (const std::exception& e) {
        std::printf("error: %s\n", e.what());
        return 2;
    }
}
