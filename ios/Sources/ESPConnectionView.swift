import AVFoundation
import VisionKit
import Foundation
import SwiftUI
import UniformTypeIdentifiers

struct ESPControllerDestination: View {
    var manageConnection = false

    @AppStorage("esp.controller.host") private var host = ""
    @AppStorage("esp.controller.port") private var port = 8443
    @AppStorage("devices.preferPi") private var preferPi = false
    @State private var activeClient: ESPClient?
    @State private var activeConnection: ESPConnection?

    var body: some View {
        Group {
            if !manageConnection, let activeClient, let activeConnection, !activeConnection.isPersistent,
               activeConnection.port == port, activeConnection.host == host {
                ESPPairingView(client: activeClient, connectionID: "\(activeConnection.host):\(activeConnection.port)")
            } else {
                ESPConnectionForm(host: host, port: port, onRemove: { removed in
                    if removed == (try? ESPConnection(host: host, port: port)) {
                        host = ""
                        port = 8443
                    }
                }) { connection in
                    preferPi = false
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
              let connection = try? ESPConnection(host: host, port: port), !connection.isPersistent,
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
    @State private var scanHub = false
    @State private var claiming = false
    @State private var verifyAfterScan: ESPConnection?
    @Environment(\.scenePhase) private var phase
    @State private var advanced = false
    @State private var hasCredentials = false
    @StateObject private var discovery = BridgeSearch()
    @State private var status: ESPConnectionState = .unconfigured
    @State private var check: Task<Void, Never>?
    @State private var error: String?
    let onRemove: (ESPConnection) -> Void
    let onSave: (ESPConnection) -> Void

    init(host: String, port: Int, onRemove: @escaping (ESPConnection) -> Void,
         onSave: @escaping (ESPConnection) -> Void) {
        _host = State(initialValue: host)
        _port = State(initialValue: String(port))
        self.onRemove = onRemove
        self.onSave = onSave
    }

    private var connection: ESPConnection? {
        guard let number = Int(port) else { return nil }
        return try? ESPConnection(host: host.trimmingCharacters(in: .whitespacesAndNewlines), port: number)
    }

    var body: some View {
        Form {
            if hasCredentials {
                Section("Your hub") {
                    Label("\(host):\(port)", systemImage: "house.fill")
                    if connection?.isPersistent == true {
                        Text("Devices reconnect automatically on your home Wi-Fi.")
                    } else {
                        Text("This iPhone has saved credentials for this hub.")
                    }
                }
            }
            if status == .localNetworkDenied || discovery.denied {
                Section("Local Network access is off") {
                    Text(ESPConnectionState.localNetworkDenied.message)
                    NetworkSettingsButton()
                }
            } else {
                Section {
                    Button("Scan Hub QR Code", systemImage: "qrcode.viewfinder") {
                        Task { await openHubScanner() }
                    }
                    if claiming { ProgressView("Connecting to hub…") }
                } footer: {
                    Text("Scan the setup code on your Mac or the LightHome label on your hub. Your saved connections will be kept.")
                }
                if !hasCredentials || advanced {
                    Section {
                        Button(action: discovery.search) {
                            Label(discovery.searching ? "Looking nearby…" : "Find a nearby bridge",
                                  systemImage: "house.and.flag")
                        }.disabled(discovery.searching || status == .checking)
                        ForEach(discovery.hosts, id: \.self) { address in
                            Button {
                                if host != address { clearImports() }
                                host = address
                            } label: {
                                Label(address, systemImage: "house")
                            }.disabled(status == .checking)
                        }
                        if let note = discovery.note {
                            Text(note).font(.footnote).foregroundStyle(.secondary)
                        }
                        TextField("Host or IP address", text: $host)
                            .textContentType(.URL).keyboardType(.URL)
                        TextField("HTTPS port", text: $port)
                            .keyboardType(.numberPad)
                    } header: {
                        Text("ESP Controller")
                    } footer: {
                        Text("Nearby hubs are suggestions. Use the address and HTTPS port that match your hub’s mobile setup.")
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

                    } header: {
                        Text("Mutual TLS")
                    } footer: {
                        Text("Import a trusted server CA or pinned server certificate and the client’s PKCS#12 identity. LightHome stores the credentials in this device’s Keychain.")
                    }

                    Button("Save and Connect") { save() }
                        .disabled(hasCredentials || connection == nil || serverCertificate == nil || clientIdentity == nil || status == .checking)
                }

                Section("Connection") {
                    if status == .checking {
                        ProgressView(status.message)
                    } else {
                        Label(status.message, systemImage: status == .connected ? "checkmark.shield.fill" : "info.circle")
                            .foregroundStyle(status == .connected ? Color.green : Color.secondary)
                    }
                    if hasCredentials {
                        Button(connection?.isPersistent == true ? "Reconnect" :
                               (status == .ready || status == .connected ? "Check Saved Connection" : "Try Again")) {
                            verify()
                        }.disabled(status == .checking)
                    }
                }

                if hasCredentials {
                    Button(advanced ? "Hide Connection Details" : "Manage Connection") { advanced.toggle() }
                    if advanced {
                        if status == .connected, let connection, connection.isPersistent,
                           let identifier = ESPCredentials.phoneAccessID(for: connection) {
                            Section {
                                ShareLink(item: identifier) {
                                    Label("Share this iPhone’s access ID", systemImage: "square.and.arrow.up")
                                }
                            } footer: {
                                Text("The hub owner can use this ID to grant control of a device. Your private key stays on this iPhone.")
                            }
                        }
                        Button("Remove Saved Credentials", role: .destructive) { confirmRemoval = true }
                    }
                }
            }
        }
        .disabled(claiming)
        .sheet(isPresented: $scanHub) {
            NavigationStack {
                MatterCameraScanner(onCode: { value in
                    scanHub = false
                    guard let label = try? HubLabel(scan: value) else {
                        error = "Scan the LightHome setup QR code for your hub."
                        return
                    }
                    guard !ESPCredentials.contains(for: label.target) else {
                        error = label.target.isPersistent ?
                            "This hub already has a saved connection. Choose Reconnect." :
                            "This hub already has a saved connection. Use Check Saved Connection instead."
                        return
                    }
                    claiming = true
                    Task {
                        defer { claiming = false }
                        do {
                            let savedHub = try await label.claim()
                            let changed = connection != savedHub
                            advanced = false
                            clearImports()
                            host = savedHub.host
                            port = String(savedHub.port)
                            onSave(savedHub)
                            if changed {
                                verifyAfterScan = savedHub
                            } else {
                                refreshCredentials()
                                verify(selectHub: false)
                            }
                        } catch {
                            self.error = "Couldn’t add this hub. Check the setup window and label. Existing credentials were kept."
                        }
                    }
                }, onFailure: {
                    scanHub = false
                    error = "Camera interrupted. Try again."
                }, rejectUnrecognized: true)
                .navigationTitle("Scan Hub QR Code")
                .toolbar { Button("Cancel") { scanHub = false } }
            }
        }
        .autocorrectionDisabled()
        .textInputAutocapitalization(.never)
        .onAppear {
            refreshCredentials()
            if host.isEmpty { discovery.search() }
            else if hasCredentials { verify(selectHub: false) }
        }
        .onChange(of: phase) { _, current in
            guard current == .active else { return }
            if discovery.denied { discovery.search() }
            if status == .localNetworkDenied { verify(selectHub: false) }
        }
        .onChange(of: connection) { _, selected in
            clearImports()
            refreshCredentials()
            if let verifyAfterScan, selected == verifyAfterScan {
                self.verifyAfterScan = nil
                verify(selectHub: false)
            }
        }
        .onDisappear {
            check?.cancel()
            discovery.stop()
            clearImports()
        }
        .fileImporter(isPresented: $importing, allowedContentTypes: [.data], onCompletion: readImport)
        .confirmationDialog("Remove credentials for this ESP controller?", isPresented: $confirmRemoval,
                            titleVisibility: .visible) {
            Button("Remove Credentials", role: .destructive) { removeCredentials() }
        }
        .alert("ESP Connection", isPresented: Binding(
            get: { error != nil },
            set: { if !$0 { error = nil } }
        )) {
            Button("OK") { error = nil }
        } message: {
            Text(error ?? "")
        }
    }

    @MainActor private func openHubScanner() async {
        guard DataScannerViewController.isSupported,
              await AVCaptureDevice.requestAccess(for: .video),
              DataScannerViewController.isAvailable else {
            error = "Check camera access in Settings or try again on a supported iPhone."
            return
        }
        discovery.stop()
        refreshCredentials()
        scanHub = true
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
                                    clientPKCS12: clientIdentity, passphrase: passphrase, createOnly: true)
            clearImports()
            refreshCredentials()
            advanced = false
            onSave(connection)
            verify(selectHub: false)
        } catch {
            self.error = error.localizedDescription
        }
    }

    private func verify(selectHub: Bool = true) {
        guard let connection, hasCredentials else { return }
        check?.cancel()
        status = .checking
        check = Task { @MainActor in
            let initial = await ESPConnectionState.check {
                try await ESPClient(connection: connection).revision()
            }
            let result = await LocalAccess.diagnose(initial)
            guard !Task.isCancelled, self.connection == connection else { return }
            if selectHub && result == .connected { onSave(connection) }
            status = result
        }
    }

    private func refreshCredentials() {
        check?.cancel()
        hasCredentials = connection.map { ESPCredentials.contains(for: $0) } ?? false
        status = connection == nil ? .unconfigured : (hasCredentials ? .ready : .credentials)
    }

    private func removeCredentials() {
        guard let connection else { return }
        do {
            try ESPCredentials.remove(for: connection)
            onRemove(connection)
            clearImports()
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

// Setup-only Bonjour lookup on the main run loop. No HTTP, Keychain
// writes, pairing or automatic selection takes place during discovery.
@MainActor
private final class BridgeSearch: NSObject, ObservableObject, @preconcurrency NetServiceBrowserDelegate, @preconcurrency NetServiceDelegate {
    @Published private(set) var hosts: [String] = []
    @Published private(set) var denied = false
    @Published private(set) var searching = false
    @Published private(set) var note: String?
    private var browser: NetServiceBrowser?
    private var pending: [NetService] = []
    private var timeout: Task<Void, Never>?

    func search() {
        stop()
        hosts = []
        note = nil
        denied = false
        searching = true
        let browser = NetServiceBrowser()
        self.browser = browser
        browser.schedule(in: .main, forMode: .common)
        browser.delegate = self
        browser.searchForServices(ofType: "_hap._tcp.", inDomain: "local.")
        timeout = Task { [weak self] in
            do { try await Task.sleep(for: .seconds(7)) } catch { return }
            guard let self else { return }
            if hosts.isEmpty { note = "No bridge found. Enter the address manually or check Local Network access." }
            stop()
        }
    }

    func stop() {
        timeout?.cancel()
        browser?.delegate = nil
        browser?.stop()
        browser = nil
        for service in pending {
            service.delegate = nil
            service.stop()
        }
        pending = []
        searching = false
    }

    func netServiceBrowser(_ sender: NetServiceBrowser, didFind service: NetService, moreComing: Bool) {
        guard sender === browser, pending.count < 12,
              service.name.lowercased().hasPrefix("lighthome") else { return }
        pending.append(service)
        service.schedule(in: .main, forMode: .common)
        service.delegate = self
        service.resolve(withTimeout: 4)
    }

    func netServiceDidResolveAddress(_ sender: NetService) {
        guard pending.contains(where: { $0 === sender }), let name = sender.hostName,
              let host = ESPAddressHint.host(name), !hosts.contains(host) else { return }
        hosts.append(host)
    }

    func netServiceBrowser(_ sender: NetServiceBrowser, didNotSearch errorDict: [String: NSNumber]) {
        guard sender === browser else { return }
        denied = LocalAccess.denied(errorDict[NetService.errorCode]?.intValue)
        note = "Search unavailable. Check Local Network access or enter the address manually."
        stop()
    }
}
