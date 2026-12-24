#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdint>
#include <string>
#include "com_ptr.hpp"

namespace mirror {

enum class CaptureResult {
    FrameAcquired,
    Timeout,
    AccessLost,
    Error
};

class DxgiCapture {
public:
    DxgiCapture() = default;
    ~DxgiCapture();

    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    // Initializes DXGI Desktop Duplication on the adapter owning the requested output (monitor).
    // If targetWidth/targetHeight are non-zero and differ from native resolution,
    // performs 100% GPU VRAM zero-copy downscaling via ID3D11VideoProcessor.
    // Automatically falls back to GDI BitBlt screen capture if DXGI Desktop Duplication is unavailable
    // (e.g., RDP sessions, corporate docking/USB displays, older drivers, or headless VMs).
    bool Initialize(uint32_t outputIndex = 0, uint32_t targetWidth = 0, uint32_t targetHeight = 0);

    bool ReinitializeDuplication();
    CaptureResult AcquireFrame(uint32_t timeoutMs);

    ID3D11Device* GetDevice() const { return device_.Get(); }
    ID3D11DeviceContext* GetContext() const { return context_.Get(); }
    ID3D11Texture2D* GetGpuTexture() const { return gpuTexture_.Get(); }

    uint32_t GetWidth() const { return outWidth_; }
    uint32_t GetHeight() const { return outHeight_; }
    uint32_t GetNativeWidth() const { return nativeWidth_; }
    uint32_t GetNativeHeight() const { return nativeHeight_; }
    RECT GetMonitorRect() const { return monitorRect_; }
    bool HasFrame() const { return hasFirstFrame_; }
    bool IsUsingGdiFallback() const { return useGdiFallback_; }
    bool IsHardwareDevice() const { return isHardwareDevice_; }
    const std::string& GetAdapterName() const { return adapterName_; }

private:
    bool InitializeDxgi();
    bool InitializeGdi();
    bool CreateDuplicationAndTexture();
    bool InitializeVideoProcessor();
    void ReleaseDuplication();
    void ReleaseGdi();

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIOutput1> output1_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> gpuTexture_;

    // Optional GPU-only hardware scaler (D3D11 Video Processor)
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;
    ComPtr<ID3D11VideoProcessorOutputView> vpOutView_;

    // Optional GDI fallback capture resources
    bool useGdiFallback_ = false;
    bool isHardwareDevice_ = true;
    HDC gdiMemDc_ = nullptr;
    HBITMAP gdiDib_ = nullptr;
    HGDIOBJ gdiOldObj_ = nullptr;
    void* gdiBits_ = nullptr;

    uint32_t outputIndex_ = 0;
    uint32_t requestedWidth_ = 0;
    uint32_t requestedHeight_ = 0;
    uint32_t nativeWidth_ = 0;
    uint32_t nativeHeight_ = 0;
    uint32_t outWidth_ = 0;
    uint32_t outHeight_ = 0;
    RECT monitorRect_{0, 0, 1920, 1080};
    bool useGpuScaler_ = false;
    bool hasFirstFrame_ = false;
    std::string adapterName_;
};

} // namespace mirror
