import SwiftUI
import UIKit

struct ContentView: View {
    @StateObject private var discovery = HostDiscovery()
    @StateObject private var connection = MirrorConnection()

    @AppStorage("lastHostIP") private var manualIP: String = "100.115.130.100"
    @AppStorage("lastHostPort") private var manualPort: String = "9876"

    @State private var showHUD = true
    @State private var fillScreen = false
    @State private var inputEnabled = true
    @State private var showSoftwareKeyboard = false

    private var isStreamingViewActive: Bool {
        if case .streaming = connection.state { return true }
        return false
    }

    var body: some View {
        Group {
            if isStreamingViewActive {
                streamingView
            } else {
                launcherView
            }
        }
        .onAppear {
            discovery.start()
            let portNum = UInt16(manualPort) ?? MirrorProtocol.defaultPort
            connection.startUsbListening(port: portNum)
        }
        .onDisappear {
            discovery.stop()
            UIApplication.shared.isIdleTimerDisabled = false
        }
        .onChange(of: isStreamingViewActive) { active in
            UIApplication.shared.isIdleTimerDisabled = active
            if active {
                showHUD = true
                showSoftwareKeyboard = false
            }
        }
    }

    private var launcherView: some View {
        NavigationStack {
            List {
                Section {
                    HStack {
                        Text("PC 주소")
                            .frame(width: 80, alignment: .leading)
                        TextField("Tailscale IP (예: 100.x.x.x)", text: $manualIP)
                            .keyboardType(.decimalPad)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                    }
                    HStack {
                        Text("포트")
                            .frame(width: 80, alignment: .leading)
                        TextField("9876", text: $manualPort)
                            .keyboardType(.numberPad)
                    }
                    Button {
                        let portNum = UInt16(manualPort) ?? MirrorProtocol.defaultPort
                        connection.connect(host: manualIP, port: portNum)
                    } label: {
                        HStack {
                            Spacer()
                            if case .connecting(let msg) = connection.state {
                                ProgressView()
                                    .padding(.trailing, 8)
                                Text(msg)
                            } else {
                                Image(systemName: "globe")
                                Text("원격 연결 (Tailscale / Wi-Fi)")
                                    .fontWeight(.semibold)
                            }
                            Spacer()
                        }
                        .padding(.vertical, 4)
                    }
                    .disabled(manualIP.trimmingCharacters(in: .whitespaces).isEmpty)
                } header: {
                    Text("외부 / 무선 원격 연결 (Tailscale VPN 추천)")
                } footer: {
                    Text("iPad에 Tailscale 앱을 켜두면 카페 Wi-Fi나 5G에서도 집 PC로 안전하게 원격 접속 및 키보드·마우스 제어가 가능합니다.")
                }

                Section {
                    HStack(spacing: 12) {
                        Image(systemName: "cable.connector")
                            .font(.title2)
                            .foregroundStyle(connection.isUsbListening ? .green : .secondary)
                            .frame(width: 36)

                        VStack(alignment: .leading, spacing: 4) {
                            HStack(spacing: 6) {
                                Circle()
                                    .fill(connection.isUsbListening ? .green : .orange)
                                    .frame(width: 8, height: 8)
                                Text(connection.isUsbListening ? "USB 직결 대기 중 (포트 \(manualPort))" : "USB 직결 대기 중지됨")
                                    .font(.headline)
                            }
                            Text("PC와 USB 케이블로 연결하고 호스트를 실행하면 자동으로 미러링이 시작됩니다.")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                    .padding(.vertical, 4)

                    Button {
                        if connection.isUsbListening {
                            connection.stopUsbListening()
                        } else {
                            let portNum = UInt16(manualPort) ?? MirrorProtocol.defaultPort
                            connection.startUsbListening(port: portNum)
                        }
                    } label: {
                        HStack {
                            Spacer()
                            Image(systemName: connection.isUsbListening ? "pause.circle" : "cable.connector")
                            Text(connection.isUsbListening ? "USB 대기 중지" : "USB 직결 대기 시작")
                                .fontWeight(.semibold)
                            Spacer()
                        }
                        .padding(.vertical, 2)
                    }
                } header: {
                    Text("USB 케이블 직결 (집에서 초저지연)")
                }

                if !discovery.hosts.isEmpty {
                    Section {
                        ForEach(discovery.hosts) { host in
                            Button {
                                manualIP = host.ip
                                manualPort = String(host.port)
                                connection.connect(host: host.ip, port: host.port)
                            } label: {
                                HStack {
                                    Image(systemName: "desktopcomputer")
                                        .font(.title2)
                                        .foregroundStyle(.blue)
                                        .frame(width: 36)
                                    VStack(alignment: .leading, spacing: 3) {
                                        Text(host.name)
                                            .font(.headline)
                                            .foregroundStyle(.primary)
                                        Text("\(host.ip):\(host.port) · \(host.width)×\(host.height) @ \(host.fps)fps")
                                            .font(.caption)
                                            .foregroundStyle(.secondary)
                                    }
                                    Spacer()
                                    Image(systemName: "chevron.right")
                                        .foregroundStyle(.tertiary)
                                }
                                .padding(.vertical, 4)
                            }
                        }
                    } header: {
                        Text("같은 Wi-Fi에서 자동 검색된 PC")
                    }
                }

                if case .failed(let message) = connection.state {
                    Section {
                        Label(message, systemImage: "exclamationmark.triangle.fill")
                            .foregroundStyle(.red)
                    }
                }
            }
            .navigationTitle("iPad Mirror (NVENC)")
        }
    }

    private var streamingView: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            DisplayLayerView(connection: connection, fillScreen: fillScreen)
                .ignoresSafeArea()

            RemoteInputOverlay(
                connection: connection,
                videoWidth: connection.streamWidth,
                videoHeight: connection.streamHeight,
                fillScreen: fillScreen,
                inputEnabled: inputEnabled,
                showSoftwareKeyboard: $showSoftwareKeyboard
            )
            .ignoresSafeArea()

            if showHUD {
                VStack {
                    HStack(spacing: 10) {
                        HStack(spacing: 8) {
                            Circle()
                                .fill(.green)
                                .frame(width: 8, height: 8)
                            Text("\(connection.streamWidth)×\(connection.streamHeight)")
                                .fontWeight(.semibold)
                            Text(String(format: "%.0f fps", connection.currentFps))
                            Text(String(format: "%.1f Mbps", connection.bitrateMbps))
                        }
                        .font(.system(.footnote, design: .monospaced))
                        .foregroundStyle(.white)

                        Spacer()

                        Button {
                            connection.toggleAudioMute()
                        } label: {
                            Image(systemName: connection.isAudioMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(connection.isAudioMuted ? .gray : .white)

                        Button {
                            inputEnabled.toggle()
                        } label: {
                            Label(inputEnabled ? "제어 ON" : "보기 전용",
                                  systemImage: inputEnabled ? "cursorarrow.click.2" : "eye")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(inputEnabled ? .green : .gray)

                        Button {
                            showSoftwareKeyboard.toggle()
                        } label: {
                            Label("키보드", systemImage: "keyboard")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button {
                            fillScreen.toggle()
                        } label: {
                            Image(systemName: fillScreen ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button {
                            connection.requestKeyframe()
                        } label: {
                            Image(systemName: "arrow.clockwise")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button {
                            withAnimation(.easeInOut(duration: 0.2)) {
                                showHUD = false
                            }
                        } label: {
                            Image(systemName: "chevron.up")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button(role: .destructive) {
                            showSoftwareKeyboard = false
                            connection.disconnect(pauseUsbListening: true)
                        } label: {
                            Label("종료", systemImage: "xmark.circle.fill")
                                .font(.footnote)
                        }
                        .buttonStyle(.borderedProminent)
                    }
                    .padding(.horizontal, 14)
                    .padding(.vertical, 8)
                    .background(.ultraThinMaterial.opacity(0.92), in: Capsule())
                    .padding(.top, 12)
                    .padding(.horizontal, 16)

                    Spacer()
                }
                .transition(.opacity)
            } else {
                // Minimal corner button to reopen HUD without interfering with remote mouse clicks
                VStack {
                    HStack {
                        Spacer()
                        Button {
                            withAnimation(.easeInOut(duration: 0.2)) {
                                showHUD = true
                            }
                        } label: {
                            Image(systemName: "slider.horizontal.3")
                                .font(.footnote)
                                .foregroundStyle(.white.opacity(0.85))
                                .padding(10)
                                .background(.black.opacity(0.45), in: Circle())
                        }
                        .padding(.top, 12)
                        .padding(.trailing, 16)
                    }
                    Spacer()
                }
            }
        }
        .statusBarHidden(!showHUD)
        .persistentSystemOverlays(.hidden)
    }
}
