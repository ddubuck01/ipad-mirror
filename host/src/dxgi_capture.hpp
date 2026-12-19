#pragma once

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

    // Initializes D3D11 device on the adapter owning the requested output (monitor)
    // and sets up DXGI Desktop Duplication + GPU-resident zero-copy texture.
    bool Initialize(uint32_t outputIndex = 0);

    // Re-creates IDXGIOutputDuplication after DXGI_ERROR_ACCESS_LOST (UAC, display mode change, etc.).
    bool ReinitializeDuplication();

    // Captures the next desktop frame directly in GPU VRAM (zero CPU copies).
    CaptureResult AcquireFrame(uint32_t timeoutMs);

    ID3D11Device* GetDevice() const { return device_.Get(); }
    ID3D11DeviceContext* GetContext() const { return context_.Get(); }
    ID3D11Texture2D* GetGpuTexture() const { return gpuTexture_.Get(); }

    uint32_t GetWidth() const { return width_; }
    uint32_t GetHeight() const { return height_; }
    bool HasFrame() const { return hasFirstFrame_; }
    const std::string& GetAdapterName() const { return adapterName_; }

private:
    bool CreateDuplicationAndTexture();
    void ReleaseDuplication();

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIOutput1> output1_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> gpuTexture_;

    uint32_t outputIndex_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool hasFirstFrame_ = false;
    std::string adapterName_;
};

} // namespace mirror
