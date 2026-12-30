import AVFoundation
import SwiftUI
import VisionKit

@MainActor
struct ESPPairingView: View {
    private enum NetworkMode: String, CaseIterable {
        case wifi = "Wi-Fi"
        case thread = "Thread"
        case onNetwork = "Already on the network"
    }

    private struct Watch: Equatable {
        let id: String
        let refresh: Int
    }

    let client: ESPClient
    @SceneStorage private var operationID: String
    @State private var mode: NetworkMode = .wifi
    @State private var qr: String?
    @State private var ssid = ""
    @State private var password = ""
    @State private var dataset = ""
    @State private var showingScanner = false
    @State private var command: Task<Void, Never>?
    @State private var requestingStatus = false
    @State private var refresh = 0
    @State private var operation: ESPOperation?
    @State private var peers: [ESPPeer]?
    @State private var reconcileNode: String?
    @State private var selectedEndpoint: Int?
    @State private var role = ""
    @State private var plan: ESPRegistrationPlan?
    @State private var registrationNeedsCheck = false
    @State private var registeredRevision: String?
    @State private var error: String?

    init(client: ESPClient, connectionID: String) {
        self.client = client
        _operationID = SceneStorage(wrappedValue: "", "esp.pairing.operation.\(connectionID)")
    }

    private var busy: Bool { command != nil || requestingStatus }

    var body: some View {
        let watch = Watch(id: operationID, refresh: refresh)
        Form {
            if let registeredRevision {
                Section {
                    Label("Device registered", systemImage: "checkmark.circle.fill")
                    Text("Saved to ESP configuration revision \(registeredRevision).")
                    Button("Pair Another Device", action: reset)
                }
            } else if operationID.isEmpty {
                setupSection
            } else {
                statusSection
                if let operation { registrationSection(operation) }
            }
            if let error {
                Section { Text(error).foregroundStyle(.red) }
            }
            if registeredRevision == nil { peersSection }
        }
        .navigationTitle("ESP Pairing")
        .navigationBarTitleDisplayMode(.inline)
        .sheet(isPresented: $showingScanner) {
            NavigationStack {
                MatterCameraScanner(onCode: { code in
                    qr = code
                    error = nil
                    showingScanner = false
                }, onFailure: {
                    showingScanner = false
                    error = "Camera scanning is unavailable."
                })
                .ignoresSafeArea(edges: .bottom)
                .navigationTitle("Scan Matter Code")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { Button("Cancel") { showingScanner = false } }
            }
        }
        .task(id: watch) { await poll(watch.id) }
        .onChange(of: mode) { _, _ in clearNetworkFields() }
        .onChange(of: selectedEndpoint) { _, _ in plan = nil }
        .onChange(of: role) { _, _ in plan = nil }
        .onDisappear {
            clearSetupFields()
            command?.cancel()
        }
        .confirmationDialog("Reconcile pending device?",
                            isPresented: Binding(get: { reconcileNode != nil }, set: {
                                if !$0 { reconcileNode = nil }
                            })) {
            if let node = reconcileNode {
                Button("Reconcile") {
                    reconcileNode = nil
                    start { try await client.reconcile(id: $0, node: node) }
                }
            }
            Button("Cancel", role: .cancel) { reconcileNode = nil }
        } message: {
            Text("Wait at least three minutes after the failed pairing attempt before continuing.")
        }
    }

    private var setupSection: some View {
        Section {
            Button(qr == nil ? "Scan Matter QR Code" : "Rescan Matter QR Code", systemImage: "qrcode.viewfinder") {
                Task { await openCamera() }
            }
            if qr != nil {
                Label("Matter QR code scanned", systemImage: "checkmark.circle")
            }
            Picker("Accessory network", selection: $mode) {
                ForEach(NetworkMode.allCases, id: \.self) { Text($0.rawValue).tag($0) }
            }
            if mode == .wifi {
                TextField("Wi-Fi network name", text: $ssid)
                    .textInputAutocapitalization(.never).autocorrectionDisabled().privacySensitive()
                SecureField("Wi-Fi password", text: $password)
                    .textInputAutocapitalization(.never).autocorrectionDisabled().privacySensitive()
            } else if mode == .thread {
                SecureField("Thread Active Operational Dataset (hex)", text: $dataset)
                    .textInputAutocapitalization(.never).autocorrectionDisabled().privacySensitive()
            }
            Button("Start Pairing", action: submitPairing)
                .disabled(qr == nil || pairingNetwork == nil || busy)
        } header: {
            Text("Matter accessory")
        } footer: {
            Text("Put the accessory in pairing mode. Stop Matter routing on the ESP before starting.")
            if mode == .thread {
                Text("Use the full dataset for a reachable Thread border router.")
            }
        }
    }

    private var statusSection: some View {
        Section("Pairing progress") {
            if let operation {
                Label(statusTitle(operation), systemImage: statusIcon(operation.state))
                    .accessibilityAddTraits(.isHeader)
                if operation.state == .running {
                    ProgressView(stageDescription(operation.stage))
                    if operation.cancelRequested {
                        Text("Cancellation requested.").foregroundStyle(.secondary)
                    } else {
                        Button("Cancel Operation", role: .destructive) {
                            let id = operation.id
                            perform { self.operation = try await client.cancel(id: id) }
                        }.disabled(busy)
                    }
                } else if operation.state == .failed {
                    LabeledContent("Last step", value: stageDescription(operation.stage))
                    if operation.trustStep > 0 {
                        LabeledContent("Trust diagnostic", value: String(operation.trustStep))
                    }
                }
                if let node = operation.node { LabeledContent("Matter node", value: node) }
            } else if busy {
                ProgressView("Checking the ESP…")
            } else {
                Text("Waiting for the ESP to report this operation.")
            }
            if operation == nil || (operation?.state == .running && error != nil) {
                Button("Check Status") { error = nil; refresh += 1 }.disabled(busy)
            }
            if operation?.state != .running && !busy {
                Button("Start Over", action: reset)
            }
        }
    }

    @ViewBuilder
    private func registrationSection(_ operation: ESPOperation) -> some View {
        if operation.state == .succeeded, let node = operation.node {
            if operation.mode == "inspect" {
                let endpoints = (operation.endpoints ?? []).filter { $0.profile.canRegister }
                Section("Register endpoint") {
                    ForEach((operation.endpoints ?? []).filter { !$0.profile.canRegister }) { item in
                        LabeledContent("Endpoint \(item.endpoint)", value: item.profile.title)
                            .foregroundStyle(.secondary)
                    }
                    if endpoints.isEmpty {
                        Text("No supported lamp or outlet endpoint was verified.")
                    } else {
                        Picker("Endpoint", selection: $selectedEndpoint) {
                            Text("Select endpoint").tag(nil as Int?)
                            ForEach(endpoints) { endpoint in
                                Text("\(endpoint.endpoint) · \(endpoint.profile.title)")
                                    .tag(Optional(endpoint.endpoint))
                            }
                        }.disabled(busy || registrationNeedsCheck)
                        TextField("Device ID", text: $role)
                            .textInputAutocapitalization(.never).autocorrectionDisabled()
                            .disabled(busy || registrationNeedsCheck)
                        Text("Use up to 40 lowercase letters, digits, or hyphens. Start with a letter.")
                            .foregroundStyle(.secondary)
                        Button("Review Registration") {
                            guard let endpoint = endpoints.first(where: { $0.endpoint == selectedEndpoint }) else { return }
                            let name = role
                            perform {
                                plan = nil
                                let revision = try await client.revision()
                                plan = try await client.planRegistration(revision: revision, node: node,
                                                                         endpoint: endpoint.endpoint, profile: endpoint.profile,
                                                                         name: name, inspection: operation.id)
                            }
                        }.disabled(busy || registrationNeedsCheck || selectedEndpoint == nil || !validRole)
                    }
                    Button("Inspect Again") { inspect(node) }.disabled(busy || registrationNeedsCheck)
                }
                if let plan {
                    Section("Review registration") {
                        LabeledContent("Device ID", value: plan.name)
                        LabeledContent("Matter node", value: plan.node)
                        LabeledContent("Endpoint", value: String(plan.endpoint))
                        LabeledContent("Profile", value: plan.profile.title)
                        LabeledContent("Base revision", value: plan.revision)
                        if registrationNeedsCheck {
                            Text("Check the saved configuration before submitting another registration.")
                                .foregroundStyle(.secondary)
                            Button("Check Saved Registration") {
                                perform {
                                    if let revision = try await client.registeredRevision(for: plan) {
                                        finishRegistration(revision)
                                    } else {
                                        registrationNeedsCheck = false
                                        self.plan = nil
                                        error = "No matching registration is saved. Review a new plan before trying again."
                                    }
                                }
                            }.disabled(busy)
                        } else {
                            Button("Register Device") {
                                perform { try await apply(plan) }
                            }.disabled(busy)
                        }
                    }
                }
            } else {
                Section("Paired accessory") {
                    Button("Inspect Endpoints") { inspect(node) }.disabled(busy)
                }
            }
        }
    }

    private var peersSection: some View {
        Section("Board peers") {
            Button("Check Board Peers") {
                perform { peers = try await client.peers() }
            }.disabled(busy || registrationNeedsCheck || operation?.state == .running)
            if let peers {
                let recoverable = peers.filter { $0.state != .reserved }
                if recoverable.isEmpty { Text("No confirmed or completion-pending peers.") }
                ForEach(recoverable, id: \.node) { peer in
                    if peer.state == .confirmed {
                        Button("Inspect Node \(peer.node)") { inspect(peer.node) }
                            .disabled(busy || registrationNeedsCheck || operation?.state == .running)
                    } else {
                        Button("Reconcile Node \(peer.node)…") { reconcileNode = peer.node }
                            .disabled(busy || registrationNeedsCheck || operation?.state == .running)
                    }
                }
            }
        }
    }

    private var pairingNetwork: ESPPairingNetwork? {
        switch mode {
        case .wifi:
            guard (1...32).contains(ssid.utf8.count),
                  ssid.utf8.allSatisfy({ $0 >= 32 && $0 != 127 }) else { return nil }
            let bytes = password.utf8
            let passphrase = (8...63).contains(bytes.count) && bytes.allSatisfy { (32...126).contains($0) }
            guard passphrase || (bytes.count == 64 && bytes.allSatisfy(Self.isHexDigit)) else { return nil }
            return .wifi(ssid: ssid, password: password)
        case .thread:
            let bytes = dataset.utf8
            guard (2...508).contains(bytes.count), bytes.count.isMultiple(of: 2),
                  bytes.allSatisfy(Self.isHexDigit) else { return nil }
            return .thread(dataset: dataset)
        case .onNetwork:
            return .onNetwork
        }
    }

    private var validRole: Bool {
        let bytes = role.utf8
        guard let first = bytes.first, (97...122).contains(first), bytes.count <= 40 else { return false }
        return bytes.allSatisfy { (97...122).contains($0) || (48...57).contains($0) || $0 == 45 }
    }

    private static func isHexDigit(_ byte: UInt8) -> Bool {
        (48...57).contains(byte) || (65...70).contains(byte) || (97...102).contains(byte)
    }

    private func openCamera() async {
        guard DataScannerViewController.isSupported else {
            error = "Camera QR scanning is unavailable on this device."
            return
        }
        let allowed: Bool
        switch AVCaptureDevice.authorizationStatus(for: .video) {
        case .authorized: allowed = true
        case .notDetermined: allowed = await AVCaptureDevice.requestAccess(for: .video)
        default: allowed = false
        }
        guard allowed else {
            error = "Enable camera access for LightHome in Settings to scan the Matter QR code."
            return
        }
        guard DataScannerViewController.isAvailable else {
            error = "The camera is currently unavailable."
            return
        }
        error = nil
        showingScanner = true
    }

    private func clearNetworkFields() {
        ssid = ""
        password = ""
        dataset = ""
    }

    private func clearSetupFields() {
        qr = nil
        clearNetworkFields()
    }

    private func submitPairing() {
        guard !busy, let qr, let network = pairingNetwork else { return }
        clearSetupFields()
        start { try await client.pair(id: $0, qr: qr, network: network) }
    }

    private func inspect(_ node: String) {
        start { try await client.inspect(id: $0, node: node) }
    }

    private func apply(_ plan: ESPRegistrationPlan) async throws {
        registrationNeedsCheck = true
        let revision: String
        do {
            revision = try await client.applyRegistration(plan)
        } catch {
            if let clientError = error as? ESPClientError, clientError.isRegistrationConflict {
                registrationNeedsCheck = false
                self.plan = nil
                throw error
            }
            // The write may have succeeded before the reply was interrupted.
            // Verify the exact entry with a read and leave resubmission manual.
            try Task.checkCancellation()
            let committed = try await client.registeredRevision(for: plan)
            try Task.checkCancellation()
            guard let committed else {
                registrationNeedsCheck = false
                self.plan = nil
                throw error
            }
            revision = committed
        }
        finishRegistration(revision)
    }

    private func finishRegistration(_ revision: String) {
        reset()
        registeredRevision = revision
    }

    private func start(_ submit: @escaping @MainActor (String) async throws -> ESPOperation) {
        guard !busy else { return }
        let id = ESPClient.operationID()
        operationID = id
        operation = nil
        plan = nil
        selectedEndpoint = nil
        registeredRevision = nil
        perform {
            operation = try await submit(id)
        }
    }

    private func perform(_ action: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        error = nil
        command = Task { @MainActor in
            defer { command = nil }
            do {
                try await action()
            } catch {
                if !Task.isCancelled { self.error = message(for: error) }
            }
        }
    }

    private func poll(_ id: String) async {
        guard !id.isEmpty else { return }
        while !Task.isCancelled && operationID == id {
            if command != nil {
                try? await Task.sleep(for: .milliseconds(200))
                continue
            }
            if let operation, operation.id == id, operation.state != .running { return }
            requestingStatus = true
            let snapshot: ESPOperation
            do {
                snapshot = try await client.operation(id: id)
                requestingStatus = false
            } catch {
                requestingStatus = false
                if !Task.isCancelled && operationID == id && self.error == nil {
                    self.error = message(for: error)
                }
                return
            }
            guard !Task.isCancelled && operationID == id else { return }
            if operation == nil { error = nil }
            operation = snapshot
            if snapshot.state != .running { return }
            try? await Task.sleep(for: .seconds(1))
        }
    }

    private func reset() {
        clearSetupFields()
        operationID = ""
        operation = nil
        peers = nil
        selectedEndpoint = nil
        role = ""
        plan = nil
        registrationNeedsCheck = false
        registeredRevision = nil
        error = nil
    }

    private func message(for error: Error) -> String {
        if let esp = error as? ESPClientError, case let .http(status, code) = esp {
            switch code {
            case "operation_not_found":
                return "The board no longer has this operation. Check Board Peers before trying a new pairing."
            case "operation_unavailable":
                return "The ESP rejected the operation. Check that the board owns the fabric and Matter routing is stopped."
            case "ble_unavailable":
                return "Factory-new accessories require the ESP firmware with BLE."
            case "inspection_required":
                return "Inspect the accessory again before planning or saving its registration."
            case "stale_revision", "stale_plan":
                return "The registration preview is stale. Review registration again."
            case "controller_unavailable":
                return "The ESP is unavailable. Check its mobile listener and trusted clock."
            default:
                return "The ESP rejected the request (HTTP \(status))."
            }
        }
        if let esp = error as? ESPClientError, let description = esp.errorDescription {
            return description
        }
        return "Couldn’t reach the ESP securely. Check the connection and try checking the operation status."
    }

    private func statusTitle(_ operation: ESPOperation) -> String {
        switch operation.state {
        case .running: return operation.mode == "inspect" ? "Inspecting endpoints" : "Operation in progress"
        case .succeeded: return operation.mode == "inspect" ? "Inspection complete" : "Pairing confirmed"
        case .failed: return "Operation failed"
        case .cancelled: return "Operation cancelled"
        }
    }

    private func statusIcon(_ state: ESPOperationState) -> String {
        switch state {
        case .running: return "clock"
        case .succeeded: return "checkmark.circle.fill"
        case .failed: return "exclamationmark.triangle"
        case .cancelled: return "xmark.circle"
        }
    }

    private func stageDescription(_ stage: Int) -> String {
        switch stage {
        case 1...3: return "Preparing Matter session"
        case 4: return "Discovering the accessory"
        case 5: return "Opening a secure pairing session"
        case 6...8: return "Verifying the accessory"
        case 9...11: return "Issuing device credentials"
        case 12: return "Joining the accessory to the network"
        case 13...15: return "Confirming the device on the fabric"
        case 16: return "Reconciling the previous pairing"
        case 17...18: return "Reading endpoint capabilities"
        default: return "Waiting for the ESP"
        }
    }


}
