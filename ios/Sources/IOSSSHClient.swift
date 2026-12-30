@preconcurrency import Citadel
import Crypto
import Foundation
import NIOCore
import NIOSSH

struct IOSSSHClient: Sendable {
    let host: String
    let port: Int
    let username: String
    let hostKey: String
    let privateKey: String

    private static let maximumInput = 256 * 1024
    private static let maximumResponse = 8 * 1024 * 1024

    func run(_ command: AgentCommand, input: Data? = nil) async throws -> Data {
        let remoteCommand = try command.remoteCommand()
        let request: String
        if let input {
            guard input.count <= Self.maximumInput else { throw IOSSSHError.inputTooLarge }
            // Citadel's public write API does not expose a half-close. Have head
            // close the agent's stdin after the last byte, while SSH stays open.
            request = "/usr/bin/head -c \(input.count) | \(remoteCommand)"
        } else {
            request = remoteCommand
        }

        let client = try await connect()
        do {
            let response = try await Self.readResponse(client, request: request, input: input)
            try? await client.close()
            return response
        } catch {
            try? await client.close()
            throw error
        }
    }

    func pair(deviceID: String, code: String) async throws {
        try Task.checkCancellation()
        guard deviceID.range(of: #"\A[a-z][a-z0-9-]{0,39}\z"#, options: .regularExpression) != nil else {
            throw MatterPairingError.invalidDeviceID
        }
        let code = try normalizedMatterCode(code)
        let client = try await connect()
        do {
            try Task.checkCancellation()
            try await Self.performPairing(client, deviceID: deviceID, code: code)
            try? await client.close()
        } catch {
            try? await client.close()
            throw error
        }
    }

    private func connect() async throws -> Citadel.SSHClient {
        guard !host.isEmpty, !username.isEmpty, (1...65535).contains(port),
              !host.contains(where: { $0.isWhitespace || $0.isNewline }) else {
            throw IOSSSHError.invalidDestination
        }
        let trustedKey = try Self.parseHostKey(hostKey)
        let identity = try Self.parseIdentity(privateKey)

        var settings = SSHClientSettings(
            host: host,
            port: port,
            authenticationMethod: { .ed25519(username: username, privateKey: identity) },
            hostKeyValidator: .trustedKeys([trustedKey])
        )
        settings.connectTimeout = .seconds(8)

        do {
            return try await Citadel.SSHClient.connect(to: settings)
        } catch is InvalidHostKey {
            throw IOSSSHError.hostKeyMismatch
        } catch is AuthenticationFailed {
            throw IOSSSHError.authenticationFailed
        } catch {
            throw IOSSSHError.connectionFailed
        }
    }

    private static func performPairing(
        _ client: Citadel.SSHClient, deviceID: String, code: String
    ) async throws {
        try await withThrowingTaskGroup(of: Void.self) { group in
            group.addTask { try await pairInTerminal(client, deviceID: deviceID, code: code) }
            group.addTask {
                try await Task.sleep(for: .seconds(135))
                throw MatterPairingError.timeout
            }
            defer { group.cancelAll() }
            do {
                _ = try await group.next()
                try Task.checkCancellation()
            } catch {
                // A disconnected SSH channel releases the Pi's interactive pairing command.
                try? await client.close()
                throw error
            }
        }
    }

    private static func pairInTerminal(
        _ client: Citadel.SSHClient, deviceID: String, code: String
    ) async throws {
        let request = SSHChannelRequestEvent.PseudoTerminalRequest(
            wantReply: true, term: "dumb", terminalCharacterWidth: 80, terminalRowHeight: 24,
            terminalPixelWidth: 0, terminalPixelHeight: 0,
            terminalModes: .init([.ECHO: 0, .ECHOE: 0, .ECHOK: 0, .ECHONL: 0])
        )
        var outcome: PairingMarker?
        var sentCode = false
        do {
            try await client.withPTY(request) { incoming, outgoing in
                try Task.checkCancellation()
                // Keep the pairing secret out of the shell command. Only the allowlisted role is an argument.
                try await outgoing.write(ByteBuffer(string: "exec ~/.local/share/badlicht/current/pi/run paaren-app \(deviceID)\n"))
                var parser = PairingMarkerParser()
                for try await chunk in incoming {
                    try Task.checkCancellation()
                    guard case .stdout(let buffer) = chunk else { continue }
                    for byte in buffer.readableBytesView {
                        guard let marker = parser.consume(byte) else { continue }
                        switch marker {
                        case .ready where !sentCode && outcome == nil:
                            sentCode = true
                            try await outgoing.write(ByteBuffer(string: code + "\n"))
                        case .ok, .mismatch:
                            outcome = marker
                        case .ready:
                            break
                        }
                    }
                }
            }
        } catch let error as ChannelError where outcome != nil && error == .alreadyClosed {
            // The server can close its channel after reporting the result.
        } catch is CancellationError {
            throw CancellationError()
        } catch {
            if outcome == .mismatch { throw MatterPairingError.endpointsMismatch }
            throw sentCode ? MatterPairingError.failed : MatterPairingError.unavailable
        }
        switch outcome {
        case .ok: return
        case .mismatch: throw MatterPairingError.endpointsMismatch
        case .ready, nil: throw sentCode ? MatterPairingError.failed : MatterPairingError.unavailable
        }
    }

    private enum PairingMarker: String, CaseIterable {
        case ready = "LIGHTHOME_PAIR_READY"
        case ok = "LIGHTHOME_PAIR_OK"
        case mismatch = "LIGHTHOME_PAIR_MISMATCH"
    }

    private struct PairingMarkerParser {
        private var line: [UInt8] = []
        private var discardLine = false

        mutating func consume(_ byte: UInt8) -> PairingMarker? {
            guard byte == 10 else {
                if line.count == 64 { discardLine = true }
                if !discardLine { line.append(byte) }
                return nil
            }
            defer {
                line.removeAll(keepingCapacity: true)
                discardLine = false
            }
            guard !discardLine else { return nil }
            if line.last == 13 { line.removeLast() }
            return PairingMarker.allCases.first { line.elementsEqual($0.rawValue.utf8) }
        }
    }

    static func validateIdentity(_ key: String) throws {
        _ = try parseIdentity(key)
    }

    private static func parseIdentity(_ key: String) throws -> Curve25519.Signing.PrivateKey {
        do {
            return try Curve25519.Signing.PrivateKey(sshEd25519: key)
        } catch {
            throw IOSSSHError.invalidIdentity
        }
    }

    private static func parseHostKey(_ value: String) throws -> NIOSSHPublicKey {
        // Accept an OpenSSH public key or one known_hosts line. Match the exact
        // key bytes. Host aliases and comments do not take part in trust.
        let lines = value.trimmingCharacters(in: .whitespacesAndNewlines).split(whereSeparator: \.isNewline)
        guard lines.count == 1, let line = lines.first else { throw IOSSSHError.invalidHostKey }
        let fields = line.split(whereSeparator: \.isWhitespace)
        let algorithms: Set<Substring> = ["ssh-ed25519", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521"]
        let index = fields.first.map { algorithms.contains($0) } == true ? 0 : 1
        guard fields.count > index + 1,
              fields.first?.hasPrefix("@") != true,
              algorithms.contains(fields[index]),
              let key = try? NIOSSHPublicKey(openSSHPublicKey: "\(fields[index]) \(fields[index + 1])") else {
            throw IOSSSHError.invalidHostKey
        }
        return key
    }

    private static func readResponse(
        _ client: Citadel.SSHClient, request: String, input: Data?
    ) async throws -> Data {
        try await withThrowingTaskGroup(of: Data.self) { group in
            group.addTask {
                var response = Data()
                var reachedEnd = false
                do {
                    try await client.withExec(request) { incoming, outgoing in
                        if let input {
                            // Stay below the default SSH maximum packet size.
                            for offset in stride(from: input.startIndex, to: input.endIndex, by: 16_384) {
                                let end = min(offset + 16_384, input.endIndex)
                                try await outgoing.write(.init(bytes: input[offset..<end]))
                            }
                        }
                        for try await chunk in incoming {
                            if case .stdout(let buffer) = chunk {
                                guard buffer.readableBytes <= maximumResponse - response.count else {
                                    throw IOSSSHError.responseTooLarge
                                }
                                response.append(contentsOf: buffer.readableBytesView)
                            }
                        }
                        reachedEnd = true
                    }
                } catch let error as ChannelError where reachedEnd && error == .alreadyClosed {
                    // The server can close its channel after a successful response.
                } catch let error as IOSSSHError {
                    throw error
                } catch {
                    if let failure = try? JSONDecoder().decode(AgentFailure.self, from: response) {
                        throw IOSSSHError.agentFailed(failure.error.message)
                    }
                    throw IOSSSHError.requestFailed
                }
                guard !response.isEmpty else { throw IOSSSHError.requestFailed }
                return response
            }
            group.addTask {
                try await Task.sleep(for: .seconds(45))
                throw IOSSSHError.timeout
            }
            defer { group.cancelAll() }
            do {
                guard let response = try await group.next() else { throw IOSSSHError.requestFailed }
                return response
            } catch {
                // Closing the session also unblocks an outstanding SSH write.
                try? await client.close()
                throw error
            }
        }
    }

    private struct AgentFailure: Decodable {
        struct Detail: Decodable { let message: String }
        let error: Detail
    }
}

private enum IOSSSHError: LocalizedError {
    case invalidDestination, invalidHostKey, invalidIdentity, inputTooLarge, responseTooLarge
    case hostKeyMismatch, authenticationFailed, connectionFailed, requestFailed, timeout, agentFailed(String)

    var errorDescription: String? {
        switch self {
        case .invalidDestination: "Enter the Pi hostname, SSH username, and a valid port."
        case .invalidHostKey: "Enter a trusted OpenSSH public host key, such as an ssh-ed25519 key."
        case .invalidIdentity: "Import an unencrypted OpenSSH Ed25519 identity."
        case .inputTooLarge: "LightHome accepts configuration files up to 256 KiB."
        case .responseTooLarge: "The Pi response exceeded the size limit."
        case .hostKeyMismatch: "The Pi presented a different SSH host key. Check your trusted key."
        case .authenticationFailed: "The Pi rejected this SSH identity for the selected username."
        case .connectionFailed: "Could not connect to the Pi. Check the address, network access, and SSH settings."
        case .requestFailed: "The Pi did not return a valid result from the LightHome agent."
        case .timeout: "The SSH request timed out. Refresh the Pi state before retrying a change."
        case .agentFailed(let message): message
        }
    }
}
