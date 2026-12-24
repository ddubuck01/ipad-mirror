#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "com_ptr.hpp"

namespace mirror {

// Ultra-low-latency Windows Media Foundation H.264 decoder (D3D11 DXVA hardware acceleration
// with automatic software fallback) + Direct3D 11 VideoProcessor NV12->BGRA swapchain renderer.
class VideoPipeline {
public:
    ~VideoPipeline();

    bool Initialize(HWND hwnd, uint32_t streamWidth, uint32_t streamHeight, uint32_t fps);
    void Shutdown();

    void Resize(uint32_t clientWidth, uint32_t clientHeight);
    void SetFillScreen(bool fill);
    bool IsFillScreen() const;
    bool IsHardwareAccelerated() const { return hwAccel_; }

    // Decodes an H.264 Annex-B access unit and presents immediately to the swapchain.
    // Returns false if a decode error occurred and the caller should request a fresh IDR keyframe.
    bool DecodeAndPresent(const uint8_t* annexBData, size_t size, uint64_t timestampUs, bool isKeyframe);

    // Maps window client coordinates to normalized [0..65535] coordinates on the host monitor.
    bool MapClientPointToNormalized(int clientX, int clientY, uint16_t& normX, uint16_t& normY) const;

    // Clears the swapchain to pure black (used before the first frame arrives).
    void ClearBlack();

private:
    bool CreateD3DAndSwapChain(HWND hwnd, uint32_t width, uint32_t height);
    bool CreateDecoder(uint32_t width, uint32_t height, uint32_t fps);
    bool ConfigureDecoderOutputType();
    bool DrainAndRender();
    bool EnsureVideoProcessor(uint32_t inputW, uint32_t inputH, uint32_t outputW, uint32_t outputH);
    bool EnsureSoftwareUploadTextures(uint32_t width, uint32_t height);
    bool RenderNv12Texture(ID3D11Texture2D* nv12Texture, UINT arraySlice);
    void ComputeLayoutRects(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
                            RECT& outSrcRect, RECT& outDstRect) const;

    mutable std::mutex mutex_;
    bool mfStarted_ = false;
    bool initialized_ = false;
    bool hwAccel_ = false;
    bool mftProvidesSamples_ = false;
    bool waitingForKeyframe_ = true;
    bool fillScreen_ = false;

    uint32_t streamWidth_ = 0;
    uint32_t streamHeight_ = 0;
    uint32_t fps_ = 60;

    uint32_t codedWidth_ = 0;
    uint32_t codedHeight_ = 0;
    uint32_t displayWidth_ = 0;
    uint32_t displayHeight_ = 0;
    int32_t defaultStride_ = 0;

    uint32_t swapWidth_ = 0;
    uint32_t swapHeight_ = 0;

    uint32_t vpInputW_ = 0;
    uint32_t vpInputH_ = 0;
    uint32_t vpOutputW_ = 0;
    uint32_t vpOutputH_ = 0;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;

    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    UINT dxgiResetToken_ = 0;
    ComPtr<IMFTransform> decoder_;

    // Software fallback upload textures (only allocated if DXVA is unavailable)
    uint32_t swTexW_ = 0;
    uint32_t swTexH_ = 0;
    ComPtr<ID3D11Texture2D> swStagingTex_;
    ComPtr<ID3D11Texture2D> swGpuTex_;
};

} // namespace mirror
