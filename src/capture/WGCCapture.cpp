// FlowScale — Windows.Graphics.Capture backend (per-window capture, Win10 1903+).
//
// FRAME-OWNERSHIP NOTE: the frame pool is free-threaded, so FrameArrived fires on
// an OS threadpool thread. The app is initialized as an MTA (see main.cpp), which
// makes the projected WinRT objects free-threaded too, so the pending frame is
// simply stored as a refcounted copy and consumed on the present thread.
#include "capture/WGCCapture.h"
#include "util/Log.h"
#include "util/Timer.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
// The native interop headers declare classic COM interfaces inside the GLOBAL
// ::Windows namespace. Include them AFTER the C++/WinRT headers and NEVER add
// "using namespace winrt;" in this file: it would make the name 'Windows'
// ambiguous between ::Windows and winrt::Windows (MSVC C2872). Projected types
// below are reached through the namespace aliases + using-declarations instead.
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <dxgi1_2.h>
#include <roapi.h>                      // RoGetActivationFactory
#include <wrl/wrappers/corewrappers.h>  // Microsoft::WRL::Wrappers::HStringReference

namespace fs {

namespace wgc  = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;

// Using-declarations (NOT directives): import individual names without dragging
// the whole winrt::Windows namespace next to the native ::Windows namespace.
using wgc::Direct3D11CaptureFrame;
using wgc::Direct3D11CaptureFramePool;
using wgc::GraphicsCaptureItem;
using wgdx::DirectXPixelFormat;

// ---- WinRT <-> D3D interop helpers (documented COM interfaces, header-only) ----
// NOTE: windows.graphics.capture.interop.h is WIDL-generated and declares the
// interface at GLOBAL scope (no Windows::Graphics::Capture namespace), while
// windows.graphics.directx.direct3d11.interop.h uses the namespace form.
using CaptureItemInterop = ::IGraphicsCaptureItemInterop;

static CaptureItemInterop* CaptureInterop() {
    static CPtr<CaptureItemInterop> interop = [] {
        CPtr<CaptureItemInterop> p;
        // No HRESULT check on purpose: if this fails (no COM apartment, ancient OS)
        // p stays null and WgcAvailable() reports false, falling back to DDA.
        RoGetActivationFactory(
            Microsoft::WRL::Wrappers::HStringReference(
                L"Windows.Graphics.Capture.GraphicsCaptureItem").Get(),
            IID_PPV_ARGS(p.GetAddressOf()));
        return p;
    }();
    return interop.Get();
}

static wgdd::IDirect3DDevice MakeDirect3DDevice(ID3D11Device* dev) {
    static wgdd::IDirect3DDevice cached{ nullptr };
    if (!cached) {
        CPtr<IDXGIDevice> dxgi;
        ThrowIfFailed(dev->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf())), "QI dxgidevice");
        // CreateDirect3D11DeviceFromDXGIDevice hands out an IInspectable that IS the
        // IDirect3DDevice interface; wrap it into the projected winrt type.
        winrt::com_ptr<::IInspectable> inspectable;
        ThrowIfFailed(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()),
                      "CreateDirect3D11DeviceFromDXGIDevice");
        cached = inspectable.as<wgdd::IDirect3DDevice>();
    }
    return cached;
}

bool WgcAvailable() {
    try {
        return CaptureInterop() != nullptr;
    } catch (...) { return false; }
}

bool WGCCapture::Start(Device& dev, HWND hwnd) {
    try {
        item_ = nullptr;
        auto* interop = CaptureInterop();
        if (!interop) { LOGE("WGC: interop factory unavailable"); return false; }
        // REFIID overload: winrt::put_abi returns void**, which IID_PPV_ARGS rejects.
        winrt::check_hresult(interop->CreateForWindow(hwnd, winrt::guid_of<GraphicsCaptureItem>(),
                                                      winrt::put_abi(item_)));
        if (!item_) { LOGE("WGC: CreateForWindow failed"); return false; }

        auto size = item_.Size();
        width_ = uint32_t(size.Width); height_ = uint32_t(size.Height);

        // Free-threaded pool: FrameArrived fires on a threadpool thread.
        pool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(MakeDirect3DDevice(dev.Dev()),
                                                               DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                                               2, size);
        // TypedEventHandler<FramePool, IInspectable> — the handler must accept both args.
        arrived_ = pool_.FrameArrived(winrt::auto_revoke, [this](auto&& sender, auto&&) {
            auto frame = sender.TryGetNextFrame();
            if (!frame) return;
            {
                std::lock_guard<std::mutex> g(pendingMtx_);
                pending_ = frame;                    // refcounted copy; MTA process-wide
                pendingTime_ = Timer::Now();
            }
            // Drain older frames so latency stays at exactly one capture frame.
            while (auto older = sender.TryGetNextFrame()) {
                std::lock_guard<std::mutex> g(pendingMtx_);
                pending_ = older;
                pendingTime_ = Timer::Now();
            }
        });

        closedRevoker_ = item_.Closed(winrt::auto_revoke, [this](auto&&, auto&&) {
            closed_.store(true, std::memory_order_relaxed);
        });

        // The session (pool.CreateCaptureSession(item)) owns capture start/stop:
        // Direct3D11CaptureFramePool itself has neither StartCapture nor StopCapture.
        session_ = pool_.CreateCaptureSession(item_);

        // Keep the pool resized to the window while content size changes.
        auto contentSize = item_.Size();
        if (contentSize.Width != int(width_) || contentSize.Height != int(height_))
            RecreateFramePool(dev, contentSize);

        session_.StartCapture();
        LOGI("WGC capturing %s (%ux%u)", WideToUtf8(std::wstring(item_.DisplayName().c_str())).c_str(), width_, height_);
        return true;
    } catch (const winrt::hresult_error& e) {
        LOGE("WGC start failed: %s", WideToUtf8(std::wstring(e.message().c_str())).c_str());
        return false;
    }
}

void WGCCapture::RecreateFramePool(Device& dev, const winrt::Windows::Graphics::SizeInt32& size) {
    pool_.Recreate(MakeDirect3DDevice(dev.Dev()), DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
    width_ = uint32_t(size.Width); height_ = uint32_t(size.Height);
    LOGI("WGC frame pool recreated at %ux%u", width_, height_);
}

CPtr<ID3D11Texture2D> WGCCapture::TakePendingSurface(double* arrivalTimeOut) {
    Direct3D11CaptureFrame frame{ nullptr };
    {
        std::lock_guard<std::mutex> g(pendingMtx_);
        frame = pending_;
        *arrivalTimeOut = pendingTime_;
        pending_ = nullptr;                          // consumed
    }
    if (!frame) return nullptr;
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    ID3D11Texture2D* raw = nullptr;
    ThrowIfFailed(access->GetInterface(IID_PPV_ARGS(&raw)), "GetInterface(capture surface)");
    CPtr<ID3D11Texture2D> tex;                        // GetInterface returns an AddRef'd
    tex.Attach(raw);                                  // reference: adopt, don't AddRef again
    return tex;
}

void WGCCapture::Stop() {
    if (arrived_) arrived_.revoke();
    if (closedRevoker_) closedRevoker_.revoke();
    // Closing the session stops frame delivery; then drop the pool and item.
    if (session_) { try { session_.Close(); } catch (...) {} session_ = nullptr; }
    pool_ = nullptr;
    item_ = nullptr;
    std::lock_guard<std::mutex> g(pendingMtx_);
    pending_ = nullptr;
}

std::unique_ptr<ICapture> CreateCapture(Device& dev, HWND hwnd) {
    UNREFERENCED_PARAMETER(dev);
    wchar_t cls[64];
    GetClassNameW(hwnd, cls, 64);
    const bool isDesktop = _wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0;
    if (!isDesktop && WgcAvailable()) return std::make_unique<WGCCapture>();
    return nullptr;    // Engine falls back to DDA for desktop/monitor targets
}

} // namespace fs
