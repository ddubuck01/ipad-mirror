# iPad Mirror — C++20 DXGI + NVENC 제로카피 미러링 앱

Windows PC 화면을 **GPU VRAM 제로카피(Zero-Copy)** 파이프라인으로 캡처·인코딩하여, 네이티브 **iPadOS(SwiftUI + VideoToolbox)** 앱으로 초저지연 스트리밍하는 프로젝트입니다.

---

## 아키텍처 (Zero-Copy Pipeline)

```
[Windows PC - C++20 Host]
  DXGI Desktop Duplication (IDXGIOutputDuplication)
     │  (ID3D11Texture2D, GPU VRAM 상주 · CPU 복사 0 바이트)
     ▼  ID3D11DeviceContext::CopyResource (VRAM→VRAM, ~0.03ms)
  GPU 입력 텍스처 (D3D11_USAGE_DEFAULT, CPUAccessFlags = 0, BGRA8)
     │  NvEncRegisterResource(NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX) 1회 등록
     ▼  NVENC 하드웨어 내부 BGRA→YUV 4:2:0 변환 + H.264 Ultra-Low-Latency 인코딩
  H.264 Annex-B 비트스트림 (IPPP · B-프레임 0 · repeatSPSPPS=1)
     │  TCP (TCP_NODELAY) :9876  +  UDP LAN 자동 검색 비콘 :9877
     ▼
[iPadOS Native App - SwiftUI + VideoToolbox]
  Network.framework (NWConnection, TCP_NODELAY)
     │  Annex-B → AVCC 변환 + CMVideoFormatDescription(SPS/PPS)
     ▼  AVSampleBufferDisplayLayer (DisplayImmediately = true)
  Apple VideoToolbox 하드웨어 H.264 디코딩 → Metal 컴포지터 즉시 출력
```

---

## 프로젝트 구조

- `host/` — Windows C++20 호스트 서버
  - `src/dxgi_capture.hpp/.cpp`: DXGI Desktop Duplication GPU VRAM 캡처
  - `src/nvenc_encoder.hpp/.cpp`: `nvEncodeAPI64.dll` 동적 로드 + DirectX 11 제로카피 H.264 초저지연 인코더
  - `src/stream_server.hpp/.cpp`: 저지연 TCP 스트림 서버 + UDP LAN 자동 검색 비콘 + `IDR1` 키프레임 즉시 요청 처리
  - `src/protocol.hpp`: 20바이트 바이너리 스트림/프레임 프레이밍 프로토콜
  - `third_party/nvenc/nvEncodeAPI.h`: NVIDIA Video Codec SDK 12.2 MIT 라이선스 ABI 헤더
- `ipad-app/` — 네이티브 iPadOS SwiftUI 앱
  - `project.yml`: XcodeGen 프로젝트 명세
  - `iPadMirror/StreamProtocol.swift`: 바이너리 프로토콜 파서 + UDP LAN PC 자동 검색
  - `iPadMirror/H264StreamDecoder.swift`: Annex-B → AVCC 변환 및 VideoToolbox / `AVSampleBufferDisplayLayer` 하드웨어 디코더
  - `iPadMirror/MirrorConnection.swift`: `Network.framework` 저지연 TCP 수신 클라이언트
  - `iPadMirror/DisplayLayerView.swift`: `AVSampleBufferDisplayLayer` 기반 무지연 비디오 뷰
  - `iPadMirror/ContentView.swift`: PC 자동 검색 목록, 수동 IP 연결, 전체 화면 미러링 및 플로팅 HUD
- `win-client/` — 네이티브 Windows 노트북 클라이언트 (`WinMirrorClient.exe`, 단일 실행 파일)
  - `src/video_pipeline.hpp/.cpp`: Media Foundation H.264 저지연 DXVA 하드웨어 디코딩 + Direct3D 11 VideoProcessor NV12→BGRA 렌더링
  - `src/wasapi_player.hpp/.cpp`: WASAPI 초저지연 PCM16 오디오 출력 (자동 리샘플링 및 지연 방지 버퍼 캡)
  - `src/stream_client.hpp/.cpp`: Winsock2 저지연 TCP 수신 + 원격 마우스/키보드/휠 입력 전송
  - `src/saved_hosts.hpp/.cpp` & `src/host_discovery.hpp/.cpp`: Tailscale/LAN 즐겨찾기 PC 저장 및 UDP LAN 자동 검색
  - `src/main.cpp`: HiDPI 대응 Win32 런처 + 테두리 없는 전체화면 미러링 창
- `tools/verify_stream.py` — PC 로컬 루프백 프로토콜 및 H.264 NAL(SPS/PPS/IDR/P) 검증 스크립트

---

## 1. Windows C++ 호스트 빌드 및 실행 (`ipad_mirror_host.exe`)

그래픽카드 종류에 관계없이 모든 Windows 10/11 PC(집 PC · 사무실 PC)에서 자동으로 최적의 파이프라인을 선택해 작동합니다.
- **인코더 자동 전환 순서**: `NVIDIA NVENC (제로카피)` → `Intel QuickSync / AMD AMF (Media Foundation HW)` → `Windows 내장 H.264 소프트웨어 인코더`
- **화면 캡처 자동 전환**: `DXGI Desktop Duplication` → (미지원 환경/RDP/도킹 스테이션 등) `GDI + 커서 캡처`
- **단일 실행 파일**: 정적 CRT(`/MT`) 빌드로 별도 Visual C++ 런타임 설치 없이 바로 실행됩니다.

### 다운로드 (GitHub Actions)
GitHub 저장소 상단 **Actions → Build Windows Host → 최신 실행 → Artifacts (`iPadMirrorHost-exe`)** 에서 `ipad_mirror_host.exe`를 내려받아 바로 실행합니다.

### 직접 빌드 (MSVC 또는 LLVM-MinGW)
```powershell
cd host
cmake -S . -B build -A x64
cmake --build build --config Release
# 결과물: host\build\Release\ipad_mirror_host.exe
```

### 실행 예시
```powershell
# 기본 실행 (자동 인코더 선택, 0번 모니터, 60fps, 12Mbps, Tailscale + 로컬 TCP 9876)
.\ipad_mirror_host.exe

# 사무실 PC 저사양/내장그래픽 권장 옵션 (1080p, 30fps, 8Mbps)
.\ipad_mirror_host.exe --width 1920 --height 1080 --fps 30 --bitrate 8

# 인코더 수동 지정 (auto | nvenc | mf-hw | mf-sw)
.\ipad_mirror_host.exe --encoder auto
```

### Windows 방화벽 허용 (최초 1회, 관리자 PowerShell)
```powershell
New-NetFirewallRule -DisplayName "iPad Mirror TCP" -Direction Inbound -Protocol TCP -LocalPort 9876 -Action Allow
New-NetFirewallRule -DisplayName "iPad Mirror UDP Discovery" -Direction Inbound -Protocol UDP -LocalPort 9877 -Action Allow
```

---

## 2. iPadOS 네이티브 앱 빌드 및 설치 (Mac + Xcode)

`ipad-app/` 폴더를 Mac으로 복사한 뒤 아래 방법 중 하나로 Xcode 프로젝트를 열어 아이패드에 설치합니다.

### 방법 A: XcodeGen 사용 (권장, 1줄 생성)
```bash
brew install xcodegen
cd ipad-app
xcodegen generate
open iPadMirror.xcodeproj
```

### 방법 B: Xcode에서 직접 생성
1. Xcode → **New Project** → **iOS App** (Interface: SwiftUI, Language: Swift, Name: `iPadMirror`, Deployment Target: iPadOS 16.0+)
2. `ipad-app/iPadMirror/` 안의 `.swift` 파일들과 `Info.plist`를 프로젝트에 추가
3. **Signing & Capabilities**에서 본인 Apple ID(Personal Team) 선택 후 USB로 연결된 iPad 선택 → **Run (⌘R)**

---

## 3. Windows 노트북 네이티브 클라이언트 (`WinMirrorClient.exe`)

외부 런타임/DLL 설치가 필요 없는 단일 실행 파일입니다. 데스크탑 호스트(`ipad_mirror_host.exe`)와 동일한 Tailscale IP(`100.x.x.x:9876`) 또는 LAN IP로 바로 연결할 수 있습니다.

### 다운로드 (GitHub Actions)
GitHub 저장소 상단 **Actions → Build Windows Client → 최신 실행 → Artifacts (`WinMirrorClient-exe`)** 에서 `WinMirrorClient.exe`를 내려받아 바로 실행합니다.

### 직접 빌드 (Windows MSVC)
```powershell
cmake -S win-client -B win-client/build -A x64
cmake --build win-client/build --config Release
# 결과물: win-client\build\Release\WinMirrorClient.exe
```

### 바로 접속 CLI 옵션 예시
```powershell
.\WinMirrorClient.exe 100.115.130.100 --fullscreen
```

### 스트리밍 중 단축키
- `Ctrl + Alt + Enter`: 테두리 없는 전체화면 전환
- `Ctrl + Alt + M`: PC 소리 음소거 전환
- `Ctrl + Alt + I`: 원격 마우스/키보드 입력 켜기/끄기
- `Ctrl + Alt + R`: 화면 새로고침(IDR 키프레임 즉시 요청)
- `Ctrl + Alt + Q`: 연결 해제

---

## 4. 프로토콜 요약 (Big-Endian)

| 패킷 | 크기 | 구성 |
|---|---|---|
| `StreamHeader` (최초 1회) | 20 B | `"IMIR"` (4B) + `version=1` (2B) + `codec=1` (2B) + `width` (4B) + `height` (4B) + `fps` (4B) |
| `FrameHeader` (프레임마다) | 20 B | `"FRM1"` (4B) + `flags` (4B, bit0=IDR) + `timestampUs` (8B) + `payloadSize` (4B) + `[H.264 Annex-B]` |
| `AudioHeader` (오디오마다) | 20 B | `"AUD1"` (4B) + `(sampleRate<<8)\|channels` (4B) + `timestampUs` (8B) + `payloadSize` (4B) + `[PCM16 LE]` |
| `IDR Request` (Client → PC) | 4 B | `"IDR1"` (즉시 SPS+PPS+IDR 키프레임 강제 출력) |
