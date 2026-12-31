import Foundation
import Security
import Matter

enum ESPClientError: LocalizedError {
    case invalidEndpoint, invalidCertificate, invalidIdentity, missingCredentials
    case invalidInput, invalidResponse, keychain(OSStatus), transport(URLError.Code)
    case http(status: Int, code: String?)

    var errorDescription: String? {
        switch self {
        case .invalidEndpoint: "Enter the ESP’s hostname or IP address and a valid port."
        case .invalidCertificate: "Choose the ESP’s trusted server CA or server certificate."
        case .invalidIdentity: "The PKCS#12 file or its passphrase could not be used."
        case .missingCredentials: "Import the ESP trust certificate and a client identity in Settings."
        case .invalidInput: "Check the pairing details and try again."
        case .invalidResponse: "The ESP returned an unexpected response."
        case .keychain: "The ESP credentials could not be accessed in Keychain."
        case .transport(let code):
            switch code {
            case .serverCertificateUntrusted, .serverCertificateHasBadDate,
                 .serverCertificateHasUnknownRoot, .serverCertificateNotYetValid,
                 .clientCertificateRejected, .clientCertificateRequired, .secureConnectionFailed,
                 .cancelled:
                "The secure connection failed. Check the ESP address, server certificate and client identity."
            default: "The ESP could not be reached. Check the local network and whether mobile access is enabled."
            }
        case .http(_, let code):
            switch code {
            case "ble_unavailable": "This firmware does not support Bluetooth pairing."
            case "operation_not_found": "The ESP no longer has this operation. Check the paired devices before retrying."
            case "operation_unavailable": "The ESP could not start this operation. Check that the Matter controller is stopped and the ESP is ready."
            case "inspection_required": "Inspect the device again before registering it."
            case "stale_revision", "stale_plan": "The saved configuration or registration plan changed. Create a new plan."
            case "invalid_registration": "The requested device registration could not be used."
            case "controller_unavailable": "The controller is unavailable. Check mobile access and the ESP’s trusted clock."
            default: "The ESP rejected the request. Review the pairing or registration details."
            }
        }
    }
}

enum ESPOperationState: String, Decodable {
    case running, succeeded, failed, cancelled
}

enum ESPPeerState: String, Decodable {
    case reserved, confirmed
    case completionPending = "completion_pending"
}

// Preserve the exact wire value for newer firmware. Only known, writable
// endpoints can be included in a registration request.
struct ESPProfile: RawRepresentable, Codable, Equatable, Sendable {
    let rawValue: String
    static let none = Self(rawValue: "none")
    static let white = Self(rawValue: "white")
    static let level = Self(rawValue: "level")
    static let outlet = Self(rawValue: "outlet")
    static let rgb = Self(rawValue: "rgb")

    var canRegister: Bool { [.white, .level, .outlet, .rgb].contains(self) }
    var title: String {
        switch self {
        case .white: "Tunable white lamp"
        case .level: "Dimmable lamp"
        case .outlet: "On/off device"
        case .rgb: "Color lamp (RGB)"
        default: "Unsupported profile"
        }
    }
}

struct ESPEndpoint: Decodable, Identifiable {
    let endpoint: Int
    let flags: Int
    let profile: ESPProfile

    var id: Int { endpoint }
}

struct ESPOperation: Decodable {
    let id: String
    let state: ESPOperationState
    let mode: String
    let stage: Int
    let trustStep: Int
    let cancelRequested: Bool
    let node: String?
    let endpoints: [ESPEndpoint]?

    enum CodingKeys: String, CodingKey {
        case id, state, mode, stage, node, endpoints
        case trustStep = "trust_step"
        case cancelRequested = "cancel_requested"
    }
}

struct ESPPeer: Decodable, Identifiable {
    let node: String
    let vendor: Int
    let product: Int
    let state: ESPPeerState

    var id: String { node }
}

struct ESPRegistrationPlan: Decodable {
    let revision: String
    let node: String
    let endpoint: Int
    let profile: ESPProfile
    let name: String
    let digest: String
}

struct ESPRevisionResponse: Decodable {
    let manual11: Bool?
    let revision: String
    let topology: Topology?

    #if targetEnvironment(simulator)
    let labPower: [String]
    private enum LabKeys: CodingKey { case labPower }
    #endif
    private enum CodingKeys: CodingKey { case revision, manual11, topology }

    init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        revision = try values.decode(String.self, forKey: .revision)
        manual11 = try values.decodeIfPresent(Bool.self, forKey: .manual11)
        #if targetEnvironment(simulator)
        let lab = try decoder.container(keyedBy: LabKeys.self)
        labPower = (try? lab.decode([String].self, forKey: .labPower)) ?? []
        #endif
        // Explicit null means an empty hub. Missing topology is a broken response.
        topology = try values.decode(Topology?.self, forKey: .topology)
    }

    struct Topology: Decodable {
        let lamps: [Lamp]
        let wheels: [Wheel]?

        struct Wheel: Decodable {
            let id: String
            let positions: [Position]?
            struct Position: Decodable {
                let dim: [String]?
                let power: [String]?
            }
        }

        struct Lamp: Decodable {
            let id: String
            let peer: Peer
            let endpoint: Int
            let profile: ESPProfile
            let enabled: Bool?
            let appleHome: Bool?
            let motionGroupZero: Motion?

            struct Motion: Decodable {
                let timeoutSeconds: Int
            }

            struct Peer: Decodable {
                let type: String
                let node: String?
            }
        }
    }
}


extension ESPRegistrationPlan {
    func nextRevision() throws -> UInt64 {
        guard profile.canRegister, let base = UInt64(revision), String(base) == revision,
              base < UInt64.max, digest.utf8.count == 64,
              digest.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) }) else {
            throw ESPClientError.invalidInput
        }
        return base + 1
    }

    // After an ambiguous reply, read back a newer topology before offering a retry.
    func registeredRevision(in response: ESPRevisionResponse) throws -> String? {
        let expected = try nextRevision()
        guard let current = UInt64(response.revision), String(current) == response.revision else {
            throw ESPClientError.invalidResponse
        }
        guard current >= expected, let topology = response.topology else { return nil }
        return topology.lamps.contains {
            $0.id == name && $0.peer.type == "matter" && $0.peer.node == node &&
            $0.endpoint == endpoint && $0.profile == profile && $0.enabled != false
        } ? response.revision : nil
    }
}

extension ESPClientError {
    var isRegistrationConflict: Bool {
        guard case let .http(status, code) = self else { return false }
        return status == 409 || code == "stale_plan" || code == "stale_revision"
    }
}

enum ESPConnectionState: Equatable, Sendable {
    case unconfigured, ready, checking, connected, offline, localNetworkDenied, credentials, trust, unavailable, unexpected

    static func check(_ readRevision: () async throws -> String) async -> Self {
        do {
            let text = try await readRevision()
            guard let revision = UInt64(text), String(revision) == text else { return .unexpected }
            return .connected
        } catch let error as ESPClientError {
            switch error {
            case .transport(let code):
                switch code {
                case .serverCertificateUntrusted, .serverCertificateHasBadDate, .serverCertificateHasUnknownRoot,
                     .serverCertificateNotYetValid, .clientCertificateRejected, .clientCertificateRequired,
                     .secureConnectionFailed, .cancelled: return .trust
                default: return .offline
                }
            case .invalidCertificate, .invalidIdentity, .missingCredentials, .keychain: return .credentials
            case .http(401, _), .http(403, _): return .trust
            case .http(503, _), .http(_, "controller_unavailable"): return .unavailable
            default: return .unexpected
            }
        } catch { return .unexpected }
    }

    var message: String {
        switch self {
        case .unconfigured: "Enter the address on your controller’s certificate."
        case .ready: "Ready to check the saved connection."
        case .checking: "Checking your controller…"
        case .connected: "Connection verified"
        case .localNetworkDenied: "Turn on Local Network for LightHome in Settings to reach your hub."
        case .offline: "No response. Check Wi-Fi and mobile access on the ESP."
        case .credentials: "Import the server certificate and your client identity."
        case .trust: "Secure connection failed. Check the address, certificates and client identity."
        case .unavailable: "Controller unavailable. Check mobile access and the ESP clock."
        case .unexpected: "Unexpected response. Check the address and HTTPS port."
        }
    }
}

// A HomeKit advertisement can suggest a host only. Its port and identity
// never authorize mobile API access. Restrict results to the firmware format.
enum ESPAddressHint {
    static func host(_ hostname: String) -> String? {
        let name = hostname.lowercased()
        let value = name.hasSuffix(".") ? String(name.dropLast()) : name
        guard value.hasPrefix("lighthome-"), value.hasSuffix(".local"),
              value.utf8.count == 22,
              value.dropFirst(10).dropLast(6).utf8.allSatisfy({
                  (48...57).contains($0) || (97...102).contains($0)
              }) else { return nil }
        return value
    }
}

// Each rescan invalidates the previous payload before requesting camera access.
// Late callbacks after dismissal or from an older scanner cannot arm pairing.
struct ESPScan {
    private(set) var attempt: UUID?
    private(set) var payload: String?

    mutating func begin() -> UUID {
        let id = UUID()
        payload = nil
        attempt = id
        return id
    }

    mutating func cancel() {
        attempt = nil
        payload = nil
    }

    @discardableResult
    mutating func finish(_ id: UUID, code: String?) -> Bool {
        guard id == attempt else { return false }
        attempt = nil
        payload = code
        return true
    }
}

@available(iOS 17.6, macOS 14.6, *)
struct ESPManualPair: Encodable {
    let id: String
    let mode = "network"
    private let manual: String

    init(id: String, input: String, supported: Bool) throws {
        guard supported, input.utf8.count <= 32 else { throw ESPClientError.invalidInput }
        let digits = input.filter { $0 != " " && $0 != "-" }
        guard digits.utf8.count == 11, digits.utf8.allSatisfy({ (48...57).contains($0) }),
              let payload = MTRSetupPayload(payload: digits), payload.commissioningFlow == .standard else {
            throw ESPClientError.invalidInput
        }
        manual = digits
        self.id = id
    }
}

/// GET /v1/config describes saved roles. It has no room, power or reachability data.
struct ESPInventory: Sendable {
    struct Item: Identifiable, Sendable {
        enum Kind: String, Sendable { case lamp, outlet, dimmer, sensor, unknown }
        let id: String
        let name: String
        let kind: Kind
        let subtitle: String
        let enabled: Bool
        let details: [String]
    }

    let items: [Item]
    #if targetEnvironment(simulator)
    let revision: String
    private let controllable: Set<String>

    func allowsPower(_ id: String) -> Bool { controllable.contains(id) }
    #endif

    init(_ response: ESPRevisionResponse) throws {
        guard let revision = UInt64(response.revision), String(revision) == response.revision else {
            throw ESPClientError.invalidResponse
        }
        let lamps = response.topology?.lamps ?? []
        #if targetEnvironment(simulator)
        self.revision = response.revision
        controllable = Set(lamps.compactMap { lamp in
            guard response.labPower.contains(lamp.id), lamp.enabled != false,
                  lamp.peer.type == "zigbee", (1...240).contains(lamp.endpoint),
                  [.rgb, .level, .white, .outlet].contains(lamp.profile) else { return nil }
            return lamp.id
        })
        #endif
        let wheels = response.topology?.wheels ?? []
        let names = lamps.map(\.id) + wheels.map(\.id)
        guard Set(names).count == names.count, !names.contains("") else { throw ESPClientError.invalidResponse }
        func title(_ id: String) -> String {
            id.replacingOccurrences(of: "-", with: " ").replacingOccurrences(of: "_", with: " ").capitalized
        }
        var entries = [Item]()
        for lamp in lamps {
            let kind: Item.Kind = switch lamp.profile {
            case .white, .level, .rgb: .lamp
            case .outlet: .outlet
            default: .unknown
            }
            let network = ["tradfri": "TRÅDFRI", "matter": "Matter", "zigbee": "Zigbee"][lamp.peer.type]
            var details = [network ?? "Other connection"]
            if lamp.appleHome == true { details.append("Shared through the HomeKit bridge") }
            entries.append(Item(id: lamp.id, name: title(lamp.id), kind: kind,
                                subtitle: lamp.profile.title, enabled: lamp.enabled ?? true, details: details))
            if let motion = lamp.motionGroupZero {
                entries.append(Item(id: "motion:" + lamp.id, name: "Motion sensor", kind: .sensor,
                                    subtitle: title(lamp.id), enabled: lamp.enabled ?? true,
                                    details: ["Zigbee", "Assigned to " + title(lamp.id),
                                              "Timer: \(motion.timeoutSeconds) seconds"]))
            }
        }
        for wheel in wheels {
            let positions = (wheel.positions ?? []).enumerated().compactMap { index, position -> String? in
                let targets = Set((position.dim ?? []) + (position.power ?? []))
                guard !targets.isEmpty else { return nil }
                return "\(index + 1) · " + targets.sorted().map(title).joined(separator: ", ")
            }
            entries.append(Item(id: wheel.id, name: title(wheel.id), kind: .dimmer, subtitle: "Dimmer",
                                enabled: true, details: positions))
        }
        guard Set(entries.map(\.id)).count == entries.count else { throw ESPClientError.invalidResponse }
        items = entries
    }
}
