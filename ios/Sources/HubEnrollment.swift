import Foundation
import Security
import SwiftASN1
import CryptoKit

/// Persist only public material and an opaque key tag. Saving the exact signed
/// CSR before sending is essential: a second ECDSA signature has a new claim ID.
struct HubEnrollment: Codable {
    let anchor: Data
    let tag: Data
    let csr: Data
    var certificate: Data?

    private static func pending(_ anchor: Data) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: "org.lighthome.ios.pending.v2",
         kSecAttrAccount as String: Data(SHA256.hash(data: anchor)).base64EncodedString()]
    }

    private static func keyQuery(_ tag: Data) -> [String: Any] {
        [kSecClass as String: kSecClassKey, kSecAttrApplicationTag as String: tag,
         kSecAttrKeyClass as String: kSecAttrKeyClassPrivate,
         kSecAttrKeyType as String: kSecAttrKeyTypeECSECPrimeRandom]
    }

    private func key() throws -> SecKey {
        var query = Self.keyQuery(tag)
        query[kSecReturnRef as String] = true
        var item: CFTypeRef?
        guard SecItemCopyMatching(query as CFDictionary, &item) == errSecSuccess,
              let item, CFGetTypeID(item) == SecKeyGetTypeID() else { throw ESPClientError.invalidIdentity }
        return item as! SecKey
    }

    private static func resume(_ anchor: Data) throws -> Self {
        var item = pending(anchor)
        item[kSecReturnData as String] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(item as CFDictionary, &result)
        if status == errSecSuccess, let bytes = result as? Data {
            let phone = try JSONDecoder().decode(Self.self, from: bytes)
            guard phone.anchor == anchor else { throw ESPClientError.invalidCertificate }
            _ = try phone.key()
            return phone
        }
        guard status == errSecItemNotFound else { throw ESPClientError.keychain(status) }
        let tag = Data(UUID().uuidString.utf8)
        var attributes: [String: Any] = [
            kSecAttrKeyType as String: kSecAttrKeyTypeECSECPrimeRandom,
            kSecAttrKeySizeInBits as String: 256,
            kSecPrivateKeyAttrs as String: [
                kSecAttrIsPermanent as String: true,
                kSecAttrApplicationTag as String: tag,
                kSecAttrAccessible as String: kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            ] as [String: Any]
        ]
        #if !targetEnvironment(simulator)
        guard let access = SecAccessControlCreateWithFlags(nil, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
                                                           .privateKeyUsage, nil) else { throw ESPClientError.invalidIdentity }
        attributes[kSecAttrTokenID as String] = kSecAttrTokenIDSecureEnclave
        attributes[kSecPrivateKeyAttrs as String] = [kSecAttrIsPermanent as String: true,
            kSecAttrApplicationTag as String: tag, kSecAttrAccessControl as String: access] as [String: Any]
        #endif
        guard let key = SecKeyCreateRandomKey(attributes as CFDictionary, nil) else {
            throw ESPClientError.invalidIdentity
        }
        do {
            let phone = Self(anchor: anchor, tag: tag, csr: try request(key))
            var record = pending(anchor)
            record[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            record[kSecValueData as String] = try JSONEncoder().encode(phone)
            let added = SecItemAdd(record as CFDictionary, nil)
            guard added == errSecSuccess else { throw ESPClientError.keychain(added) }
            return phone
        } catch {
            SecItemDelete(keyQuery(tag) as CFDictionary)
            throw error
        }
    }

    // RFC 2986 with P-256 SubjectPublicKeyInfo and no requested extensions.
    private static func request(_ key: SecKey) throws -> Data {
        guard let pub = SecKeyCopyPublicKey(key),
              let point = SecKeyCopyExternalRepresentation(pub, nil) as Data?,
              point.count == 65, point.first == 4 else { throw ESPClientError.invalidIdentity }
        var info = DER.Serializer()
        try info.appendConstructedNode(identifier: .sequence) { fields in
            fields.appendPrimitiveNode(identifier: .integer) { $0.append(0) }
            try fields.appendConstructedNode(identifier: .sequence) { name in
                try name.appendConstructedNode(identifier: .set) { rdn in
                    try rdn.appendConstructedNode(identifier: .sequence) { cn in
                        try cn.serialize(ASN1ObjectIdentifier("2.5.4.3"))
                        cn.appendPrimitiveNode(identifier: .utf8String) { $0 += "LightHome Phone".utf8 }
                    }
                }
            }
            try fields.appendConstructedNode(identifier: .sequence) { spki in
                try spki.appendConstructedNode(identifier: .sequence) { algorithm in
                    try algorithm.serialize(ASN1ObjectIdentifier("1.2.840.10045.2.1"))
                    try algorithm.serialize(ASN1ObjectIdentifier("1.2.840.10045.3.1.7"))
                }
                spki.appendPrimitiveNode(identifier: .bitString) { $0.append(0); $0 += point }
            }
            fields.appendConstructedNode(identifier: .init(tagWithNumber: 0, tagClass: .contextSpecific)) { _ in }
        }
        guard let signature = SecKeyCreateSignature(key, .ecdsaSignatureMessageX962SHA256,
                                                    Data(info.serializedBytes) as CFData, nil) as Data? else {
            throw ESPClientError.invalidIdentity
        }
        var csr = DER.Serializer()
        try csr.appendConstructedNode(identifier: .sequence) { top in
            top.serializeRawBytes(info.serializedBytes)
            try top.appendConstructedNode(identifier: .sequence) {
                try $0.serialize(ASN1ObjectIdentifier("1.2.840.10045.4.3.2"))
            }
            top.appendPrimitiveNode(identifier: .bitString) { $0.append(0); $0 += signature }
        }
        return Data(csr.serializedBytes)
    }

    func material(install: Bool = false) throws -> ESPCredentials.TLSMaterial {
        guard let certificate, let leaf = SecCertificateCreateWithData(nil, certificate as CFData),
              let root = SecCertificateCreateWithData(nil, anchor as CFData),
              let own = SecKeyCopyPublicKey(try key()), let issued = SecCertificateCopyKey(leaf),
              let a = SecKeyCopyExternalRepresentation(own, nil) as Data?,
              let b = SecKeyCopyExternalRepresentation(issued, nil) as Data?, a == b else {
            throw ESPClientError.invalidIdentity
        }
        if install {
            let add: [String: Any] = [kSecClass as String: kSecClassCertificate, kSecValueRef as String: leaf,
                                      kSecAttrAccessible as String: kSecAttrAccessibleWhenUnlockedThisDeviceOnly]
            let inserted = SecItemAdd(add as CFDictionary, nil)
            guard inserted == errSecSuccess || inserted == errSecDuplicateItem else {
                throw ESPClientError.keychain(inserted)
            }
        }
        let query: [String: Any] = [kSecClass as String: kSecClassIdentity, kSecReturnRef as String: true,
                                    kSecMatchLimit as String: kSecMatchLimitAll]
        var result: CFTypeRef?
        if SecItemCopyMatching(query as CFDictionary, &result) == errSecSuccess,
           let identities = result as? [SecIdentity] {
            for identity in identities {
                var cert: SecCertificate?
                if SecIdentityCopyCertificate(identity, &cert) == errSecSuccess, cert == leaf {
                    return .init(anchor: root, identity: identity, chain: [], requiresPinnedLeaf: true)
                }
            }
        }
        throw ESPClientError.invalidIdentity
    }

    #if targetEnvironment(simulator)
    // Simulator only. Same signed CSR, device key and pinned server leaf.
    func renewalRequest(_ connection: ESPConnection, confirm: Bool) async throws -> Data {
        guard connection.host == "127.0.0.1" else { throw ESPClientError.invalidInput }
        var request = URLRequest(url: try connection.url(path: confirm ? "/lab/commit" : "/lab/offer"))
        request.httpMethod = "POST"
        if !confirm {
            request.httpBody = csr
            request.setValue("application/pkcs10", forHTTPHeaderField: "Content-Type")
        }
        let delegate = TLSDelegate(connection: connection, material: try material())
        return try await Self.exchange(request, delegate, status: confirm ? 204 : 200)
    }

    static func removePendingFixture(_ anchor: Data) {
        var query = pending(anchor)
        query[kSecReturnData as String] = true
        var item: CFTypeRef?
        if SecItemCopyMatching(query as CFDictionary, &item) == errSecSuccess,
           let data = item as? Data, let phone = try? JSONDecoder().decode(Self.self, from: data) {
            phone.discard()
            SecItemDelete(pending(anchor) as CFDictionary)
        }
    }
    #endif

    func discard() {
        SecItemDelete(Self.keyQuery(tag) as CFDictionary)
        if let certificate, let leaf = SecCertificateCreateWithData(nil, certificate as CFData) {
            SecItemDelete([kSecClass as String: kSecClassCertificate, kSecValueRef as String: leaf] as CFDictionary)
        }
    }

    static func run(setup: ESPConnection, target: ESPConnection, anchor: SecCertificate, bearer: String) async throws {
        let der = SecCertificateCopyData(anchor) as Data
        var phone = try resume(der)
        if phone.certificate == nil {
            var req = URLRequest(url: try setup.url(path: "/setup/claim"))
            req.httpMethod = "POST"
            req.httpBody = phone.csr
            req.setValue("application/pkcs10", forHTTPHeaderField: "Content-Type")
            req.setValue("Bearer " + bearer, forHTTPHeaderField: "Authorization")
            phone.certificate = try await exchange(req, TLSDelegate(setup: setup, leaf: anchor), status: 200)
            _ = try phone.material(install: true)
            let update = [kSecValueData as String: try JSONEncoder().encode(phone)]
            let saved = SecItemUpdate(pending(der) as CFDictionary, update as CFDictionary)
            guard saved == errSecSuccess else { throw ESPClientError.keychain(saved) }
        }
        var confirm = URLRequest(url: try target.url(path: "/setup/confirm"))
        confirm.httpMethod = "POST"
        _ = try await exchange(confirm, TLSDelegate(connection: target, material: try phone.material()), status: 204)
        try ESPCredentials.activate(phone, for: target)
        SecItemDelete(pending(der) as CFDictionary)
    }

    private static func exchange(_ request: URLRequest, _ delegate: TLSDelegate, status: Int) async throws -> Data {
        let config = URLSessionConfiguration.ephemeral
        config.urlCache = nil
        config.urlCredentialStorage = nil
        config.httpCookieStorage = nil
        config.tlsMinimumSupportedProtocolVersion = .TLSv12
        config.timeoutIntervalForResource = 15
        let session = URLSession(configuration: config, delegate: delegate, delegateQueue: nil)
        defer { session.invalidateAndCancel() }
        let (bytes, result) = try await session.bytes(for: request)
        guard let response = result as? HTTPURLResponse, response.url == request.url,
              response.statusCode == status else { throw ESPClientError.invalidResponse }
        if status == 204 { return Data() }
        guard response.mimeType == "application/pkix-cert", (1...768).contains(response.expectedContentLength)
        else { throw ESPClientError.invalidResponse }
        var data = Data()
        for try await byte in bytes {
            guard data.count < 768 else { throw ESPClientError.invalidResponse }
            data.append(byte)
        }
        guard data.count == response.expectedContentLength else { throw ESPClientError.invalidResponse }
        return data
    }
}
