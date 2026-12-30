import Foundation

struct Configuration: Decodable {
    let revision: String
    let effective: EffectiveConfiguration
}

struct EffectiveConfiguration: Decodable {
    struct Role: Decodable {
        let id: String
        let name: String?
    }

    let lamps: [Device]
    let wheels: [Device]
    let roles: [Role]?
    let colorProfile: ColorProfile

    var matterPairingTargets: [MatterPairingTarget] {
        (roles ?? []).map { MatterPairingTarget(id: $0.id, name: $0.name ?? $0.id) }
    }

    var reservedDeviceIDs: Set<String> {
        Set((lamps + wheels).map(\.id) + (roles ?? []).map(\.id))
    }
}

struct Device: Decodable, Identifiable {
    let id: String
    let name: String
    let enabled: Bool?
}

struct ServiceStatus: Decodable {
    struct Service: Decodable { let state: String }
    struct Runtime: Decodable {
        let configRevision: String
        let stale: Bool
        let devices: [RuntimeDevice]
    }
    struct RuntimeDevice: Decodable, Identifiable {
        let id: String
        let name: String
        let kind: String
        let status: String
        let lastContactAt: String?
    }
    let revision: String
    let service: Service
    let runtime: Runtime?
}

struct Backup: Decodable, Identifiable {
    var id: String { revision }
    let revision: String
    let createdAt: String
}

struct ChangePlan: Decodable {
    let expectedRevision: String
    let proposedRevision: String
    let changed: Bool
}

struct ColorProfile: Codable {
    var warmKelvin: Int?
    var brightKelvin = 3000
    var gamma = 1.2
    var rgbSplit = 0.4
    var rgb = [[255, 104, 18], [255, 152, 57], [255, 180, 119]]

    var canonicalData: Data {
        get throws { try JSONEncoder().encode(self) }
    }
}

enum ConfigurationError: LocalizedError {
    case response, candidate, stale

    var errorDescription: String? {
        switch self {
        case .response: "LightHome returned an unexpected response."
        case .candidate: "The configuration must be a JSON object."
        case .stale: "The Pi configuration changed. Refresh and reapply your edits."
        }
    }
}

func jsonObject(_ data: Data) throws -> [String: Any] {
    guard let object = try JSONSerialization.jsonObject(with: data) as? [String: Any] else {
        throw ConfigurationError.candidate
    }
    return object
}

func formattedJSON(_ value: Any) throws -> String {
    let data = try JSONSerialization.data(withJSONObject: value, options: [.prettyPrinted, .sortedKeys])
    return String(decoding: data, as: UTF8.self)
}

enum AgentCommand: Sendable {
    case status, config, validate, plan, apply(String), backups, restore(String, String)

    func remoteCommand() throws -> String {
        let arguments: String
        switch self {
        case .status: arguments = "status"
        case .config: arguments = "config"
        case .validate: arguments = "validate"
        case .plan: arguments = "plan"
        case let .apply(revision): arguments = "apply \(try Self.validRevision(revision))"
        case .backups: arguments = "backups"
        case let .restore(backup, revision):
            arguments = "restore \(try Self.validRevision(backup)) \(try Self.validRevision(revision))"
        }
        return "~/.local/share/badlicht/current/pi/run agent \(arguments)"
    }

    private static func validRevision(_ value: String) throws -> String {
        guard value == "missing" || (
            value.utf8.count == 64 &&
                value.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
        ) else {
            throw ConfigurationError.response
        }
        return value
    }
}

enum DemoData {
    static let config = """
    {"revision":"sample","raw":{"lamps":[{"id":"desk","name":"Reading Lamp","enabled":true},{"id":"pendant","name":"Kitchen Pendant","enabled":true},{"id":"entry","name":"Entry Lamp","enabled":true},{"id":"night","name":"Bedside Lamp","enabled":true}],"wheels":[{"id":"dial","name":"Living Room Dial","positions":["desk",null,null]}]},"effective":{"lamps":[{"id":"desk","name":"Reading Lamp","enabled":true},{"id":"pendant","name":"Kitchen Pendant","enabled":true},{"id":"entry","name":"Entry Lamp","enabled":true},{"id":"night","name":"Bedside Lamp","enabled":true}],"wheels":[{"id":"dial","name":"Living Room Dial"}],"colorProfile":{"warmKelvin":null,"brightKelvin":3000,"gamma":1.2,"rgbSplit":0.4,"rgb":[[255,104,18],[255,152,57],[255,180,119]]}}}
    """
    static let status = """
    {"revision":"sample","service":{"state":"active"},"runtime":{"configRevision":"sample","stale":false,"devices":[{"id":"desk","name":"Reading Lamp","kind":"lamp","status":"connected"},{"id":"pendant","name":"Kitchen Pendant","kind":"lamp","status":"connected"},{"id":"entry","name":"Entry Lamp","kind":"lamp","status":"connected"},{"id":"night","name":"Bedside Lamp","kind":"lamp","status":"waiting"},{"id":"dial","name":"Living Room Dial","kind":"wheel","status":"connected"}]}}
    """
}
