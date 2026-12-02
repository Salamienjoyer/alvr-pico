#include "DesktopView.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "alvr_server/Logger.h"

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;

namespace {

// vrserver isn't DPI aware: Windows would hand us scaled ("virtualized") coordinates on
// high-DPI monitors, so capture and mouse math run per-monitor aware on this thread.
struct PerMonitorDpi {
    using SetCtx = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    SetCtx set = nullptr;
    DPI_AWARENESS_CONTEXT old = nullptr;
    PerMonitorDpi() {
        if (HMODULE u = GetModuleHandleW(L"user32.dll"))
            set = reinterpret_cast<SetCtx>(GetProcAddress(u, "SetThreadDpiAwarenessContext"));
        if (set)
            old = set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    ~PerMonitorDpi() {
        if (set && old)
            set(old);
    }
};

// Corners arrive already projected (CPU side), so the shaders stay tiny and are compiled
// at runtime (no new .cso build step).
const char* kShader = R"(
cbuffer DesktopCB : register(b0) {
    float4 corners[4];   // clip-space positions: TL, TR, BL, BR
    float4 pointer;      // u, v, radius (in screen heights), visible (0/1)
    float4 pointerColor; // rgb, pressed
    float4 screenInfo;   // aspect, has picture, capture failing, unused
};
Texture2D desk : register(t0);
SamplerState samp : register(s0);

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    o.pos = corners[id];
    o.uv = float2(id & 1, id >> 1);
    return o;
}

float4 ps_main(VSOut i) : SV_Target {
    // No picture yet: dark blue = starting, dark red = capture failing (see the ALVR log).
    float3 none = screenInfo.z > 0.5 ? float3(0.06, 0.004, 0.004) : float3(0.004, 0.008, 0.03);
    float3 c = screenInfo.y > 0.5 ? desk.Sample(samp, i.uv).rgb : none;
    // Thin frame around the screen.
    float2 edge = min(i.uv, 1.0 - i.uv) * float2(screenInfo.x, 1.0);
    if (min(edge.x, edge.y) < 0.004) c = float3(0.02, 0.025, 0.035);
    if (pointer.w > 0.5) {
        float2 d = (i.uv - pointer.xy) * float2(screenInfo.x, 1.0);
        float r = length(d);
        float dot_ = 1.0 - smoothstep(pointer.z * 0.75, pointer.z, r);
        float ring = (1.0 - smoothstep(pointer.z * 1.6, pointer.z * 1.9, r)) * (1.0 - dot_);
        c = lerp(c, float3(0.02, 0.02, 0.03), ring * 0.8);
        c = lerp(c, pointerColor.rgb, dot_);
    }
    return float4(c, 1.0);
}
)";

struct DesktopCB {
    float corners[4][4];
    float pointer[4];
    float pointerColor[4];
    float screenInfo[4];
};

struct V3 { float x, y, z; };

V3 mul34(const vr::HmdMatrix34_t& m, V3 p) {
    return { m.m[0][0] * p.x + m.m[0][1] * p.y + m.m[0][2] * p.z + m.m[0][3],
             m.m[1][0] * p.x + m.m[1][1] * p.y + m.m[1][2] * p.z + m.m[1][3],
             m.m[2][0] * p.x + m.m[2][1] * p.y + m.m[2][2] * p.z + m.m[2][3] };
}

vr::HmdMatrix34_t compose(const vr::HmdMatrix34_t& a, const vr::HmdMatrix34_t& b) {
    vr::HmdMatrix34_t r {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 4; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
            if (j == 3) r.m[i][j] += a.m[i][3];
        }
    return r;
}

// Inverse of a rigid transform (rotation + translation).
vr::HmdMatrix34_t inverse_rigid(const vr::HmdMatrix34_t& m) {
    vr::HmdMatrix34_t r {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[i][j] = m.m[j][i];
    for (int i = 0; i < 3; ++i)
        r.m[i][3] = -(r.m[i][0] * m.m[0][3] + r.m[i][1] * m.m[1][3] + r.m[i][2] * m.m[2][3]);
    return r;
}

} // namespace

DesktopView& DesktopView::Instance() {
    static DesktopView v;
    return v;
}

void DesktopView::SetView(const FfiDesktopView& view) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_view = view;
}

bool DesktopView::Active() {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_view.active;
}

int DesktopView::Status() { return m_status; }

float DesktopView::Aspect() {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_aspect;
}

bool DesktopView::EnsurePipeline(ID3D11Device* device) {
    if (m_device == device && m_vs)
        return true;
    m_device = device;
    m_vs.Reset();
    m_ps.Reset();
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(D3DCompile(
            kShader, strlen(kShader), "desktop", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb, &err
        ))
        || FAILED(D3DCompile(
            kShader, strlen(kShader), "desktop", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb, &err
        ))) {
        Error(
            "DesktopView: shader compile failed: %s\n",
            err ? (const char*)err->GetBufferPointer() : "?"
        );
        return false;
    }
    device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &m_vs);
    device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &m_ps);

    D3D11_BUFFER_DESC bd {};
    bd.ByteWidth = sizeof(DesktopCB);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    device->CreateBuffer(&bd, nullptr, &m_cb);

    D3D11_SAMPLER_DESC sd {};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;  // text stays readable at an angle
    sd.MaxAnisotropy = 8;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&sd, &m_sampler);

    D3D11_BLEND_DESC bl {};
    bl.RenderTarget[0].BlendEnable = FALSE;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    device->CreateBlendState(&bl, &m_blend);

    D3D11_RASTERIZER_DESC rd {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    device->CreateRasterizerState(&rd, &m_raster);
    return m_vs && m_ps && m_cb;
}

void DesktopView::ReleaseCapture() {
    m_dxgiFrameSeen = false;
    m_dupl.Reset();
    m_captureDevice.Reset();
    m_captureCtx.Reset();
    m_sharedOnCapture.Reset();
    m_sharedOnRender.Reset();
}

bool DesktopView::EnsureCapture(ID3D11Device* device) {
    if (m_dupl)
        return true;
    // Don't hammer DuplicateOutput when it keeps failing (secure desktop, mode change...).
    const DWORD now = GetTickCount();
    if (now - m_lastCaptureAttempt < 1000)
        return false;
    m_lastCaptureAttempt = now;
    PerMonitorDpi dpi;

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> renderAdapter;
    device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (!dxgiDevice || FAILED(dxgiDevice->GetAdapter(&renderAdapter)))
        return false;
    DXGI_ADAPTER_DESC renderDesc {};
    renderAdapter->GetDesc(&renderDesc);

    // The primary monitor (the one at 0,0) on whichever GPU drives it.
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter1> outAdapter;
    ComPtr<IDXGIOutput> output;
    for (UINT a = 0; !output; ++a) {
        ComPtr<IDXGIAdapter1> ad;
        if (factory->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND)
            break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> out;
            if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_OUTPUT_DESC od {};
            out->GetDesc(&od);
            if (od.AttachedToDesktop && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0) {
                output = out;
                outAdapter = ad;
                break;
            }
        }
    }
    if (!output) {
        if (!m_loggedFailure)
            Error("DesktopView: no primary monitor found\n");
        m_loggedFailure = true;
        return false;
    }
    DXGI_OUTPUT_DESC od {};
    output->GetDesc(&od);
    ComPtr<IDXGIOutput1> output1;
    output->QueryInterface(IID_PPV_ARGS(&output1));
    if (!output1)
        return false;

    DXGI_ADAPTER_DESC1 outDesc {};
    outAdapter->GetDesc1(&outDesc);
    const bool sameGpu = outDesc.AdapterLuid.LowPart == renderDesc.AdapterLuid.LowPart
        && outDesc.AdapterLuid.HighPart == renderDesc.AdapterLuid.HighPart;

    ID3D11Device* dupDevice = device;
    if (!sameGpu) {
        D3D_FEATURE_LEVEL fl;
        if (FAILED(D3D11CreateDevice(
                outAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                &m_captureDevice, &fl, &m_captureCtx
            ))) {
            Error("DesktopView: cannot create a device on the monitor's GPU\n");
            return false;
        }
        dupDevice = m_captureDevice.Get();
    }
    HRESULT hr = output1->DuplicateOutput(dupDevice, &m_dupl);
    if (FAILED(hr)) {
        if (!m_loggedFailure)
            Error(
                "DesktopView: DuplicateOutput failed (0x%08x) - using the slower GDI capture\n",
                (unsigned)hr
            );
        m_loggedFailure = true;
        ReleaseCapture();
        return false;
    }
    m_loggedFailure = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_monitorRect = od.DesktopCoordinates;
        // DesktopCoordinates are already in the rotated orientation.
        const float w = float(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
        const float h = float(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
        if (h > 0)
            m_aspect = w / h;
    }
    Info(
        "DesktopView: capturing %ls (%ldx%ld)%s\n",
        od.DeviceName,
        od.DesktopCoordinates.right - od.DesktopCoordinates.left,
        od.DesktopCoordinates.bottom - od.DesktopCoordinates.top,
        sameGpu ? "" : " via a second GPU"
    );
    return true;
}

void DesktopView::Capture(ID3D11Device* device, ID3D11DeviceContext* ctx) {
    if (!EnsureCapture(device))
        return;
    DXGI_OUTDUPL_FRAME_INFO info {};
    ComPtr<IDXGIResource> res;
    HRESULT hr = m_dupl->AcquireNextFrame(0, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return;  // nothing changed: keep the last picture
    if (FAILED(hr)) {
        // ACCESS_LOST: resolution change, UAC / lock screen, fullscreen app switch...
        ReleaseCapture();
        return;
    }
    ComPtr<ID3D11Texture2D> frame;
    res->QueryInterface(IID_PPV_ARGS(&frame));
    // LastPresentTime == 0 means only the mouse moved, but the surface still holds the whole
    // desktop: take it anyway until we have a first picture (a static desktop may never
    // produce another "real" frame).
    if (frame && (info.LastPresentTime.QuadPart != 0 || !m_dxgiFrameSeen)) {
        D3D11_TEXTURE2D_DESC fd {};
        frame->GetDesc(&fd);
        if (!m_desktopTex || fd.Width != m_texW || fd.Height != m_texH || (m_captureDevice && !m_sharedOnCapture)) {
            m_sharedOnCapture.Reset();
            m_sharedOnRender.Reset();
            EnsureDesktopTexture(device, fd.Width, fd.Height);
            if (m_captureDevice) {
                D3D11_TEXTURE2D_DESC sh {};
                sh.Width = fd.Width;
                sh.Height = fd.Height;
                sh.MipLevels = 1;
                sh.ArraySize = 1;
                sh.SampleDesc.Count = 1;
                sh.Usage = D3D11_USAGE_DEFAULT;
                sh.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sh.BindFlags = 0;
                sh.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
                m_captureDevice->CreateTexture2D(&sh, nullptr, &m_sharedOnCapture);
                ComPtr<IDXGIResource> r;
                HANDLE h = nullptr;
                if (m_sharedOnCapture && SUCCEEDED(m_sharedOnCapture.As(&r)) && SUCCEEDED(r->GetSharedHandle(&h)))
                    device->OpenSharedResource(h, IID_PPV_ARGS(&m_sharedOnRender));
            }
        }
        if (!m_captureDevice) {
            if (m_desktopTex) {
                ctx->CopyResource(m_desktopTex.Get(), frame.Get());
                m_haveFrame = true;
                m_dxgiFrameSeen = true;
            }
        } else if (m_sharedOnCapture && m_sharedOnRender) {
            ComPtr<IDXGIKeyedMutex> km;
            m_sharedOnCapture.As(&km);
            if (km && km->AcquireSync(0, 0) == S_OK) {
                m_captureCtx->CopyResource(m_sharedOnCapture.Get(), frame.Get());
                km->ReleaseSync(1);
                m_captureCtx->Flush();
                m_dxgiFrameSeen = true;
            }
        }
    }
    m_dupl->ReleaseFrame();

    // Cross-GPU: pick up the last frame the capture device finished.
    if (m_captureDevice && m_sharedOnRender && m_desktopTex) {
        ComPtr<IDXGIKeyedMutex> km;
        m_sharedOnRender.As(&km);
        if (km && km->AcquireSync(1, 0) == S_OK) {
            ctx->CopyResource(m_desktopTex.Get(), m_sharedOnRender.Get());
            km->ReleaseSync(0);
            m_haveFrame = true;
        }
    }
}

bool DesktopView::EnsureDesktopTexture(ID3D11Device* device, UINT w, UINT h) {
    if (m_desktopTex && m_texW == w && m_texH == h)
        return true;
    m_desktopTex.Reset();
    m_desktopSrv.Reset();
    m_haveFrame = false;
    D3D11_TEXTURE2D_DESC td {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;  // so we can sample it as sRGB
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &m_desktopTex)))
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv {};
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(m_desktopTex.Get(), &sv, &m_desktopSrv);
    m_texW = w;
    m_texH = h;
    return m_desktopSrv != nullptr;
}

void DesktopView::StartGdi() {
    if (m_gdiRun)
        return;
    if (m_gdiThread.joinable())
        m_gdiThread.join();
    m_gdiRun = true;
    m_gdiThread = std::thread([this] { GdiLoop(); });
    Info("DesktopView: GDI capture started\n");
}

void DesktopView::StopGdi() {
    m_gdiRun = false;
    if (m_gdiThread.joinable())
        m_gdiThread.join();
}

void DesktopView::GdiLoop() {
    PerMonitorDpi dpi;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = nullptr;
    void* bits = nullptr;
    int bw = 0, bh = 0;
    while (m_gdiRun) {
        const DWORD start = GetTickCount();
        // Primary monitor (the one containing 0,0).
        MONITORINFO mi { sizeof mi };
        GetMonitorInfoW(MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT r = mi.rcMonitor;
        const int w = r.right - r.left, h = r.bottom - r.top;
        if (w > 0 && h > 0) {
            if (w != bw || h != bh) {
                if (bmp)
                    DeleteObject(bmp);
                BITMAPINFO bi {};
                bi.bmiHeader.biSize = sizeof bi.bmiHeader;
                bi.bmiHeader.biWidth = w;
                bi.bmiHeader.biHeight = -h;  // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                SelectObject(mem, bmp);
                bw = w;
                bh = h;
            }
            if (bmp && bits && BitBlt(mem, 0, 0, w, h, screen, r.left, r.top, SRCCOPY | CAPTUREBLT)) {
                // Windows' own cursor (DXGI path draws our pointer dot instead).
                CURSORINFO ci { sizeof ci };
                if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
                    ICONINFO ii {};
                    if (GetIconInfo(ci.hCursor, &ii)) {
                        DrawIconEx(
                            mem, ci.ptScreenPos.x - r.left - int(ii.xHotspot),
                            ci.ptScreenPos.y - r.top - int(ii.yHotspot), ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL
                        );
                        if (ii.hbmMask)
                            DeleteObject(ii.hbmMask);
                        if (ii.hbmColor)
                            DeleteObject(ii.hbmColor);
                    }
                }
                GdiFlush();
                std::lock_guard<std::mutex> lk(m_gdiMutex);
                m_gdiPixels.assign((const uint8_t*)bits, (const uint8_t*)bits + size_t(w) * h * 4);
                m_gdiW = w;
                m_gdiH = h;
                m_gdiNew = true;
            }
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_monitorRect = r;
                m_aspect = float(w) / float(h);
            }
        }
        const DWORD spent = GetTickCount() - start;
        if (spent < 33)
            Sleep(33 - spent);
    }
    if (bmp)
        DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

bool DesktopView::UploadGdiFrame(ID3D11Device* device, ID3D11DeviceContext* ctx) {
    std::lock_guard<std::mutex> lk(m_gdiMutex);
    if (!m_gdiNew || m_gdiPixels.empty())
        return false;
    m_gdiNew = false;
    if (!EnsureDesktopTexture(device, m_gdiW, m_gdiH))
        return false;
    ctx->UpdateSubresource(m_desktopTex.Get(), 0, nullptr, m_gdiPixels.data(), m_gdiW * 4, 0);
    m_haveFrame = true;
    return true;
}

bool DesktopView::Render(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11RenderTargetView* rtv,
    const D3D11_VIEWPORT viewports[2],
    const D3D11_RECT scissors[2],
    const vr::HmdMatrix34_t& hmdPose,
    const vr::HmdRect2_t proj[2],
    const vr::HmdMatrix34_t eyeToHead[2]
) {
    FfiDesktopView view;
    float aspect;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        view = m_view;
        aspect = m_aspect;
    }
    if (!view.active) {
        // Free the duplication / GDI thread (and the GPU, CPU they use) when not needed.
        if (m_dupl)
            ReleaseCapture();
        StopGdi();
        m_status = 0;
        return false;
    }
    if (!EnsurePipeline(device))
        return false;
    Capture(device, ctx);
    // DXGI duplication is the fast path; while it has no picture, GDI fills in.
    if (m_dxgiFrameSeen) {
        StopGdi();
        m_status = 2;
    } else {
        StartGdi();
        UploadGdiFrame(device, ctx);
        m_status = m_haveFrame ? 3 : (m_dupl ? 1 : -1);
    }

    // Linear values: the target is sRGB, so these come out as a dark, slightly blue grey.
    const float bg[4] = { 0.004f, 0.005f, 0.008f, 1.0f };
    ctx->ClearRenderTargetView(rtv, bg);

    // Screen corners in tracking space: centre + yaw, flat.
    const float w = view.width, h = view.width / std::max(0.3f, aspect);
    const float cy = std::cos(view.yaw), sy = std::sin(view.yaw);
    auto corner = [&](float x, float y) {
        // Local (x right, y up) rotated by yaw around +Y; the screen faces +Z (the user).
        return V3 { view.center[0] + cy * x, view.center[1] + y, view.center[2] - sy * x };
    };
    const V3 world[4] = { corner(-w / 2, h / 2), corner(w / 2, h / 2), corner(-w / 2, -h / 2),
                          corner(w / 2, -h / 2) };

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->PSSetShader(m_ps.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    ID3D11ShaderResourceView* srv = m_desktopSrv.Get();
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
    ctx->OMSetBlendState(m_blend.Get(), nullptr, 0xffffffff);
    ctx->RSSetState(m_raster.Get());
    ctx->OMSetRenderTargets(1, &rtv, nullptr);

    for (int e = 0; e < 2; ++e) {
        const vr::HmdMatrix34_t worldToEye = inverse_rigid(compose(hmdPose, eyeToHead[e]));
        // Tangents: left/right, down(bottom)/up(top).
        const float L = proj[e].vTopLeft.v[0], R = proj[e].vBottomRight.v[0];
        const float B = proj[e].vTopLeft.v[1], T = proj[e].vBottomRight.v[1];
        DesktopCB cb {};
        for (int i = 0; i < 4; ++i) {
            const V3 p = mul34(worldToEye, world[i]);
            const float wc = -p.z;  // looking down -Z
            cb.corners[i][0] = (2.0f * p.x - (R + L) * wc) / (R - L);
            cb.corners[i][1] = (2.0f * p.y - (T + B) * wc) / (T - B);
            cb.corners[i][2] = 0.5f * wc;
            cb.corners[i][3] = wc;
        }
        cb.pointer[0] = view.pointerU;
        cb.pointer[1] = view.pointerV;
        cb.pointer[2] = 0.006f;
        cb.pointer[3] = view.pointerVisible ? 1.0f : 0.0f;
        cb.pointerColor[0] = view.pointerPressed ? 0.45f : 1.0f;
        cb.pointerColor[1] = view.pointerPressed ? 0.70f : 1.0f;
        cb.pointerColor[2] = 1.0f;
        cb.screenInfo[0] = aspect;
        cb.screenInfo[1] = (m_haveFrame && m_desktopSrv) ? 1.0f : 0.0f;
        cb.screenInfo[2] = m_status < 0 ? 1.0f : 0.0f;
        D3D11_MAPPED_SUBRESOURCE mapped {};
        if (SUCCEEDED(ctx->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &cb, sizeof cb);
            ctx->Unmap(m_cb.Get(), 0);
        }
        ctx->RSSetViewports(1, &viewports[e]);
        ctx->RSSetScissorRects(1, &scissors[e]);
        ctx->Draw(4, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->RSSetState(nullptr);
    return true;
}

// ---- mouse ----

void DesktopView::MouseMove(float u, float v) {
    PerMonitorDpi dpi;  // physical pixels for GetSystemMetrics, like the capture rect
    RECT r;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        r = m_monitorRect;
    }
    // Absolute coordinates over the whole virtual desktop (all monitors), 0..65535.
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN)),
              vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    const float px = r.left + std::clamp(u, 0.0f, 1.0f) * (r.right - r.left - 1);
    const float py = r.top + std::clamp(v, 0.0f, 1.0f) * (r.bottom - r.top - 1);
    INPUT in {};
    in.type = INPUT_MOUSE;
    in.mi.dx = LONG((px - vx) * 65535.0f / (vw - 1));
    in.mi.dy = LONG((py - vy) * 65535.0f / (vh - 1));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &in, sizeof in);
}

void DesktopView::MouseButton(unsigned int button, bool down) {
    INPUT in {};
    in.type = INPUT_MOUSE;
    if (button == 0)
        in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    else if (button == 1)
        in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    else
        in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
    SendInput(1, &in, sizeof in);
}

void DesktopView::MouseScroll(float amount) {
    INPUT in {};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = DWORD(LONG(amount * WHEEL_DELTA));
    SendInput(1, &in, sizeof in);
}
