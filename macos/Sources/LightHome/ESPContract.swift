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

    struct Topology: Decodable {
        let lamps: [Lamp]

        struct Lamp: Decodable {
            let id: String
            let peer: Peer
            let endpoint: Int
            let profile: ESPProfile
            let enabled: Bool?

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
    case unconfigured, ready, checking, connected, offline, credentials, trust, unavailable, unexpected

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
