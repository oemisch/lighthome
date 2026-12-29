import Darwin
import Foundation
import os

enum SSHError: LocalizedError {
    case invalidTarget
    case timeout
    case responseTooLarge
    case inputFailed
    case commandFailed(Int32, String)

    var errorDescription: String? {
        switch self {
        case .invalidTarget:
            "Enter an SSH host alias or a destination such as user@lighthome.local."
        case .timeout:
            "The SSH request timed out. Check for a macOS access prompt and refresh the Pi state before retrying a change."
        case .responseTooLarge:
            "The Pi response exceeded the size limit."
        case .inputFailed:
            "Could not send the full configuration to the Pi."
        case let .commandFailed(code, details):
            details.isEmpty ? "The SSH command failed with exit status \(code)." : details
        }
    }
}

struct SSHClient: Sendable {
    let target: String
    let setupDirectory: String

    func run(_ command: AgentCommand, input: Data? = nil) async throws -> Data {
        let arguments = try makeArguments(remoteCommand: command.remoteCommand(), allocateTerminal: false)
        return try await withCheckedThrowingContinuation { continuation in
            DispatchQueue.global(qos: .userInitiated).async {
                continuation.resume(with: Result { try Self.execute(arguments, input: input) })
            }
        }
    }

    func pair(deviceID: String, code: String) async throws {
        guard deviceID.range(of: #"\A[a-z][a-z0-9-]{0,39}\z"#, options: .regularExpression) != nil else {
            throw MatterPairingError.invalidDeviceID
        }
        let code = try normalizedMatterCode(code)
        let remoteCommand = "stty -echo && exec ~/.local/share/badlicht/current/pi/run paaren-app \(deviceID)"
        let arguments = try makeArguments(remoteCommand: remoteCommand, allocateTerminal: true)
        let pairing = PairingProcess()
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, any Error>) in
                DispatchQueue.global(qos: .userInitiated).async {
                    continuation.resume(with: Result { try pairing.run(arguments, code: code) })
                }
            }
        } onCancel: {
            pairing.cancel()
        }
    }

    private func makeArguments(remoteCommand: String, allocateTerminal: Bool) throws -> [String] {
        let directory = setupDirectory.trimmingCharacters(in: .whitespacesAndNewlines)
        let setup = directory.isEmpty ? nil : URL(
            fileURLWithPath: (directory as NSString).expandingTildeInPath,
            isDirectory: true
        )
        var destination = target.trimmingCharacters(in: .whitespacesAndNewlines)
        if destination.isEmpty, let targetFile = setup?.appendingPathComponent("pi-target"),
           let value = try? String(contentsOf: targetFile, encoding: .utf8) {
            destination = value.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        if destination.isEmpty {
            destination = "\(NSUserName())@lighthome.local"
        }
        let pattern = #"\A(?:[a-zA-Z0-9_][a-zA-Z0-9_.-]*@)?[a-zA-Z0-9][a-zA-Z0-9_.-]*\z"#
        guard destination.range(of: pattern, options: .regularExpression) != nil else {
            throw SSHError.invalidTarget
        }

        var arguments = [
            allocateTerminal ? "-tt" : "-T", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
            "-o", "ConnectTimeout=8", "-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=2",
            "-o", "ControlMaster=no", "-o", "ControlPath=none",
            "-o", "ClearAllForwardings=yes", "-o", "ForwardAgent=no", "-o", "ForwardX11=no",
            "-o", "PermitLocalCommand=no",
        ]
        if allocateTerminal { arguments += ["-e", "none"] }
        if let setup {
            let identity = setup.appendingPathComponent("pi-identity").path
            let knownHosts = setup.appendingPathComponent("pi-known-hosts").path
            if FileManager.default.fileExists(atPath: identity) {
                arguments += ["-i", identity, "-o", "IdentitiesOnly=yes"]
            }
            if FileManager.default.fileExists(atPath: knownHosts) {
                // ssh_config parses this option as a list, so quote a path containing spaces.
                let quotedPath = knownHosts
                    .replacingOccurrences(of: "\\", with: "\\\\")
                    .replacingOccurrences(of: "\"", with: "\\\"")
                    .replacingOccurrences(of: "%", with: "%%")
                arguments += ["-o", "UserKnownHostsFile=\"\(quotedPath)\""]
            }
        }
        return arguments + ["--", destination, remoteCommand]
    }

    private static func execute(_ arguments: [String], input: Data?) throws -> Data {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/ssh")
        process.arguments = arguments

        let stdout = Pipe()
        let stderr = Pipe()
        let stdin = input.map { _ in Pipe() }
        process.standardOutput = stdout
        process.standardError = stderr
        process.standardInput = stdin.map { $0 as Any } ?? FileHandle.nullDevice
        if let stdin, fcntl(stdin.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1) == -1 {
            throw SSHError.inputFailed
        }

        let exited = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in exited.signal() }
        try process.run()

        let output = ReadResult(stdout.fileHandleForReading)
        let diagnostic = ReadResult(stderr.fileHandleForReading)
        let written = DispatchSemaphore(value: 0)
        let writeSucceeded = OSAllocatedUnfairLock(initialState: true)
        if let input, let writer = stdin?.fileHandleForWriting {
            DispatchQueue.global(qos: .userInitiated).async {
                defer {
                    try? writer.close()
                    written.signal()
                }
                do {
                    try writer.write(contentsOf: input)
                } catch {
                    writeSucceeded.withLock { $0 = false }
                }
            }
        } else {
            written.signal()
        }

        let deadline = DispatchTime.now() + 60
        guard exited.wait(timeout: deadline) == .success else {
            process.terminate()
            throw SSHError.timeout
        }
        guard written.wait(timeout: deadline) == .success else { throw SSHError.timeout }
        let response = try output.get(until: deadline)
        let errors = try diagnostic.get(until: deadline)
        if process.terminationStatus != 0 {
            struct AgentFailure: Decodable {
                struct Detail: Decodable { let message: String }
                let error: Detail
            }
            let failure = try? JSONDecoder().decode(AgentFailure.self, from: response)
            let details = failure?.error.message ??
                String(decoding: errors.prefix(4_096), as: UTF8.self)
                .trimmingCharacters(in: .whitespacesAndNewlines)
            throw SSHError.commandFailed(process.terminationStatus, details)
        }
        guard writeSucceeded.withLock({ $0 }) else { throw SSHError.inputFailed }
        return response
    }
}

private final class PairingProcess: Sendable {
    private struct State {
        var cancelled = false
        var process: Process?
    }

    private struct Reply {
        var sentCode = false
        var paired = false
        var endpointsMismatch = false
    }

    private let state = OSAllocatedUnfairLock(initialState: State())

    func cancel() {
        state.withLock { state in
            state.cancelled = true
            if let process = state.process, process.isRunning { process.terminate() }
        }
    }

    func run(_ arguments: [String], code: String) throws {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/ssh")
        process.arguments = arguments
        let input = Pipe()
        let output = Pipe()
        process.standardInput = input
        process.standardOutput = output
        // Pairing errors are presented using only the app protocol markers.
        process.standardError = FileHandle.nullDevice
        let writer = input.fileHandleForWriting
        guard fcntl(writer.fileDescriptor, F_SETNOSIGPIPE, 1) != -1 else { throw MatterPairingError.failed }

        let exited = DispatchSemaphore(value: 0)
        process.terminationHandler = { _ in exited.signal() }
        try state.withLock { state in
            if state.cancelled { throw CancellationError() }
            do { try process.run() } catch { throw MatterPairingError.unavailable }
            state.process = process
        }
        defer { state.withLock { $0.process = nil } }

        let drained = DispatchSemaphore(value: 0)
        let reply = OSAllocatedUnfairLock(initialState: Result<Reply, any Error>.success(Reply()))
        let reader = output.fileHandleForReading
        DispatchQueue.global(qos: .userInitiated).async {
            defer {
                try? reader.close()
                try? writer.close()
                drained.signal()
            }
            let result = Result {
                try Self.readReply(reader) {
                    try self.state.withLock { state in
                        guard !state.cancelled, state.process?.isRunning == true else {
                            throw CancellationError()
                        }
                        try writer.write(contentsOf: Data((code + "\n").utf8))
                    }
                }
            }
            reply.withLock { $0 = result }
        }

        let deadline = DispatchTime.now() + 120
        guard exited.wait(timeout: deadline) == .success, drained.wait(timeout: deadline) == .success else {
            cancel()
            throw MatterPairingError.timeout
        }
        if state.withLock({ $0.cancelled }) { throw CancellationError() }
        let result: Reply
        do { result = try reply.withLock { try $0.get() } } catch { throw MatterPairingError.failed }
        if result.endpointsMismatch { throw MatterPairingError.endpointsMismatch }
        if result.paired && process.terminationStatus == 0 { return }
        throw result.sentCode ? MatterPairingError.failed : MatterPairingError.unavailable
    }

    private static func readReply(_ reader: FileHandle, sendCode: () throws -> Void) throws -> Reply {
        var reply = Reply()
        var line = [UInt8]()
        var discardLine = false
        while let chunk = try reader.read(upToCount: 4096), !chunk.isEmpty {
            for byte in chunk {
                if byte == 10 {
                    if !discardLine {
                        if line.last == 13 { line.removeLast() }
                        switch String(decoding: line, as: UTF8.self) {
                        case "LIGHTHOME_PAIR_READY" where !reply.sentCode:
                            try sendCode()
                            reply.sentCode = true
                        case "LIGHTHOME_PAIR_OK": reply.paired = true
                        case "LIGHTHOME_PAIR_MISMATCH": reply.endpointsMismatch = true
                        default: break
                        }
                    }
                    line.removeAll(keepingCapacity: true)
                    discardLine = false
                } else if line.count < 64 {
                    line.append(byte)
                } else {
                    discardLine = true
                }
            }
        }
        return reply
    }
}

private struct ReadResult: Sendable {
    private let finished = DispatchSemaphore(value: 0)
    private let result = OSAllocatedUnfairLock<Result<Data, any Error>?>(initialState: nil)

    init(_ reader: FileHandle) {
        DispatchQueue.global(qos: .userInitiated).async { [finished, result] in
            defer {
                try? reader.close()
                finished.signal()
            }
            let read = Result {
                let maxSize = 8 * 1024 * 1024
                var bytes = Data()
                var exceededLimit = false
                while let chunk = try reader.read(upToCount: 65_536), !chunk.isEmpty {
                    if bytes.count + chunk.count <= maxSize, !exceededLimit {
                        bytes.append(chunk)
                    } else {
                        // Drain the pipe so the subprocess can still finish.
                        exceededLimit = true
                    }
                }
                if exceededLimit { throw SSHError.responseTooLarge }
                return bytes
            }
            result.withLock { $0 = read }
        }
    }

    func get(until deadline: DispatchTime) throws -> Data {
        guard finished.wait(timeout: deadline) == .success else { throw SSHError.timeout }
        return try result.withLock { try $0!.get() }
    }
}
