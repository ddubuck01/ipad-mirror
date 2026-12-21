import Foundation
import Darwin

enum MirrorProtocol {
    static let streamMagic: UInt32 = 0x494D4952 // "IMIR"
    static let frameMagic: UInt32  = 0x46524D31 // "FRM1"
    static let audioMagic: UInt32  = 0x41554431 // "AUD1"
    static let cmdIdrMagic: UInt32 = 0x49445231 // "IDR1"
    static let cmdMovMagic: UInt32 = 0x4D4F5631 // "MOV1"
    static let cmdRelMagic: UInt32 = 0x52454C31 // "REL1"
    static let cmdBtnMagic: UInt32 = 0x42544E31 // "BTN1"
    static let cmdWhlMagic: UInt32 = 0x57484C31 // "WHL1"
    static let cmdKeyMagic: UInt32 = 0x4B455931 // "KEY1"
    static let cmdTxtMagic: UInt32 = 0x54585431 // "TXT1"
    static let defaultPort: UInt16 = 9876
    static let discoveryPort: UInt16 = 9877

    static let streamHeaderSize = 20
    static let frameHeaderSize = 20

    struct StreamHeader {
        let version: UInt16
        let codec: UInt16
        let width: UInt32
        let height: UInt32
        let fps: UInt32

        init?(data: Data) {
            guard data.count == MirrorProtocol.streamHeaderSize else { return nil }
            let magic = readBE32(data, offset: 0)
            guard magic == MirrorProtocol.streamMagic else { return nil }
            self.version = readBE16(data, offset: 4)
            self.codec = readBE16(data, offset: 6)
            self.width = readBE32(data, offset: 8)
            self.height = readBE32(data, offset: 12)
            self.fps = readBE32(data, offset: 16)
        }
    }

    enum PacketKind {
        case video
        case audio
    }

    struct FrameHeader {
        let kind: PacketKind
        let flags: UInt32
        let timestampUs: UInt64
        let payloadSize: UInt32

        var isKeyframe: Bool { kind == .video && (flags & 1) != 0 }
        var audioSampleRate: Int { Int(flags >> 8) }
        var audioChannels: Int { Int(flags & 0xFF) }

        init?(data: Data) {
            guard data.count == MirrorProtocol.frameHeaderSize else { return nil }
            let magic = readBE32(data, offset: 0)
            if magic == MirrorProtocol.frameMagic {
                self.kind = .video
            } else if magic == MirrorProtocol.audioMagic {
                self.kind = .audio
            } else {
                return nil
            }
            self.flags = readBE32(data, offset: 4)
            self.timestampUs = readBE64(data, offset: 8)
            self.payloadSize = readBE32(data, offset: 16)
        }
    }

    static var requestIdrPacket: Data {
        var val = cmdIdrMagic.bigEndian
        return Data(bytes: &val, count: 4)
    }

    static func mouseMovePacket(normX: UInt16, normY: UInt16) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdMovMagic)
        appendBE16(&data, normX)
        appendBE16(&data, normY)
        return data
    }

    static func mouseRelativePacket(dx: Int16, dy: Int16) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdRelMagic)
        appendBE16(&data, UInt16(bitPattern: dx))
        appendBE16(&data, UInt16(bitPattern: dy))
        return data
    }

    static func mouseButtonPacket(button: UInt8, isDown: Bool) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdBtnMagic)
        data.append(button)
        data.append(isDown ? 1 : 0)
        data.append(0)
        data.append(0)
        return data
    }

    static func mouseWheelPacket(deltaX: Int16, deltaY: Int16) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdWhlMagic)
        appendBE16(&data, UInt16(bitPattern: deltaX))
        appendBE16(&data, UInt16(bitPattern: deltaY))
        return data
    }

    static func keyEventPacket(vkCode: UInt16, isDown: Bool) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdKeyMagic)
        appendBE16(&data, vkCode)
        data.append(isDown ? 1 : 0)
        data.append(0)
        return data
    }

    static func unicodeCharPacket(utf16: UInt16) -> Data {
        var data = Data(capacity: 8)
        appendBE32(&data, cmdTxtMagic)
        appendBE16(&data, utf16)
        data.append(0)
        data.append(0)
        return data
    }

    private static func appendBE16(_ data: inout Data, _ value: UInt16) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    private static func appendBE32(_ data: inout Data, _ value: UInt32) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    static func readBE16(_ data: Data, offset: Int) -> UInt16 {
        let b0 = UInt16(data[data.startIndex + offset])
        let b1 = UInt16(data[data.startIndex + offset + 1])
        return (b0 << 8) | b1
    }

    static func readBE32(_ data: Data, offset: Int) -> UInt32 {
        let i = data.startIndex + offset
        return (UInt32(data[i]) << 24) |
               (UInt32(data[i + 1]) << 16) |
               (UInt32(data[i + 2]) << 8) |
               UInt32(data[i + 3])
    }

    static func readBE64(_ data: Data, offset: Int) -> UInt64 {
        let hi = UInt64(readBE32(data, offset: offset))
        let lo = UInt64(readBE32(data, offset: offset + 4))
        return (hi << 32) | lo
    }
}

struct DiscoveredHost: Identifiable, Equatable {
    var id: String { "\(ip):\(port)" }
    let name: String
    let ip: String
    let port: UInt16
    let width: Int
    let height: Int
    let fps: Int
    var lastSeen: Date
}

private struct DiscoveryBeaconPayload: Decodable {
    let magic: String
    let name: String
    let port: UInt16
    let width: Int
    let height: Int
    let fps: Int
}

/// Listens for UDP LAN discovery beacons from the Windows C++ host (port 9877).
@MainActor
final class HostDiscovery: ObservableObject {
    @Published private(set) var hosts: [DiscoveredHost] = []

    private var socketFD: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var pruneTimer: Timer?
    private let queue = DispatchQueue(label: "ipadmirror.discovery", qos: .utility)

    func start() {
        stop()

        let fd = Darwin.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
        guard fd >= 0 else { return }

        var reuse: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, socklen_t(MemoryLayout<Int32>.size))
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = MirrorProtocol.discoveryPort.bigEndian
        addr.sin_addr = in_addr(s_addr: INADDR_ANY)

        let bindResult = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }

        guard bindResult == 0 else {
            Darwin.close(fd)
            return
        }

        _ = fcntl(fd, F_SETFL, O_NONBLOCK)
        socketFD = fd

        let source = DispatchSource.makeReadSource(fileDescriptor: fd, queue: queue)
        source.setEventHandler { [weak self] in
            self?.receivePendingBeacons(fd: fd)
        }
        source.resume()
        readSource = source

        pruneTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let cutoff = Date().addingTimeInterval(-5.0)
                self.hosts.removeAll { $0.lastSeen < cutoff }
            }
        }
    }

    func stop() {
        pruneTimer?.invalidate()
        pruneTimer = nil
        readSource?.cancel()
        readSource = nil
        if socketFD >= 0 {
            Darwin.close(socketFD)
            socketFD = -1
        }
    }

    nonisolated private func receivePendingBeacons(fd: Int32) {
        var buffer = [UInt8](repeating: 0, count: 1024)
        var senderAddr = sockaddr_in()
        var addrLen = socklen_t(MemoryLayout<sockaddr_in>.size)

        while true {
            let received = withUnsafeMutablePointer(to: &senderAddr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.recvfrom(fd, &buffer, buffer.count, 0, $0, &addrLen)
                }
            }
            if received <= 0 { break }

            let data = Data(buffer.prefix(received))
            guard let beacon = try? JSONDecoder().decode(DiscoveryBeaconPayload.self, from: data),
                  beacon.magic == "IMIR" else {
                continue
            }

            var ipBuf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
            var sinAddr = senderAddr.sin_addr
            guard inet_ntop(AF_INET, &sinAddr, &ipBuf, socklen_t(INET_ADDRSTRLEN)) != nil else {
                continue
            }
            let ipString = String(cString: ipBuf)

            let host = DiscoveredHost(
                name: beacon.name,
                ip: ipString,
                port: beacon.port,
                width: beacon.width,
                height: beacon.height,
                fps: beacon.fps,
                lastSeen: Date()
            )

            Task { @MainActor [weak self] in
                guard let self else { return }
                if let idx = self.hosts.firstIndex(where: { $0.id == host.id }) {
                    self.hosts[idx] = host
                } else {
                    self.hosts.append(host)
                }
            }
        }
    }
}
