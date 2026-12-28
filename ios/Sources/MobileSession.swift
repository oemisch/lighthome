import Foundation
import Observation

@MainActor @Observable
final class MobileSession {
    struct Review: Identifiable {
        let id = UUID()
        let plan: ChangePlan
        let candidate: Data
        let details: String
        let registration: DeviceRegistration?
    }

    var connection = Connection.load()
    var configuration: Configuration?
    var status: ServiceStatus?
    var profile = ColorProfile()
    var resetProfile = false
    var raw = ""
    var originalRaw = ""
    var backups: [Backup]?
    var review: Review?
    var busy = false
    var demo = ProcessInfo.processInfo.arguments.contains("--demo")
    var error: String?
    var message: String?

    func perform(_ action: @escaping @MainActor () async throws -> Void) {
        guard !busy else { return }
        busy = true
        error = nil
        message = nil
        Task {
            defer { busy = false }
            do { try await action() }
            catch { self.error = error.localizedDescription }
        }
    }

    func connect(_ newConnection: Connection) {
        perform { [self] in
            connection = newConnection
            demo = false
            configuration = nil
            status = nil
            review = nil
            backups = nil
            try await load()
        }
    }

    func load() async throws {
        if demo {
            try update(Data(DemoData.config.utf8))
            status = try JSONDecoder().decode(ServiceStatus.self, from: Data(DemoData.status.utf8))
        } else {
            let client = try connection.client
            status = try JSONDecoder().decode(ServiceStatus.self, from: await client.run(.status))
            try update(await client.run(.config))
        }
        backups = nil
    }

    private func update(_ data: Data) throws {
        guard let stored = try jsonObject(data)["raw"] as? [String: Any] else {
            throw ConfigurationError.response
        }
        let decoded = try JSONDecoder().decode(Configuration.self, from: data)
        originalRaw = try formattedJSON(stored)
        raw = originalRaw
        profile = decoded.effective.colorProfile
        resetProfile = false
        configuration = decoded
    }

    func previewProfile() async throws {
        var candidate = try jsonObject(Data(originalRaw.utf8))
        candidate["colorProfile"] = resetProfile ? nil : try jsonObject(profile.canonicalData)
        try await preview(JSONSerialization.data(withJSONObject: candidate, options: [.sortedKeys]))
    }

    func preview(_ candidate: Data, registration: DeviceRegistration? = nil) async throws {
        let object = try jsonObject(candidate)
        if demo {
            review = Review(plan: ChangePlan(expectedRevision: "sample", proposedRevision: "preview", changed: true),
                            candidate: candidate, details: try formattedJSON(object), registration: registration)
            return
        }
        guard let base = configuration?.revision else { throw ConfigurationError.response }
        let client = try connection.client
        let validation = try await client.run(.validate, input: candidate)
        let planData = try await client.run(.plan, input: candidate)
        let plan = try JSONDecoder().decode(ChangePlan.self, from: planData)
        guard base == plan.expectedRevision else { throw ConfigurationError.stale }
        var details = try formattedJSON(jsonObject(planData))
        if let effective = (try jsonObject(validation)["effective"] as? [String: Any])?["colorProfile"] {
            details += "\n\nEffective color profile\n" + (try formattedJSON(effective))
        }
        review = Review(plan: plan, candidate: candidate, details: details, registration: registration)
    }

    func save(_ review: Review) async throws {
        guard !demo && review.plan.changed else { return }
        _ = try await connection.client.run(.apply(review.plan.expectedRevision), input: review.candidate)
        if review.registration == nil {
            message = "Configuration saved. Activate it separately on your Pi."
        }
    }

    func loadBackups() async throws {
        backups = demo ? [] : try JSONDecoder().decode([Backup].self, from: await connection.client.run(.backups))
    }

    func restore(_ backup: Backup) async throws {
        guard !demo, let base = configuration?.revision else { return }
        _ = try await connection.client.run(.restore(backup.revision, base))
        message = "Backup restored. Activate it separately on your Pi."
        try await load()
    }
}
