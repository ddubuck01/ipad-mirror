import Foundation
import AVFoundation
import Network

enum ConnectionState: Equatable {
    case disconnected
    case connecting(String)
    case streaming
    case failed(String)
}

/// Dedicated background network & decode engine (strictly serialized on `netQueue`).
private final class StreamClientEngine {
    let decoder = H264StreamDecoder()

    var onStateChange: ((ConnectionState) -> Void)?
    var onStreamHeader: ((Int, Int, Int) -> Void)?
    var onStats: ((Double, Double) -> Void)?

    private let netQueue = DispatchQueue(label: "ipadmirror.network", qos: .userInteractive)
    private var connection: NWConnection?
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
            self.connection = conn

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

            conn.start(queue: self.netQueue)
        }
    }

    func disconnect() {
        netQueue.async { [weak self] in
            self?.disconnectLocked(emitDisconnected: true)
        }
    }

    func requestKeyframe() {
        netQueue.async { [weak self] in
            guard let conn = self?.connection else { return }
            conn.send(content: MirrorProtocol.requestIdrPacket, completion: .contentProcessed { _ in })
        }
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
            case .failure(let msg):
                self.failLocked(msg)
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
            case .failure(let msg):
                self.failLocked(msg)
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
            case .failure(let msg):
                self.failLocked(msg)
            case .success(let payload):
                self.framesInWindow += 1
                self.bytesInWindow += payload.count
                self.decoder.decodeAnnexBFrame(
                    payload,
                    timestampUs: header.timestampUs,
                    isKeyframe: header.isKeyframe
                )
                self.readNextFrameHeaderLocked(conn: conn)
            }
        }
    }

    private func receiveExactLocked(
        conn: NWConnection,
        length: Int,
        completion: @escaping (Result<Data, String>) -> Void
    ) {
        conn.receive(minimumIncompleteLength: length, maximumLength: length) { data, _, isComplete, error in
            if let error {
                completion(.failure("수신 오류: \(error.localizedDescription)"))
                return
            }
            if let data, data.count == length {
                completion(.success(data))
                return
            }
            if isComplete {
                completion(.failure("호스트 연결이 종료되었습니다."))
                return
            }
            completion(.failure("예상치 못한 스트림 종료"))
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
}

@MainActor
final class MirrorConnection: ObservableObject {
    @Published private(set) var state: ConnectionState = .disconnected
    @Published private(set) var streamWidth: Int = 0
    @Published private(set) var streamHeight: Int = 0
    @Published private(set) var targetFps: Int = 0
    @Published private(set) var currentFps: Double = 0
    @Published private(set) var bitrateMbps: Double = 0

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
    }

    func attachDisplayLayer(_ layer: AVSampleBufferDisplayLayer) {
        engine.attachDisplayLayer(layer)
    }

    func connect(host: String, port: UInt16) {
        let trimmedHost = host.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmedHost.isEmpty else {
            state = .failed("올바른 IP 주소를 입력해주세요.")
            return
        }
        engine.connect(host: trimmedHost, port: port)
    }

    func disconnect() {
        engine.disconnect()
    }

    func requestKeyframe() {
        engine.requestKeyframe()
    }
}
