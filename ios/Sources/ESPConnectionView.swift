import Foundation
import SwiftUI
import UniformTypeIdentifiers

struct ESPControllerDestination: View {
    var manageConnection = false

    @AppStorage("esp.controller.host") private var host = ""
    @AppStorage("esp.controller.port") private var port = 8443
    @State private var activeClient: ESPClient?
    @State private var activeConnection: ESPConnection?

    var body: some View {
        Group {
            if !manageConnection, let activeClient, let activeConnection {
                ESPPairingView(client: activeClient, connectionID: "\(activeConnection.host):\(activeConnection.port)")
            } else {
                ESPConnectionForm(host: host, port: port) { connection in
                    host = connection.host
                    port = connection.port
                    loadClient()
                }
                .navigationTitle("ESP Connection")
                .navigationBarTitleDisplayMode(.inline)
            }
        }
        .onAppear(perform: loadClient)
    }

    private func loadClient() {
        guard !manageConnection, activeClient == nil,
              let connection = try? ESPConnection(host: host, port: port),
              let client = try? ESPClient(connection: connection) else { return }
        activeConnection = connection
        activeClient = client
    }
}

private struct ESPConnectionForm: View {
    private enum Import { case serverCertificate, clientIdentity }
    @State private var host: String
    @State private var port: String
    @State private var serverCertificate: Data?
    @State private var clientIdentity: Data?
    @State private var passphrase = ""
    @State private var importKind: Import = .serverCertificate
    @State private var importing = false
    @State private var confirmRemoval = false
    @State private var saved = false
    @State private var hasCredentials = false
    @State private var error: String?
    let onSave: (ESPConnection) -> Void

    init(host: String, port: Int, onSave: @escaping (ESPConnection) -> Void) {
        _host = State(initialValue: host)
        _port = State(initialValue: String(port))
        self.onSave = onSave
    }

    private var connection: ESPConnection? {
        guard let number = Int(port) else { return nil }
        return try? ESPConnection(host: host.trimmingCharacters(in: .whitespacesAndNewlines), port: number)
    }

    var body: some View {
        Form {
            Section {
                TextField("Host or IP address", text: $host)
                    .textContentType(.URL).keyboardType(.URL)
                TextField("HTTPS port", text: $port)
                    .keyboardType(.numberPad)
            } header: {
                Text("ESP Controller")
            } footer: {
                Text("Use the address listed in the ESP server certificate. The default HTTPS port is 8443.")
            }

            Section {
                Button(serverCertificate == nil ? "Import Server Trust Certificate…" : "Replace Selected Certificate…",
                       systemImage: serverCertificate == nil ? "doc.badge.plus" : "checkmark.circle") {
                    importFile(.serverCertificate)
                }
                Button(clientIdentity == nil ? "Import Client Identity…" : "Replace Selected Client Identity…",
                       systemImage: clientIdentity == nil ? "key" : "checkmark.circle") {
                    importFile(.clientIdentity)
                }
                if clientIdentity != nil {
                    SecureField("PKCS#12 passphrase", text: $passphrase)
                }
                if hasCredentials {
                    Label("Credentials saved for this controller", systemImage: "checkmark.shield")
                    Button("Remove Saved Credentials", role: .destructive) { confirmRemoval = true }
                }
            } header: {
                Text("Mutual TLS")
            } footer: {
                Text("Import a trusted server CA or pinned server certificate and the client’s PKCS#12 identity. LightHome stores the credentials in this device’s Keychain.")
            }

            Button("Save ESP Connection") { save() }
                .disabled(connection == nil || serverCertificate == nil || clientIdentity == nil)
        }
        .autocorrectionDisabled()
        .textInputAutocapitalization(.never)
        .onAppear(perform: refreshCredentials)
        .onChange(of: connection) { _, _ in refreshCredentials() }
        .onDisappear(perform: clearImports)
        .fileImporter(isPresented: $importing, allowedContentTypes: [.data], onCompletion: readImport)
        .confirmationDialog("Remove credentials for this ESP controller?", isPresented: $confirmRemoval,
                            titleVisibility: .visible) {
            Button("Remove Credentials", role: .destructive) { removeCredentials() }
        }
        .alert("ESP Connection", isPresented: Binding(
            get: { error != nil || saved },
            set: { if !$0 { error = nil; saved = false } }
        )) {
            Button("OK") { error = nil; saved = false }
        } message: {
            Text(error ?? "Connection saved. Open Pair with ESP to scan an accessory.")
        }
    }

    private func importFile(_ kind: Import) {
        importKind = kind
        importing = true
    }

    private func readImport(_ result: Result<URL, Error>) {
        do {
            let url = try result.get()
            let accessed = url.startAccessingSecurityScopedResource()
            defer { if accessed { url.stopAccessingSecurityScopedResource() } }
            let handle = try FileHandle(forReadingFrom: url)
            defer { try? handle.close() }
            let limit = importKind == .serverCertificate ? 16_384 : 65_536
            guard let data = try handle.read(upToCount: limit + 1), !data.isEmpty, data.count <= limit else {
                throw ImportError.unreadable
            }
            switch importKind {
            case .serverCertificate: serverCertificate = data
            case .clientIdentity:
                clientIdentity = data
                passphrase = ""
            }
        } catch {
            self.error = "Unable to import that file. Select the server certificate or the client’s PKCS#12 identity."
        }
    }

    private func save() {
        guard let connection, let serverCertificate, let clientIdentity else { return }
        defer { passphrase = "" }
        do {
            try ESPCredentials.save(for: connection, serverCertificate: serverCertificate,
                                    clientPKCS12: clientIdentity, passphrase: passphrase)
            clearImports()
            refreshCredentials()
            onSave(connection)
            saved = true
        } catch {
            self.error = error.localizedDescription
        }
    }

    private func refreshCredentials() {
        hasCredentials = connection.map { ESPCredentials.contains(for: $0) } ?? false
    }

    private func removeCredentials() {
        guard let connection else { return }
        do {
            try ESPCredentials.remove(for: connection)
            refreshCredentials()
        } catch {
            self.error = error.localizedDescription
        }
    }

    private func clearImports() {
        passphrase = ""
        clientIdentity = nil
        serverCertificate = nil
    }

    private enum ImportError: Error { case unreadable }
}
