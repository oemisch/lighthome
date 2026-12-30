import SwiftUI

struct HomeOverview: View {
    let status: ServiceStatus
    let configuration: Configuration?
    let demo: Bool
    let openColor: () -> Void
    @State private var selected: HomeDevice?

    private struct HomeDevice: Identifiable {
        let id: String
        let name: String
        let kind: String
        let state: String
        let lastContact: String?

        var available: Bool { state == "connected" }
        var stateLabel: String {
            switch state {
            case "connected": "Connected"
            case "waiting": "Waiting to connect"
            case "disabled": "Disabled"
            case "unpaired": "Needs pairing"
            case "stale": "Status out of date"
            default: "No recent status"
            }
        }
        var icon: String { kind == "lamp" ? "lightbulb.fill" : "dial.medium.fill" }
    }

    private var devices: [HomeDevice] {
        let report = status.runtime?.devices ?? []
        let entries = report.map {
            HomeDevice(id: "\($0.kind)-\($0.id)", name: $0.name, kind: $0.kind,
                       state: status.runtime?.stale == true ? "stale" : $0.status,
                       lastContact: $0.lastContactAt)
        }
        let configured: [(String, [Device])] = [
            ("lamp", configuration?.effective.lamps ?? []),
            ("wheel", configuration?.effective.wheels ?? [])
        ]
        return entries + configured.flatMap { kind, devices in
            devices.compactMap { device in
                let id = "\(kind)-\(device.id)"
                guard !entries.contains(where: { $0.id == id }) else { return nil }
                return HomeDevice(id: id, name: device.name, kind: kind,
                                  state: device.enabled == false ? "disabled" : "unknown", lastContact: nil)
            }
        }
    }

    private var controllerReady: Bool { ["active", "process_exists"].contains(status.service.state) }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 24) {
                welcome
                deviceGroup("Lights", devices.filter { $0.kind == "lamp" })
                deviceGroup("Dimmers", devices.filter { $0.kind == "wheel" })
                DisclosureGroup("Controller details") {
                    VStack(alignment: .leading, spacing: 10) {
                        LabeledContent("Service", value: status.service.state.replacingOccurrences(of: "_", with: " ").capitalized)
                        LabeledContent("Saved revision", value: String(status.revision.prefix(12)))
                        if let runtime = status.runtime {
                            LabeledContent("Running revision", value: String(runtime.configRevision.prefix(12)))
                        }
                    }.font(.subheadline).padding(.top, 10)
                }
                .font(.subheadline)
                .foregroundStyle(.secondary)
            }
            .padding(.horizontal, 20).padding(.bottom, 28).padding(.top, 8)
            .frame(maxWidth: 920).frame(maxWidth: .infinity)
        }
        .background(Color(uiColor: .systemGroupedBackground))
        .sheet(item: $selected) { device in
            NavigationStack {
                List {
                    LabeledContent("Connection", value: device.stateLabel)
                    if let contact = device.lastContact {
                        LabeledContent("Last seen", value: contact)
                    }
                }
                .navigationTitle(device.name)
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { Button("Done") { selected = nil } }
            }
            .presentationDetents([.medium, .large])
        }
    }

    private var welcome: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Label(demo ? "Demo home" : controllerReady ? "Controller online" : "Check controller",
                      systemImage: controllerReady ? "circle.fill" : "exclamationmark.circle.fill")
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(.white.opacity(0.88))
                Spacer()
                Image(systemName: "house.and.flag.fill")
                    .font(.system(size: 30, weight: .medium))
                    .foregroundStyle(Color(red: 1, green: 0.82, blue: 0.61))
                    .accessibilityHidden(true)
            }
            Text("My Lights").font(.system(.largeTitle, design: .rounded, weight: .semibold))
            Button(action: openColor) {
                Label("Adjust warmth", systemImage: "sun.max")
                    .font(.subheadline.weight(.semibold))
                    .padding(.horizontal, 12).padding(.vertical, 8)
                    .background(.white.opacity(0.15), in: Capsule())
            }.buttonStyle(.plain)
        }
        .padding(22)
        .foregroundStyle(.white)
        .background {
            RoundedRectangle(cornerRadius: 26).fill(
                LinearGradient(colors: [Color(red: 0.19, green: 0.13, blue: 0.28),
                                        Color(red: 0.57, green: 0.32, blue: 0.25)],
                               startPoint: .bottomLeading, endPoint: .topTrailing)
            )
        }
    }

    @ViewBuilder private func deviceGroup(_ title: String, _ devices: [HomeDevice]) -> some View {
        if !devices.isEmpty {
            VStack(alignment: .leading, spacing: 10) {
                Text(title).font(.title2.weight(.semibold)).accessibilityAddTraits(.isHeader)
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 146), spacing: 10)], spacing: 10) {
                    ForEach(devices) { device in
                        Button { selected = device } label: {
                            VStack(alignment: .leading, spacing: 6) {
                                Image(systemName: device.icon)
                                    .font(.system(size: 18, weight: .semibold))
                                    .foregroundStyle(device.available ? Color.orange : Color.secondary)
                                    .frame(width: 34, height: 34)
                                    .background(device.available ? Color.orange.opacity(0.15) : Color.gray.opacity(0.13), in: Circle())
                                Text(device.name).font(.subheadline.weight(.semibold))
                                Text(device.stateLabel).font(.caption).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity, minHeight: 91, alignment: .leading)
                            .padding(12)
                            .background(Color(uiColor: .secondarySystemGroupedBackground), in: RoundedRectangle(cornerRadius: 20))
                        }
                        .buttonStyle(.plain)
                        .accessibilityElement(children: .combine)
                    }
                }
            }
        }
    }
}
