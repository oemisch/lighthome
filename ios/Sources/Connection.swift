import Foundation
import Security
import SwiftUI
import UniformTypeIdentifiers

struct Connection: Codable, Equatable {
    var host = ""
    var port = "22"
    var username = ""
    var hostKey = ""

    var complete: Bool {
        !host.isEmpty && !username.isEmpty && !hostKey.isEmpty &&
        Int(port).map { (1...65535).contains($0) } == true
    }

    var client: IOSSSHClient {
        get throws {
            guard complete, let port = Int(port) else { throw ConnectionError.incomplete }
            return try IOSSSHClient(host: host, port: port, username: username,
                                    hostKey: hostKey, privateKey: Identity.load())
        }
    }

    static func load() -> Self {
        guard let data = UserDefaults.standard.data(forKey: "connection") else { return Self() }
        return (try? JSONDecoder().decode(Self.self, from: data)) ?? Self()
    }

    func save() throws {
        UserDefaults.standard.set(try JSONEncoder().encode(self), forKey: "connection")
    }
}

enum ConnectionError: LocalizedError {
    case incomplete, missingIdentity, invalidIdentity, keychain(OSStatus)

    var errorDescription: String? {
        switch self {
        case .incomplete: "Enter the Pi address, port, SSH user, and trusted server host key."
        case .missingIdentity: "Import an SSH identity in Settings."
        case .invalidIdentity: "Choose an OpenSSH private key file for your iOS device."
        case .keychain(let status): "Keychain returned status \(status)."
        }
    }
}

enum Identity {
    private static let item: [String: Any] = [
        kSecClass as String: kSecClassGenericPassword,
        kSecAttrService as String: "org.lighthome.ios.ssh",
        kSecAttrAccount as String: "pi-identity"
    ]

    static func load() throws -> String {
        var query = item
        query[kSecReturnData as String] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &result)
        guard status != errSecItemNotFound else { throw ConnectionError.missingIdentity }
        guard status == errSecSuccess else { throw ConnectionError.keychain(status) }
        guard let data = result as? Data, let key = String(data: data, encoding: .utf8) else {
            throw ConnectionError.invalidIdentity
        }
        return key
    }

    static func save(_ key: Data) throws {
        let changes = [kSecValueData as String: key]
        let update = SecItemUpdate(item as CFDictionary, changes as CFDictionary)
        if update == errSecItemNotFound {
            var newItem = item.merging(changes) { _, rhs in rhs }
            newItem[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            let status = SecItemAdd(newItem as CFDictionary, nil)
            guard status == errSecSuccess else { throw ConnectionError.keychain(status) }
        } else if update != errSecSuccess {
            throw ConnectionError.keychain(update)
        }
    }

    static func remove() throws {
        let status = SecItemDelete(item as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else {
            throw ConnectionError.keychain(status)
        }
    }
}

struct ConnectionForm: View {
    @State var draft: Connection
    let busy: Bool
    let connect: (Connection) -> Void
    @State private var keyReady = (try? Identity.load()) != nil
    @State private var importing = false
    @State private var error: String?

    var body: some View {
        Form {
            Section("Raspberry Pi") {
                TextField("Host or IP address", text: $draft.host)
                    .textContentType(.URL).keyboardType(.URL)
                TextField("SSH port", text: $draft.port).keyboardType(.numberPad)
                TextField("SSH user", text: $draft.username).textContentType(.username)
            }
            Section {
                TextField("Trusted SSH host key", text: $draft.hostKey, axis: .vertical)
                    .lineLimit(2...4).monospaced()
            } header: {
                Text("Server identity")
            } footer: {
                Text("Paste the Pi’s trusted ssh-ed25519 host public key or its known_hosts line.")
            }
            Section {
                Button(keyReady ? "Replace SSH Identity…" : "Import SSH Identity…", systemImage: "key") {
                    importing = true
                }
                if keyReady {
                    Button("Remove SSH Identity", role: .destructive) {
                        do { try Identity.remove(); keyReady = false }
                        catch { self.error = error.localizedDescription }
                    }
                }
            } footer: {
                Text("Use a dedicated Ed25519 OpenSSH key authorized on the Pi. LightHome stores the key in this device’s Keychain.")
            }
            Button("Save and Connect") {
                draft.host = draft.host.trimmingCharacters(in: .whitespacesAndNewlines)
                draft.username = draft.username.trimmingCharacters(in: .whitespacesAndNewlines)
                do { try draft.save(); connect(draft) }
                catch { self.error = error.localizedDescription }
            }.disabled(!draft.complete || !keyReady)
        }
        .disabled(busy)
        .autocorrectionDisabled()
        .textInputAutocapitalization(.never)
        .fileImporter(isPresented: $importing, allowedContentTypes: [.data]) { result in
            do {
                let url = try result.get()
                let accessed = url.startAccessingSecurityScopedResource()
                defer { if accessed { url.stopAccessingSecurityScopedResource() } }
                let handle = try FileHandle(forReadingFrom: url)
                defer { try? handle.close() }
                guard let data = try handle.read(upToCount: 16_385), data.count <= 16_384,
                      let key = String(data: data, encoding: .utf8),
                      key.hasPrefix("-----BEGIN OPENSSH PRIVATE KEY-----") else {
                    throw ConnectionError.invalidIdentity
                }
                try IOSSSHClient.validateIdentity(key)
                try Identity.save(data)
                keyReady = true
            } catch {
                self.error = error.localizedDescription
            }
        }
        .alert("SSH Identity", isPresented: Binding(get: { error != nil }, set: { if !$0 { error = nil } })) {
            Button("OK") { error = nil }
        } message: { Text(error ?? "") }
    }
}
