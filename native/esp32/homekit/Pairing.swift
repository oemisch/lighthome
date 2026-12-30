// Display only. The setup material arrives on an anonymous pipe and is never
// passed to a shell, a URL handler, the clipboard or an image file.
import AppKit
import CoreImage

let data = FileHandle.standardInput.readDataToEndOfFile()
guard data.count == 12, data.prefix(8).allSatisfy({ (48...57).contains($0) }),
      data.suffix(4).allSatisfy({ (48...57).contains($0) || (65...90).contains($0) }) else { exit(1) }
let digits = String(decoding: data.prefix(8), as: UTF8.self)
let setupID = String(decoding: data.suffix(4), as: UTF8.self)
// Espressif HAP payload for category 2, IP transport, no WAC.
let number = (UInt64(2) << 31) | (1 << 28) | UInt64(digits)!
let base36 = String(number, radix: 36, uppercase: true)
let payload = "X-HM://" + String(repeating: "0", count: 9-base36.count) + base36 + setupID
guard let qr = CIFilter(name: "CIQRCodeGenerator") else { exit(1) }
qr.setValue(Data(payload.utf8), forKey: "inputMessage")
qr.setValue("M", forKey: "inputCorrectionLevel")
guard let image = qr.outputImage else { exit(1) }
let canvas = CIImage(color: .white).cropped(to: image.extent.insetBy(dx: -4, dy: -4))
let scaled = image.composited(over: canvas).transformed(by: CGAffineTransform(scaleX: 8, y: 8))
guard let cg = CIContext().createCGImage(scaled, from: scaled.extent) else { exit(1) }
// Decode the rendered pixels before allowing the ESP to commit the verifier.
guard let decoder = CIDetector(ofType: CIDetectorTypeQRCode, context: nil, options: nil),
      (decoder.features(in: CIImage(cgImage: cg)).first as? CIQRCodeFeature)?.messageString == payload else { exit(1) }
let app = NSApplication.shared
app.setActivationPolicy(.regular)
let box = NSAlert()
box.messageText = "LightHome mit Apple Home koppeln"
box.informativeText = "In der Home-App auf dem iPhone auf + und dann auf „Gerät hinzufügen“ tippen. Scanne diesen QR-Code.\n\nLass das Fenster bis zur Kopplung offen. Der Code lässt sich später nicht aus dem ESP auslesen."
let panel = NSView(frame: NSRect(x: 0,y: 0,width: 340,height: 324))
let picture = NSImageView(frame: NSRect(x: 38,y: 52,width: 264,height: 264))
picture.image = NSImage(cgImage: cg, size: NSSize(width: 264,height: 264))
panel.addSubview(picture)
let label = NSTextField(labelWithString: "\(digits.prefix(3))-\(digits.dropFirst(3).prefix(2))-\(digits.suffix(3))")
label.frame = NSRect(x: 0,y: 4,width: 340,height: 40)
label.alignment = .center
label.font = .monospacedDigitSystemFont(ofSize: 28,weight: .medium)
panel.addSubview(label)
box.accessoryView = panel
box.addButton(withTitle: "Schließen").keyEquivalent = ""
box.window.sharingType = .none
box.window.isRestorable = false
app.activate(ignoringOtherApps: true)
FileHandle.standardOutput.write(Data("ready\n".utf8))
_ = box.runModal()
