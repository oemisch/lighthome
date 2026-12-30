import SwiftUI

@main
struct LightHomeApp: App {
    var body: some Scene {
        WindowGroup { MobileDashboard() }
    }
}

private enum AppTab: Hashable {
    case devices, color, settings
}

struct MobileDashboard: View {
    @State private var session = MobileSession()
    @AppStorage("esp.controller.host") private var espHost = ""
    @AppStorage("esp.controller.port") private var espPort = 8443
    @AppStorage("devices.preferPi") private var preferPi = false

    private var esp: ESPConnection? {
        guard !session.demo, !preferPi else { return nil }
        return try? ESPConnection(host: espHost, port: espPort)
    }
    @State private var showAddDevice = false
    @State private var pendingDevice: DeviceRegistration?
    @State private var pairingDevice: MatterPairingTarget?
    @State private var pendingSave: MobileSession.Review?
    @State private var tab: AppTab = ProcessInfo.processInfo.arguments.contains("--color") ? .color : .devices

    var body: some View {
        @Bindable var session = session

        TabView(selection: $tab) {
            NavigationStack {
                devices
                    .navigationTitle("LightHome")
                    .navigationBarTitleDisplayMode(.inline)
                    .toolbar {
                        ToolbarItem(placement: .primaryAction) {
                            if esp != nil {
                                NavigationLink { ESPControllerDestination(manageConnection: true) } label: {
                                    Label("ESP Connection", systemImage: "gearshape")
                                }
                            } else if session.busy {
                                ProgressView().accessibilityLabel("Connecting")
                            } else {
                                if session.configuration != nil {
                                    Button("Add Device", systemImage: "plus") { showAddDevice = true }
                                }
                                if session.status != nil && espPort != ESPConnection.persistentPort {
                                    NavigationLink {
                                        ESPControllerDestination()
                                    } label: {
                                        Label("Pair with ESP", systemImage: "qrcode.viewfinder")
                                    }
                                }
                                if session.demo || (esp == nil && session.connection.complete) {
                                    Button("Refresh", systemImage: "arrow.clockwise") {
                                        session.perform { try await session.load() }
                                    }
                                }
                            }
                        }
                    }
            }
            .id(session.demo)
            .tabItem { Label("Devices", systemImage: "lightbulb") }
            .tag(AppTab.devices)

            NavigationStack {
                Group {
                    if esp != nil {
                        ContentUnavailableView("Warmth is available on Pi only", systemImage: "sun.max")
                    } else if session.configuration != nil {
                        ColorProfileView(profile: $session.profile, reset: $session.resetProfile) {
                            session.perform { try await session.previewProfile() }
                        }.disabled(session.busy)
                    } else {
                        ContentUnavailableView("Color Profile Unavailable", systemImage: "sun.max",
                                               description: Text("Connect to your Pi to load its profile."))
                    }
                }
                .navigationTitle("Warmth")
                .navigationBarTitleDisplayMode(.inline)
            }
            .tabItem { Label("Warmth", systemImage: "sun.max") }
            .tag(AppTab.color)

            NavigationStack {
                List {
                    if !session.demo && !espHost.isEmpty && session.connection.complete {
                        Picker("Show devices from", selection: $preferPi) {
                            Text("LightHome ESP").tag(false)
                            Text("Raspberry Pi").tag(true)
                        }
                        .onChange(of: preferPi) { _, selected in
                            if selected { session.perform { try await session.load() } }
                        }
                    }
                    Section("ESP Controller") {
                        NavigationLink {
                            ESPControllerDestination(manageConnection: true)
                        } label: { Label("ESP Connection", systemImage: "lock.shield") }
                        if espPort != ESPConnection.persistentPort {
                            NavigationLink {
                                ESPControllerDestination()
                            } label: { Label("Pair with ESP", systemImage: "qrcode.viewfinder") }
                        }
                    }
                    Section("Raspberry Pi") {
                        NavigationLink {
                            ConnectionForm(draft: session.connection, busy: session.busy) { connection in
                                tab = .devices
                                preferPi = true
                                session.connect(connection)
                            }.navigationTitle("SSH Connection")
                        } label: { Label("SSH Connection", systemImage: "network") }

                        if let targets = session.configuration?.effective.matterPairingTargets, !targets.isEmpty {
                            Menu {
                                ForEach(targets) { target in
                                    Button(target.name) { pairingDevice = target }
                                }
                            } label: { Label("Pair a Matter Accessory", systemImage: "qrcode.viewfinder") }
                        }
                        if session.configuration != nil {
                            NavigationLink {
                                ConfigurationEditor(session: session)
                            } label: { Label("Configuration JSON", systemImage: "doc.text") }
                            NavigationLink {
                                BackupsView(session: session)
                            } label: { Label("Backups", systemImage: "clock.arrow.circlepath") }
                        }
                    }
                    Section {
                        Button(session.demo ? "Leave Demo" : "Try Demo", systemImage: "play.rectangle") {
                            session.demo.toggle()
                            session.status = nil
                            session.configuration = nil
                            tab = .devices
                            if session.demo { session.perform { try await session.load() } }
                        }
                    }
                }
                .disabled(session.busy)
                .navigationTitle("Settings")
            }
            .tabItem { Label("Settings", systemImage: "gearshape") }
            .tag(AppTab.settings)
        }
        .tint(Color(red: 0.65, green: 0.32, blue: 0.08))
        .task {
            if session.demo || (esp == nil && session.connection.complete) {
                session.perform {
                    try await session.load()
                    if session.demo {
                        if ProcessInfo.processInfo.arguments.contains("--add-device") { showAddDevice = true }
                        if ProcessInfo.processInfo.arguments.contains("--pair") {
                            pairingDevice = MatterPairingTarget(id: "desk", name: "Reading Lamp")
                        }
                    }
                }
            }
        }
        .sheet(isPresented: $showAddDevice, onDismiss: reviewNewDevice) {
            AddDeviceView(existingIDs: existingIDs) {
                pendingDevice = $0
                showAddDevice = false
            }
        }
        .sheet(item: $pairingDevice) { target in
            MatterPairingView(target: target, demo: session.demo, pair: { code in
                try await session.connection.client.pair(deviceID: target.id, code: code)
            }, completed: {
                session.perform {
                    try await session.load()
                }
            })
        }
        .sheet(item: $session.review, onDismiss: applyPendingReview) { review in
            NavigationStack {
                ScrollView {
                    VStack(alignment: .leading, spacing: 16) {
                        Text(session.demo ? "Demo preview" : review.plan.changed
                             ? "Review the changes before saving to the Pi."
                             : "This configuration matches what is stored on the Pi.")
                            .font(.headline)
                        if let device = review.registration {
                            Label(device.name, systemImage: "plus.circle.fill").font(.title2.bold())
                            Text(device.kind.rawValue).foregroundStyle(.secondary)
                            Text(device.gatewayID == nil
                                 ? "After saving, scan the Matter QR code or enter a setup code."
                                 : "This device will use your existing IKEA gateway.")
                            DisclosureGroup("Configuration details") { planText(review.details) }
                        } else {
                            planText(review.details)
                        }
                    }.padding()
                    .frame(maxWidth: .infinity, alignment: .leading)
                }
                .navigationTitle("Review Changes")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar {
                    ToolbarItem(placement: .cancellationAction) {
                        Button("Close") { session.review = nil }
                    }
                    ToolbarItem(placement: .confirmationAction) {
                        Button("Save") {
                            pendingSave = review
                            session.review = nil
                        }.disabled(session.demo || !review.plan.changed)
                    }
                }
            }
        }
        .alert("LightHome", isPresented: Binding(
            get: { session.error != nil || session.message != nil },
            set: { if !$0 { session.error = nil; session.message = nil } }
        )) {
            Button("OK") { session.error = nil; session.message = nil }
        } message: { Text(session.error ?? session.message ?? "") }
    }

    private var existingIDs: Set<String> {
        session.configuration?.effective.reservedDeviceIDs ?? []
    }

    private func applyPendingReview() {
        guard let review = pendingSave else { return }
        pendingSave = nil
        session.perform {
            try await session.save(review)
            if let device = review.registration {
                if device.gatewayID == nil {
                    pairingDevice = MatterPairingTarget(id: device.id, name: device.name)
                } else {
                    session.message = "Device added. Activate it separately on your Pi."
                }
            }
            try await session.load()
        }
    }

    private func reviewNewDevice() {
        guard let device = pendingDevice else { return }
        pendingDevice = nil
        session.perform {
            try await session.preview(device.candidate(from: session.originalRaw), registration: device)
        }
    }

    private func planText(_ text: String) -> some View {
        Text(text).font(.system(.footnote, design: .monospaced)).textSelection(.enabled)
    }

    @ViewBuilder private var devices: some View {
        if let esp {
            ESPOverview(connection: esp).id(esp)
        } else if let status = session.status {
            HomeOverview(status: status, configuration: session.configuration, demo: session.demo) {
                tab = .color
            }
        } else if session.busy {
            ProgressView("Connecting to your Pi…")
                .frame(maxWidth: .infinity, maxHeight: .infinity)
        } else {
            ContentUnavailableView {
                Label("Connect to LightHome", systemImage: "lightbulb")
            } description: {
                Text("Connect to your hub to see its devices and assignments.")
            } actions: {
                NavigationLink("Connect to ESP") { ESPControllerDestination(manageConnection: true) }
                    .buttonStyle(.borderedProminent)
                Button("Pi Connection Settings") { tab = .settings }
                Button("Try Demo") {
                    session.demo = true
                    session.perform { try await session.load() }
                }
            }
        }
    }
}

private struct ConfigurationEditor: View {
    @Bindable var session: MobileSession

    var body: some View {
        TextEditor(text: $session.raw)
            .font(.system(.footnote, design: .monospaced))
            .autocorrectionDisabled().textInputAutocapitalization(.never)
            .accessibilityLabel("Configuration JSON")
            .padding(.horizontal, 10)
            .navigationTitle("Configuration JSON")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                Button("Review") {
                    session.perform { try await session.preview(Data(session.raw.utf8)) }
                }.disabled(session.busy || session.raw == session.originalRaw)
            }
    }
}

private struct BackupsView: View {
    let session: MobileSession
    @State private var selected: Backup?

    var body: some View {
        Group {
            if let backups = session.backups, !backups.isEmpty {
                List(backups) { backup in
                    Button { selected = backup } label: {
                        VStack(alignment: .leading) {
                            Text(backup.createdAt)
                            Text(String(backup.revision.prefix(12))).font(.caption.monospaced())
                        }
                    }.disabled(session.busy)
                }
            } else if session.busy {
                ProgressView()
            } else {
                ContentUnavailableView("No Backups", systemImage: "clock.arrow.circlepath")
            }
        }
        .navigationTitle("Backups")
        .task { session.perform { try await session.loadBackups() } }
        .confirmationDialog("Restore this configuration backup?", isPresented: Binding(
            get: { selected != nil }, set: { if !$0 { selected = nil } }
        ), titleVisibility: .visible, presenting: selected) { backup in
            Button("Restore Backup") { session.perform { try await session.restore(backup) } }
        }
    }
}

#Preview("Dashboard") {
    MobileDashboard()
}
