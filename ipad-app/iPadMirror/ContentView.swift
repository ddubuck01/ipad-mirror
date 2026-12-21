import SwiftUI
import UIKit

struct ContentView: View {
    @StateObject private var discovery = HostDiscovery()
    @StateObject private var connection = MirrorConnection()
    @StateObject private var savedHosts = SavedHostsStore()

    @AppStorage("lastHostIP") private var manualIP: String = "100.115.130.100"
    @AppStorage("lastHostPort") private var manualPort: String = "9876"

    @State private var showHUD = true
    @State private var fillScreen = false
    @State private var inputEnabled = true
    @State private var fpsMode = false
    @State private var showSoftwareKeyboard = false

    @State private var showingAddHostSheet = false
    @State private var editingHost: SavedHost? = nil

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
        .sheet(isPresented: $showingAddHostSheet) {
            HostEditorSheet(existing: nil) { name, ip, port, icon in
                savedHosts.add(name: name, ip: ip, port: port, icon: icon)
            }
        }
        .sheet(item: $editingHost) { target in
            HostEditorSheet(existing: target) { name, ip, port, icon in
                var updated = target
                updated.name = name
                updated.ip = ip
                updated.port = port
                updated.icon = icon
                savedHosts.update(updated)
            }
        }
    }

    private var launcherView: some View {
        NavigationStack {
            List {
                // 1. Saved Favorite PCs (Home / Office 1-tap connect)
                Section {
                    if savedHosts.hosts.isEmpty {
                        Text("즐겨찾기 PC가 없습니다. 오른쪽 위 + 버튼으로 집/사무실 PC를 추가해 보세요.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                            .padding(.vertical, 6)
                    } else {
                        ForEach(savedHosts.hosts) { host in
                            HStack(spacing: 12) {
                                Button {
                                    manualIP = host.ip
                                    manualPort = String(host.port)
                                    connection.connect(host: host.ip, port: host.port)
                                } label: {
                                    HStack(spacing: 12) {
                                        Image(systemName: host.icon)
                                            .font(.title2)
                                            .foregroundStyle(.blue)
                                            .frame(width: 34)

                                        VStack(alignment: .leading, spacing: 3) {
                                            Text(host.name)
                                                .font(.headline)
                                                .foregroundStyle(.primary)
                                            Text("\(host.ip):\(host.port)")
                                                .font(.caption)
                                                .foregroundStyle(.secondary)
                                        }
                                        Spacer()
                                    }
                                    .contentShape(Rectangle())
                                }
                                .buttonStyle(.plain)

                                Button {
                                    editingHost = host
                                } label: {
                                    Image(systemName: "pencil.circle")
                                        .font(.title3)
                                        .foregroundStyle(.secondary)
                                }
                                .buttonStyle(.borderless)
                            }
                            .padding(.vertical, 4)
                        }
                        .onDelete { offsets in
                            savedHosts.delete(at: offsets)
                        }
                    }

                    Button {
                        showingAddHostSheet = true
                    } label: {
                        Label("새 PC 즐겨찾기 추가 (사무실 PC 등)", systemImage: "plus.circle.fill")
                    }
                } header: {
                    Text("즐겨찾기 PC (탭해서 바로 원격 접속)")
                } footer: {
                    Text("Tailscale 앱을 켜두면 집 PC·사무실 PC 모두 외부에서 탭 한 번으로 접속됩니다.")
                }

                // 2. Direct Connection Status / Errors
                if case .connecting(let msg) = connection.state {
                    Section {
                        HStack(spacing: 12) {
                            ProgressView()
                            Text(msg)
                            Spacer()
                            Button("취소") {
                                connection.disconnect(pauseUsbListening: false)
                            }
                            .buttonStyle(.bordered)
                        }
                    }
                } else if case .failed(let message) = connection.state {
                    Section {
                        Label(message, systemImage: "exclamationmark.triangle.fill")
                            .foregroundStyle(.red)
                    }
                }

                // 3. Direct USB Mode
                Section {
                    HStack(spacing: 12) {
                        Image(systemName: "cable.connector")
                            .font(.title2)
                            .foregroundStyle(connection.isUsbListening ? .green : .secondary)
                            .frame(width: 34)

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
                    Text("USB 케이블 직결 (초저지연)")
                }

                // 4. Manual IP Connect
                Section {
                    HStack {
                        Text("PC 주소")
                            .frame(width: 80, alignment: .leading)
                        TextField("Tailscale / LAN IP (예: 100.x.x.x)", text: $manualIP)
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
                            Image(systemName: "play.fill")
                            Text("입력한 주소로 연결")
                                .fontWeight(.semibold)
                            Spacer()
                        }
                        .padding(.vertical, 4)
                    }
                    .disabled(manualIP.trimmingCharacters(in: .whitespaces).isEmpty)
                } header: {
                    Text("수동 IP 직접 연결")
                }

                // 5. Auto-discovered LAN PCs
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
                                        .frame(width: 34)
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
            }
            .navigationTitle("iPad Mirror (NVENC)")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        showingAddHostSheet = true
                    } label: {
                        Image(systemName: "plus")
                    }
                }
            }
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
                fpsMode: fpsMode,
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
                            fpsMode.toggle()
                        } label: {
                            Label(fpsMode ? "FPS 모드" : "데스크톱",
                                  systemImage: fpsMode ? "scope" : "cursorarrow")
                                .font(.footnote)
                        }
                        .buttonStyle(.bordered)
                        .tint(fpsMode ? .orange : .white)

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

private struct HostEditorSheet: View {
    @Environment(\.dismiss) private var dismiss

    let existing: SavedHost?
    let onSave: (String, String, UInt16, String) -> Void

    @State private var name: String = ""
    @State private var ip: String = ""
    @State private var portText: String = "9876"
    @State private var icon: String = "building.2.fill"

    var body: some View {
        NavigationStack {
            Form {
                Section("빠른 이름 선택") {
                    HStack(spacing: 10) {
                        Button("집 PC") {
                            name = "집 PC"
                            icon = "house.fill"
                        }
                        .buttonStyle(.bordered)

                        Button("사무실 PC") {
                            name = "사무실 PC"
                            icon = "building.2.fill"
                        }
                        .buttonStyle(.bordered)
                    }
                }

                Section("PC 정보") {
                    TextField("이름 (예: 사무실 PC)", text: $name)
                    TextField("Tailscale IP (예: 100.x.x.x)", text: $ip)
                        .keyboardType(.decimalPad)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                    TextField("포트 (기본 9876)", text: $portText)
                        .keyboardType(.numberPad)
                }

                Section("아이콘") {
                    Picker("아이콘", selection: $icon) {
                        ForEach(SavedHost.availableIcons, id: \.symbol) { item in
                            Label(item.label, systemImage: item.symbol).tag(item.symbol)
                        }
                    }
                    .pickerStyle(.segmented)
                }
            }
            .navigationTitle(existing == nil ? "PC 즐겨찾기 추가" : "PC 정보 수정")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("취소") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("저장") {
                        let portNum = UInt16(portText) ?? MirrorProtocol.defaultPort
                        onSave(name, ip, portNum, icon)
                        dismiss()
                    }
                    .disabled(
                        name.trimmingCharacters(in: .whitespaces).isEmpty ||
                        ip.trimmingCharacters(in: .whitespaces).isEmpty
                    )
                }
            }
            .onAppear {
                if let existing {
                    name = existing.name
                    ip = existing.ip
                    portText = String(existing.port)
                    icon = existing.icon
                }
            }
        }
    }
}
