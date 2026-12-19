#include "Desktop.h"
#include "CapturePolicy.h"
#include "DesktopSync.h"
#include <d3d10.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include "GraphicsCapture.h"
#include "WgcTrayBridge.h"

namespace tv {
Desktop::~Desktop() = default;
std::string formatHr(HRESULT result, const char* operation) {
    char message[200];
    std::snprintf(message, sizeof(message), "%s (HRESULT 0x%08lx)", operation, static_cast<unsigned long>(result));
    return message;
}

namespace {
struct DisplayOwner {
    std::wstring deviceName;
    LUID adapterLuid{};
};

bool sameLuid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

std::vector<DisplayOwner> queryDisplayOwners() {
    UINT32 pathCount = 0, modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_GEN_FAILURE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0) return {};
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                                    &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) break;
        if (status != ERROR_INSUFFICIENT_BUFFER) return {};
    }
    if (status != ERROR_SUCCESS) return {};

    std::vector<DisplayOwner> owners;
    owners.reserve(pathCount);
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
        sourceName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS || !sourceName.viewGdiDeviceName[0])
            continue;
        bool seen = false;
        for (const auto& existing : owners) {
            if (_wcsicmp(existing.deviceName.c_str(), sourceName.viewGdiDeviceName) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            owners.push_back({sourceName.viewGdiDeviceName, paths[i].sourceInfo.adapterId});
        }
    }
    return owners;
}

bool findHardwareAdapterByLuid(IDXGIFactory1* factory, LUID luid, ComPtr<IDXGIAdapter1>& out,
                               DXGI_ADAPTER_DESC1& descOut) {
    ComPtr<IDXGIFactory4> factory4;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory4)))) {
        ComPtr<IDXGIAdapter1> candidate;
        if (SUCCEEDED(factory4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&candidate))) && candidate) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(candidate->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                out = std::move(candidate);
                descOut = desc;
                return true;
            }
        }
        return false;
    }
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, &candidate) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
            sameLuid(desc.AdapterLuid, luid) &&
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            out = std::move(candidate);
            descOut = desc;
            return true;
        }
    }
    return false;
}

bool findOutputOnAdapter(IDXGIAdapter1* adapter, const wchar_t* deviceName, ComPtr<IDXGIOutput1>& out) {
    for (UINT o = 0;; ++o) {
        ComPtr<IDXGIOutput> output;
        if (adapter->EnumOutputs(o, &output) != S_OK) break;
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop &&
            _wcsicmp(desc.DeviceName, deviceName) == 0) {
            return SUCCEEDED(output.As(&out)) && out;
        }
    }
    return false;
}

bool outputMatchesAdapterLuid(IDXGIOutput1* output, LUID expected) {
    if (!output) return false;
    ComPtr<IDXGIAdapter1> parent;
    if (FAILED(output->GetParent(IID_PPV_ARGS(&parent))) || !parent) return false;
    DXGI_ADAPTER_DESC1 desc{};
    return SUCCEEDED(parent->GetDesc1(&desc)) && sameLuid(desc.AdapterLuid, expected);
}

bool findOutputOnAnyHardwareAdapter(IDXGIFactory1* factory, const wchar_t* deviceName, LUID skipLuid,
                                    ComPtr<IDXGIAdapter1>& adapterOut, ComPtr<IDXGIOutput1>& outputOut) {
    if (!factory || !deviceName || !deviceName[0]) return false;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, &candidate) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc)) ||
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
            sameLuid(desc.AdapterLuid, skipLuid)) {
            continue;
        }
        ComPtr<IDXGIOutput1> output;
        if (findOutputOnAdapter(candidate.Get(), deviceName, output) && output) {
            adapterOut = std::move(candidate);
            outputOut = std::move(output);
            return true;
        }
    }
    return false;
}

bool isOutputHdr(IUnknown* output) {
    if (!output) return false;
    ComPtr<IDXGIOutput6> output6;
    if (FAILED(output->QueryInterface(IID_PPV_ARGS(&output6))) || !output6) return false;
    DXGI_OUTPUT_DESC1 desc1{};
    return SUCCEEDED(output6->GetDesc1(&desc1)) &&
           desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

float querySdrWhiteScale(const std::wstring& gdiDeviceName) {
    if (gdiDeviceName.empty()) return 1.0f;
    UINT32 pathCount = 0, modeCount = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_GEN_FAILURE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0) return 1.0f;
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                                    &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) break;
        if (status != ERROR_INSUFFICIENT_BUFFER) return 1.0f;
    }
    if (status != ERROR_SUCCESS) return 1.0f;

    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
        sourceName.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS ||
            _wcsicmp(sourceName.viewGdiDeviceName, gdiDeviceName.c_str()) != 0) {
            continue;
        }
        DISPLAYCONFIG_SDR_WHITE_LEVEL sdrWhite{};
        sdrWhite.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        sdrWhite.header.size = sizeof(sdrWhite);
        sdrWhite.header.adapterId = paths[i].targetInfo.adapterId;
        sdrWhite.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&sdrWhite.header) == ERROR_SUCCESS) {
            return std::max(1.0f, static_cast<float>(sdrWhite.SDRWhiteLevel) / 1000.0f);
        }
        return 1.0f;
    }
    return 1.0f;
}

bool queryLiveOutputHdr(LUID adapterLuid, const std::wstring& deviceName, IDXGIOutput1* fallbackOutput, bool currentHdr) {
    ComPtr<IDXGIFactory1> factory;
    if (!deviceName.empty() && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if (findHardwareAdapterByLuid(factory.Get(), adapterLuid, adapter, desc)) {
            ComPtr<IDXGIOutput1> output;
            if (findOutputOnAdapter(adapter.Get(), deviceName.c_str(), output) && output) {
                return isOutputHdr(output.Get());
            }
        }
        // On hybrid-GPU systems the owning render adapter may not expose any DXGI
        // outputs; search across all adapters for the matching GDI output name.
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND) break;
            if (!candidate) continue;
            ComPtr<IDXGIOutput1> output;
            if (findOutputOnAdapter(candidate.Get(), deviceName.c_str(), output) && output) {
                return isOutputHdr(output.Get());
            }
        }
    }
    if (fallbackOutput) return isOutputHdr(fallbackOutput);
    return currentHdr;
}
} // namespace

std::vector<Display> displays(std::string* err) {
    ComPtr<IDXGIFactory1> factory;
    if (!setHrError(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1", err)) return {};
    ComPtr<IDXGIFactory6> factory6;
    factory.As(&factory6);
    const auto owners = queryDisplayOwners();
    std::vector<Display> result;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory6
            ? factory6->EnumAdapterByGpuPreference(a, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&adapter))
            : factory->EnumAdapters1(a, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (!setHrError(hr, "EnumAdapters1", err)) return {};
        DXGI_ADAPTER_DESC1 gpu{};
        if (!setHrError(adapter->GetDesc1(&gpu), "Adapter description", err)) return {};
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(o, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (!setHrError(hr, "EnumOutputs", err)) return {};
            DXGI_OUTPUT_DESC desc{};
            if (!setHrError(output->GetDesc(&desc), "Output description", err)) return {};
            if (!desc.AttachedToDesktop) continue;
            bool duplicate = false;
            for (auto& existing : result) {
                if (_wcsicmp(existing.name.c_str(), desc.DeviceName) == 0) {
                    if (!existing.output && existing.adapter) {
                        DXGI_ADAPTER_DESC1 existingGpu{};
                        if (SUCCEEDED(existing.adapter->GetDesc1(&existingGpu)) &&
                            sameLuid(existingGpu.AdapterLuid, gpu.AdapterLuid)) {
                            if (SUCCEEDED(output.As(&existing.output)) && existing.output) {
                                existing.hdr = isOutputHdr(existing.output.Get());
                            }
                        }
                    }
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;

            // On MSHybrid / Optimus laptops, DXGI may expose an iGPU-owned output under the
            // dGPU adapter. Resolve the physical owning adapter via QueryDisplayConfig's
            // sourceInfo.adapterId so capture and status bind to the GPU driving the panel.
            ComPtr<IDXGIAdapter1> ownerAdapter = adapter;
            DXGI_ADAPTER_DESC1 ownerGpu = gpu;
            ComPtr<IDXGIOutput1> ownerOutput;
            if (!setHrError(output.As(&ownerOutput), "DXGI output", err)) return {};
            for (const auto& owner : owners) {
                if (_wcsicmp(owner.deviceName.c_str(), desc.DeviceName) != 0) continue;
                if (!sameLuid(owner.adapterLuid, gpu.AdapterLuid)) {
                    ComPtr<IDXGIAdapter1> resolvedAdapter;
                    DXGI_ADAPTER_DESC1 resolvedGpu{};
                    if (findHardwareAdapterByLuid(factory.Get(), owner.adapterLuid, resolvedAdapter, resolvedGpu)) {
                        ownerAdapter = std::move(resolvedAdapter);
                        ownerGpu = resolvedGpu;
                        ownerOutput.Reset();
                        findOutputOnAdapter(ownerAdapter.Get(), desc.DeviceName, ownerOutput);
                    }
                }
                break;
            }

            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(desc.Monitor, &mi);
            Display item{};
            item.adapter = std::move(ownerAdapter);
            item.output = std::move(ownerOutput);
            item.monitor = desc.Monitor;
            item.rotation = desc.Rotation;
            UINT dpiX = 96, dpiY = 96;
            if (SUCCEEDED(GetDpiForMonitor(desc.Monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX)
                item.dpi = dpiX;
            item.name = desc.DeviceName;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
                item.refreshRate = static_cast<int>(mode.dmDisplayFrequency);
            item.id.reserve(item.name.size());
            for (wchar_t ch : item.name) item.id.push_back(static_cast<char>(ch));
            item.id = item.id.substr(item.id.find_last_of('\\') + 1);
            item.bounds = desc.DesktopCoordinates;
            item.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            item.vendor = ownerGpu.VendorId;
            if (ownerGpu.Description[0]) {
                int len = static_cast<int>(wcsnlen(ownerGpu.Description, 128));
                int bytes = WideCharToMultiByte(CP_UTF8, 0, ownerGpu.Description, len, nullptr, 0, nullptr, nullptr);
                if (bytes > 0) {
                    item.gpu.resize(bytes);
                    WideCharToMultiByte(CP_UTF8, 0, ownerGpu.Description, len, item.gpu.data(), bytes, nullptr, nullptr);
                }
            }
            item.hdr = isOutputHdr(item.output ? static_cast<IUnknown*>(item.output.Get())
                                               : static_cast<IUnknown*>(output.Get()));
            result.push_back(std::move(item));
        }
    }
    return result;
}

namespace {
bool switchToInputDesktop() {
    return syncThreadInputDesktop();
}

bool isSecureDesktopActive() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t name[128]{};
    DWORD needed = 0;
    bool got = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed) != FALSE;
    CloseDesktop(input);
    return got && _wcsicmp(name, L"Default") != 0;
}

const char* querySystemCursorShape() {
    struct Entry { HCURSOR handle; const char* css; };
    static const Entry kCursors[] = {
        {LoadCursorW(nullptr, IDC_IBEAM),       "text"},
        {LoadCursorW(nullptr, IDC_HAND),        "pointer"},
        {LoadCursorW(nullptr, IDC_SIZEWE),      "ew-resize"},
        {LoadCursorW(nullptr, IDC_SIZENS),      "ns-resize"},
        {LoadCursorW(nullptr, IDC_SIZENWSE),    "nwse-resize"},
        {LoadCursorW(nullptr, IDC_SIZENESW),    "nesw-resize"},
        {LoadCursorW(nullptr, IDC_SIZEALL),     "move"},
        {LoadCursorW(nullptr, IDC_WAIT),        "wait"},
        {LoadCursorW(nullptr, IDC_APPSTARTING), "progress"},
        {LoadCursorW(nullptr, IDC_CROSS),       "crosshair"},
        {LoadCursorW(nullptr, IDC_NO),          "not-allowed"},
        {LoadCursorW(nullptr, IDC_ARROW),       "default"},
    };
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor)
        return "default";
    for (const auto& e : kCursors) {
        if (ci.hCursor == e.handle) return e.css;
    }
    return "default";
}
struct ColorParams {
    UINT mode;
    float sdrWhiteScale;
    float pad0;
    float pad1;
};
static_assert(sizeof(ColorParams) == 16);

const char kRgbToNv12Hlsl[] = R"(
Texture2D srcTex : register(t0);
SamplerState srcSampler : register(s0);

cbuffer ColorParams : register(b0) {
    uint mode;
    float sdrWhiteScale;
    float pad0;
    float pad1;
};

struct VSOut {
    float4 pos : SV_Position;
};

VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float3 linearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = 12.92 * c;
    float3 hi = 1.055 * pow(max(c, 0.0031308), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 pqToLinearNits(float3 pq) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    float3 np = pow(saturate(pq), 1.0 / m2);
    float3 num = max(np - c1, 0.0);
    float3 den = max(c2 - c3 * np, 1e-6);
    return pow(num / den, 1.0 / m1) * 10000.0;
}

float3 toSrgb(float3 rgb) {
    if (mode == 0u) return rgb;
    float white = max(sdrWhiteScale, 1.0);
    if (mode == 1u) {
        rgb = max(rgb, 0.0) / white;
    } else {
        float3 nits2020 = pqToLinearNits(rgb);
        float3 nits709 = float3(
            dot(nits2020, float3( 1.6604910, -0.5876411, -0.0728499)),
            dot(nits2020, float3(-0.1245505,  1.1328999, -0.0083494)),
            dot(nits2020, float3(-0.0181508, -0.1005789,  1.1187297))
        );
        rgb = max(nits709, 0.0) / (white * 80.0);
    }
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    if (peak > 1.0) {
        rgb /= peak;
    }
    return linearToSrgb(rgb);
}

float psY(VSOut i) : SV_Target {
    float3 rgb = toSrgb(srcTex.Load(int3(int2(i.pos.xy), 0)).rgb);
    return saturate((16.0 + 219.0 * dot(rgb, float3(0.2126, 0.7152, 0.0722))) / 255.0);
}

float2 psUV(VSOut i) : SV_Target {
    uint texW, texH;
    srcTex.GetDimensions(texW, texH);
    float3 rgb;
    if (mode == 0u) {
        // BT.709 4:2:0 left-sited [1,2,1]/4 horizontal + [1,1]/2 vertical chroma prefilter.
        // Two bilinear taps at (2x, 2y+1) and (2x+1, 2y+1) average cols (2x-1, 2x, 2x+1) with
        // weights (0.25, 0.5, 0.25) across rows (2y, 2y+1), attenuating 1px ClearType color fringes.
        float2 inv = 1.0 / float2(texW, texH);
        float2 base = float2(2.0, 2.0) * floor(i.pos.xy);
        float3 rgbL = srcTex.SampleLevel(srcSampler, (base + float2(0.0, 1.0)) * inv, 0).rgb;
        float3 rgbR = srcTex.SampleLevel(srcSampler, (base + float2(1.0, 1.0)) * inv, 0).rgb;
        rgb = 0.5 * (rgbL + rgbR);
    } else {
        // Apply HDR->sRGB per texel before chroma averaging so bright HDR pixels
        // do not bleed linearly into adjacent SDR chroma.
        int2 p = 2 * int2(i.pos.xy);
        int maxX = int(texW) - 1;
        int maxY = int(texH) - 1;
        int x0 = max(p.x - 1, 0);
        int x1 = min(p.x, maxX);
        int x2 = min(p.x + 1, maxX);
        int y0 = min(p.y, maxY);
        int y1 = min(p.y + 1, maxY);
        float3 r0 = 0.25 * toSrgb(srcTex.Load(int3(x0, y0, 0)).rgb)
                  + 0.50 * toSrgb(srcTex.Load(int3(x1, y0, 0)).rgb)
                  + 0.25 * toSrgb(srcTex.Load(int3(x2, y0, 0)).rgb);
        float3 r1 = 0.25 * toSrgb(srcTex.Load(int3(x0, y1, 0)).rgb)
                  + 0.50 * toSrgb(srcTex.Load(int3(x1, y1, 0)).rgb)
                  + 0.25 * toSrgb(srcTex.Load(int3(x2, y1, 0)).rgb);
        rgb = 0.5 * (r0 + r1);
    }
    float cb = (128.0 + 224.0 * dot(rgb, float3(-0.114572, -0.385428, 0.5))) / 255.0;
    float cr = (128.0 + 224.0 * dot(rgb, float3(0.5, -0.454153, -0.045847))) / 255.0;
    return saturate(float2(cb, cr));
}

float4 psTonemap(VSOut i) : SV_Target {
    float3 rgb = toSrgb(srcTex.Load(int3(int2(i.pos.xy), 0)).rgb);
    return float4(rgb, 1.0);
}
)";

DXGI_FORMAT resolveSrvFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return format;
    }
}

UINT resolveColorMode(DXGI_FORMAT viewFormat, bool hdr) {
    if (viewFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) return 1u;
    if (viewFormat == DXGI_FORMAT_R10G10B10A2_UNORM && hdr) return 2u;
    return 0u;
}

bool compileHlsl(const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(kRgbToNv12Hlsl, sizeof(kRgbToNv12Hlsl) - 1, nullptr, nullptr, nullptr,
        entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    return SUCCEEDED(hr) && blob;
}
} // namespace

std::unique_ptr<Desktop> Desktop::create(const Display& display, std::string* err) {
    std::unique_ptr<Desktop> d(new Desktop());
    if (!d->init(display, err)) return nullptr;
    return d;
}

bool Desktop::init(const Display& display, std::string* err) {
    bounds_ = display.bounds;
    displayName_ = display.name;
    monitorCapture_ = !display.window;
    ComPtr<IDXGIAdapter1> captureAdapter = display.adapter;
    DXGI_ADAPTER_DESC1 adapter{};
    if (!captureAdapter) {
        return setHrError(E_INVALIDARG, "Get capture adapter LUID", err);
    }
    if (!setHrError(captureAdapter->GetDesc1(&adapter), "Get capture adapter LUID", err)) return false;
    adapterLuid_ = adapter.AdapterLuid;
    outputDevice_ = display.output;
    if (outputDevice_ && !outputMatchesAdapterLuid(outputDevice_.Get(), adapterLuid_)) {
        outputDevice_.Reset();
    }
    const bool secureAtInit = monitorCapture_ && isSecureDesktopActive();
    if (secureAtInit && !outputDevice_ && !displayName_.empty()) {
        ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
            ComPtr<IDXGIAdapter1> primaryAdapter;
            DXGI_ADAPTER_DESC1 primaryDesc{};
            if (findHardwareAdapterByLuid(factory.Get(), adapterLuid_, primaryAdapter, primaryDesc)) {
                findOutputOnAdapter(primaryAdapter.Get(), displayName_.c_str(), outputDevice_);
            }
            if (!outputDevice_) {
                ComPtr<IDXGIAdapter1> fallbackAdapter;
                ComPtr<IDXGIOutput1> fallbackOutput;
                if (findOutputOnAnyHardwareAdapter(factory.Get(), displayName_.c_str(), adapterLuid_,
                                                   fallbackAdapter, fallbackOutput)) {
                    DXGI_ADAPTER_DESC1 fallbackDesc{};
                    if (SUCCEEDED(fallbackAdapter->GetDesc1(&fallbackDesc))) {
                        captureAdapter = std::move(fallbackAdapter);
                        outputDevice_ = std::move(fallbackOutput);
                        adapterLuid_ = fallbackDesc.AdapterLuid;
                        usingFallbackAdapter_ = true;
                    }
                }
            }
        }
    }
    if (!setHrError(D3D11CreateDevice(captureAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_), "Create capture device", err))
        return false;
    ComPtr<ID3D10Multithread> protection;
    if (!setHrError(context_.As(&protection), "D3D multithread protection", err)) return false;
    protection->SetMultithreadProtected(TRUE);
    DXGI_MODE_ROTATION rotation = display.rotation;
    monitor_ = display.monitor;
    if (outputDevice_) {
        DXGI_OUTPUT_DESC desc{};
        if (!setHrError(outputDevice_->GetDesc(&desc), "Get display geometry", err)) return false;
        monitor_ = desc.Monitor;
        rotation = desc.Rotation;
    } else if (!monitor_) {
        POINT center{(display.bounds.left + display.bounds.right) / 2,
                     (display.bounds.top + display.bounds.bottom) / 2};
        monitor_ = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    }
    hdr_ = display.hdr;
    if (monitorCapture_ && outputDevice_) {
        hdr_ = isOutputHdr(outputDevice_.Get());
    }
    sdrWhiteScale_ = hdr_ ? querySdrWhiteScale(displayName_) : 1.0f;
    nextHdrCheckAt_ = GetTickCount64() + 1000;
    const UINT w = display.bounds.right - display.bounds.left, h = display.bounds.bottom - display.bounds.top;
    width_ = std::max(2, int(w) & ~1);
    height_ = std::max(2, int(h) & ~1);
    D3D11_TEXTURE2D_DESC target{};
    target.Width = width_;
    target.Height = height_;
    target.MipLevels = target.ArraySize = target.SampleDesc.Count = 1;
    target.Format = DXGI_FORMAT_NV12;
    target.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&target, nullptr, &surface_))) {
        target.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (!setHrError(device_->CreateTexture2D(&target, nullptr, &surface_), "Create NV12 surface", err))
            return false;
    }
    if (!initNv12Shader()) {
        if (!initVideoProcessorFallback(w, h, err)) return false;
    }
    if (display.window) {
        graphics_ = GraphicsCapture::create(monitor_, device_.Get(), display.window, false, false, err, nullptr, hdr_);
        if (!graphics_) return false;
    } else if (isSecureDesktopActive()) {
        const auto sync = syncThreadInputDesktopDetailed();
        const char* dupOp = "Duplicate desktop output";
        const HRESULT dupHr = duplicateOutput(&dupOp);
        if (SUCCEEDED(dupHr)) {
            secureDupDeadline_ = startDeadlineOnce(0, GetTickCount64(), kSecureDesktopGraceMs);
        } else {
            const auto kind = classifyDuplicationError(dupHr);
            if (kind == DuplicationErrorKind::Transient) {
                secureDupDeadline_ = startDeadlineOnce(0, GetTickCount64(), kSecureDesktopGraceMs);
            } else if (!tryEnableSecureGdiFallback(
                           shouldActivateSecureGdiFallback(kind, true, sync.attachedToInput && sync.isSecure),
                           sync, dupHr, dupOp, err)) {
                return false;
            }
        }
    } else {
        switchToInputDesktop();
        if (!openDefaultCapture(false)) {
            if (rotation != DXGI_MODE_ROTATION_IDENTITY || FAILED(duplicateOutput())) {
                graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, false, false, err, nullptr, hdr_);
                if (!graphics_) return false;
                firstWgcFrameBy_ = GetTickCount64() + 2000;
            }
        }
    }
    return true;
}

const char* Desktop::captureMode() const {
    if (wgcBridge_) return "wgc_bridge";
    if (graphics_) return "wgc";
    if (duplication_) return "dxgi";
    if (gdiSecureFallback_) return "gdi_secure";
    return "none";
}

HRESULT Desktop::duplicateOutput(const char** opOut) {
    duplication_.Reset();
    if (outputDevice_ && !outputMatchesAdapterLuid(outputDevice_.Get(), adapterLuid_)) {
        outputDevice_.Reset();
    }
    auto refreshOutput = [&]() -> bool {
        if (displayName_.empty()) return false;
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) return false;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if (!findHardwareAdapterByLuid(factory.Get(), adapterLuid_, adapter, desc)) return false;
        return findOutputOnAdapter(adapter.Get(), displayName_.c_str(), outputDevice_) && outputDevice_;
    };
    bool refreshed = false;
    if (!outputDevice_) {
        refreshed = true;
        if (!refreshOutput()) {
            if (opOut) *opOut = "Find DXGI output on capture adapter";
            return DXGI_ERROR_NOT_FOUND;
        }
    }
    auto tryDup = [&]() -> HRESULT {
        if (shouldUseDuplicateOutput1(hdr_)) {
            ComPtr<IDXGIOutput5> output5;
            if (SUCCEEDED(outputDevice_.As(&output5)) && output5) {
                static constexpr DXGI_FORMAT kFormats[] = {
                    DXGI_FORMAT_R16G16B16A16_FLOAT,
                    DXGI_FORMAT_R10G10B10A2_UNORM,
                    DXGI_FORMAT_B8G8R8A8_UNORM,
                };
                const HRESULT hr1 = output5->DuplicateOutput1(
                    device_.Get(), 0, static_cast<UINT>(std::size(kFormats)), kFormats, &duplication_);
                if (SUCCEEDED(hr1) || classifyDuplicationError(hr1) == DuplicationErrorKind::DeviceLost) {
                    return hr1;
                }
                duplication_.Reset();
            }
        }
        return outputDevice_->DuplicateOutput(device_.Get(), &duplication_);
    };
    HRESULT hr = tryDup();
    if (FAILED(hr) && !refreshed && shouldRetryDuplicateOutputRefresh(hr)) {
        outputDevice_.Reset();
        if (refreshOutput()) {
            hr = tryDup();
        }
    }
    if (FAILED(hr) && opOut) *opOut = "Duplicate desktop output";
    return hr;
}

bool Desktop::initNv12Shader() {
    auto resetNv12Only = [&]() {
        yRtv_.Reset();
        uvRtv_.Reset();
        yPs_.Reset();
        uvPs_.Reset();
        linearSampler_.Reset();
    };
    auto resetAll = [&]() {
        resetNv12Only();
        fullscreenVs_.Reset();
        tonemapPs_.Reset();
        colorParamsCb_.Reset();
        rasterizer_.Reset();
    };

    // Always compile the shared HDR->SDR tonemap pipeline first so both
    // compositeCursor() and the VideoProcessor fallback can tone-map HDR frames
    // even if NV12 RTV creation fails on a given GPU.
    ComPtr<ID3DBlob> vsBlob, tmBlob;
    if (!compileHlsl("vsMain", "vs_4_0", vsBlob) ||
        !compileHlsl("psTonemap", "ps_4_0", tmBlob) ||
        FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &fullscreenVs_)) ||
        FAILED(device_->CreatePixelShader(tmBlob->GetBufferPointer(), tmBlob->GetBufferSize(), nullptr, &tonemapPs_))) {
        resetAll();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(ColorParams);
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &colorParamsCb_))) {
        resetAll();
        return false;
    }

    D3D11_RASTERIZER_DESC rast{};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rast, &rasterizer_))) {
        resetAll();
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC yDesc{};
    yDesc.Format = DXGI_FORMAT_R8_UNORM;
    yDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &yDesc, &yRtv_))) {
        resetNv12Only();
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC uvDesc{};
    uvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
    uvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(surface_.Get(), &uvDesc, &uvRtv_))) {
        resetNv12Only();
        return false;
    }

    ComPtr<ID3DBlob> yBlob, uvBlob;
    if (!compileHlsl("psY", "ps_4_0", yBlob) ||
        !compileHlsl("psUV", "ps_4_0", uvBlob) ||
        FAILED(device_->CreatePixelShader(yBlob->GetBufferPointer(), yBlob->GetBufferSize(), nullptr, &yPs_)) ||
        FAILED(device_->CreatePixelShader(uvBlob->GetBufferPointer(), uvBlob->GetBufferSize(), nullptr, &uvPs_))) {
        resetNv12Only();
        return false;
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&samp, &linearSampler_))) {
        resetNv12Only();
        return false;
    }
    colorConvertMode_ = "hlsl_bt709";
    return true;
}

bool Desktop::initVideoProcessorFallback(UINT srcWidth, UINT srcHeight, std::string* err) {
    if (!setHrError(device_.As(&video_), "D3D video device", err)) return false;
    if (!setHrError(context_.As(&processorContext_), "D3D video context", err)) return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputWidth = srcWidth;
    content.InputHeight = srcHeight;
    content.OutputWidth = width_;
    content.OutputHeight = height_;
    content.InputFrameRate = content.OutputFrameRate = {60, 1};
    content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (!setHrError(video_->CreateVideoProcessorEnumerator(&content, &formats_), "Video conversion formats", err)) return false;
    if (!setHrError(video_->CreateVideoProcessor(formats_.Get(), 0, &processor_), "Video processor", err)) return false;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (!setHrError(video_->CreateVideoProcessorOutputView(surface_.Get(), formats_.Get(), &view, &output_), "NV12 output view", err))
        return false;
    processorContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    ComPtr<ID3D11VideoContext1> vc1;
    ComPtr<ID3D11VideoProcessorEnumerator1> enum1;
    BOOL supported = FALSE;
    if (SUCCEEDED(processorContext_.As(&vc1)) && SUCCEEDED(formats_.As(&enum1)) &&
        SUCCEEDED(enum1->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, &supported)) &&
        supported) {
        vc1->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(processor_.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        colorConvertMode_ = "video_processor_cs1";
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{};
        rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        processorContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &rgb);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        color.YCbCr_Matrix = 1; // BT.709
        processorContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &color);
        colorConvertMode_ = "video_processor_legacy";
    }
    return true;
}

bool Desktop::openDefaultCapture(bool showCursor) {
    // Try the user-session tray bridge first: returns in 0ms when absent (normal user mode or lock screen),
    // and avoids a 2s in-process WGC stall when running as SYSTEM in service mode.
    if (openBridge(showCursor)) return true;
    graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, true, nullptr, nullptr, hdr_);
    if (graphics_) {
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        return true;
    }
    return false;
}

bool Desktop::openBridge(bool showCursor) {
    if (bridgeUnsupported_) return false;
    BridgeConnectStatus status = BridgeConnectStatus::Transient;
    wgcBridge_ = WgcBridgeClient::connect(device_.Get(), adapterLuid_, displayName_,
        bounds_.right - bounds_.left, bounds_.bottom - bounds_.top, showCursor, hdr_, &status);
    if (status == BridgeConnectStatus::Unsupported) {
        bridgeUnsupported_ = true;
    }
    return bool(wgcBridge_);
}

bool Desktop::ensureCompositedSurface(UINT width, UINT height) {
    if (width == 0 || height == 0) return false;
    if (composited_) {
        D3D11_TEXTURE2D_DESC cached{};
        composited_->GetDesc(&cached);
        if (cached.Width == width && cached.Height == height && compositedSurface_ && compositedRtv_) {
            return true;
        }
        composited_.Reset();
        compositedSurface_.Reset();
        compositedRtv_.Reset();
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &composited_)) ||
        FAILED(composited_.As(&compositedSurface_)) ||
        FAILED(device_->CreateRenderTargetView(composited_.Get(), nullptr, &compositedRtv_))) {
        composited_.Reset();
        compositedSurface_.Reset();
        compositedRtv_.Reset();
        return false;
    }
    return true;
}

void Desktop::drawCursorOnDc(HDC hdc, UINT width, UINT height) {
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    ICONINFO ii{};
    int hotX = 0, hotY = 0;
    if (GetIconInfo(ci.hCursor, &ii)) {
        hotX = static_cast<int>(ii.xHotspot);
        hotY = static_cast<int>(ii.yHotspot);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }
    const int x = ci.ptScreenPos.x - bounds_.left - hotX;
    const int y = ci.ptScreenPos.y - bounds_.top - hotY;
    if (x > -256 && y > -256 && x < static_cast<int>(width) && y < static_cast<int>(height)) {
        DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    }
}

void Desktop::resetCachedCaptureState() {
    duplication_.Reset();
    received_ = false;
    lastFrame_.Reset();
    cursorEmbedded_ = false;
    lastShowCursor_ = false;
}

bool Desktop::tryEnableSecureGdiFallback(bool allowed, const DesktopSyncState& sync,
                                         HRESULT fallbackHr, const char* fallbackOp, std::string* err) {
    const UINT w = static_cast<UINT>(bounds_.right - bounds_.left);
    const UINT h = static_cast<UINT>(bounds_.bottom - bounds_.top);
    if (allowed && ensureCompositedSurface(w, h)) {
        resetCachedCaptureState();
        gdiSecureFallback_ = true;
        nextGdiCaptureAt_ = 0;
        return true;
    }
    if (!sync.attachedToInput && sync.lastError != ERROR_SUCCESS) {
        setHrError(HRESULT_FROM_WIN32(sync.lastError), "Switch to secure desktop", err);
    } else {
        setHrError(fallbackHr, fallbackOp, err);
    }
    return false;
}

CaptureResult Desktop::captureSecureGdi(unsigned timeout, bool showCursor, std::string* err) {
    const auto sync = syncThreadInputDesktopDetailed();
    if (!sync.attachedToInput) {
        const DWORD winErr = sync.lastError != ERROR_SUCCESS ? sync.lastError : ERROR_ACCESS_DENIED;
        setHrError(HRESULT_FROM_WIN32(winErr), "Switch to secure desktop", err);
        return CaptureResult::Error;
    }
    if (!sync.isSecure) {
        return CaptureResult::Timeout;
    }
    const ULONGLONG now = GetTickCount64();
    if (showCursor == lastShowCursor_ && nextGdiCaptureAt_ != 0 && now < nextGdiCaptureAt_) {
        const ULONGLONG remaining = nextGdiCaptureAt_ - now;
        const DWORD waitMs = static_cast<DWORD>(std::min<ULONGLONG>(timeout, remaining));
        if (waitMs > 0) Sleep(waitMs);
        if (GetTickCount64() < nextGdiCaptureAt_) {
            return CaptureResult::Timeout;
        }
    }
    const UINT w = static_cast<UINT>(bounds_.right - bounds_.left);
    const UINT h = static_cast<UINT>(bounds_.bottom - bounds_.top);
    if (!ensureCompositedSurface(w, h)) {
        setHrError(E_FAIL, "Create secure desktop GDI surface", err);
        return CaptureResult::Error;
    }
    HDC dstDc = nullptr;
    const HRESULT getDcHr = compositedSurface_->GetDC(TRUE, &dstDc);
    if (FAILED(getDcHr) || !dstDc) {
        setHrError(FAILED(getDcHr) ? getDcHr : E_FAIL, "Acquire secure desktop GDI surface", err);
        return CaptureResult::Error;
    }
    HDC srcDc = ::GetDC(nullptr);
    if (!srcDc) {
        const DWORD winErr = GetLastError();
        compositedSurface_->ReleaseDC(nullptr);
        setHrError(HRESULT_FROM_WIN32(winErr ? winErr : ERROR_GEN_FAILURE), "Acquire secure desktop DC", err);
        return CaptureResult::Error;
    }
    const BOOL bltOk = BitBlt(dstDc, 0, 0, static_cast<int>(w), static_cast<int>(h),
                              srcDc, bounds_.left, bounds_.top, SRCCOPY);
    const DWORD bltErr = bltOk ? ERROR_SUCCESS : GetLastError();
    if (bltOk && showCursor) {
        drawCursorOnDc(dstDc, w, h);
    }
    ::ReleaseDC(nullptr, srcDc);
    const HRESULT relHr = compositedSurface_->ReleaseDC(nullptr);
    if (!bltOk) {
        setHrError(HRESULT_FROM_WIN32(bltErr ? bltErr : ERROR_GEN_FAILURE), "BitBlt secure desktop", err);
        return CaptureResult::Error;
    }
    if (FAILED(relHr)) {
        setHrError(relHr, "Release secure desktop GDI surface", err);
        return CaptureResult::Error;
    }
    cursorEmbedded_ = false;
    lastShowCursor_ = showCursor;
    if (!convert(composited_.Get(), err)) return CaptureResult::Error;
    received_ = true;
    nextGdiCaptureAt_ = GetTickCount64() + 33;
    return CaptureResult::Frame;
}

ID3D11Texture2D* Desktop::tonemapToBgra(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& srcDesc) {
    if (!ensureCompositedSurface(srcDesc.Width, srcDesc.Height)) return nullptr;
    if (texture == composited_.Get()) return composited_.Get();
    if (srcDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        context_->CopyResource(composited_.Get(), texture);
        return composited_.Get();
    }
    if (!fullscreenVs_ || !tonemapPs_ || !colorParamsCb_ || !compositedRtv_) {
        return nullptr;
    }
    ComPtr<ID3D11ShaderResourceView> directSrv;
    ID3D11ShaderResourceView* srv = resolveSourceSrv(texture, srcDesc, directSrv, nullptr);
    if (!srv) return nullptr;
    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    const ColorParams params{resolveColorMode(viewFormat, hdr_), sdrWhiteScale_, 0.0f, 0.0f};
    context_->UpdateSubresource(colorParamsCb_.Get(), 0, nullptr, &params, 0, 0);

    ID3D11Buffer* cb = colorParamsCb_.Get();
    ID3D11RenderTargetView* rtv = compositedRtv_.Get();
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(srcDesc.Width), static_cast<float>(srcDesc.Height), 0.0f, 1.0f};
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetState(rasterizer_.Get());
    context_->RSSetViewports(1, &vp);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->VSSetShader(fullscreenVs_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetShader(tonemapPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->PSSetShaderResources(0, 1, &nullSrv);
    return composited_.Get();
}

ID3D11Texture2D* Desktop::compositeCursor(ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);
    if (!tonemapToBgra(texture, srcDesc)) return texture;
    CURSORINFO ci{sizeof(ci)};
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) {
        HDC hdc = nullptr;
        if (SUCCEEDED(compositedSurface_->GetDC(FALSE, &hdc))) {
            drawCursorOnDc(hdc, srcDesc.Width, srcDesc.Height);
            compositedSurface_->ReleaseDC(nullptr);
        }
    }
    return composited_.Get();
}

CaptureResult Desktop::captureFrame(unsigned timeout, bool showCursor, std::string* err) {
    cursorShape_ = querySystemCursorShape();
    if (monitorCapture_) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextHdrCheckAt_) {
            nextHdrCheckAt_ = now + 1000;
            const bool currentHdr = queryLiveOutputHdr(adapterLuid_, displayName_, outputDevice_.Get(), hdr_);
            if (currentHdr != hdr_) {
                return CaptureResult::Recreate;
            }
            if (hdr_) {
                sdrWhiteScale_ = querySdrWhiteScale(displayName_);
            }
        }
        if (!isSecureDesktopActive()) {
            secureDupDeadline_ = 0;
            if (usingFallbackAdapter_) {
                return CaptureResult::Recreate;
            }
            if (gdiSecureFallback_) {
                gdiSecureFallback_ = false;
                nextGdiCaptureAt_ = 0;
                resetCachedCaptureState();
                nextBridgeRetryAt_ = 0;
                syncThreadInputDesktopDetailed();
                if (openDefaultCapture(showCursor)) {
                    return CaptureResult::Timeout;
                }
            }
        } else if (gdiSecureFallback_) {
            return captureSecureGdi(timeout, showCursor, err);
        }
    }
    bool sizeMismatch = false;
    bool convertFailed = false;
    auto convertFrame = [this, &sizeMismatch, &convertFailed, err](ID3D11Texture2D* texture, auto size) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if ((monitorCapture_ && (size.Width != bounds_.right - bounds_.left || size.Height != bounds_.bottom - bounds_.top)) ||
            int(desc.Width) != (bounds_.right - bounds_.left) || int(desc.Height) != (bounds_.bottom - bounds_.top)) {
            sizeMismatch = true;
            return;
        }
        if (!convert(texture, err)) convertFailed = true;
    };
    if (wgcBridge_) {
        cursorEmbedded_ = false;
        if (!isSecureDesktopActive()) {
            bool convErr = false;
            auto result = wgcBridge_->read(timeout, showCursor, [this, &convErr, err](auto* texture) {
                if (!convert(texture, err)) { convErr = true; return false; }
                return true;
            });
            if (convErr) return CaptureResult::Error;
            if (result == BridgeResult::Frame) return CaptureResult::Frame;
            if (result == BridgeResult::Timeout) return CaptureResult::Timeout;
            if (result == BridgeResult::Recreate) return CaptureResult::Recreate;
        }
        wgcBridge_.reset();
        nextBridgeRetryAt_ = GetTickCount64() + 2000;
        received_ = false;
        lastFrame_.Reset();
    }
    if (graphics_) {
        cursorEmbedded_ = false;
        graphics_->setCursor(showCursor);
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        if (readErr) {
            if (!monitorCapture_) return CaptureResult::Error;
            if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        } else if (!monitorCapture_ || (!isSecureDesktopActive() &&
            (!firstWgcFrameBy_ || GetTickCount64() < firstWgcFrameBy_))) {
            return CaptureResult::Timeout;
        }
        graphics_.reset();
        firstWgcFrameBy_ = 0;
        if (!isSecureDesktopActive() && openBridge(showCursor)) return CaptureResult::Timeout;
    }
    if (monitorCapture_ && !bridgeUnsupported_ && !isSecureDesktopActive()) {
        const ULONGLONG now = GetTickCount64();
        if (now >= nextBridgeRetryAt_) {
            nextBridgeRetryAt_ = now + 2000;
            if (openBridge(showCursor)) {
                duplication_.Reset();
                received_ = false;
                lastFrame_.Reset();
                cursorEmbedded_ = false;
                return CaptureResult::Timeout;
            }
        }
    }
    if (!duplication_) {
        if (device_->GetDeviceRemovedReason() != S_OK) return CaptureResult::Recreate;
        const auto sync = syncThreadInputDesktopDetailed();
        const char* dupOp = "Duplicate desktop output";
        const HRESULT dupHr = duplicateOutput(&dupOp);
        if (FAILED(dupHr)) {
            const auto kind = classifyDuplicationError(dupHr);
            if (kind == DuplicationErrorKind::DeviceLost) {
                return CaptureResult::Recreate;
            }
            if (monitorCapture_) {
                if (isSecureDesktopActive()) {
                    if (!outputDevice_ && !usingFallbackAdapter_) {
                        ComPtr<IDXGIFactory1> factory;
                        ComPtr<IDXGIAdapter1> fallbackAdapter;
                        ComPtr<IDXGIOutput1> fallbackOutput;
                        const bool hasOther = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory &&
                            findOutputOnAnyHardwareAdapter(factory.Get(), displayName_.c_str(), adapterLuid_,
                                                           fallbackAdapter, fallbackOutput);
                        if (shouldRecreateForFallbackAdapter(true, false, hasOther, usingFallbackAdapter_)) {
                            return CaptureResult::Recreate;
                        }
                    }
                    const ULONGLONG now = GetTickCount64();
                    secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, now, kSecureDesktopGraceMs);
                    const bool graceExpired = now >= secureDupDeadline_;
                    if (kind == DuplicationErrorKind::Transient && !graceExpired) {
                        return CaptureResult::Timeout;
                    }
                    if (tryEnableSecureGdiFallback(
                            shouldActivateSecureGdiFallback(kind, graceExpired, sync.attachedToInput && sync.isSecure),
                            sync, dupHr, dupOp, err)) {
                        return captureSecureGdi(timeout, showCursor, err);
                    }
                    return CaptureResult::Error;
                }
                graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, false, nullptr, nullptr, hdr_);
                if (graphics_) {
                    firstWgcFrameBy_ = GetTickCount64() + 2000;
                    return CaptureResult::Timeout;
                }
                if (kind != DuplicationErrorKind::Transient) {
                    setHrError(dupHr, dupOp, err);
                    return CaptureResult::Error;
                }
            }
            return CaptureResult::Timeout;
        }
        if (monitorCapture_ && isSecureDesktopActive() && !received_) {
            secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, GetTickCount64(), kSecureDesktopGraceMs);
        }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    auto hr = duplication_->AcquireNextFrame(timeout, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT && (received_ || isSecureDesktopActive())) {
        if (!received_ && monitorCapture_ && isSecureDesktopActive()) {
            const ULONGLONG now = GetTickCount64();
            secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, now, kSecureDesktopGraceMs);
            if (now >= secureDupDeadline_) {
                const auto sync = syncThreadInputDesktopDetailed();
                if (tryEnableSecureGdiFallback(
                        shouldFallbackFromSecureTimeout(received_, true, sync.attachedToInput && sync.isSecure),
                        sync, DXGI_ERROR_WAIT_TIMEOUT, "Acquire first secure desktop frame", err)) {
                    return captureSecureGdi(timeout, showCursor, err);
                }
                return CaptureResult::Error;
            }
            return CaptureResult::Timeout;
        }
        if (showCursor != lastShowCursor_ && lastFrame_) {
            lastShowCursor_ = showCursor;
            if (!convert(showCursor ? compositeCursor(lastFrame_.Get()) : lastFrame_.Get(), err))
                return CaptureResult::Error;
            return CaptureResult::Frame;
        }
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        resetCachedCaptureState();
        // Switch thread desktop (e.g., Default <-> Winlogon for lock screen / UAC).
        syncThreadInputDesktopDetailed();
        // When returning from Winlogon to Default desktop, switch back to borderless WGC so drag cursors stay hidden.
        if (monitorCapture_ && !isSecureDesktopActive()) {
            secureDupDeadline_ = 0;
            if (usingFallbackAdapter_) return CaptureResult::Recreate;
            if (openDefaultCapture(showCursor)) return CaptureResult::Timeout;
        }
        const bool dupOk = SUCCEEDED(duplicateOutput());
        if (const bool secure = isSecureDesktopActive(); dupOk || secure) {
            if (secure && monitorCapture_) {
                secureDupDeadline_ = startDeadlineOnce(secureDupDeadline_, GetTickCount64(), kSecureDesktopGraceMs);
            }
            return CaptureResult::Timeout;
        }
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT || hr == DXGI_ERROR_ACCESS_LOST) {
        graphics_ = GraphicsCapture::create(monitor_, device_.Get(), nullptr, showCursor, false, nullptr, nullptr, hdr_);
        if (!graphics_) {
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) return CaptureResult::Timeout;
            duplication_.Reset();
            duplicateOutput();
            return CaptureResult::Timeout;
        }
        duplication_.Reset();
        firstWgcFrameBy_ = GetTickCount64() + 2000;
        bool readErr = false;
        if (graphics_->read(timeout, convertFrame, &readErr, err)) {
            if (convertFailed) return CaptureResult::Error;
            firstWgcFrameBy_ = 0;
            return sizeMismatch ? CaptureResult::Recreate : CaptureResult::Frame;
        }
        return readErr ? CaptureResult::Error : CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return CaptureResult::Recreate;
    }
    if (!setHrError(hr, "Acquire desktop frame", err)) return CaptureResult::Error;
    struct Release { IDXGIOutputDuplication* duplication; ~Release(){ duplication->ReleaseFrame(); } } release{duplication_.Get()};
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        if (info.PointerPosition.Visible) {
            cursorEmbedded_ = false;
        } else {
            CURSORINFO ci{sizeof(ci)};
            cursorEmbedded_ = !showCursor && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
        }
    }
    ComPtr<ID3D11Texture2D> texture;
    if (!setHrError(resource.As(&texture), "Desktop texture", err)) return CaptureResult::Error;
    D3D11_TEXTURE2D_DESC frameDesc{};
    texture->GetDesc(&frameDesc);
    if (int(frameDesc.Width) != (bounds_.right - bounds_.left) || int(frameDesc.Height) != (bounds_.bottom - bounds_.top)) {
        return CaptureResult::Recreate;
    }
    if (lastFrame_) {
        D3D11_TEXTURE2D_DESC cached{};
        lastFrame_->GetDesc(&cached);
        if (cached.Width != frameDesc.Width || cached.Height != frameDesc.Height || cached.Format != frameDesc.Format) {
            lastFrame_.Reset();
        }
    }
    if (!lastFrame_) {
        D3D11_TEXTURE2D_DESC desc = frameDesc;
        desc.MiscFlags = 0;
        device_->CreateTexture2D(&desc, nullptr, &lastFrame_);
    }
    if (lastFrame_) context_->CopyResource(lastFrame_.Get(), texture.Get());
    lastShowCursor_ = showCursor;
    if (!convert(showCursor ? compositeCursor(texture.Get()) : texture.Get(), err))
        return CaptureResult::Error;
    received_ = true;
    secureDupDeadline_ = 0;
    return CaptureResult::Frame;
}
ID3D11ShaderResourceView* Desktop::resolveSourceSrv(ID3D11Texture2D* texture,
    const D3D11_TEXTURE2D_DESC& srcDesc, ComPtr<ID3D11ShaderResourceView>& directSrv, std::string* err) {
    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    if ((srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        const D3D11_SHADER_RESOURCE_VIEW_DESC* descPtr = nullptr;
        if (viewFormat != srcDesc.Format) {
            srvDesc.Format = viewFormat;
            srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvDesc.Texture2D.MipLevels = 1;
            descPtr = &srvDesc;
        }
        if (SUCCEEDED(device_->CreateShaderResourceView(texture, descPtr, &directSrv))) {
            return directSrv.Get();
        }
    }
    bool recreate = !srvScratch_ || !srvScratchView_;
    if (!recreate) {
        D3D11_TEXTURE2D_DESC cached{};
        srvScratch_->GetDesc(&cached);
        recreate = (cached.Width != srcDesc.Width || cached.Height != srcDesc.Height || cached.Format != viewFormat);
    }
    if (recreate) {
        srvScratch_.Reset();
        srvScratchView_.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = srcDesc.Width;
        desc.Height = srcDesc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = viewFormat;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (!setHrError(device_->CreateTexture2D(&desc, nullptr, &srvScratch_), "Create NV12 shader scratch texture", err))
            return nullptr;
        if (!setHrError(device_->CreateShaderResourceView(srvScratch_.Get(), nullptr, &srvScratchView_), "Create NV12 shader scratch SRV", err))
            return nullptr;
    }
    context_->CopyResource(srvScratch_.Get(), texture);
    return srvScratchView_.Get();
}

bool Desktop::convertWithShader(ID3D11Texture2D* texture, std::string* err) {
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);

    ComPtr<ID3D11ShaderResourceView> directSrv;
    ID3D11ShaderResourceView* srv = resolveSourceSrv(texture, srcDesc, directSrv, err);
    if (!srv) return false;

    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    const ColorParams params{resolveColorMode(viewFormat, hdr_), sdrWhiteScale_, 0.0f, 0.0f};
    context_->UpdateSubresource(colorParamsCb_.Get(), 0, nullptr, &params, 0, 0);

    ID3D11Buffer* cb = colorParamsCb_.Get();
    ID3D11SamplerState* sampler = linearSampler_.Get();
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->VSSetShader(fullscreenVs_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cb);
    context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetShaderResources(0, 1, &srv);

    // Y Pass (width_ x height_)
    D3D11_VIEWPORT yVp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = yRtv_.Get();
    context_->RSSetViewports(1, &yVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(yPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    // UV Pass ((width_ / 2) x (height_ / 2))
    D3D11_VIEWPORT uvVp{0.0f, 0.0f, static_cast<float>(width_ / 2), static_cast<float>(height_ / 2), 0.0f, 1.0f};
    rtv = uvRtv_.Get();
    context_->RSSetViewports(1, &uvVp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->PSSetShader(uvPs_.Get(), nullptr, 0);
    context_->Draw(3, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);
    context_->PSSetShaderResources(0, 1, &nullSrv);
    return true;
}

bool Desktop::convert(ID3D11Texture2D* texture, std::string* err) {
    if (yRtv_ && uvRtv_ && fullscreenVs_ && yPs_ && uvPs_ && colorParamsCb_) {
        return convertWithShader(texture, err);
    }
    D3D11_TEXTURE2D_DESC srcDesc{};
    texture->GetDesc(&srcDesc);
    const DXGI_FORMAT viewFormat = resolveSrvFormat(srcDesc.Format);
    if (resolveColorMode(viewFormat, hdr_) != 0 || srcDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        ID3D11Texture2D* mapped = tonemapToBgra(texture, srcDesc);
        if (!mapped) {
            if (err) *err = "Tone-map HDR desktop texture failed";
            return false;
        }
        texture = mapped;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11VideoProcessorInputView> input;
    if (!setHrError(video_->CreateVideoProcessorInputView(texture, formats_.Get(), &view, &input), "Desktop input view", err))
        return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = input.Get();
    return setHrError(processorContext_->VideoProcessorBlt(processor_.Get(), output_.Get(), 0, 1, &stream), "Convert desktop to NV12", err);
}
}
