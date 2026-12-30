import Foundation
import SwiftUI
#if os(iOS)
import AVFoundation
import VisionKit
import UIKit
#else
import UniformTypeIdentifiers
import Vision
#endif

enum MatterPairingError: LocalizedError {
    case invalidDeviceID, invalidCode, unavailable, endpointsMismatch, failed, timeout

    var errorDescription: String? {
        switch self {
        case .invalidDeviceID: "This device has an invalid Matter identifier."
        case .invalidCode: "Scan a Matter QR code or enter an 11- or 21-digit Matter code."
        case .unavailable: "The Pi did not open the in-app pairing prompt. Check the Pi connection and update its LightHome pairing helper."
        case .endpointsMismatch: "The accessory paired, but its controls don’t match the device type. Check the device type before enabling control."
        case .failed: "The accessory could not be paired. Check that pairing mode is open, the device is on the local network, and the code is fresh."
        case .timeout: "Pairing timed out. Check the accessory before opening a fresh pairing window and trying again."
        }
    }
}

func normalizedMatterCode(_ value: String) throws -> String {
    let code = value.trimmingCharacters(in: .whitespacesAndNewlines)
    if code.range(of: #"\AMT:[0-9A-Z.\-]{19,252}\z"#, options: .regularExpression) != nil {
        return code
    }
    let digits = code.filter { !$0.isWhitespace && $0 != "-" }
    guard (digits.utf8.count == 11 || digits.utf8.count == 21),
          digits.utf8.allSatisfy({ (48...57).contains($0) }) else {
        throw MatterPairingError.invalidCode
    }
    return digits
}

struct MatterPairingTarget: Identifiable {
    let id: String
    let name: String
}

struct MatterPairingView: View {
    let target: MatterPairingTarget
    let demo: Bool
    let pair: (String) async throws -> Void
    let completed: () -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var entered = ""
    @State private var scanned: String?
    @State private var showScanner = false
    @State private var operation: Task<Void, Never>?
    @State private var success = false
    @State private var error: String?

    var body: some View {
        #if os(iOS)
        NavigationStack {
            form
                .navigationTitle("Pair Accessory")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { ToolbarItem(placement: .cancellationAction) { closeButton } }
        }
        .sheet(isPresented: $showScanner) {
            NavigationStack {
                MatterCameraScanner(onCode: found, onFailure: {
                    showScanner = false
                    error = "Camera scanning is unavailable. You can enter the setup code instead."
                })
                .ignoresSafeArea(edges: .bottom)
                .navigationTitle("Scan Matter Code")
                .navigationBarTitleDisplayMode(.inline)
                .toolbar { Button("Cancel") { showScanner = false } }
            }
        }
        .interactiveDismissDisabled(operation != nil)
        #else
        VStack(alignment: .leading, spacing: 0) {
            Text("Pair Accessory").font(.title2.bold()).padding([.top, .horizontal], 24)
            form
            HStack { Spacer(); closeButton }.padding([.horizontal, .bottom], 24)
        }
        .frame(width: 520, height: 515)
        .fileImporter(isPresented: $showScanner, allowedContentTypes: [.image]) { result in
            do {
                let url = try result.get()
                let accessed = url.startAccessingSecurityScopedResource()
                defer { if accessed { url.stopAccessingSecurityScopedResource() } }
                let request = VNDetectBarcodesRequest()
                request.symbologies = [.qr]
                try VNImageRequestHandler(url: url).perform([request])
                guard let payload = request.results?.compactMap(\.payloadStringValue)
                    .first(where: { $0.hasPrefix("MT:") && (try? normalizedMatterCode($0)) != nil }) else {
                    throw MatterPairingError.invalidCode
                }
                found(payload)
            } catch {
                self.error = "No Matter QR code was found in that image."
            }
        }
        #endif
    }

    private var form: some View {
        Form {
            Section {
                Label(target.name, systemImage: success ? "checkmark.circle.fill" : "lightbulb.fill")
                    .font(.title3.bold())
                if success {
                    Text("Matter pairing complete.")
                } else {
                    Text("Put the accessory in pairing mode and make sure it’s reachable from your Pi.")
                }
            }
            if !success {
                Section {
                    #if os(iOS)
                    Button("Scan Matter QR Code", systemImage: "qrcode.viewfinder") {
                        Task { await openCamera() }
                    }
                    #else
                    Button("Read QR Code from Image…", systemImage: "qrcode.viewfinder") { showScanner = true }
                    #endif
                    if scanned != nil {
                        Label("Matter QR code scanned", systemImage: "checkmark.circle")
                        Button("Use a Different Code") { scanned = nil }
                    } else {
                        SecureField("Matter setup code", text: $entered)
                            #if os(iOS)
                            .keyboardType(.numberPad)
                            #endif
                            .privacySensitive()
                    }
                } header: {
                    Text("Setup code")
                } footer: {
                    Text("Already in Apple Home? Open the accessory settings, turn on pairing mode, then copy the new Matter code and paste it here.")
                }
                .disabled(operation != nil)
                Section {
                    if operation != nil {
                        ProgressView("Pairing accessory…")
                    } else {
                        Button(demo ? "Preview Pairing" : "Pair Accessory", action: startPairing)
                            .buttonStyle(.borderedProminent)
                            .disabled(!demo && (try? normalizedMatterCode(scanned ?? entered)) == nil)
                    }
                    if let error {
                        Text(error).font(.callout).foregroundStyle(.secondary)
                    }
                }
            }
        }.formStyle(.grouped)
    }

    private var closeButton: some View {
        Button(success ? "Done" : "Cancel") {
            if let operation { operation.cancel() }
            else { dismiss() }
        }
    }

    #if os(iOS)
    private func openCamera() async {
        guard DataScannerViewController.isSupported,
              await AVCaptureDevice.requestAccess(for: .video),
              DataScannerViewController.isAvailable else {
            error = "Camera scanning is unavailable. You can enter the setup code instead."
            return
        }
        showScanner = true
    }
    #endif

    private func found(_ value: String) {
        guard value.hasPrefix("MT:"), let code = try? normalizedMatterCode(value) else { return }
        entered = ""
        scanned = code
        error = nil
        showScanner = false
    }

    private func startPairing() {
        if demo {
            success = true
            return
        }
        guard let code = try? normalizedMatterCode(scanned ?? entered) else { return }
        entered = ""
        scanned = nil
        error = nil
        operation = Task {
            defer { operation = nil }
            do {
                try await pair(code)
                success = true
                completed()
            } catch is CancellationError {
                error = "Pairing was cancelled. Check the accessory before trying again."
            } catch {
                self.error = error.localizedDescription
            }
        }
    }
}

#if os(iOS)
struct MatterCameraScanner: UIViewControllerRepresentable {
    let onCode: (String) -> Void
    let onFailure: () -> Void

    var rejectUnrecognized = false

    func makeCoordinator() -> Coordinator {
        Coordinator(onCode: onCode, onFailure: onFailure, rejectUnrecognized: rejectUnrecognized)
    }

    func makeUIViewController(context: Context) -> DataScannerViewController {
        let scanner = DataScannerViewController(recognizedDataTypes: [.barcode(symbologies: [.qr])],
                                               qualityLevel: .balanced, recognizesMultipleItems: false,
                                               isGuidanceEnabled: true, isHighlightingEnabled: true)
        scanner.delegate = context.coordinator
        do { try scanner.startScanning() }
        catch { let handler = context.coordinator; DispatchQueue.main.async { handler.fail() } }
        return scanner
    }

    func updateUIViewController(_ scanner: DataScannerViewController, context: Context) {}

    static func dismantleUIViewController(_ scanner: DataScannerViewController, coordinator: Coordinator) {
        coordinator.cancel()
        scanner.stopScanning()
    }

    final class Coordinator: NSObject, DataScannerViewControllerDelegate {
        let onCode: (String) -> Void
        let onFailure: () -> Void
        private var finished = false
        private let rejectUnrecognized: Bool
        func cancel() { finished = true }
        func fail() {
            guard !finished else { return }
            finished = true
            onFailure()
        }

        init(onCode: @escaping (String) -> Void, onFailure: @escaping () -> Void, rejectUnrecognized: Bool) {
            self.rejectUnrecognized = rejectUnrecognized
            self.onCode = onCode
            self.onFailure = onFailure
        }

        func dataScanner(_ scanner: DataScannerViewController, didAdd addedItems: [RecognizedItem],
                         allItems: [RecognizedItem]) {
            guard !finished else { return }
            if rejectUnrecognized, let item = addedItems.first, case .barcode(let barcode) = item {
                finished = true
                scanner.stopScanning()
                onCode(barcode.payloadStringValue ?? "")
                return
            }
            for item in addedItems {
                if case .barcode(let barcode) = item, let payload = barcode.payloadStringValue,
                   payload.hasPrefix("MT:"), (try? normalizedMatterCode(payload)) != nil {
                    finished = true
                    scanner.stopScanning()
                    onCode(payload)
                    return
                }
            }
        }

        func dataScanner(_ scanner: DataScannerViewController,
                         becameUnavailableWithError error: DataScannerViewController.ScanningUnavailable) {
            fail()
        }
    }
}
#endif
