// alvr-pico: "PC mode" — the Windows desktop on a virtual screen in VR.
//
// While desktop mode is on, FrameRender draws this screen into the eye images instead of
// the game's layers (SteamVR and the game keep running behind it). The mode itself, the
// screen placement, the laser-pointer hit test and the ☰ gestures live in Rust
// (server_openvr/src/desktop.rs); this file only captures the desktop (DXGI Desktop
// Duplication), renders it, and injects mouse input.
#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "alvr_server/bindings.h"
#include "alvr_server/openvr_driver_wrap.h"

class DesktopView {
public:
    static DesktopView& Instance();

    void SetView(const FfiDesktopView& view);
    bool Active();
    // Width / height of the captured monitor (16:9 until the first capture).
    float Aspect();
    // 0 off, 1 starting, 2 DXGI capture, 3 GDI capture (fallback), -1 failing
    int Status();

    // Draws the screen into both eye viewports of the composition target.
    // Returns false when desktop mode is off (caller renders the game as usual).
    bool Render(
        ID3D11Device* device,
        ID3D11DeviceContext* ctx,
        ID3D11RenderTargetView* rtv,
        const D3D11_VIEWPORT viewports[2],
        const D3D11_RECT scissors[2],
        const vr::HmdMatrix34_t& hmdPose,
        const vr::HmdRect2_t proj[2],
        const vr::HmdMatrix34_t eyeToHead[2]
    );

    // Mouse on the captured monitor: u, v in 0..1 from its top-left corner.
    void MouseMove(float u, float v);
    void MouseButton(unsigned int button, bool down);
    void MouseScroll(float amount);

private:
    bool EnsurePipeline(ID3D11Device* device);
    bool EnsureDesktopTexture(ID3D11Device* device, UINT w, UINT h);
    void StartGdi();
    void StopGdi();
    void GdiLoop();
    bool UploadGdiFrame(ID3D11Device* device, ID3D11DeviceContext* ctx);
    bool EnsureCapture(ID3D11Device* device);
    void ReleaseCapture();
    void Capture(ID3D11Device* device, ID3D11DeviceContext* ctx);

    std::mutex m_mutex;
    FfiDesktopView m_view {};
    float m_aspect = 16.0f / 9.0f;
    RECT m_monitorRect { 0, 0, 1920, 1080 };

    ID3D11Device* m_device = nullptr;  // device the pipeline was built for
    Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_ps;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cb;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_sampler;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_blend;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_raster;

    // Capture. Same GPU: duplicate straight on the render device. Different GPU (laptops:
    // monitor on the iGPU, SteamVR on the dGPU): duplicate on a second device and hand
    // frames over through a shared keyed-mutex texture.
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_dupl;
    Microsoft::WRL::ComPtr<ID3D11Device> m_captureDevice;  // only when cross-GPU
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_captureCtx;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_sharedOnCapture, m_sharedOnRender;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_desktopTex;  // B8G8R8A8_TYPELESS, sampled as sRGB
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_desktopSrv;
    UINT m_texW = 0, m_texH = 0;
    bool m_haveFrame = false;
    DWORD m_lastCaptureAttempt = 0;
    bool m_loggedFailure = false;
    bool m_dxgiFrameSeen = false;  // the current duplication has delivered a picture
    std::atomic<int> m_status { 0 };

    // GDI fallback (BitBlt on a worker thread, ~30 fps) for when Desktop Duplication isn't
    // available: other GPU without sharing, protected content, driver quirks...
    std::thread m_gdiThread;
    std::atomic<bool> m_gdiRun { false };
    std::mutex m_gdiMutex;
    std::vector<uint8_t> m_gdiPixels;  // BGRA, top-down
    UINT m_gdiW = 0, m_gdiH = 0;
    bool m_gdiNew = false;
};
