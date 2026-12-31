import SwiftUI
import Network
import CryptoKit

enum ESPFavorites {
    static func key(_ connection: ESPConnection, _ item: ESPInventory.Item) -> String {
        let scope = "\(connection.host)/\(connection.port)/\(item.kind.rawValue)/\(item.id)"
        return Data(SHA256.hash(data: Data(scope.utf8))).base64EncodedString()
    }

    static func toggling(_ key: String, in saved: String) -> String {
        var keys = Set(saved.split(separator: " ").map(String.init))
        if !keys.insert(key).inserted { keys.remove(key) }
        return keys.sorted().joined(separator: " ")
    }
}

// TN3179. Only a positive policy denial changes the transport diagnosis.
// The browser never supplies a hub address, identity or credentials.
enum LocalAccess {
    static func denied(_ code: Int?) -> Bool { code == -65570 } // kDNSServiceErr_PolicyDenied

    static func diagnose(_ result: ESPConnectionState, probe: () async -> Bool = policyDenied) async -> ESPConnectionState {
        guard result == .offline, !Task.isCancelled else { return result }
        return await probe() ? .localNetworkDenied : result
    }

    private static func policyDenied() async -> Bool {
        let browser = NWBrowser(for: .bonjour(type: "_hap._tcp", domain: "local."), using: .tcp)
        let (events, output) = AsyncStream<Bool>.makeStream()
        browser.stateUpdateHandler = { state in
            switch state {
            case .waiting(.dns(let code)), .failed(.dns(let code)):
                output.yield(denied(Int(code)))
            case .ready, .failed, .cancelled: output.yield(false)
            default: break
            }
        }
        let timeout = Task {
            try await Task.sleep(for: .seconds(2))
            output.finish()
        }
        defer {
            timeout.cancel()
            browser.cancel()
            output.finish()
        }
        browser.start(queue: .main)
        for await event in events { return event }
        return false
    }
}

struct NetworkSettingsButton: View {
    @Environment(\.openURL) private var openURL
    var body: some View {
        Button("Open Settings", systemImage: "gearshape") {
            if let url = URL(string: UIApplication.openSettingsURLString) { openURL(url) }
        }
    }
}

extension ESPConnection {
    static let persistentPort = 8445
    var isPersistent: Bool { port == Self.persistentPort }
    var supportsPowerRoute: Bool {
        #if targetEnvironment(simulator)
        if host == "127.0.0.1" { return true }
        #endif
        return isPersistent
    }
}

// Only the persistent inventory service supports background retries while
// this screen is visible. Authentication failures need user attention.
struct ESPRefreshSchedule {
    private var failures = 0

    mutating func next(for state: ESPConnectionState, connection: ESPConnection) -> Duration? {
        guard connection.isPersistent else { return nil }
        switch state {
        case .connected:
            failures = 0
            return .seconds(60)
        case .offline, .unavailable, .unexpected:
            let delays = [2, 5, 10, 20, 30]
            let delay = delays[failures]
            failures = min(failures + 1, delays.count - 1)
            return .seconds(delay)
        default:
            return nil
        }
    }
}

struct ESPOverview: View {
    let connection: ESPConnection
    @Environment(\.scenePhase) private var phase
    @State private var status = ESPConnectionState.checking
    @State private var inventory: ESPInventory?
    @State private var monitoring: Task<Void, Never>?
    @State private var generation = UUID()
    @State private var selected: ESPInventory.Item?
    @AppStorage("esp.localFavorites.v1") private var favorites = ""

    private func favorite(_ item: ESPInventory.Item) -> Bool {
        favorites.split(separator: " ").contains(Substring(ESPFavorites.key(connection, item)))
    }

    private var issue: String {
        switch status {
        case .unavailable where connection.isPersistent: "The hub is temporarily unavailable. Reconnecting automatically…"
        case .offline where connection.isPersistent: "Reconnecting automatically when your hub is reachable on Wi-Fi."
        case .unavailable: "The hub responded but couldn’t load devices. Its 20-minute access window may have expired."
        case .credentials: "Reconnect this hub in ESP Connection."
        case .offline: "Check that the hub has power and your iPhone is on the same Wi-Fi."
        default: status.message
        }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 18) {
                if status == .checking {
                    ProgressView("Loading devices…").frame(maxWidth: .infinity).padding(.top, 32)
                } else if status != .connected {
                    VStack(alignment: .leading, spacing: 10) {
                        Label(status == .localNetworkDenied ? "Local Network access is off" : status == .offline ? "Hub offline" : "Check your hub", systemImage: "wifi.exclamationmark")
                            .font(.headline)
                        Text(issue)
                        if inventory != nil { Text("Showing the last device list.").font(.footnote) }
                        if status == .localNetworkDenied {
                            NetworkSettingsButton().buttonStyle(.borderedProminent)
                        } else {
                            HStack {
                                Button("Try Again") { generation = UUID() }.buttonStyle(.borderedProminent)
                                NavigationLink("ESP Connection") { ESPControllerDestination(manageConnection: true) }
                            }
                        }
                    }.frame(maxWidth: .infinity, alignment: .leading)
                        .padding().background(.background, in: RoundedRectangle(cornerRadius: 18))
                }
                if let inventory {
                    if inventory.items.isEmpty && status == .connected {
                        ContentUnavailableView("No devices yet", systemImage: "house",
                                               description: Text("Your hub has no saved devices."))
                    } else if !inventory.items.isEmpty {
                        if status == .connected {
                            Label("Connected to LightHome ESP", systemImage: "checkmark.shield.fill")
                                .font(.subheadline.weight(.medium)).foregroundStyle(.secondary)
                        }
                        let enabled = inventory.items.filter(\.enabled)
                        let rest = enabled.filter { !favorite($0) }
                        group("Favorites", enabled.filter(favorite))
                        group("Lights & outlets", rest.filter { [.lamp, .outlet, .unknown].contains($0.kind) })
                        group("Dimmers & sensors", rest.filter { [.sensor, .dimmer].contains($0.kind) })
                        group("Disabled", inventory.items.filter { !$0.enabled })
                        Text("Your hub doesn’t report live power or brightness.")
                            .font(.footnote).foregroundStyle(.secondary)
                    }
                }
                if status == .connected && !connection.isPersistent {
                    NavigationLink { ESPControllerDestination() } label: {
                        Label("Pair an accessory", systemImage: "plus.circle.fill")
                    }
                }
            }.padding()
        }
        .background(Color(uiColor: .systemGroupedBackground))
        .refreshable { generation = UUID() }
        .task(id: phase == .active ? generation : nil) {
            if phase == .active { await monitor() }
        }
        .sheet(item: $selected) { item in
            NavigationStack {
                List {
                    if let inventory, connection.supportsPowerRoute, inventory.allowsPower(item.id) {
                        PowerButtons(connection: connection, inventory: inventory, id: item.id,
                                        online: status == .connected && phase == .active)
                            .id(inventory.revision)
                    }
                    if item.enabled || favorite(item) {
                        Section {
                            Button {
                                favorites = ESPFavorites.toggling(ESPFavorites.key(connection, item), in: favorites)
                            } label: {
                                Label(favorite(item) ? "Remove from Favorites" : "Add to Favorites",
                                      systemImage: favorite(item) ? "star.fill" : "star")
                            }
                        } footer: {
                            Text("Favorites appear first on this iPhone.")
                        }
                    }
                    Section {
                        Label(item.enabled ? item.subtitle : "Disabled", systemImage: icon(item.kind))
                        ForEach(item.details, id: \.self) { Text($0) }
                    } header: {
                        Text(item.kind == .dimmer ? "Dimmer positions" : "Saved setup")
                    }
                }
                .navigationTitle(item.name)
                .toolbar { Button("Done") { selected = nil } }
            }.presentationDetents([.medium, .large])
        }
    }

    private func icon(_ kind: ESPInventory.Item.Kind) -> String {
        switch kind {
        case .lamp: "lightbulb.fill"
        case .outlet: "powerplug.fill"
        case .dimmer: "dial.medium.fill"
        case .sensor: "sensor.fill"
        case .unknown: "square.dashed"
        }
    }

    @ViewBuilder private func group(_ title: String, _ items: [ESPInventory.Item]) -> some View {
        if !items.isEmpty {
            VStack(alignment: .leading, spacing: 10) {
                Text(title).font(.title3.bold())
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 146), spacing: 12)], spacing: 12) {
                    ForEach(items) { item in
                        Button { selected = item } label: {
                            VStack(alignment: .leading, spacing: 4) {
                                Image(systemName: icon(item.kind)).font(.title2)
                                    .foregroundStyle(item.enabled ? Color.accentColor : .secondary)
                                    .padding(.bottom, 6)
                                Text(item.name).font(.headline)
                                Text(item.subtitle).font(.caption).foregroundStyle(.secondary)
                            }.frame(maxWidth: .infinity, alignment: .leading)
                                .padding(14).background(.background, in: RoundedRectangle(cornerRadius: 18))
                        }.buttonStyle(.plain)
                        .overlay(alignment: .topTrailing) {
                            if favorite(item) {
                                Image(systemName: "star.fill").font(.caption).foregroundStyle(.orange)
                                    .padding(14).allowsHitTesting(false)
                            }
                        }
                    }
                }
            }
        }
    }

    // A foreground transition or manual refresh replaces the entire loop.
    // Wait for the prior URLSession task to unwind before starting another.
    @MainActor private func monitor() async {
        guard !Task.isCancelled else { return }
        let previous = monitoring
        previous?.cancel()
        let current = Task { @MainActor in
            await previous?.value
            var schedule = ESPRefreshSchedule()
            while !Task.isCancelled {
                if inventory == nil && !connection.isPersistent { status = .checking }
                var next: ESPInventory?
                let initial = await ESPConnectionState.check {
                    let response = try await ESPClient(connection: connection).configuration()
                    next = try ESPInventory(response)
                    return response.revision
                }
                let result = await LocalAccess.diagnose(initial)
                guard !Task.isCancelled else { return }
                if result == .connected {
                    inventory = next
                    if let id = selected?.id { selected = next?.items.first { $0.id == id } }
                } else if result == .credentials || result == .trust {
                    inventory = nil
                    selected = nil
                }
                status = result
                guard let delay = schedule.next(for: result, connection: connection) else { return }
                do { try await Task.sleep(for: delay) } catch { return }
            }
        }
        monitoring = current
        await withTaskCancellationHandler {
            await current.value
        } onCancel: {
            current.cancel()
        }
    }
}

private struct PowerButtons: View {
    let connection: ESPConnection
    let inventory: ESPInventory
    let id: String
    let online: Bool
    @State private var sending = false
    @State private var blocked = false
    @State private var feedback: String?

    var body: some View {
        Section("Power") {
            HStack {
                Button("Turn on", systemImage: "sun.max.fill") { send(true) }
                Button("Turn off", systemImage: "moon.fill") { send(false) }
            }
            .buttonStyle(.bordered)
            .disabled(!online || sending || blocked)
            if !online { Text("Reconnect to your hub to control this light.") }
            else if sending { ProgressView("Sending…") }
            else if let feedback { Text(feedback) }
        }
    }

    private func send(_ on: Bool) {
        guard online, !sending, !blocked else { return }
        sending = true
        Task { @MainActor in
            defer { sending = false }
            do {
                try await ESPClient(connection: connection).setPower(id, on: on, inventory: inventory)
                feedback = "Request accepted. Live status is unavailable."
            } catch ESPClientError.http(409, "scope_changed"), ESPClientError.http(403, _) {
                blocked = true
                feedback = "This iPhone no longer has permission to control this device."
            } catch {
                feedback = "No confirmation. Check the device before trying again."
            }
        }
    }
}
