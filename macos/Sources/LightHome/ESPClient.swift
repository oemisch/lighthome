import Darwin
import Foundation
import Security
#if os(iOS)
import CryptoKit
#endif

struct ESPConnection: Hashable, Codable {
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
                return String(decoding: output.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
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

    func url(path: String, operationID: String? = nil) throws -> URL {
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

enum ESPCredentials {
    #if os(iOS)
    private struct Stored: Codable {
        var certificate: Data
        var pkcs12: Data
        var passphrase: String
        var phone: HubEnrollment? = nil
        #if targetEnvironment(simulator)
        var renewal: Data? = nil
        #endif
    }

    #endif
    struct TLSMaterial {
        let anchor: SecCertificate
        let identity: SecIdentity
        let chain: [SecCertificate]
        var requiresPinnedLeaf = false
    }

    #if os(iOS)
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
                     clientPKCS12: Data, passphrase: String, createOnly: Bool = false) throws {
        let certificate = try certificate(from: serverCertificate)
        _ = try importIdentity(clientPKCS12, passphrase: passphrase)
        // Keep the entire credential replacement atomic. Keychain encrypts
        // both the identity archive and the passphrase with a device-only key.
        let stored = Stored(certificate: SecCertificateCopyData(certificate) as Data,
                            pkcs12: clientPKCS12, passphrase: passphrase)
        let item = query(connection)
        let values = [kSecValueData as String: try JSONEncoder().encode(stored)]
        let updated = createOnly ? errSecItemNotFound : SecItemUpdate(item as CFDictionary, values as CFDictionary)
        if updated == errSecItemNotFound {
            var added = item.merging(values) { _, rhs in rhs }
            added[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            let status = SecItemAdd(added as CFDictionary, nil)
            guard status == errSecSuccess else { throw ESPClientError.keychain(status) }
        } else if updated != errSecSuccess {
            throw ESPClientError.keychain(updated)
        }
    }

    // Identifier only. A matching TLS private key and a separate owner
    // grant are both required to use it.
    static func phoneAccessID(for connection: ESPConnection) -> String? {
        guard let leaf = try? stored(for: connection).phone?.certificate else { return nil }
        return SHA256.hash(data: leaf).map { String(format: "%02x", $0) }.joined()
    }

    static func activate(_ phone: HubEnrollment, for connection: ESPConnection) throws {
        let stored = Stored(certificate: phone.anchor, pkcs12: Data(), passphrase: "", phone: phone)
        var item = query(connection)
        item[kSecValueData as String] = try JSONEncoder().encode(stored)
        item[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
        let status = SecItemAdd(item as CFDictionary, nil)
        guard status == errSecSuccess else { throw ESPClientError.keychain(status) }
    }

    #if targetEnvironment(simulator)
    // Only the serialized loopback test drives this transaction. Each step
    // starts from the Keychain, never from an in-memory enrollment session.
    static func renewalStep(_ connection: ESPConnection, failWrite: Bool = false) async throws {
        var record = try stored(for: connection)
        guard var phone = record.phone, let old = phone.certificate,
              connection.host == "127.0.0.1", phone.anchor == record.certificate else {
            throw ESPClientError.invalidIdentity
        }
        let previous = record.renewal
        if let next = previous {
            phone.certificate = next
            _ = try phone.material(install: true)
            _ = try await phone.renewalRequest(connection, confirm: true)
            record.phone = phone
            record.renewal = nil
        } else {
            let next = try await phone.renewalRequest(connection, confirm: false)
            guard next != old else { throw ESPClientError.invalidCertificate }
            phone.certificate = next
            _ = try phone.material(install: true)
            record.renewal = next
        }
        let current = try stored(for: connection)
        guard current.phone?.tag == phone.tag, current.phone?.certificate == old,
              current.certificate == phone.anchor, current.renewal == previous else {
            throw ESPClientError.invalidIdentity
        }
        if failWrite { throw ESPClientError.keychain(errSecNotAvailable) }
        let update = [kSecValueData as String: try JSONEncoder().encode(record)]
        let result = SecItemUpdate(query(connection) as CFDictionary, update as CFDictionary)
        guard result == errSecSuccess else { throw ESPClientError.keychain(result) }
        if previous != nil, let retired = SecCertificateCreateWithData(nil, old as CFData) {
            SecItemDelete([kSecClass as String: kSecClassCertificate, kSecValueRef as String: retired] as CFDictionary)
        }
    }
    #endif

    static func remove(for connection: ESPConnection) throws {
        let phone = try? stored(for: connection).phone
        let result = SecItemDelete(query(connection) as CFDictionary)
        if result == errSecSuccess { phone?.discard() }
        guard result == errSecSuccess || result == errSecItemNotFound else {
            throw ESPClientError.keychain(result)
        }
    }

    private static func stored(for connection: ESPConnection) throws -> Stored {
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
        return stored
    }

    fileprivate static func load(for connection: ESPConnection) throws -> TLSMaterial {
        let stored = try stored(for: connection)
        if let phone = stored.phone { return try phone.material() }
        let anchor = try certificate(from: stored.certificate)
        let (identity, chain) = try importIdentity(stored.pkcs12, passphrase: stored.passphrase)
        return TLSMaterial(anchor: anchor, identity: identity, chain: chain)
    }

    #endif

    fileprivate static func certificate(from input: Data) throws -> SecCertificate {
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

    fileprivate static func importIdentity(_ data: Data, passphrase: String)
        throws -> (SecIdentity, [SecCertificate]) {
        guard !data.isEmpty, data.count <= 65_536 else { throw ESPClientError.invalidIdentity }
        var result: CFArray?
        var options: [String: Any] = [kSecImportExportPassphrase as String: passphrase]
        #if os(macOS)
        guard #available(macOS 15, *) else { throw ESPClientError.invalidIdentity }
        options[kSecImportToMemoryOnly as String] = true
        #endif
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

final class ESPClient {
    private let connection: ESPConnection
    private let material: ESPCredentials.TLSMaterial

    #if os(macOS)
    @available(macOS 15, *)
    init(connection: ESPConnection, certificate: Data, identity: Data, password: String) throws {
        self.connection = connection
        let anchor = try ESPCredentials.certificate(from: certificate)
        let (key, chain) = try ESPCredentials.importIdentity(identity, passphrase: password)
        material = .init(anchor: anchor, identity: key, chain: chain)
    }
    #else
    init(connection: ESPConnection) throws {
        self.connection = connection
        material = try ESPCredentials.load(for: connection)
    }

    #endif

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

    @available(iOS 17.6, macOS 14.6, *)
    func pairManual(_ request: ESPManualPair) async throws -> ESPOperation {
        try validateID(request.id)
        return try await postOperation("/v1/pair", id: request.id, body: request)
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
        try await configuration().revision
    }

    func configuration() async throws -> ESPRevisionResponse {
        try await request(connection.url(path: "/v1/config"))
    }

    #if os(iOS)
    // An accepted command is not a measurement of the lamp.
    func setPower(_ id: String, on: Bool, inventory: ESPInventory) async throws {
        struct Response: Decodable { let accepted: Bool; let id, revision: String; let on: Bool }
        guard material.requiresPinnedLeaf, connection.supportsPowerRoute, inventory.allowsPower(id) else {
            throw ESPClientError.invalidInput
        }
        let body = Data("\(id)/\(inventory.revision)/\(on ? 1 : 0)".utf8)
        let reply: Response = try await request(connection.url(path: "/v1/power"), body: body,
                                                contentType: "text/plain")
        guard reply.accepted, reply.id == id, reply.revision == inventory.revision, reply.on == on else {
            throw ESPClientError.invalidResponse
        }
    }
    #endif

    func planRegistration(revision: String, node: String, endpoint: Int,
                          profile: ESPProfile, name: String,
                          inspection: String) async throws -> ESPRegistrationPlan {
        try validateID(inspection)
        guard Self.decimal(revision) != nil, let peer = Self.decimal(node), peer > 0,
              (1...65_534).contains(endpoint), profile.canRegister, Self.validRole(name) else {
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
        let expected = try plan.nextRevision()
        struct Receipt: Decodable { let revision: String }
        let result: Receipt = try await post("/v1/register/apply",
            body: ApplyPayload(revision: plan.revision, digest: plan.digest))
        guard result.revision == String(expected) else {
            throw ESPClientError.invalidResponse
        }
        return result.revision
    }

    func registeredRevision(for plan: ESPRegistrationPlan) async throws -> String? {
        let result: ESPRevisionResponse = try await request(connection.url(path: "/v1/config"))
        return try plan.registeredRevision(in: result)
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

    private func request<Response: Decodable>(_ url: URL, body: Data? = nil,
                                               contentType: String = "application/json") async throws -> Response {
        var request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 12)
        request.setValue("application/json", forHTTPHeaderField: "Accept")
        if let body {
            request.httpMethod = "POST"
            request.setValue(contentType, forHTTPHeaderField: "Content-Type")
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
    private struct ErrorResponse: Decodable {
        let error: String
        static let recognized: Set<String> = [
            "ble_unavailable", "operation_not_found", "operation_unavailable",
            "inspection_required", "stale_revision", "stale_plan", "scope_changed",
            "invalid_registration", "controller_unavailable"
        ]
    }
}

// One delegate and one request per ephemeral session. The session's serial
// delegate queue owns authentication state and the credential never becomes a
// URLCredentialStorage entry or follows an HTTP redirect.
final class TLSDelegate: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
    private let connection: ESPConnection
    private let material: ESPCredentials.TLSMaterial?
    private let anchor: SecCertificate
    private var verifiedServer = false
    private var offeredIdentity = false

    init(connection: ESPConnection, material: ESPCredentials.TLSMaterial) {
        self.connection = connection
        self.material = material
        anchor = material.anchor
    }

    init(setup: ESPConnection, leaf: SecCertificate) {
        connection = setup
        material = nil
        anchor = leaf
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
                  SecTrustSetAnchorCertificates(trust, [anchor] as CFArray) == errSecSuccess,
                  SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess,
                  SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess,
                  SecTrustEvaluateWithError(trust, nil),
                  material?.requiresPinnedLeaf == false || (SecTrustCopyCertificateChain(trust) as? [SecCertificate])?.first == anchor else {
                done(.cancelAuthenticationChallenge, nil)
                return
            }
            verifiedServer = true
            done(.useCredential, URLCredential(trust: trust))
        case NSURLAuthenticationMethodClientCertificate:
            guard let material, verifiedServer, !offeredIdentity else {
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

#if os(iOS)
/// The label is a physical trust anchor. Never accept this data from Bonjour or a URL.
struct HubLabel {
    let setup: ESPConnection
    let target: ESPConnection
    var port: Int { setup.port }
    private let leaf: SecCertificate
    private let bearer: String

    private static func privateIPv4(_ text: String) -> Bool {
        let parts = text.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 4 else { return false }
        let bytes = parts.compactMap { UInt8($0) }
        guard bytes.count == 4, bytes.map({ String($0) }).joined(separator: ".") == text else { return false }
        return bytes[0] == 10 || (bytes[0] == 172 && (16...31).contains(bytes[1])) ||
            (bytes[0] == 192 && bytes[1] == 168)
    }

    static func endpoints(_ fields: [String]) throws -> (setup: ESPConnection, target: ESPConnection) {
        guard fields.count == 5 || fields.count == 6,
              let port = Int(fields[2]), String(port) == fields[2], (49152...65535).contains(port)
        else { throw ESPClientError.invalidInput }
        let host = fields[1]
        switch (fields[0], fields.count) {
        case ("LH2", 5):
            guard ESPAddressHint.host(host) == host else { throw ESPClientError.invalidInput }
            return try (ESPConnection(host: host, port: port), ESPConnection(host: host))
        case ("LH3", 6):
            guard privateIPv4(host), privateIPv4(fields[5]), host != fields[5] else {
                throw ESPClientError.invalidInput
            }
            return try (ESPConnection(host: host, port: port), ESPConnection(host: fields[5], port: 8445))
        default: throw ESPClientError.invalidInput
        }
    }

    init(scan: String) throws {
        guard scan.utf8.count <= 2300 else { throw ESPClientError.invalidInput }
        let fields = scan.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
        let route = try Self.endpoints(fields)
        guard let der = Data(base64Encoded: fields[3]), der.count <= 1536,
              der.base64EncodedString() == fields[3],
              let leaf = SecCertificateCreateWithData(nil, der as CFData),
              SecCertificateCopyData(leaf) as Data == der,
              fields[4].utf8.count == 64,
              fields[4].utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
        else { throw ESPClientError.invalidInput }
        setup = route.setup
        target = route.target
        self.leaf = leaf
        bearer = fields[4]
    }

    func claim() async throws -> ESPConnection {
        try await redeem(at: setup, for: target)
        return target
    }

    // Only the original simulator fixture substitutes loopback endpoints.
    func redeem(at setup: ESPConnection, for target: ESPConnection) async throws {
        #if targetEnvironment(simulator)
        let loopback = self.setup.host == self.target.host && setup.host == "127.0.0.1" &&
            target.host == setup.host && setup.port == port
        #else
        let loopback = false
        #endif
        guard loopback || (setup == self.setup && target == self.target),
              !ESPCredentials.contains(for: target) else {
            throw ESPClientError.invalidInput
        }
        // Check the two SANs before disclosing a bearer or generating a phone key.
        // Each live TLS handshake also checks its host, port and exact leaf.
        if setup.host != target.host {
            for host in [setup.host, target.host] {
                var trust: SecTrust?
                guard SecTrustCreateWithCertificates(leaf, SecPolicyCreateSSL(true, host as CFString), &trust) == errSecSuccess,
                      let trust,
                      SecTrustSetAnchorCertificates(trust, [leaf] as CFArray) == errSecSuccess,
                      SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess,
                      SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess,
                      SecTrustEvaluateWithError(trust, nil) else { throw ESPClientError.invalidCertificate }
            }
        }
        try await HubEnrollment.run(setup: setup, target: target, anchor: leaf, bearer: bearer)
    }
}
#endif
