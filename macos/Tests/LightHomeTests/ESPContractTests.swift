import Security
import Matter
import XCTest
@testable import LightHome

final class ESPContractTests: XCTestCase {
    let decoder = JSONDecoder()

    private func topology(_ revision: String = "12", profile: String = "rgb",
                          enabled: Bool = true) throws -> ESPRevisionResponse {
        let json = #"""
        {"revision":"\#(revision)","topology":{"lamps":[
          {"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"\#(profile)","enabled":\#(enabled)},
          {"id":"future","peer":{"type":"zigbee"},"endpoint":2,"profile":"future-v2","appleHome":true},
          {"id":"plug","peer":{"type":"tradfri"},"endpoint":1,"profile":"outlet"}
        ],"wheels":[]}}
        """#
        return try decoder.decode(ESPRevisionResponse.self, from: Data(json.utf8))
    }

    private func plan(_ profile: String = "rgb", base: String = "11") throws -> ESPRegistrationPlan {
        let json = #"{"revision":"\#(base)","node":"42","endpoint":1,"profile":"\#(profile)","name":"desk","digest":"\#(String(repeating:"a", count:64))"}"#
        return try decoder.decode(ESPRegistrationPlan.self, from: Data(json.utf8))
    }

    func testMixedTopologyPreservesUnknownValues() throws {
        let lamps = try XCTUnwrap(try topology().topology?.lamps)
        XCTAssertEqual(lamps.map(\.profile.rawValue), ["rgb","future-v2","outlet"])
        XCTAssertEqual(lamps.map(\.profile.canRegister), [true,false,true])
        XCTAssertEqual(lamps.first?.profile.title, "Color lamp (RGB)")
        XCTAssertEqual(try JSONEncoder().encode(lamps[1].profile), Data(#""future-v2""#.utf8))
    }

    func testInspectionAndProfileAllowlist() throws {
        for name in ["rgb", "white", "level", "outlet", "none", "future-v2", "RGB", ""] {
            let json = #"{"id":"op","state":"succeeded","mode":"inspect","stage":18,"trust_step":0,"cancel_requested":false,"node":"42","endpoints":[{"endpoint":1,"flags":87,"profile":"\#(name)"}]}"#
            let op = try decoder.decode(ESPOperation.self, from: Data(json.utf8))
            let profile = try XCTUnwrap(op.endpoints?.first?.profile)
            XCTAssertEqual(profile.rawValue, name)
            if ["rgb", "white", "level", "outlet"].contains(name) {
                XCTAssertTrue(profile.canRegister)
                XCTAssertEqual(try plan(name).nextRevision(), 12)
            } else {
                XCTAssertFalse(profile.canRegister)
                XCTAssertThrowsError(try plan(name).nextRevision())
            }
        }
        XCTAssertThrowsError(try decoder.decode(ESPProfile.self, from: Data("null".utf8)))
    }

    func testAmbiguousApplyRequiresExactReadback() throws {
        let rgb = try plan()
        XCTAssertNil(try rgb.registeredRevision(in: topology("11")))
        XCTAssertNil(try rgb.registeredRevision(in: topology(profile: "level")))
        XCTAssertNil(try rgb.registeredRevision(in: topology(enabled: false)))
        XCTAssertEqual(try rgb.registeredRevision(in: topology()), "12")
        XCTAssertThrowsError(try rgb.registeredRevision(in: topology("012")))
        XCTAssertThrowsError(try plan(base: String(UInt64.max)).nextRevision())
    }

    func testConflictRequiresNewReview() {
        for code in ["stale_plan", "stale_revision"] {
            XCTAssertTrue(ESPClientError.http(status: 409, code: code).isRegistrationConflict)
        }
        XCTAssertFalse(ESPClientError.transport(.timedOut).isRegistrationConflict)
    }

    func testFailedOperationAndIndependentRetry() throws {
        for state in ["running", "failed", "cancelled", "succeeded"] {
            let json = #"{"id":"op","mode":"inspect","state":"\#(state)","stage":4,"trust_step":0,"cancel_requested":false}"#
            XCTAssertEqual(try decoder.decode(ESPOperation.self, from: Data(json.utf8)).state.rawValue, state)
        }
    }
}

final class ESPConnectionTests: XCTestCase {
    func testReadOnlyRetry() async {
        var attempts = 0
        func read() async throws -> String {
            attempts += 1
            if attempts == 1 { throw ESPClientError.transport(.timedOut) }
            return "7"
        }
        let offline = await ESPConnectionState.check(read)
        XCTAssertEqual(offline, .offline)
        XCTAssertEqual(attempts, 1)
        let retry = await ESPConnectionState.check(read)
        XCTAssertEqual(retry, .connected)
        XCTAssertEqual(attempts, 2)
    }

    func testFailuresNeverImplyTrust() async {
        let cases: [(ESPClientError, ESPConnectionState)] = [
            (.http(status: 503, code: "controller_unavailable"), .unavailable),
            (.http(status: 403, code: nil), .trust),
            (.transport(.serverCertificateUntrusted), .trust),
            (.transport(.clientCertificateRejected), .trust),
            (.missingCredentials, .credentials),
            (.invalidResponse, .unexpected)
        ]
        for (error, expected) in cases {
            let state = await ESPConnectionState.check { throw error }
            XCTAssertEqual(state, expected)
        }
        let invalid = await ESPConnectionState.check { "01" }
        XCTAssertEqual(invalid, .unexpected)
    }

    func testBonjourHintIsOnlyALocalHost() {
        XCTAssertEqual(ESPAddressHint.host("LightHome-01ABcd.local."), "lighthome-01abcd.local")
        for host in ["other.local", "lighthome-01abcd.local.example", "lighthome-01abcd.local:1234",
                     "lighthome-01abcg.local", "lighthome-01abcd.local..", "lighthome-01abcd.local/path"] {
            XCTAssertNil(ESPAddressHint.host(host))
        }
    }
}

#if os(macOS)
extension ESPContractTests {
    func testMacESPAddress() throws {
        XCTAssertEqual(try ESPConnection(host: " ESP.LOCAL ").host, "esp.local")
        XCTAssertEqual(try ESPConnection(host: "[::1]").port, 8443)
        for host in ["", "http://host", "host:80", "host/path", "user@host"] {
            XCTAssertThrowsError(try ESPConnection(host: host))
        }
    }

    func testMacESPReadOnlySummary() async throws {
        let config = try topology()
        let result = await ESPCheckResult.check { config }
        XCTAssertEqual(result.state, .connected)
        XCTAssertEqual(result.detail, "Revision 12 · Lamps: 3")
        let empty = try decoder.decode(ESPRevisionResponse.self, from: Data(#"{"revision":"0","topology":null}"#.utf8))
        let initial = await ESPCheckResult.check { empty }
        XCTAssertEqual(initial.detail, "Revision 0 · No saved configuration")
    }

    func testMacESPFailureAndRetry() async throws {
        let malformed = try topology("01")
        let invalid = await ESPCheckResult.check { malformed }
        XCTAssertEqual(invalid, .init(state: .unexpected, detail: nil))
        let trust = await ESPCheckResult.check { throw ESPClientError.transport(.serverCertificateUntrusted) }
        XCTAssertEqual(trust, .init(state: .trust, detail: nil))
        let unavailable = await ESPCheckResult.check { throw ESPClientError.http(status: 503, code: nil) }
        XCTAssertEqual(unavailable.state, .unavailable)
        let valid = try topology()
        let retry = await ESPCheckResult.check { valid }
        XCTAssertEqual(retry.state, .connected)
    }
}
#endif

extension ESPContractTests {
    func testScanCancellationDiscardsLateResult() {
        var scan = ESPScan()
        let dismissed = scan.begin()
        scan.cancel()
        XCTAssertFalse(scan.finish(dismissed, code: "discard"))
        XCTAssertNil(scan.payload)
        XCTAssertNil(scan.attempt)
    }

    func testScanRetryClearsStaleSelectionAndRejectsDuplicateEvents() {
        var scan = ESPScan()
        let first = scan.begin()
        XCTAssertTrue(scan.finish(first, code: "selection"))
        XCTAssertFalse(scan.finish(first, code: nil))
        XCTAssertNotNil(scan.payload)
        let retry = scan.begin()
        XCTAssertNil(scan.payload)
        XCTAssertFalse(scan.finish(first, code: "stale"))
        XCTAssertTrue(scan.finish(retry, code: nil))
        XCTAssertNil(scan.payload)
        XCTAssertNil(scan.attempt)
        let next = scan.begin()
        XCTAssertTrue(scan.finish(next, code: "new selection"))
        XCTAssertNotNil(scan.payload)
    }
}

extension ESPContractTests {
    func testManualRequiresAdvertisedSupport() throws {
        XCTAssertNil(try topology().manual11)
        let config = try decoder.decode(ESPRevisionResponse.self, from: Data(#"{"manual11":true,"revision":"1","topology":null}"#.utf8))
        XCTAssertTrue(config.manual11 == true)
    }

    func testManualEnvelopeAndCheckDigit() throws {
        guard #available(iOS 17.6, macOS 14.6, *) else { throw XCTSkip("Requires the Matter payload parser") }
        let synthetic = MTRSetupPayload(setupPasscode: MTRSetupPayload.generateRandomSetupPasscode(), discriminator: 0)
        guard let digits = synthetic.manualEntryCode(), digits.count == 11 else { return XCTFail("Fixture unavailable") }
        let id = ESPClient.operationID()
        let input = String(digits.prefix(4)) + "-" + String(digits.dropFirst(4))
        let request = try ESPManualPair(id: id, input: input, supported: true)
        let data = try JSONEncoder().encode(request)
        let fields = try decoder.decode([String: String].self, from: data)
        XCTAssertTrue(fields.count == 3 && fields["id"] == id && fields["mode"] == "network" && fields["manual"] == digits)
        let wrong = String(digits.dropLast()) + (digits.last == "0" ? "1" : "0")
        for (text, supported) in [(digits, false), (wrong, true), (digits + digits.dropLast(), true), ("bad", true)] {
            let rejected = (try? ESPManualPair(id: id, input: text, supported: supported)) == nil
            XCTAssertTrue(rejected)
        }
    }
}

extension ESPContractTests {
    func testInventoryIncludesDisabledAndFutureRoles() throws {
        let items = try ESPInventory(topology(enabled: false)).items
        XCTAssertEqual(items.map(\.kind), [.lamp, .unknown, .outlet])
        XCTAssertEqual(items.map(\.enabled), [false, true, true])
        XCTAssertThrowsError(try ESPInventory(topology("01")))
    }

    func testSavedMotionAndDimmerTargets() throws {
        let json = #"""
        {"revision":"8","topology":{"lamps":[
          {"id":"desk-light","peer":{"type":"zigbee"},"endpoint":1,"profile":"white",
           "motionGroupZero":{"endpoint":1,"timeoutSeconds":60}}
        ],"wheels":[{"id":"desk-wheel","positions":[{},{"dim":["desk-light"],"power":["desk-light"]}]}]}}
        """#
        let items = try ESPInventory(decoder.decode(ESPRevisionResponse.self, from: Data(json.utf8))).items
        XCTAssertEqual(items.map(\.kind), [.lamp, .sensor, .dimmer])
        XCTAssertEqual(items.last?.details, ["2 · Desk Light"])
        XCTAssertTrue(items[1].details.contains("Timer: 60 seconds"))
        let duplicate = json.replacingOccurrences(of: "desk-wheel", with: "desk-light")
        XCTAssertThrowsError(try ESPInventory(decoder.decode(ESPRevisionResponse.self, from: Data(duplicate.utf8))))
    }

    func testMissingTopologyIsNotAnEmptyHub() throws {
        let empty = Data(#"{"revision":"0","topology":null}"#.utf8)
        XCTAssertTrue(try ESPInventory(decoder.decode(ESPRevisionResponse.self, from: empty)).items.isEmpty)
        XCTAssertThrowsError(try decoder.decode(ESPRevisionResponse.self, from: Data(#"{"revision":"0"}"#.utf8)))
    }
}

#if targetEnvironment(simulator)
extension ESPContractTests {
    func testLocalAccessDiagnosis() async throws {
        XCTAssertTrue(LocalAccess.denied(-65570))
        XCTAssertFalse(LocalAccess.denied(nil))
        XCTAssertFalse(LocalAccess.denied(-1009))
        let denied = await LocalAccess.diagnose(.offline) { true }
        XCTAssertEqual(denied, .localNetworkDenied)
        let unreachable = await LocalAccess.diagnose(.offline) { false }
        XCTAssertEqual(unreachable, .offline)
        for state: ESPConnectionState in [.connected, .trust, .credentials, .unavailable, .unexpected] {
            let unchanged = await LocalAccess.diagnose(state) { XCTFail("Unnecessary probe"); return true }
            XCTAssertEqual(unchanged, state)
        }
    }

    func testInvalidHubLabels() {
        for label in ["", "MT:", "LH1:example.com", String(repeating: "a", count: 2301)] {
            XCTAssertThrowsError(try HubLabel(scan: label))
        }
    }

    func testPersistentConnectionRefresh() throws {
        let saved = try ESPConnection(host: "192.168.10.3", port: 8445)
        let restored = try JSONDecoder().decode(ESPConnection.self, from: JSONEncoder().encode(saved))
        XCTAssertEqual(restored, saved)
        XCTAssertTrue(restored.isPersistent)
        var schedule = ESPRefreshSchedule()
        for seconds in [2, 5, 10, 20, 30, 30] {
            XCTAssertEqual(schedule.next(for: .offline, connection: restored), .seconds(seconds))
        }
        XCTAssertEqual(schedule.next(for: .connected, connection: restored), .seconds(60))
        XCTAssertEqual(schedule.next(for: .unavailable, connection: restored), .seconds(2))
        XCTAssertNil(schedule.next(for: .credentials, connection: restored))
        XCTAssertNil(schedule.next(for: .localNetworkDenied, connection: restored))
        XCTAssertNil(schedule.next(for: .trust, connection: restored))
        for port in [8443, 8444] {
            let legacy = try ESPConnection(host: saved.host, port: port)
            XCTAssertFalse(legacy.isPersistent)
            XCTAssertNil(schedule.next(for: .connected, connection: legacy))
            XCTAssertNil(schedule.next(for: .offline, connection: legacy))
        }
    }

    func testHubLabelRoutes() throws {
        // Endpoint validation is independent of certificate and bearer material.
        let original = ["LH2", "lighthome-01abcd.local", "49152", "", ""]
        let legacy = try HubLabel.endpoints(original)
        XCTAssertEqual(legacy.setup, try ESPConnection(host: original[1], port: 49152))
        XCTAssertEqual(legacy.target, try ESPConnection(host: original[1], port: 8443))
        let fields = ["LH3", "192.168.10.2", "65535", "", "", "192.168.10.3"]
        let route = try HubLabel.endpoints(fields)
        XCTAssertEqual(route.setup, try ESPConnection(host: fields[1], port: 65535))
        XCTAssertEqual(route.target, try ESPConnection(host: fields[5], port: 8445))
        for invalid in [original + [fields[5]], Array(fields.dropLast()), fields + [""], []] {
            XCTAssertThrowsError(try HubLabel.endpoints(invalid))
        }
        for address in ["10.0.0.2", "172.16.0.2", "172.31.0.2", "192.168.0.2"] {
            var candidate = fields
            candidate[1] = address
            XCTAssertEqual(try HubLabel.endpoints(candidate).setup.host, address)
        }
        for address in ["", "127.0.0.1", "192.168.0.256", "192.168.01.2", "10.0.1",
                        "10.0.0.+1", "192.168.0.2 ", "172.15.0.1", "172.32.0.1", "169.254.1.1",
                        "203.0.113.1", "224.0.0.1", "::1", original[1], "user@10.0.0.2"] {
            for index in [1, 5] {
                var candidate = fields
                candidate[index] = address
                XCTAssertThrowsError(try HubLabel.endpoints(candidate))
            }
        }
        for port in ["", "049152", "+49152", "49151", "8444", "65536", "50000 "] {
            for var candidate in [original, fields] {
                candidate[2] = port
                XCTAssertThrowsError(try HubLabel.endpoints(candidate))
            }
        }
        for host in [fields[1], "LIGHTHOME-01ABCD.local", original[1] + "."] {
            var candidate = original
            candidate[1] = host
            XCTAssertThrowsError(try HubLabel.endpoints(candidate))
        }
        var same = fields
        same[5] = same[1]
        XCTAssertThrowsError(try HubLabel.endpoints(same))
        XCTAssertThrowsError(try HubLabel(scan: fields.joined(separator: ":")))
    }

    func testLocalFavoritesAndPowerScope() throws {
        let json = #"""
        {"revision":"8","powerTargets":["desk","future","off","remote","wheel"],"topology":{"lamps":[
          {"id":"desk","appleHome":true,"peer":{"type":"zigbee"},"profile":"rgb","endpoint":1},
          {"id":"future","appleHome":true,"peer":{"type":"zigbee"},"profile":"other","endpoint":1},
          {"id":"off","enabled":false,"appleHome":true,"peer":{"type":"zigbee"},"profile":"white","endpoint":1},
          {"id":"remote","peer":{"type":"matter"},"profile":"rgb","endpoint":1},
          {"id":"outlet","appleHome":true,"peer":{"type":"zigbee"},"profile":"outlet","endpoint":1}
        ],"wheels":[{"id":"wheel"}]}}
        """#
        let inventory = try ESPInventory(decoder.decode(ESPRevisionResponse.self, from: Data(json.utf8)))
        XCTAssertEqual(inventory.items.map(\.id).filter(inventory.allowsPower), ["desk"])
        for broken in [json.replacingOccurrences(of: "true", with: "false"),
                       json.replacingOccurrences(of: "powerTargets", with: "unrecognized"),
                       json.replacingOccurrences(of: "desk", with: "desk/8/1")] {
            let denied = try ESPInventory(decoder.decode(ESPRevisionResponse.self, from: Data(broken.utf8)))
            XCTAssertFalse(denied.items.contains { denied.allowsPower($0.id) })
        }
        let desk = try XCTUnwrap(inventory.items.first)
        let key = ESPFavorites.key(try ESPConnection(host: "one.local"), desk)
        XCTAssertNotEqual(key, ESPFavorites.key(try ESPConnection(host: "two.local"), desk))
        let saved = ESPFavorites.toggling(key, in: "")
        XCTAssertEqual(saved, key)
        XCTAssertEqual(ESPFavorites.toggling(key, in: saved), "")
    }

    func testHubLoopback() async throws {
        guard let port = ProcessInfo.processInfo.environment["LH_HUB_TEST_PORT"].flatMap(Int.init),
              (1024...65535).contains(port) else { throw XCTSkip("Requires hub_fixture.py") }
        struct Fixture: Decodable { let label, wrong: String; let admin: Int; let renewal, power: Bool }
        let url = try XCTUnwrap(URL(string: "http://127.0.0.1:\(port)/fixture"))
        let (data, _) = try await URLSession(configuration: .ephemeral).data(from: url)
        let fixture = try JSONDecoder().decode(Fixture.self, from: data)
        let label = try HubLabel(scan: fixture.label)
        defer {
            for qr in [fixture.label, fixture.wrong] {
                let fields = qr.components(separatedBy: ":")
                if fields.count == 5, let der = Data(base64Encoded: fields[3]) {
                    HubEnrollment.removePendingFixture(der)
                }
            }
        }
        let setup = try ESPConnection(host: "127.0.0.1", port: label.port)
        let target = try ESPConnection(host: setup.host, port: fixture.admin)
        guard !ESPCredentials.contains(for: target) else { throw ESPClientError.invalidInput }
        do {
            try await HubLabel(scan: fixture.wrong).redeem(at: setup, for: target)
            XCTFail("Untrusted leaf accepted")
        } catch { }
        XCTAssertFalse(ESPCredentials.contains(for: target))
        // The lab loses the first certificate response and the first confirmation.
        for _ in 0..<2 {
            do {
                try await HubLabel(scan: fixture.label).redeem(at: setup, for: target)
                XCTFail("Unexpected success before acknowledgement")
            } catch ESPClientError.invalidResponse { }
            XCTAssertFalse(ESPCredentials.contains(for: target))
        }
        try await HubLabel(scan: fixture.label).redeem(at: setup, for: target)
        defer { try? ESPCredentials.remove(for: target) }
        do {
            try await label.redeem(at: setup, for: target)
            XCTFail("Existing credentials replaced")
        } catch { }
        let originalID = try XCTUnwrap(ESPCredentials.phoneAccessID(for: target))
        XCTAssertTrue(originalID.count == 64 && originalID.allSatisfy(\.isHexDigit))
        let client = try ESPClient(connection: target)
        let readOnly = try ESPInventory(await client.configuration())
        XCTAssertFalse(readOnly.allowsPower("desk"))
        do {
            try await client.setPower("desk", on: true, inventory: readOnly)
            XCTFail("Read-only client sent a command")
        } catch ESPClientError.invalidInput { }
        let inventory = try ESPInventory(await client.configuration())
        XCTAssertEqual(inventory.items.first?.name, "Desk")
        XCTAssertEqual(inventory.allowsPower("desk"), fixture.power)
        if fixture.power {
            try await client.setPower("desk", on: true, inventory: inventory)
            try await client.setPower("desk", on: false, inventory: inventory)
            do {
                try await client.setPower("desk", on: true, inventory: inventory)
                XCTFail("Revoked permission accepted")
            } catch ESPClientError.http(409, "scope_changed") { }
        }
        if fixture.renewal {
            for _ in 0..<2 {
                do {
                    try await ESPCredentials.renewalStep(target)
                    XCTFail("Expected lost reply")
                } catch ESPClientError.invalidResponse { }
                do {
                    try await ESPCredentials.renewalStep(target, failWrite: true)
                    XCTFail("Expected interrupted Keychain write")
                } catch ESPClientError.keychain(errSecNotAvailable) { }
                try await ESPCredentials.renewalStep(target)
            }
            let renewedID = try XCTUnwrap(ESPCredentials.phoneAccessID(for: target))
            XCTAssertTrue(renewedID != originalID)
            let renewed = try await ESPClient(connection: target).configuration()
            XCTAssertEqual(try ESPInventory(renewed).items.first?.name, "Desk")
        }
    }
}
#endif
