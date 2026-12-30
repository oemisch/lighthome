import Darwin
import Foundation
import Security

struct ESPConnection: Equatable, Codable {
    let host: String
    let port: Int

    init(host: String, port: Int = 8443) throws {
        let host = Self.normalizedHost(host)
        guard (1...65535).contains(port), Self.validHost(host) else {
            throw ESPClientError.invalidEndpoint
        }
        self.host = host
        self.port = port
    }

    init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        try self.init(host: container.decode(String.self, forKey: .host),
                      port: container.decode(Int.self, forKey: .port))
    }

    fileprivate var authority: String {
        host.contains(":") ? "[\(host)]:\(port)" : "\(host):\(port)"
    }

    fileprivate static func normalizedHost(_ text: String) -> String {
        var text = text.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if text.hasPrefix("[") && text.hasSuffix("]") {
            text = String(text.dropFirst().dropLast())
        }
        if text.contains(":") {
            var address = in6_addr()
            let capacity = socklen_t(INET6_ADDRSTRLEN)
            var output = [CChar](repeating: 0, count: Int(capacity))
            if inet_pton(AF_INET6, text, &address) == 1,
               inet_ntop(AF_INET6, &address, &output, capacity) != nil {
                return String(cString: output)
            }
        }
        return text
    }

    private static func validHost(_ host: String) -> Bool {
        guard !host.isEmpty, host.utf8.count <= 253 else { return false }
        if host.contains(":") {
            var address = in6_addr()
            return inet_pton(AF_INET6, host, &address) == 1
        }
        return host.split(separator: ".", omittingEmptySubsequences: false).allSatisfy { label in
            !label.isEmpty && label.utf8.count <= 63 && label.first != "-" && label.last != "-" &&
                label.utf8.allSatisfy { (97...122).contains($0) || (48...57).contains($0) || $0 == 45 }
        }
    }

    fileprivate func url(path: String, operationID: String? = nil) throws -> URL {
        guard var parts = URLComponents(string: "https://\(authority)") else {
            throw ESPClientError.invalidEndpoint
        }
        parts.path = path
        if let operationID {
            parts.queryItems = [URLQueryItem(name: "id", value: operationID)]
        }
        guard let url = parts.url else { throw ESPClientError.invalidEndpoint }
        return url
    }
}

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

enum ESPCredentials {
    private struct Stored: Codable {
        var certificate: Data
        var pkcs12: Data
        var passphrase: String
    }

    fileprivate struct TLSMaterial {
        let anchor: SecCertificate
        let identity: SecIdentity
        let chain: [SecCertificate]
    }

    private static func query(_ connection: ESPConnection) -> [String: Any] {
        [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: "org.lighthome.ios.esp.tls",
            kSecAttrAccount as String: connection.authority
        ]
    }

    static func contains(for connection: ESPConnection) -> Bool {
        SecItemCopyMatching(query(connection) as CFDictionary, nil) == errSecSuccess
    }

    static func save(for connection: ESPConnection, serverCertificate: Data,
                     clientPKCS12: Data, passphrase: String) throws {
        let certificate = try certificate(from: serverCertificate)
        _ = try importIdentity(clientPKCS12, passphrase: passphrase)
        // Keep the entire credential replacement atomic. Keychain encrypts
        // both the identity archive and the passphrase with a device-only key.
        let stored = Stored(certificate: SecCertificateCopyData(certificate) as Data,
                            pkcs12: clientPKCS12, passphrase: passphrase)
        let item = query(connection)
        let values = [kSecValueData as String: try JSONEncoder().encode(stored)]
        let updated = SecItemUpdate(item as CFDictionary, values as CFDictionary)
        if updated == errSecItemNotFound {
            var added = item.merging(values) { _, rhs in rhs }
            added[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            let status = SecItemAdd(added as CFDictionary, nil)
            guard status == errSecSuccess else { throw ESPClientError.keychain(status) }
        } else if updated != errSecSuccess {
            throw ESPClientError.keychain(updated)
        }
    }

    static func remove(for connection: ESPConnection) throws {
        let result = SecItemDelete(query(connection) as CFDictionary)
        guard result == errSecSuccess || result == errSecItemNotFound else {
            throw ESPClientError.keychain(result)
        }
    }

    fileprivate static func load(for connection: ESPConnection) throws -> TLSMaterial {
        var item = query(connection)
        item[kSecReturnData as String] = true
        var value: CFTypeRef?
        let status = SecItemCopyMatching(item as CFDictionary, &value)
        guard status != errSecItemNotFound else { throw ESPClientError.missingCredentials }
        guard status == errSecSuccess else { throw ESPClientError.keychain(status) }
        guard let data = value as? Data,
              let stored = try? JSONDecoder().decode(Stored.self, from: data) else {
            throw ESPClientError.invalidIdentity
        }
        let anchor = try certificate(from: stored.certificate)
        let (identity, chain) = try importIdentity(stored.pkcs12, passphrase: stored.passphrase)
        return TLSMaterial(anchor: anchor, identity: identity, chain: chain)
    }

    private static func certificate(from input: Data) throws -> SecCertificate {
        guard !input.isEmpty, input.count <= 16_384 else { throw ESPClientError.invalidCertificate }
        let start = "-----BEGIN CERTIFICATE-----"
        let end = "-----END CERTIFICATE-----"
        var der = input
        if let pem = String(data: input, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
           pem.hasPrefix(start), pem.hasSuffix(end) {
            let body = pem.dropFirst(start.count).dropLast(end.count).filter { !$0.isWhitespace }
            guard let decoded = Data(base64Encoded: String(body)) else {
                throw ESPClientError.invalidCertificate
            }
            der = decoded
        }
        guard let certificate = SecCertificateCreateWithData(nil, der as CFData),
              SecCertificateCopyData(certificate) as Data == der else {
            throw ESPClientError.invalidCertificate
        }
        return certificate
    }

    private static func importIdentity(_ data: Data, passphrase: String)
        throws -> (SecIdentity, [SecCertificate]) {
        guard !data.isEmpty, data.count <= 65_536 else { throw ESPClientError.invalidIdentity }
        var result: CFArray?
        let options = [kSecImportExportPassphrase as String: passphrase]
        guard SecPKCS12Import(data as CFData, options as CFDictionary, &result) == errSecSuccess,
              let items = result as? [[String: Any]], items.count == 1,
              let value = items[0][kSecImportItemIdentity as String],
              CFGetTypeID(value as CFTypeRef) == SecIdentityGetTypeID() else {
            throw ESPClientError.invalidIdentity
        }
        // The CF type check above establishes the Security object type.
        let identity = value as! SecIdentity
        let chain = items[0][kSecImportItemCertChain as String] as? [SecCertificate] ?? []
        var leaf: SecCertificate?
        guard SecIdentityCopyCertificate(identity, &leaf) == errSecSuccess, let leaf else {
            throw ESPClientError.invalidIdentity
        }
        return (identity, chain.filter { !CFEqual($0, leaf) })
    }
}

enum ESPPairingNetwork {
    case onNetwork
    case wifi(ssid: String, password: String)
    case thread(dataset: String)
}

enum ESPOperationState: String, Decodable {
    case running, succeeded, failed, cancelled
}

enum ESPPeerState: String, Decodable {
    case reserved, confirmed
    case completionPending = "completion_pending"
}

enum ESPProfile: String, Codable {
    case none, white, level, outlet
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

final class ESPClient {
    private let connection: ESPConnection
    private let material: ESPCredentials.TLSMaterial

    init(connection: ESPConnection) throws {
        self.connection = connection
        material = try ESPCredentials.load(for: connection)
    }

    static func operationID() -> String {
        UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
    }

    func pair(id: String, qr: String, network: ESPPairingNetwork) async throws -> ESPOperation {
        try validateID(id)
        guard qr.hasPrefix("MT:"), (4...255).contains(qr.utf8.count),
              qr.utf8.dropFirst(3).allSatisfy(Self.base38) else {
            throw ESPClientError.invalidInput
        }
        let payload: PairPayload
        switch network {
        case .onNetwork:
            payload = PairPayload(id: id, mode: "network", qr: qr)
        case .wifi(let ssid, let password):
            guard (1...32).contains(ssid.utf8.count),
                  !ssid.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains),
                  (8...64).contains(password.utf8.count),
                  password.utf8.allSatisfy({ (32...126).contains($0) }),
                  password.utf8.count != 64 || password.utf8.allSatisfy(Self.hex) else {
                throw ESPClientError.invalidInput
            }
            payload = PairPayload(id: id, mode: "wifi", qr: qr, ssid: ssid, password: password)
        case .thread(let dataset):
            guard (2...508).contains(dataset.utf8.count), dataset.utf8.count.isMultiple(of: 2),
                  dataset.utf8.allSatisfy(Self.hex) else { throw ESPClientError.invalidInput }
            payload = PairPayload(id: id, mode: "thread", qr: qr, dataset: dataset)
        }
        return try await postOperation("/v1/pair", id: id, body: payload)
    }

    func operation(id: String) async throws -> ESPOperation {
        try validateID(id)
        let url = try connection.url(path: "/v1/operation", operationID: id)
        let result: ESPOperation = try await request(url)
        guard result.id == id else { throw ESPClientError.invalidResponse }
        return result
    }

    func cancel(id: String) async throws -> ESPOperation {
        try validateID(id)
        return try await postOperation("/v1/cancel", id: id, body: OperationPayload(id: id))
    }

    func inspect(id: String, node: String) async throws -> ESPOperation {
        try await peerOperation("/v1/inspect", id: id, node: node)
    }

    func reconcile(id: String, node: String) async throws -> ESPOperation {
        try await peerOperation("/v1/reconcile", id: id, node: node)
    }

    func peers() async throws -> [ESPPeer] {
        let result: PeersResponse = try await request(connection.url(path: "/v1/peers"))
        return result.peers
    }

    func revision() async throws -> String {
        let result: RevisionResponse = try await request(connection.url(path: "/v1/config"))
        return result.revision
    }

    func planRegistration(revision: String, node: String, endpoint: Int,
                          profile: ESPProfile, name: String,
                          inspection: String) async throws -> ESPRegistrationPlan {
        try validateID(inspection)
        guard Self.decimal(revision) != nil, let peer = Self.decimal(node), peer > 0,
              (1...65_534).contains(endpoint), profile != .none, Self.validRole(name) else {
            throw ESPClientError.invalidInput
        }
        let result: ESPRegistrationPlan = try await post("/v1/register/plan", body: PlanPayload(
            revision: revision, node: node, endpoint: endpoint, profile: profile, name: name,
            inspection: inspection))
        guard result.revision == revision, result.node == node, result.endpoint == endpoint,
              result.profile == profile, result.name == name,
              Self.lowerHex(result.digest, count: 64) else {
            throw ESPClientError.invalidResponse
        }
        return result
    }

    func applyRegistration(_ plan: ESPRegistrationPlan) async throws -> String {
        guard let revision = Self.decimal(plan.revision), revision < UInt64.max,
              Self.lowerHex(plan.digest, count: 64) else {
            throw ESPClientError.invalidInput
        }
        let result: RevisionResponse = try await post("/v1/register/apply",
            body: ApplyPayload(revision: plan.revision, digest: plan.digest))
        guard result.revision == String(revision + 1) else {
            throw ESPClientError.invalidResponse
        }
        return result.revision
    }

    func registeredRevision(for plan: ESPRegistrationPlan) async throws -> String? {
        guard let base = Self.decimal(plan.revision) else { throw ESPClientError.invalidInput }
        let result: RevisionResponse = try await request(connection.url(path: "/v1/config"))
        guard let current = Self.decimal(result.revision) else { throw ESPClientError.invalidResponse }
        guard current > base, let topology = result.topology else { return nil }
        let registered = topology.lamps.contains {
            $0.id == plan.name && $0.peer.type == "matter" && $0.peer.node == plan.node &&
            $0.endpoint == plan.endpoint && $0.profile == plan.profile && $0.enabled != false
        }
        return registered ? result.revision : nil
    }

    private func peerOperation(_ path: String, id: String, node: String) async throws -> ESPOperation {
        try validateID(id)
        guard let peer = Self.decimal(node), peer > 0 else { throw ESPClientError.invalidInput }
        let result = try await postOperation(path, id: id, body: OperationPayload(id: id, node: node))
        guard result.node == node else { throw ESPClientError.invalidResponse }
        return result
    }

    private func postOperation<Body: Encodable>(_ path: String, id: String,
                                                 body: Body) async throws -> ESPOperation {
        let result: ESPOperation = try await post(path, body: body)
        guard result.id == id else { throw ESPClientError.invalidResponse }
        return result
    }

    private func validateID(_ id: String) throws {
        guard Self.lowerHex(id, count: 32) else { throw ESPClientError.invalidInput }
    }

    private static func lowerHex(_ string: String, count: Int) -> Bool {
        string.utf8.count == count && string.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
    }

    private static func decimal(_ string: String) -> UInt64? {
        guard let value = UInt64(string), String(value) == string else { return nil }
        return value
    }

    private static func validRole(_ role: String) -> Bool {
        guard (1...40).contains(role.utf8.count), let first = role.utf8.first,
              (97...122).contains(first) else { return false }
        return role.utf8.allSatisfy { (48...57).contains($0) || (97...122).contains($0) || $0 == 45 }
    }

    private static func hex(_ byte: UInt8) -> Bool {
        (48...57).contains(byte) || (65...70).contains(byte) || (97...102).contains(byte)
    }

    private static func base38(_ byte: UInt8) -> Bool {
        (48...57).contains(byte) || (65...90).contains(byte) || byte == 45 || byte == 46
    }

    private func post<Response: Decodable, Body: Encodable>(_ path: String, body: Body)
        async throws -> Response {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.withoutEscapingSlashes]
        let payload = try encoder.encode(body)
        guard payload.count <= 2048 else { throw ESPClientError.invalidInput }
        return try await request(connection.url(path: path), body: payload)
    }

    private func request<Response: Decodable>(_ url: URL, body: Data? = nil) async throws -> Response {
        var request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 12)
        request.setValue("application/json", forHTTPHeaderField: "Accept")
        if let body {
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = body
        }
        let configuration = URLSessionConfiguration.ephemeral
        configuration.urlCache = nil
        configuration.httpCookieStorage = nil
        configuration.urlCredentialStorage = nil
        configuration.httpMaximumConnectionsPerHost = 1
        configuration.timeoutIntervalForResource = 20
        configuration.tlsMinimumSupportedProtocolVersion = .TLSv12
        let delegate = TLSDelegate(connection: connection, material: material)
        let session = URLSession(configuration: configuration, delegate: delegate, delegateQueue: nil)
        defer { session.invalidateAndCancel() }

        do {
            let (bytes, response) = try await session.bytes(for: request)
            let limit = 32_768
            guard let response = response as? HTTPURLResponse,
                  response.url == url, response.mimeType == "application/json",
                  response.expectedContentLength <= limit else {
                throw ESPClientError.invalidResponse
            }
            var data = Data()
            for try await byte in bytes {
                guard data.count < limit else { throw ESPClientError.invalidResponse }
                data.append(byte)
            }
            let decoder = JSONDecoder()
            guard (200...299).contains(response.statusCode) else {
                let code = (try? decoder.decode(ErrorResponse.self, from: data))?.error
                throw ESPClientError.http(status: response.statusCode,
                    code: code.flatMap { ErrorResponse.recognized.contains($0) ? $0 : nil })
            }
            guard let value = try? decoder.decode(Response.self, from: data) else {
                throw ESPClientError.invalidResponse
            }
            return value
        } catch let error as URLError {
            if Task.isCancelled { throw CancellationError() }
            throw ESPClientError.transport(error.code)
        }
    }

    private struct PairPayload: Encodable {
        let id: String
        let mode: String
        let qr: String
        var ssid: String? = nil
        var password: String? = nil
        var dataset: String? = nil
    }

    private struct OperationPayload: Encodable {
        let id: String
        var node: String? = nil
    }

    private struct PlanPayload: Encodable {
        let revision: String
        let node: String
        let endpoint: Int
        let profile: ESPProfile
        let name: String
        let inspection: String
    }

    private struct ApplyPayload: Encodable {
        let revision: String
        let digest: String
    }

    private struct PeersResponse: Decodable { let peers: [ESPPeer] }
    private struct RevisionResponse: Decodable {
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

    private struct ErrorResponse: Decodable {
        let error: String
        static let recognized: Set<String> = [
            "ble_unavailable", "operation_not_found", "operation_unavailable",
            "inspection_required", "stale_revision", "stale_plan",
            "invalid_registration", "controller_unavailable"
        ]
    }
}

// One delegate and one request per ephemeral session. The session's serial
// delegate queue owns authentication state and the credential never becomes a
// URLCredentialStorage entry or follows an HTTP redirect.
private final class TLSDelegate: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
    private let connection: ESPConnection
    private let material: ESPCredentials.TLSMaterial
    private var verifiedServer = false
    private var offeredIdentity = false

    init(connection: ESPConnection, material: ESPCredentials.TLSMaterial) {
        self.connection = connection
        self.material = material
    }

    func urlSession(_ session: URLSession, didReceive challenge: URLAuthenticationChallenge,
                    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        authenticate(challenge, done: completionHandler)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask,
                    didReceive challenge: URLAuthenticationChallenge,
                    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        authenticate(challenge, done: completionHandler)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask,
                    willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
                    completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }

    private func authenticate(_ challenge: URLAuthenticationChallenge,
                              done: (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        let space = challenge.protectionSpace
        guard !space.isProxy(), ESPConnection.normalizedHost(space.host) == connection.host,
              space.port == connection.port, challenge.previousFailureCount == 0 else {
            done(.cancelAuthenticationChallenge, nil)
            return
        }

        switch space.authenticationMethod {
        case NSURLAuthenticationMethodServerTrust:
            verifiedServer = false
            guard let trust = space.serverTrust,
                  SecTrustSetPolicies(trust, SecPolicyCreateSSL(true, connection.host as CFString)) == errSecSuccess,
                  SecTrustSetAnchorCertificates(trust, [material.anchor] as CFArray) == errSecSuccess,
                  SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess,
                  SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess,
                  SecTrustEvaluateWithError(trust, nil) else {
                done(.cancelAuthenticationChallenge, nil)
                return
            }
            verifiedServer = true
            done(.useCredential, URLCredential(trust: trust))
        case NSURLAuthenticationMethodClientCertificate:
            guard verifiedServer, !offeredIdentity else {
                done(.cancelAuthenticationChallenge, nil)
                return
            }
            offeredIdentity = true
            let certificates = material.chain.isEmpty ? nil : material.chain
            done(.useCredential, URLCredential(identity: material.identity,
                                               certificates: certificates, persistence: .none))
        default:
            done(.cancelAuthenticationChallenge, nil)
        }
    }
}
