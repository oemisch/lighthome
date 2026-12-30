import SwiftUI

struct ESPCheckResult: Equatable, Sendable {
    let state: ESPConnectionState
    let detail: String?

    static func check(_ read: @Sendable () async throws -> ESPRevisionResponse) async -> Self {
        var detail: String?
        let state = await ESPConnectionState.check {
            let config = try await read()
            if let lamps = config.topology?.lamps {
                detail = "Revision \(config.revision) · Lamps: \(lamps.count)"
            } else {
                detail = "Revision \(config.revision) · No saved configuration"
            }
            return config.revision
        }
        return Self(state: state, detail: state == .connected ? detail : nil)
    }
}

@available(macOS 15, *)
struct MacESPCheck: View {
    @Environment(\.dismiss) private var dismiss
    @State private var host = ""
    @State private var certificate: Data?
    @State private var identity: Data?
    @State private var password = ""
    @State private var result: ESPCheckResult?
    @State private var error: String?
    @State private var checking = false

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Label("Check your ESP", systemImage: "cpu").font(.title2.bold())
            Text("This reads the saved configuration over Wi-Fi. Your Pi settings stay unchanged. Credentials are only used in this window.")
            GroupBox {
                VStack(alignment: .leading, spacing: 10) {
                    TextField("Host or IP on the server certificate", text: $host)
                        .autocorrectionDisabled()
                        .onChange(of: host) {
                            certificate = nil
                            identity = nil
                            password = ""
                            reset()
                        }
                    HStack {
                        Button(certificate == nil ? "Choose server CA…" : "Replace server CA…") { choose(server: true) }
                        Button(identity == nil ? "Choose client (.p12)…" : "Replace client (.p12)…") { choose(server: false) }
                    }
                    SecureField("Client passphrase", text: $password)
                        .onChange(of: password) { if !password.isEmpty { reset() } }
                }.padding(8)
            }.disabled(checking)
            Text("On the ESP USB console, set the clock and run mobile-start. Check mobile-status if the 20-minute window has expired.").foregroundStyle(.secondary)
            if checking {
                ProgressView(ESPConnectionState.checking.message).controlSize(.small)
            } else if let error {
                Text(error).foregroundStyle(.red)
            } else if let result {
                Label(result.state.message, systemImage: result.state == .connected ? "checkmark.shield" : "exclamationmark.triangle")
                if let detail = result.detail { Text(detail) }
            }
            HStack {
                Spacer()
                Button("Done") { dismiss() }.keyboardShortcut(.cancelAction)
                Button(result == nil ? "Check connection" : "Check again") { check() }
                    .keyboardShortcut(.defaultAction)
            }.disabled(checking)
        }.padding(24).frame(width: 470).fixedSize(horizontal: false, vertical: true)
            .interactiveDismissDisabled(checking)
    }

    private func reset() { result = nil; error = nil }

    private func choose(server: Bool) {
        let panel = NSOpenPanel()
        panel.title = server ? "Server certificate or CA (PEM or DER)" : "Client identity (PKCS#12)"
        guard panel.runModal() == .OK, let url = panel.url else { return }
        reset()
        if server { certificate = nil } else { identity = nil; password = "" }
        do {
            let file = try FileHandle(forReadingFrom: url)
            defer { try? file.close() }
            let limit = server ? 16_384 : 65_536
            guard let data = try file.read(upToCount: limit + 1), !data.isEmpty, data.count <= limit else {
                throw ESPClientError.invalidInput
            }
            if server { certificate = data } else { identity = data }
        } catch {
            self.error = server ? ESPClientError.invalidCertificate.localizedDescription : ESPClientError.invalidIdentity.localizedDescription
        }
    }

    private func check() {
        reset()
        guard let address = try? ESPConnection(host: host) else {
            error = "Enter only the host or IP on the ESP certificate. Port 8443 is used automatically."
            return
        }
        guard let certificate, let identity else {
            error = ESPConnectionState.credentials.message
            return
        }
        guard !password.isEmpty else {
            error = "Enter the passphrase for a password-protected client identity."
            return
        }
        checking = true
        let phrase = password
        password = ""
        Task {
            let response = await ESPCheckResult.check {
                let client = try ESPClient(connection: address, certificate: certificate, identity: identity, password: phrase)
                return try await client.configuration()
            }
            if response.state == .credentials {
                error = "Check your certificate, client identity and passphrase."
            } else {
                result = response
            }
            checking = false
        }
    }
}
