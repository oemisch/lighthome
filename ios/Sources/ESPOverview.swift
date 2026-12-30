import SwiftUI

struct ESPOverview: View {
    let connection: ESPConnection
    @Environment(\.scenePhase) private var phase
    @State private var status = ESPConnectionState.checking
    @State private var inventory: ESPInventory?
    @State private var latestLoad = UUID()
    @State private var generation = UUID()
    @State private var selected: ESPInventory.Item?

    private var issue: String {
        switch status {
        case .unavailable: "The hub responded, but app access is paused. Check the access window in ESP Connection."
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
                        Label(status == .offline ? "Hub offline" : "Check your hub", systemImage: "wifi.exclamationmark")
                            .font(.headline)
                        Text(issue)
                        if inventory != nil { Text("Showing the last device list.").font(.footnote) }
                        HStack {
                            Button("Try Again") { generation = UUID() }.buttonStyle(.borderedProminent)
                            NavigationLink("ESP Connection") { ESPControllerDestination(manageConnection: true) }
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
                        group("Lights & outlets", inventory.items.filter { $0.enabled && [.lamp, .outlet, .unknown].contains($0.kind) })
                        group("Dimmers & sensors", inventory.items.filter { $0.enabled && [.sensor, .dimmer].contains($0.kind) })
                        group("Disabled", inventory.items.filter { !$0.enabled })
                        Text("Saved devices and assignments. Live power and brightness are unavailable.")
                            .font(.footnote).foregroundStyle(.secondary)
                    }
                }
                if status == .connected {
                    NavigationLink { ESPControllerDestination() } label: {
                        Label("Pair an accessory", systemImage: "plus.circle.fill")
                    }
                }
            }.padding()
        }
        .background(Color(uiColor: .systemGroupedBackground))
        .refreshable { await load() }
        .onChange(of: phase) { _, value in
            if value == .active && status != .checking { generation = UUID() }
        }
        .task(id: generation) { await load() }
        .sheet(item: $selected) { item in
            NavigationStack {
                List {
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
                    }
                }
            }
        }
    }

    @MainActor private func load() async {
        guard !Task.isCancelled else { return }
        let request = UUID()
        latestLoad = request
        status = .checking
        var next: ESPInventory?
        let result = await ESPConnectionState.check {
            let response = try await ESPClient(connection: connection).configuration()
            next = try ESPInventory(response)
            return response.revision
        }
        guard !Task.isCancelled, latestLoad == request else { return }
        if result == .connected { inventory = next }
        if result == .credentials || result == .trust { inventory = nil }
        status = result
    }
}
