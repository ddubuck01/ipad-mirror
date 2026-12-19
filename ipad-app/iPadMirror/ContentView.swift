import SwiftUI
import UIKit

struct ContentView: View {
    @StateObject private var discovery = HostDiscovery()
    @StateObject private var connection = MirrorConnection()

    @AppStorage("lastHostIP") private var manualIP: String = ""
    @AppStorage("lastHostPort") private var manualPort: String = "9876"

    @State private var showHUD = true
    @State private var fillScreen = false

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
            }
        }
    }

    private var launcherView: some View {
        NavigationStack {
            List {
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
                            Text("PC와 USB 케이블로 연결하고 ipad_mirror_host.exe를 실행하면 자동으로 미러링이 시작됩니다.")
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
                    Text("USB 케이블 직결 (초저지연 · 추천)")
                }

                Section {
                    if discovery.hosts.isEmpty {
                        HStack(spacing: 12) {
                            ProgressView()
                            Text("같은 Wi-Fi의 Windows PC 호스트를 검색하는 중...")
                                .foregroundStyle(.secondary)
                        }
                        .padding(.vertical, 8)
                    } else {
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
                    }
                } header: {
                    Text("Wi-Fi / LAN 자동 검색된 PC")
                }

                Section {
                    HStack {
                        Text("PC IP 주소")
                            .frame(width: 90, alignment: .leading)
                        TextField("예: 192.168.0.10", text: $manualIP)
                            .keyboardType(.decimalPad)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                    }
                    HStack {
                        Text("포트")
                            .frame(width: 90, alignment: .leading)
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
                                Image(systemName: "play.fill")
                                Text("네트워크 수동 연결")
                                    .fontWeight(.semibold)
                            }
                            Spacer()
                        }
                        .padding(.vertical, 4)
                    }
                    .disabled(manualIP.trimmingCharacters(in: .whitespaces).isEmpty)
                } header: {
                    Text("수동 IP 연결")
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
                .contentShape(Rectangle())
                .onTapGesture {
                    withAnimation(.easeInOut(duration: 0.2)) {
                        showHUD.toggle()
                    }
                }

            if showHUD {
                VStack {
                    HStack(spacing: 16) {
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
                            fillScreen.toggle()
                        } label: {
                            Label(fillScreen ? "원본 비율" : "화면 채우기",
                                  systemImage: fillScreen ? "arrow.down.right.and.arrow.up.left" : "arrow.up.left.and.arrow.down.right")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button {
                            connection.requestKeyframe()
                        } label: {
                            Label("화면 갱신", systemImage: "arrow.clockwise")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(.white)

                        Button(role: .destructive) {
                            connection.disconnect(pauseUsbListening: true)
                        } label: {
                            Label("종료", systemImage: "xmark.circle.fill")
                                .font(.footnote)
                        }
                        .buttonStyle(.borderedProminent)
                    }
                    .padding(.horizontal, 16)
                    .padding(.vertical, 10)
                    .background(.ultraThinMaterial.opacity(0.9), in: Capsule())
                    .padding(.top, 16)
                    .padding(.horizontal, 20)

                    Spacer()
                }
                .transition(.opacity)
            }
        }
        .statusBarHidden(!showHUD)
        .persistentSystemOverlays(.hidden)
    }
}
