import SwiftUI

struct MacOverview: View {
    private struct Accessory: Identifiable {
        let id: String
        let name: String
        let dimmer: Bool
        let status: String

        var symbol: String { dimmer ? "dial.medium" : "lightbulb.fill" }

        var label: String {
            switch status {
            case "connected": "Connected"
            case "waiting": "Waiting"
            case "disabled": "Disabled"
            case "stale": "Status out of date"
            default: "No recent status"
            }
        }
    }

    let status: ServiceStatus
    let config: Configuration?
    let demo: Bool
    let editLook: () -> Void

    @State private var showDetails = false

    private let accent = Color(red: 0.96, green: 0.64, blue: 0.40)
    private let violet = Color(red: 0.64, green: 0.59, blue: 0.91)
    private var running: Bool { ["active", "activating"].contains(status.service.state) }
    private var serviceLabel: String {
        if status.service.state == "active" { return "Controller online" }
        if status.service.state == "activating" { return "Controller starting" }
        return "Controller unavailable"
    }

    private var accessories: [Accessory] {
        let reports = status.runtime?.devices ?? []
        let configured = [
            (dimmer: false, devices: config?.effective.lamps ?? []),
            (dimmer: true, devices: config?.effective.wheels ?? [])
        ]
        let known = configured.flatMap { group in
            group.devices.map { device in
                let report = reports.first { $0.id == device.id && ($0.kind == "wheel") == group.dimmer }
                return Accessory(
                    id: (group.dimmer ? "wheel:" : "lamp:") + device.id,
                    name: device.name,
                    dimmer: group.dimmer,
                    status: device.enabled == false ? "disabled" : reportStatus(report)
                )
            }
        }
        let knownIDs = Set(known.map { $0.id })
        let extra = reports.compactMap { report -> Accessory? in
            let id = (report.kind == "wheel" ? "wheel:" : "lamp:") + report.id
            guard !knownIDs.contains(id) else { return nil }
            return Accessory(id: id, name: report.name, dimmer: report.kind == "wheel", status: reportStatus(report))
        }
        return known + extra
    }

    private func reportStatus(_ report: ServiceStatus.RuntimeDevice?) -> String {
        guard let report else { return "unknown" }
        return status.runtime?.stale == true ? "stale" : report.status
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 26) {
                hero
                VStack(alignment: .leading, spacing: 13) {
                    Text("Accessories")
                        .font(.title2.weight(.semibold))
                        .accessibilityAddTraits(.isHeader)
                    if accessories.isEmpty {
                        Text("Your lamps and dimmers will appear here.")
                            .foregroundStyle(.secondary)
                    } else {
                        LazyVGrid(columns: [GridItem(.adaptive(minimum: 180), spacing: 12)], spacing: 12) {
                            ForEach(accessories) { accessory in
                                tile(accessory)
                            }
                        }
                    }
                }
                DisclosureGroup("Controller details", isExpanded: $showDetails) {
                    VStack(alignment: .leading, spacing: 8) {
                        LabeledContent("Service", value: serviceLabel)
                        LabeledContent("Saved configuration", value: String(status.revision.prefix(12)))
                        if let runtime = status.runtime {
                            LabeledContent("Active configuration", value: String(runtime.configRevision.prefix(12)))
                            if runtime.stale {
                                Label("Device report is out of date", systemImage: "clock")
                            }
                        }
                    }
                    .font(.callout)
                    .padding(.top, 10)
                    .textSelection(.enabled)
                }
                .font(.callout)
                .foregroundStyle(.secondary)
            }
            .frame(maxWidth: 1000)
            .padding(28)
            .frame(maxWidth: .infinity)
        }
    }

    private var hero: some View {
        ZStack(alignment: .leading) {
            RoundedRectangle(cornerRadius: 24)
                .fill(
                    LinearGradient(
                        colors: [
                            Color(red: 0.17, green: 0.13, blue: 0.24),
                            Color(red: 0.31, green: 0.18, blue: 0.25)
                        ],
                        startPoint: .topLeading, endPoint: .bottomTrailing
                    )
                )
            GeometryReader { geometry in
                ZStack {
                    Circle()
                        .fill(accent.opacity(0.65))
                        .frame(width: 156)
                        .blur(radius: 40)
                    Circle()
                        .fill(
                            LinearGradient(colors: [Color(red: 1, green: 0.85, blue: 0.61), accent],
                                           startPoint: .topLeading, endPoint: .bottomTrailing)
                        )
                        .frame(width: 112)
                    Circle()
                        .strokeBorder(.white.opacity(0.22), lineWidth: 1)
                        .frame(width: 160)
                    Circle()
                        .strokeBorder(.white.opacity(0.12), lineWidth: 1)
                        .frame(width: 208)
                }
                .position(x: geometry.size.width - 104, y: geometry.size.height / 2)
            }
            .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 11) {
                Label(demo ? "Demo home" : serviceLabel,
                      systemImage: demo ? "sparkle" : running ? "checkmark.circle.fill" : "exclamationmark.circle")
                    .font(.caption.weight(.medium))
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(.white.opacity(0.12), in: Capsule())
                Text("Your lights")
                    .font(.system(size: 43, weight: .semibold))
                    .tracking(-1.5)
                    .accessibilityAddTraits(.isHeader)
                Button(action: editLook) {
                    Label("Edit light look", systemImage: "sun.max")
                }
                .buttonStyle(.bordered)
                .tint(accent)
            }
            .foregroundStyle(.white)
            .padding(25)
            .padding(.trailing, 135)
        }
        .clipShape(RoundedRectangle(cornerRadius: 24))
    }

    private func tile(_ accessory: Accessory) -> some View {
        let color = accessory.dimmer ? violet : accent
        return VStack(alignment: .leading, spacing: 12) {
            Image(systemName: accessory.symbol)
                .font(.system(size: 20, weight: .medium))
                .foregroundStyle(color)
                .frame(width: 39, height: 39)
                .background(color.opacity(0.14), in: RoundedRectangle(cornerRadius: 13))
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(accessory.name)
                    .font(.headline)
                Text(accessory.label)
                    .font(.callout)
                    .foregroundStyle(.secondary)
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, minHeight: 116, alignment: .topLeading)
        .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 18))
        .overlay {
            RoundedRectangle(cornerRadius: 18).strokeBorder(.primary.opacity(0.09), lineWidth: 1)
        }
        .accessibilityElement(children: .combine)
    }
}
