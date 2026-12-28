import SwiftUI

struct DeviceRegistration {
    enum Kind: String, CaseIterable, Identifiable {
        case light = "Light", outlet = "Outlet", dimmer = "Dimmer"
        var id: Self { self }
    }

    let name: String
    let id: String
    let kind: Kind
    let gatewayID: Int?
    let enabled: Bool

    static func availableID(for name: String, excluding existingIDs: Set<String>) -> String {
        let folded = name.folding(options: [.diacriticInsensitive, .widthInsensitive],
                                  locale: Locale(identifier: "en_US_POSIX"))
            .lowercased().replacingOccurrences(of: "ß", with: "ss")
        let stem = folded.replacingOccurrences(of: "[^a-z0-9]+", with: "-", options: .regularExpression)
            .replacingOccurrences(of: "^[^a-z]+|-+$", with: "", options: .regularExpression)
        let base = stem.isEmpty ? "device" : stem
        var result = String(base.prefix(40))
        var discriminator = 2
        while existingIDs.contains(result) {
            let suffix = "-\(discriminator)"
            result = String(base.prefix(40 - suffix.count)) + suffix
            discriminator += 1
        }
        return result
    }

    func candidate(from raw: String) throws -> Data {
        var config = try jsonObject(Data(raw.utf8))
        let list = kind == .dimmer ? "wheels" : "lamps"
        var entry: [String: Any] = ["id": id, "name": name]
        if kind == .dimmer {
            entry["positions"] = [NSNull(), NSNull(), NSNull()]
        } else {
            entry["enabled"] = enabled
            if kind == .outlet { entry["onOffOnly"] = true }
            if let gatewayID { entry["gatewayId"] = gatewayID }
        }
        var entries = config[list] as? [[String: Any]] ?? []
        entries.append(entry)
        config[list] = entries
        return try JSONSerialization.data(withJSONObject: config, options: [.sortedKeys])
    }
}

struct AddDeviceView: View {
    private enum Connection: String, CaseIterable, Identifiable {
        case matter = "Matter", ikea = "IKEA TRÅDFRI"
        var id: Self { self }
    }

    let existingIDs: Set<String>
    let preview: (DeviceRegistration) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var name = ""
    @State private var kind = DeviceRegistration.Kind.light
    @State private var connection = Connection.matter
    @State private var gatewayNumber = ""
    @State private var enabled = false

    private var cleanName: String { name.trimmingCharacters(in: .whitespacesAndNewlines) }
    private var usesGateway: Bool { connection == .ikea && kind != .dimmer }
    private var gatewayID: Int? {
        guard let value = Int(gatewayNumber), (1...9_007_199_254_740_991).contains(value) else { return nil }
        return value
    }

    var body: some View {
        #if os(iOS)
        NavigationStack {
            form
                .navigationTitle("Add Device")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } } }
        }
        #else
        VStack(alignment: .leading, spacing: 0) {
            Text("Add Device").font(.title2.bold()).padding([.top, .horizontal], 24)
            form
            HStack { Spacer(); Button("Cancel") { dismiss() }.keyboardShortcut(.cancelAction) }
                .padding([.bottom, .horizontal], 24)
        }.frame(width: 480, height: 480)
        #endif
    }

    private var form: some View {
        Form {
            Section("Device") {
                TextField("Name", text: $name, prompt: Text("e.g. Hallway Lamp"))
                Picker("Type", selection: $kind) {
                    ForEach(DeviceRegistration.Kind.allCases) { Text($0.rawValue).tag($0) }
                }
            }
            Section {
                if kind != .dimmer {
                    Picker("Connection", selection: $connection) {
                        ForEach(Connection.allCases) { Text($0.rawValue).tag($0) }
                    }
                }
                if usesGateway {
                    TextField("Gateway device number", text: $gatewayNumber)
                        #if os(iOS)
                        .keyboardType(.numberPad)
                        #endif
                }
                if kind != .dimmer {
                    Toggle("Allow LightHome to control it", isOn: $enabled)
                }
            } header: {
                Text("Connection")
            } footer: {
                Text(usesGateway
                     ? "Use the device number from your existing IKEA gateway inventory."
                     : "After saving, use the Matter QR code or a fresh pairing code to connect the accessory.")
            }
            Button {
                preview(DeviceRegistration(name: cleanName,
                                           id: DeviceRegistration.availableID(for: cleanName, excluding: existingIDs),
                                           kind: kind, gatewayID: usesGateway ? gatewayID : nil, enabled: enabled))
            } label: { Text("Review Device").frame(maxWidth: .infinity) }
                .buttonStyle(.borderedProminent)
                .disabled(cleanName.isEmpty || cleanName.utf16.count > 100 ||
                          cleanName.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains) ||
                          (usesGateway && gatewayID == nil))
        }.formStyle(.grouped)
    }
}
