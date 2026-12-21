import Foundation
import AVFoundation
import Network

enum ConnectionState: Equatable {
    case disconnected
    case connecting(String)
    case streaming
    case failed(String)
}

private struct StreamError: Error {
    let message: String
}

/// Dedicated background network & decode engine (strictly serialized on `netQueue`).
/// Supports both direct USB incoming tunnels (via Apple usbmuxd -> NWListener)
/// and outgoing LAN/Wi-Fi TCP connections (NWConnection).
private final class StreamClientEngine {
    let decoder = H264StreamDecoder()
    let audioPlayer = AudioStreamPlayer()

    var onStateChange: ((ConnectionState) -> Void)?
    var onStreamHeader: ((Int, Int, Int) -> Void)?
    var onStats: ((Double, Double) -> Void)?
    var onUsbListeningChange: ((Bool) -> Void)?

    private let netQueue = DispatchQueue(label: "ipadmirror.network", qos: .userInteractive)
    private var connection: NWConnection?
    private var usbListener: NWListener?
    private var statsSource: DispatchSourceTimer?
    private var framesInWindow: Int = 0
    private var bytesInWindow: Int = 0

    init() {
        decoder.onDecodeError = { [weak self] in
            self?.requestKeyframe()
        }
    }

    func attachDisplayLayer(_ layer: AVSampleBufferDisplayLayer) {
        decoder.attachDisplayLayer(layer)
    }

    /// Starts listening on local TCP port so Windows PC host (`usbmuxd`) can connect directly over USB.
    func startUsbListening(port: UInt16) {
        netQueue.async { [weak self] in
            guard let self else { return }
            self.stopUsbListeningLocked()

            guard let nwPort = NWEndpoint.Port(rawValue: port) else {
                self.notifyUsbListening(false)
                return
            }

            let tcpOptions = NWProtocolTCP.Options()
            tcpOptions.noDelay = true

            let params = NWParameters(tls: nil, tcp: tcpOptions)
            params.allowLocalEndpointReuse = true
            params.serviceClass = .interactiveVideo

            do {
                let listener = try NWListener(using: params, on: nwPort)
                self.usbListener = listener

                listener.stateUpdateHandler = { [weak self] state in
                    guard let self, self.usbListener === listener else { return }
                    switch state {
                    case .ready:
                        self.notifyUsbListening(true)
                    case .failed, .cancelled:
                        self.notifyUsbListening(false)
                    default:
                        break
                    }
                }

                listener.newConnectionHandler = { [weak self] incoming in
                    guard let self else {
                        incoming.cancel()
                        return
                    }
                    self.acceptIncomingConnectionLocked(incoming)
                }

                listener.start(queue: self.netQueue)
            } catch {
                self.notifyUsbListening(false)
                self.notifyState(.failed("USB 대기 포트(\(port)) 열기 실패: \(error.localizedDescription)"))
            }
        }
    }

    func stopUsbListening() {
        netQueue.async { [weak self] in
            self?.stopUsbListeningLocked()
        }
    }

    func connect(host: String, port: UInt16) {
        netQueue.async { [weak self] in
            guard let self else { return }
            self.disconnectLocked(emitDisconnected: false)

            guard let nwPort = NWEndpoint.Port(rawValue: port) else {
                self.notifyState(.failed("올바른 포트를 입력해주세요."))
                return
            }

            self.notifyState(.connecting("\(host):\(port)"))
            self.decoder.reset()

            let tcpOptions = NWProtocolTCP.Options()
            tcpOptions.noDelay = true
            tcpOptions.connectionTimeout = 5

            let params = NWParameters(tls: nil, tcp: tcpOptions)
            params.serviceClass = .interactiveVideo

            let conn = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: params)
            self.activateConnectionLocked(conn)
        }
    }

    func disconnect(pauseUsbListening: Bool) {
        netQueue.async { [weak self] in
            guard let self else { return }
            if pauseUsbListening {
                self.stopUsbListeningLocked()
            }
            self.disconnectLocked(emitDisconnected: true)
        }
    }

    func requestKeyframe() {
        sendControl(MirrorProtocol.requestIdrPacket)
    }

    func setAudioMuted(_ muted: Bool) {
        audioPlayer.setMuted(muted)
    }

    func sendControl(_ data: Data) {
        netQueue.async { [weak self] in
            guard let conn = self?.connection else { return }
            conn.send(content: data, completion: .contentProcessed { _ in })
        }
    }

    private func acceptIncomingConnectionLocked(_ incoming: NWConnection) {
        disconnectLocked(emitDisconnected: false)
        notifyState(.connecting("USB 직결 연결 중..."))
        decoder.reset()
        activateConnectionLocked(incoming)
    }

    private func activateConnectionLocked(_ conn: NWConnection) {
        connection = conn

        conn.stateUpdateHandler = { [weak self] newState in
            guard let self, self.connection === conn else { return }
            switch newState {
            case .ready:
                self.startStatsTimerLocked()
                self.readStreamHeaderLocked(conn: conn)
            case .failed(let err):
                self.failLocked("연결 실패: \(err.localizedDescription)")
            case .waiting(let err):
                self.notifyState(.connecting("대기 중: \(err.localizedDescription)"))
            case .cancelled:
                break
            default:
                break
            }
        }

        conn.start(queue: netQueue)
    }

    private func stopUsbListeningLocked() {
        usbListener?.stateUpdateHandler = nil
        usbListener?.newConnectionHandler = nil
        usbListener?.cancel()
        usbListener = nil
        notifyUsbListening(false)
    }

    private func disconnectLocked(emitDisconnected: Bool) {
        statsSource?.cancel()
        statsSource = nil
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        connection = nil
        framesInWindow = 0
        bytesInWindow = 0
        decoder.reset()
        audioPlayer.stop()
        if emitDisconnected {
            notifyState(.disconnected)
            notifyStats(fps: 0, mbps: 0)
        }
    }

    private func failLocked(_ message: String) {
        statsSource?.cancel()
        statsSource = nil
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        connection = nil
        framesInWindow = 0
        bytesInWindow = 0
        audioPlayer.stop()
        notifyState(.failed(message))
        notifyStats(fps: 0, mbps: 0)
    }

    private func startStatsTimerLocked() {
        statsSource?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: netQueue)
        timer.schedule(deadline: .now() + 1.0, repeating: 1.0)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            let fps = Double(self.framesInWindow)
            let mbps = (Double(self.bytesInWindow) * 8.0) / 1_000_000.0
            self.framesInWindow = 0
            self.bytesInWindow = 0
            self.notifyStats(fps: fps, mbps: mbps)
        }
        timer.resume()
        statsSource = timer
    }

    private func readStreamHeaderLocked(conn: NWConnection) {
        receiveExactLocked(conn: conn, length: MirrorProtocol.streamHeaderSize) { [weak self] result in
            guard let self, self.connection === conn else { return }
            switch result {
            case .failure(let err):
                self.failLocked(err.message)
            case .success(let data):
                guard let header = MirrorProtocol.StreamHeader(data: data) else {
                    self.failLocked("잘못된 스트림 헤더입니다.")
                    return
                }
                let w = Int(header.width)
                let h = Int(header.height)
                let fps = Int(header.fps)
                DispatchQueue.main.async { [weak self] in
                    self?.onStreamHeader?(w, h, fps)
                }
                self.notifyState(.streaming)
                self.readNextFrameHeaderLocked(conn: conn)
            }
        }
    }

    private func readNextFrameHeaderLocked(conn: NWConnection) {
        receiveExactLocked(conn: conn, length: MirrorProtocol.frameHeaderSize) { [weak self] result in
            guard let self, self.connection === conn else { return }
            switch result {
            case .failure(let err):
                self.failLocked(err.message)
            case .success(let data):
                guard let frameHeader = MirrorProtocol.FrameHeader(data: data),
                      frameHeader.payloadSize > 0,
                      frameHeader.payloadSize <= 16 * 1024 * 1024 else {
                    self.failLocked("프레임 동기화 오류")
                    return
                }
                self.readFramePayloadLocked(conn: conn, header: frameHeader)
            }
        }
    }

    private func readFramePayloadLocked(conn: NWConnection, header: MirrorProtocol.FrameHeader) {
        receiveExactLocked(conn: conn, length: Int(header.payloadSize)) { [weak self] result in
            guard let self, self.connection === conn else { return }
            switch result {
            case .failure(let err):
                self.failLocked(err.message)
            case .success(let payload):
                self.bytesInWindow += payload.count
                switch header.kind {
                case .video:
                    self.framesInWindow += 1
                    self.decoder.decodeAnnexBFrame(
                        payload,
                        timestampUs: header.timestampUs,
                        isKeyframe: header.isKeyframe
                    )
                case .audio:
                    self.audioPlayer.enqueuePCM16(
                        payload,
                        sampleRate: header.audioSampleRate,
                        channels: header.audioChannels
                    )
                }
                self.readNextFrameHeaderLocked(conn: conn)
            }
        }
    }

    private func receiveExactLocked(
        conn: NWConnection,
        length: Int,
        completion: @escaping (Result<Data, StreamError>) -> Void
    ) {
        conn.receive(minimumIncompleteLength: length, maximumLength: length) { data, _, isComplete, error in
            if let error {
                completion(.failure(StreamError(message: "수신 오류: \(error.localizedDescription)")))
                return
            }
            if let data, data.count == length {
                completion(.success(data))
                return
            }
            if isComplete {
                completion(.failure(StreamError(message: "호스트 연결이 종료되었습니다.")))
                return
            }
            completion(.failure(StreamError(message: "예상치 못한 스트림 종료")))
        }
    }

    private func notifyState(_ state: ConnectionState) {
        DispatchQueue.main.async { [weak self] in
            self?.onStateChange?(state)
        }
    }

    private func notifyStats(fps: Double, mbps: Double) {
        DispatchQueue.main.async { [weak self] in
            self?.onStats?(fps, mbps)
        }
    }

    private func notifyUsbListening(_ active: Bool) {
        DispatchQueue.main.async { [weak self] in
            self?.onUsbListeningChange?(active)
        }
    }
}

@MainActor
final class MirrorConnection: ObservableObject {
    @Published private(set) var state: ConnectionState = .disconnected
    @Published private(set) var isUsbListening: Bool = false
    @Published private(set) var streamWidth: Int = 0
    @Published private(set) var streamHeight: Int = 0
    @Published private(set) var targetFps: Int = 0
    @Published private(set) var currentFps: Double = 0
    @Published private(set) var bitrateMbps: Double = 0
    @Published private(set) var isAudioMuted: Bool = false

    private let engine = StreamClientEngine()

    init() {
        engine.onStateChange = { [weak self] newState in
            self?.state = newState
        }
        engine.onStreamHeader = { [weak self] w, h, fps in
            self?.streamWidth = w
            self?.streamHeight = h
            self?.targetFps = fps
        }
        engine.onStats = { [weak self] fps, mbps in
            self?.currentFps = fps
            self?.bitrateMbps = mbps
        }
        engine.onUsbListeningChange = { [weak self] listening in
            self?.isUsbListening = listening
        }
    }

    func attachDisplayLayer(_ layer: AVSampleBufferDisplayLayer) {
        engine.attachDisplayLayer(layer)
    }

    func startUsbListening(port: UInt16 = MirrorProtocol.defaultPort) {
        engine.startUsbListening(port: port)
    }

    func stopUsbListening() {
        engine.stopUsbListening()
    }

    func connect(host: String, port: UInt16) {
        let trimmedHost = host.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmedHost.isEmpty else {
            state = .failed("올바른 IP 주소를 입력해주세요.")
            return
        }
        engine.connect(host: trimmedHost, port: port)
    }

    func disconnect(pauseUsbListening: Bool = true) {
        engine.disconnect(pauseUsbListening: pauseUsbListening)
    }

    func requestKeyframe() {
        engine.requestKeyframe()
    }

    func toggleAudioMute() {
        isAudioMuted.toggle()
        engine.setAudioMuted(isAudioMuted)
    }

    func sendMouseMove(normX: UInt16, normY: UInt16) {
        engine.sendControl(MirrorProtocol.mouseMovePacket(normX: normX, normY: normY))
    }

    func sendMouseRelative(dx: Int16, dy: Int16) {
        engine.sendControl(MirrorProtocol.mouseRelativePacket(dx: dx, dy: dy))
    }

    func sendMouseButton(button: UInt8, isDown: Bool) {
        engine.sendControl(MirrorProtocol.mouseButtonPacket(button: button, isDown: isDown))
    }

    func sendMouseWheel(deltaX: Int16, deltaY: Int16) {
        engine.sendControl(MirrorProtocol.mouseWheelPacket(deltaX: deltaX, deltaY: deltaY))
    }

    func sendKeyEvent(vkCode: UInt16, isDown: Bool) {
        engine.sendControl(MirrorProtocol.keyEventPacket(vkCode: vkCode, isDown: isDown))
    }

    func sendText(_ text: String) {
        for unit in text.utf16 {
            if unit == 10 || unit == 13 {
                sendKeyEvent(vkCode: 0x0D, isDown: true)
                sendKeyEvent(vkCode: 0x0D, isDown: false)
            } else {
                engine.sendControl(MirrorProtocol.unicodeCharPacket(utf16: unit))
            }
        }
    }
}
