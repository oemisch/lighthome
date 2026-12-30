import AppKit
import SwiftUI

struct Dashboard: View {
    private enum Page: String {
        case devices = "Overview", color = "Light look", configuration = "Advanced", backups = "Backups"
        var icon: String {
            switch self {
            case .devices: "house"
            case .color: "sun.max"
            case .configuration: "slider.horizontal.3"
            case .backups: "clock.arrow.circlepath"
            }
        }
    }

    private struct Review: Identifiable {
        let id = UUID()
        let plan: ChangePlan
        let input: Data
        let details: String
        var registration: DeviceRegistration? = nil
    }

    @AppStorage("sshTarget") private var target = ""
    @AppStorage("sshSetup") private var setupDirectory =
        Bundle.main.object(forInfoDictionaryKey: "LightHomeSSHSetup") as? String ?? ""
    @State private var showESP = false
    @State private var page: Page? = .devices
    @State private var config: Configuration?
    @State private var status: ServiceStatus?
    @State private var raw = ""
    @State private var originalRaw = ""
    @State private var profile = ColorProfile()
    @State private var resetProfile = false
    @State private var backups: [Backup]?
    @State private var backupToRestore: Backup?
    @State private var review: Review?
    @State private var pendingApply: Review?
    @State private var pairingNextStep: MatterPairingTarget?
    @State private var showConnection = false
    @State private var showAddDevice = false
    @State private var pendingRegistration: DeviceRegistration?
    @State private var busy = false
    @State private var message: String?
    @State private var error: String?
    private let demo = ProcessInfo.processInfo.arguments.contains("--demo")

    private var client: SSHClient {
        SSHClient(target: target, setupDirectory: setupDirectory)
    }

    var body: some View {
        NavigationSplitView {
            List(selection: $page) {
                Section("Home") {
                    destination(.devices)
                    destination(.color)
                }
                Section("Settings") {
                    if #available(macOS 15, *) {
                        Button { showESP = true } label: {
                            Label("Check ESP…", systemImage: "cpu")
                        }
                        .buttonStyle(.plain)
                        .disabled(busy || demo)
                    }
                    destination(.configuration)
                    destination(.backups)
                }
            }
            .navigationTitle("LightHome")
            .navigationSplitViewColumnWidth(min: 164, ideal: 180)
        } detail: {
            VStack(spacing: 0) {
                detail
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                if let message {
                    Divider()
                    Text(message).font(.callout).padding(10)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }
            .navigationTitle(page?.rawValue ?? "LightHome")
            .toolbar {
                if busy { ProgressView().controlSize(.small).accessibilityLabel("Working") }
                if config != nil {
                    Menu("Add Device", systemImage: "plus") {
                        Button("Add Device…") { showAddDevice = true }
                        if let targets = config?.effective.matterPairingTargets, !targets.isEmpty {
                            Menu("Pair a Registered Matter Device") {
                                ForEach(targets) { target in
                                    Button(target.name) { pairingNextStep = target }
                                }
                            }
                        }
                    }.disabled(busy)
                }
                Button("Refresh", systemImage: "arrow.clockwise") {
                    perform { try await load() }
                }
                .keyboardShortcut("r")
                .disabled(busy)
                Button("Connection", systemImage: "network") { showConnection = true }
                    .disabled(busy || demo)
            }
        }
        .task {
            if config == nil && (demo || !target.isEmpty || !setupDirectory.isEmpty) {
                perform { try await load() }
            }
        }
        .sheet(isPresented: $showESP) {
            if #available(macOS 15, *) { MacESPCheck() }
        }
        .sheet(isPresented: $showConnection) {
            ConnectionView(target: target, directory: setupDirectory) { newTarget, newDirectory in
                target = newTarget
                setupDirectory = newDirectory
                config = nil
                status = nil
                backups = nil
                showConnection = false
                perform { try await load() }
            }
        }
        .sheet(isPresented: $showAddDevice, onDismiss: reviewRegistration) {
            AddDeviceView(existingIDs: config?.effective.reservedDeviceIDs ?? []) { registration in
                pendingRegistration = registration
                showAddDevice = false
            }
            .frame(minWidth: 520, idealWidth: 520, minHeight: 420)
        }
        .sheet(item: $review, onDismiss: applyPendingReview) { current in
            VStack(alignment: .leading, spacing: 16) {
                Text(current.registration == nil ? "Review configuration" : "Review new device")
                    .font(.title2.bold())
                if let device = current.registration {
                    LabeledContent("Name", value: device.name)
                    LabeledContent("Device type", value: device.kind.rawValue)
                    if device.gatewayID == nil {
                        Text("After saving, scan a Matter QR image or enter a fresh setup code to pair the accessory.")
                            .foregroundStyle(.secondary)
                    }
                    ScrollView {
                        DisclosureGroup("Configuration plan") {
                            planDetails(current.details)
                                .padding(.top, 8)
                        }
                    }
                } else {
                    Text(current.plan.changed ? "Save these changes to the Pi. Activate them separately using the terminal." : "This configuration matches what is stored on the Pi.")
                    ScrollView {
                        planDetails(current.details)
                    }
                }
                HStack {
                    Spacer()
                    Button("Close", role: .cancel) { review = nil }
                    Button("Save to Pi") {
                        pendingApply = current
                        review = nil
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(!current.plan.changed || demo)
                }
            }.padding(24).frame(width: 600, height: 460)
        }
        .sheet(item: $pairingNextStep) { next in
            MatterPairingView(target: next, demo: demo, pair: { code in
                try await client.pair(deviceID: next.id, code: code)
            }, completed: {
                perform {
                    try await load()
                    message = "Accessory paired. Native releases may need a separate refresh before controlling it."
                }
            })
        }
        .alert("LightHome", isPresented: Binding(
            get: { error != nil }, set: { if !$0 { error = nil } }
        )) {
            Button("OK") { error = nil }
        } message: { Text(error ?? "") }
        .confirmationDialog("Restore this configuration backup?", isPresented: Binding(
            get: { backupToRestore != nil }, set: { if !$0 { backupToRestore = nil } }
        ), titleVisibility: .visible, presenting: backupToRestore) { backup in
            Button("Restore Backup") {
                guard let revision = config?.revision else { return }
                perform {
                    _ = try await client.run(.restore(backup.revision, revision))
                    message = "Backup restored. Activate it separately using the terminal."
                    try await load()
                }
            }
        }
    }

    private func destination(_ destination: Page) -> some View {
        Label(destination.rawValue, systemImage: destination.icon).tag(destination)
    }

    @ViewBuilder private var detail: some View {
        if let page, page == .devices {
            if let status {
                MacOverview(status: status, config: config, demo: demo) {
                    self.page = .color
                }
            } else {
                ContentUnavailableView {
                    Label("Connect to your Pi", systemImage: "lightbulb")
                } description: {
                    Text("Use your LightHome SSH setup to see devices and edit settings.")
                } actions: {
                    Button("Configure Connection") { showConnection = true }.disabled(busy)
                }
            }
        } else if config == nil {
            ContentUnavailableView("Configuration Unavailable", systemImage: "network.slash",
                                   description: Text("Connect to your Pi and refresh."))
        } else {
            switch page {
            case .color:
                ColorProfileView(profile: $profile, reset: $resetProfile) {
                    perform { try await previewColor() }
                }.disabled(busy)
            case .configuration:
                VStack(alignment: .leading, spacing: 12) {
                    Text("Edit device settings and dimmer assignments in the stored JSON.").foregroundStyle(.secondary)
                    TextEditor(text: $raw)
                        .font(.system(.body, design: .monospaced))
                        .accessibilityLabel("Configuration JSON")
                        .border(.quaternary)
                    HStack {
                        Button("Discard Edits") { raw = originalRaw }
                        Spacer()
                        Button("Review Changes") { perform { try await preview(Data(raw.utf8)) } }
                            .buttonStyle(.borderedProminent)
                    }.disabled(raw == originalRaw)
                }.padding(20).disabled(busy)
            case .backups:
                VStack(alignment: .leading) {
                    Button("Load Backups") {
                        perform {
                            backups = demo ? [] : try JSONDecoder().decode([Backup].self, from: await client.run(.backups))
                        }
                    }.padding([.top, .horizontal], 20).disabled(busy)
                    if let backups, !backups.isEmpty {
                        List(backups) { backup in
                            HStack {
                                VStack(alignment: .leading) {
                                    Text(backup.createdAt)
                                    Text(String(backup.revision.prefix(12))).font(.caption.monospaced())
                                }
                                Spacer()
                                Button("Restore…") { backupToRestore = backup }.disabled(busy)
                            }
                        }
                    } else {
                        ContentUnavailableView(backups == nil ? "Load configuration backups" : "No backups",
                                               systemImage: "clock.arrow.circlepath")
                    }
                }
            default: EmptyView()
            }
        }
    }

    private func planDetails(_ details: String) -> some View {
        Text(details).font(.system(.body, design: .monospaced))
            .textSelection(.enabled)
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(12)
            .background(.quaternary, in: RoundedRectangle(cornerRadius: 8))
    }

    private func applyPendingReview() {
        guard let current = pendingApply else { return }
        pendingApply = nil
        perform {
            _ = try await client.run(.apply(current.plan.expectedRevision), input: current.input)
            if let device = current.registration, device.gatewayID == nil {
                message = "Device saved. You can finish pairing now or return to it later."
                do {
                    try await load()
                } catch {
                    message = "Device saved. Refresh the overview after pairing."
                }
                pairingNextStep = MatterPairingTarget(id: device.id, name: device.name)
            } else {
                message = "Configuration saved. Activate it separately using the terminal."
                try await load()
            }
        }
    }

    private func reviewRegistration() {
        guard let registration = pendingRegistration else { return }
        pendingRegistration = nil
        perform {
            let candidate = try registration.candidate(from: originalRaw)
            try await preview(candidate, registration: registration)
        }
    }

    private func perform(_ action: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        busy = true
        message = nil
        Task {
            defer { busy = false }
            do { try await action() }
            catch { self.error = error.localizedDescription }
        }
    }

    private func load() async throws {
        if demo {
            try updateConfiguration(Data(DemoData.config.utf8))
            status = try JSONDecoder().decode(ServiceStatus.self, from: Data(DemoData.status.utf8))
        } else {
            status = try JSONDecoder().decode(ServiceStatus.self, from: await client.run(.status))
            try updateConfiguration(await client.run(.config))
        }
        backups = nil
    }

    private func updateConfiguration(_ data: Data) throws {
        let decoded = try JSONDecoder().decode(Configuration.self, from: data)
        guard let rawObject = try jsonObject(data)["raw"] as? [String: Any] else {
            throw ConfigurationError.response
        }
        originalRaw = try formattedJSON(rawObject)
        raw = originalRaw
        profile = decoded.effective.colorProfile
        resetProfile = false
        config = decoded
    }

    private func previewColor() async throws {
        var candidate = try jsonObject(Data(originalRaw.utf8))
        candidate["colorProfile"] = resetProfile ? nil : try jsonObject(profile.canonicalData)
        try await preview(JSONSerialization.data(withJSONObject: candidate, options: [.sortedKeys]))
    }

    private func preview(_ candidate: Data, registration: DeviceRegistration? = nil) async throws {
        _ = try jsonObject(candidate)
        if demo {
            review = Review(plan: ChangePlan(expectedRevision: "demo", proposedRevision: "demo", changed: true),
                            input: candidate, details: "Demo configuration\n\n" + formattedCandidate(candidate),
                            registration: registration)
            return
        }
        guard let revision = config?.revision else { throw ConfigurationError.response }
        let validation = try await client.run(.validate, input: candidate)
        let planData = try await client.run(.plan, input: candidate)
        let plan = try JSONDecoder().decode(ChangePlan.self, from: planData)
        guard plan.expectedRevision == revision else { throw ConfigurationError.stale }
        let effective = (try jsonObject(validation)["effective"] as? [String: Any])?["colorProfile"]
        var details = try formattedJSON(jsonObject(planData))
        if let effective {
            details += "\n\nEffective color profile\n" + (try formattedJSON(effective))
        }
        review = Review(plan: plan, input: candidate, details: details, registration: registration)
    }

    private func formattedCandidate(_ candidate: Data) -> String {
        (try? formattedJSON(jsonObject(candidate))) ?? ""
    }


}

private struct ConnectionView: View {
    @State var target: String
    @State var directory: String
    let connect: (String, String) -> Void
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        Form {
            TextField("SSH destination", text: $target, prompt: Text("user@lighthome.local"))
            TextField("SSH setup folder", text: $directory, prompt: Text("Optional path to .local"))
            Text("Enter an SSH destination or use a LightHome setup folder containing pi-target. The Pi must already be trusted by SSH.")
                .foregroundStyle(.secondary)
            HStack {
                Spacer()
                Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Connect") { connect(target, directory) }
                    .buttonStyle(.borderedProminent).keyboardShortcut(.defaultAction)
                    .disabled(target.trimmingCharacters(in: .whitespaces).isEmpty &&
                              directory.trimmingCharacters(in: .whitespaces).isEmpty)
            }
        }.formStyle(.grouped).frame(width: 520).padding(12)
    }
}
