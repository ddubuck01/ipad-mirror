import Foundation

struct SavedHost: Identifiable, Codable, Equatable {
    var id: UUID = UUID()
    var name: String
    var ip: String
    var port: UInt16
    var icon: String

    static let availableIcons: [(symbol: String, label: String)] = [
        ("house.fill", "집"),
        ("building.2.fill", "사무실"),
        ("desktopcomputer", "데스크탑"),
        ("laptopcomputer", "노트북")
    ]
}

@MainActor
final class SavedHostsStore: ObservableObject {
    @Published private(set) var hosts: [SavedHost] = []

    private let storageKey = "savedMirrorHosts_v1"

    init() {
        load()
    }

    func add(name: String, ip: String, port: UInt16, icon: String) {
        let cleanName = name.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanIP = ip.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cleanName.isEmpty, !cleanIP.isEmpty else { return }

        hosts.append(SavedHost(name: cleanName, ip: cleanIP, port: port, icon: icon))
        save()
    }

    func update(_ host: SavedHost) {
        guard let idx = hosts.firstIndex(where: { $0.id == host.id }) else { return }
        hosts[idx] = host
        save()
    }

    func delete(at offsets: IndexSet) {
        hosts.remove(atOffsets: offsets)
        save()
    }

    func delete(id: UUID) {
        hosts.removeAll { $0.id == id }
        save()
    }

    private func load() {
        if let data = UserDefaults.standard.data(forKey: storageKey),
           let decoded = try? JSONDecoder().decode([SavedHost].self, from: data) {
            hosts = decoded
            return
        }

        // Pre-populate default Home PC entry on first launch
        hosts = [
            SavedHost(name: "집 PC", ip: "100.115.130.100", port: MirrorProtocol.defaultPort, icon: "house.fill")
        ]
        save()
    }

    private func save() {
        if let data = try? JSONEncoder().encode(hosts) {
            UserDefaults.standard.set(data, forKey: storageKey)
        }
    }
}
