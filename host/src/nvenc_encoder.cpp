#include "nvenc_encoder.hpp"

#include <cstdio>
#include <cstring>

namespace mirror {

namespace {

using PFN_NvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

const char* NvencStatusToString(NVENCSTATUS st) {
    switch (st) {
        case NV_ENC_SUCCESS: return "NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE: return "NV_ENC_ERR_NO_ENCODE_DEVICE";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE: return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE: return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
        case NV_ENC_ERR_INVALID_DEVICE: return "NV_ENC_ERR_INVALID_DEVICE";
        case NV_ENC_ERR_DEVICE_NOT_EXIST: return "NV_ENC_ERR_DEVICE_NOT_EXIST";
        case NV_ENC_ERR_INVALID_PTR: return "NV_ENC_ERR_INVALID_PTR";
        case NV_ENC_ERR_INVALID_EVENT: return "NV_ENC_ERR_INVALID_EVENT";
        case NV_ENC_ERR_INVALID_PARAM: return "NV_ENC_ERR_INVALID_PARAM";
        case NV_ENC_ERR_INVALID_CALL: return "NV_ENC_ERR_INVALID_CALL";
        case NV_ENC_ERR_OUT_OF_MEMORY: return "NV_ENC_ERR_OUT_OF_MEMORY";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED: return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
        case NV_ENC_ERR_UNSUPPORTED_PARAM: return "NV_ENC_ERR_UNSUPPORTED_PARAM";
        case NV_ENC_ERR_LOCK_BUSY: return "NV_ENC_ERR_LOCK_BUSY";
        case NV_ENC_ERR_NOT_ENOUGH_BUFFER: return "NV_ENC_ERR_NOT_ENOUGH_BUFFER";
        case NV_ENC_ERR_INVALID_VERSION: return "NV_ENC_ERR_INVALID_VERSION";
        case NV_ENC_ERR_MAP_FAILED: return "NV_ENC_ERR_MAP_FAILED";
        case NV_ENC_ERR_NEED_MORE_INPUT: return "NV_ENC_ERR_NEED_MORE_INPUT";
        case NV_ENC_ERR_ENCODER_BUSY: return "NV_ENC_ERR_ENCODER_BUSY";
        case NV_ENC_ERR_GENERIC: return "NV_ENC_ERR_GENERIC";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: return "NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY";
        case NV_ENC_ERR_UNIMPLEMENTED: return "NV_ENC_ERR_UNIMPLEMENTED";
        case NV_ENC_ERR_RESOURCE_REGISTER_FAILED: return "NV_ENC_ERR_RESOURCE_REGISTER_FAILED";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED: return "NV_ENC_ERR_RESOURCE_NOT_REGISTERED";
        case NV_ENC_ERR_RESOURCE_NOT_MAPPED: return "NV_ENC_ERR_RESOURCE_NOT_MAPPED";
        default: return "NV_ENC_ERR_UNKNOWN";
    }
}

} // namespace

NvencEncoder::~NvencEncoder() {
    Shutdown();
    if (nvencModule_) {
        FreeLibrary(nvencModule_);
        nvencModule_ = nullptr;
    }
}

bool NvencEncoder::LoadNvencLibrary() {
    if (nvencModule_) {
        return true;
    }

#if defined(_WIN64)
    nvencModule_ = LoadLibraryW(L"nvEncodeAPI64.dll");
#else
    nvencModule_ = LoadLibraryW(L"nvEncodeAPI.dll");
#endif
    if (!nvencModule_) {
        std::fprintf(stderr, "[NVENC] Failed to load nvEncodeAPI64.dll (Win32 error %lu).\n", GetLastError());
        return false;
    }

    auto getMaxVersion = reinterpret_cast<PFN_NvEncodeAPIGetMaxSupportedVersion>(
        GetProcAddress(nvencModule_, "NvEncodeAPIGetMaxSupportedVersion"));
    auto createInstance = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
        GetProcAddress(nvencModule_, "NvEncodeAPICreateInstance"));

    if (!getMaxVersion || !createInstance) {
        std::fprintf(stderr, "[NVENC] Failed to resolve NVENC entry points.\n");
        return false;
    }

    uint32_t driverVer = 0;
    NVENCSTATUS st = getMaxVersion(&driverVer);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] NvEncodeAPIGetMaxSupportedVersion failed: %s\n", NvencStatusToString(st));
        return false;
    }

    uint32_t currentVer = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (currentVer > driverVer) {
        std::fprintf(stderr, "[NVENC] Driver NVENC API %u.%u is older than required %u.%u. Please update NVIDIA drivers.\n",
                     driverVer >> 4, driverVer & 0xF, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        return false;
    }

    std::memset(&nvenc_, 0, sizeof(nvenc_));
    nvenc_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    st = createInstance(&nvenc_);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] NvEncodeAPICreateInstance failed: %s\n", NvencStatusToString(st));
        return false;
    }

    std::printf("[NVENC] Loaded nvEncodeAPI64.dll (Driver max API %u.%u, using SDK %u.%u)\n",
                driverVer >> 4, driverVer & 0xF, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
    return true;
}

bool NvencEncoder::Initialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* /*d3dContext*/,
                              ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) {
    Shutdown();

    if (!d3dDevice || !gpuInputTexture) {
        std::fprintf(stderr, "[NVENC] Invalid D3D11 device or GPU texture.\n");
        return false;
    }

    if (!LoadNvencLibrary()) {
        return false;
    }

    cfg_ = cfg;
    frameIdx_ = 0;

    // 1. Open NVENC session bound directly to the DXGI Capture ID3D11Device.
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sessionParams{};
    sessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sessionParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sessionParams.device = d3dDevice;
    sessionParams.apiVersion = NVENCAPI_VERSION;

    NVENCSTATUS st = nvenc_.nvEncOpenEncodeSessionEx(&sessionParams, &encoder_);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncOpenEncodeSessionEx failed: %s (%d)\n", NvencStatusToString(st), st);
        return false;
    }

    // 2. Fetch ultra-low-latency H.264 preset configuration (P3: crisp text + ~1ms encode on RTX).
    const GUID codecGuid = NV_ENC_CODEC_H264_GUID;
    const GUID presetGuid = NV_ENC_PRESET_P3_GUID;
    const NV_ENC_TUNING_INFO tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    NV_ENC_PRESET_CONFIG presetConfig{};
    presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
    presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;

    st = nvenc_.nvEncGetEncodePresetConfigEx(encoder_, codecGuid, presetGuid, tuningInfo, &presetConfig);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncGetEncodePresetConfigEx failed: %s (%d)\n", NvencStatusToString(st), st);
        Shutdown();
        return false;
    }

    encodeConfig_ = presetConfig.presetCfg;
    encodeConfig_.version = NV_ENC_CONFIG_VER;
    encodeConfig_.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
    encodeConfig_.gopLength = cfg_.gopLength;
    encodeConfig_.frameIntervalP = 1; // IPPP... zero B-frames -> zero reorder latency for VideoToolbox
    encodeConfig_.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    // Rate control: CBR with tight VBV for low latency & smooth Wi-Fi delivery
    encodeConfig_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    encodeConfig_.rcParams.averageBitRate = cfg_.bitrateBps;
    encodeConfig_.rcParams.maxBitRate = cfg_.bitrateBps;
    encodeConfig_.rcParams.vbvBufferSize = (cfg_.bitrateBps / (cfg_.fps > 0 ? cfg_.fps : 60)) * 2;
    encodeConfig_.rcParams.vbvInitialDelay = encodeConfig_.rcParams.vbvBufferSize;
    encodeConfig_.rcParams.zeroReorderDelay = 1;
    encodeConfig_.rcParams.lowDelayKeyFrameScale = 1;

    // H.264 specific config tailored for Apple VideoToolbox hardware decoding
    auto& h264 = encodeConfig_.encodeCodecConfig.h264Config;
    h264.idrPeriod = cfg_.gopLength;
    h264.repeatSPSPPS = 1; // Emit SPS+PPS before every IDR so iPad can lock on immediately
    h264.chromaFormatIDC = 1; // 4:2:0 (hardware decoded by iPad VideoToolbox)
    h264.sliceMode = 0;
    h264.sliceModeData = 0;
    h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
    h264.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    h264.h264VUIParameters.videoFullRangeFlag = 0;
    h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
    h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;

    std::memset(&initParams_, 0, sizeof(initParams_));
    initParams_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams_.encodeGUID = codecGuid;
    initParams_.presetGUID = presetGuid;
    initParams_.encodeWidth = cfg_.width;
    initParams_.encodeHeight = cfg_.height;
    initParams_.darWidth = cfg_.width;
    initParams_.darHeight = cfg_.height;
    initParams_.frameRateNum = cfg_.fps;
    initParams_.frameRateDen = 1;
    initParams_.enablePTD = 1;
    initParams_.enableEncodeAsync = 0; // Synchronous immediate output
    initParams_.tuningInfo = tuningInfo;
    initParams_.encodeConfig = &encodeConfig_;

    st = nvenc_.nvEncInitializeEncoder(encoder_, &initParams_);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncInitializeEncoder failed: %s (%d)\n", NvencStatusToString(st), st);
        Shutdown();
        return false;
    }

    // 3. Register the DXGI GPU-resident BGRA ID3D11Texture2D ONCE (zero-copy input!).
    //    DXGI_FORMAT_B8G8R8A8_UNORM maps directly to NV_ENC_BUFFER_FORMAT_ARGB;
    //    NVENC performs BGRA -> YUV 4:2:0 conversion directly in hardware/GPU VRAM.
    NV_ENC_REGISTER_RESOURCE regRes{};
    regRes.version = NV_ENC_REGISTER_RESOURCE_VER;
    regRes.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    regRes.width = cfg_.width;
    regRes.height = cfg_.height;
    regRes.pitch = 0; // Must be 0 for DirectX textures
    regRes.resourceToRegister = gpuInputTexture;
    regRes.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;
    regRes.bufferUsage = NV_ENC_INPUT_IMAGE;

    st = nvenc_.nvEncRegisterResource(encoder_, &regRes);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncRegisterResource (DX11 zero-copy) failed: %s (%d)\n",
                     NvencStatusToString(st), st);
        Shutdown();
        return false;
    }
    registeredResource_ = regRes.registeredResource;

    // 4. Allocate output bitstream buffer.
    NV_ENC_CREATE_BITSTREAM_BUFFER createBuf{};
    createBuf.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = nvenc_.nvEncCreateBitstreamBuffer(encoder_, &createBuf);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncCreateBitstreamBuffer failed: %s (%d)\n",
                     NvencStatusToString(st), st);
        Shutdown();
        return false;
    }
    bitstreamBuffer_ = createBuf.bitstreamBuffer;

    std::printf("[NVENC] Initialized H.264 Ultra-Low-Latency Zero-Copy (%ux%u @ %ufps, %.1f Mbps)\n",
                cfg_.width, cfg_.height, cfg_.fps, static_cast<double>(cfg_.bitrateBps) / 1e6);
    return true;
}

bool NvencEncoder::Reinitialize(ID3D11Device* d3dDevice, ID3D11DeviceContext* d3dContext,
                                ID3D11Texture2D* gpuInputTexture, const EncoderConfig& cfg) {
    return Initialize(d3dDevice, d3dContext, gpuInputTexture, cfg);
}

EncodeStatus NvencEncoder::Encode(bool forceIdr, uint64_t timestampUs, EncodedPacket& outPacket) {
    if (!encoder_ || !registeredResource_ || !bitstreamBuffer_) {
        return EncodeStatus::Error;
    }

    // Map the registered GPU texture directly for this encode pass (no CPU transfer).
    NV_ENC_MAP_INPUT_RESOURCE mapRes{};
    mapRes.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapRes.registeredResource = registeredResource_;

    NVENCSTATUS st = nvenc_.nvEncMapInputResource(encoder_, &mapRes);
    if (st != NV_ENC_SUCCESS) {
        std::fprintf(stderr, "[NVENC] nvEncMapInputResource failed: %s (%d)\n", NvencStatusToString(st), st);
        return EncodeStatus::Error;
    }

    NV_ENC_PIC_PARAMS picParams{};
    picParams.version = NV_ENC_PIC_PARAMS_VER;
    picParams.inputWidth = cfg_.width;
    picParams.inputHeight = cfg_.height;
    picParams.inputPitch = 0;
    picParams.inputBuffer = mapRes.mappedResource;
    picParams.outputBitstream = bitstreamBuffer_;
    picParams.bufferFmt = mapRes.mappedBufferFmt;
    picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picParams.frameIdx = frameIdx_++;
    picParams.inputTimeStamp = timestampUs;
    picParams.inputDuration = (cfg_.fps > 0) ? (1'000'000ULL / cfg_.fps) : 16666ULL;
    if (forceIdr) {
        picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    st = nvenc_.nvEncEncodePicture(encoder_, &picParams);
    if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
        std::fprintf(stderr, "[NVENC] nvEncEncodePicture failed: %s (%d)\n", NvencStatusToString(st), st);
        nvenc_.nvEncUnmapInputResource(encoder_, mapRes.mappedResource);
        return EncodeStatus::Error;
    }

    EncodeStatus result = EncodeStatus::NeedMoreInput;
    if (st == NV_ENC_SUCCESS) {
        NV_ENC_LOCK_BITSTREAM lock{};
        lock.version = NV_ENC_LOCK_BITSTREAM_VER;
        lock.outputBitstream = bitstreamBuffer_;

        NVENCSTATUS lockSt = nvenc_.nvEncLockBitstream(encoder_, &lock);
        if (lockSt == NV_ENC_SUCCESS) {
            const auto* src = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
            outPacket.data.assign(src, src + lock.bitstreamSizeInBytes);
            outPacket.timestampUs = lock.outputTimeStamp;
            outPacket.isKeyframe = (lock.pictureType == NV_ENC_PIC_TYPE_IDR);
            result = !outPacket.data.empty() ? EncodeStatus::Encoded : EncodeStatus::NeedMoreInput;
            nvenc_.nvEncUnlockBitstream(encoder_, bitstreamBuffer_);
        } else {
            std::fprintf(stderr, "[NVENC] nvEncLockBitstream failed: %s (%d)\n", NvencStatusToString(lockSt), lockSt);
            result = EncodeStatus::Error;
        }
    }

    nvenc_.nvEncUnmapInputResource(encoder_, mapRes.mappedResource);
    return result;
}

void NvencEncoder::Shutdown() {
    if (!encoder_) {
        return;
    }
    if (bitstreamBuffer_) {
        nvenc_.nvEncDestroyBitstreamBuffer(encoder_, bitstreamBuffer_);
        bitstreamBuffer_ = nullptr;
    }
    if (registeredResource_) {
        nvenc_.nvEncUnregisterResource(encoder_, registeredResource_);
        registeredResource_ = nullptr;
    }
    nvenc_.nvEncDestroyEncoder(encoder_);
    encoder_ = nullptr;
}

} // namespace mirror
