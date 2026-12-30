import AppKit
import CoreImage

// Never put a bearer on the command line, clipboard, disk or console.
let app = NSApplication.shared
app.setActivationPolicy(.regular)
if CommandLine.arguments.dropFirst().first == "--ready" {
    let prompt = NSAlert()
    prompt.messageText = "iPhone mit LightHome verbinden"
    prompt.informativeText = "Lass den ESP am USB-Anschluss und schließe die USB-Konsole. Öffne in LightHome auf dem iPhone „Settings → ESP Connection → Scan Hub QR Code“. Der Code gilt zwei Minuten."
    prompt.addButton(withTitle:"QR-Code anzeigen")
    prompt.addButton(withTitle:"Abbrechen")
    app.activate(ignoringOtherApps:true)
    exit(prompt.runModal() == .alertFirstButtonReturn ? 0 : 1)
}
guard let code = readLine(), code.hasPrefix("LH3:"), let filter = CIFilter(name:"CIQRCodeGenerator") else { exit(1) }
filter.setValue(Data(code.utf8), forKey:"inputMessage")
filter.setValue("M", forKey:"inputCorrectionLevel")
guard let image = filter.outputImage else { exit(1) }
let scale = floor(1040 / image.extent.width)
let scaled = image.transformed(by: CGAffineTransform(scaleX:scale,y:scale))
guard let cg = CIContext().createCGImage(scaled, from:scaled.extent) else { exit(1) }
let window = NSWindow(contentRect:NSRect(x:0,y:0,width:580,height:640),styleMask:[.titled,.closable],backing:.buffered,defer:false)
window.title = "LightHome ESP · iPhone verbinden"
window.isReleasedWhenClosed = false
window.isRestorable = false
window.backgroundColor = .white
let qr = NSImageView(frame:NSRect(x:30,y:68,width:520,height:520))
qr.image = NSImage(cgImage:cg,size:NSSize(width:scaled.extent.width/2,height:scaled.extent.height/2))
qr.imageScaling = .scaleProportionallyDown
window.contentView?.addSubview(qr)
func caption(_ text:String,_ y:Int) -> NSTextField {
    let label = NSTextField(labelWithString:text)
    label.frame = NSRect(x:0,y:y,width:580,height:26)
    label.alignment = .center
    label.font = .systemFont(ofSize:16,weight:.medium)
    label.textColor = .black
    window.contentView?.addSubview(label)
    return label
}
_ = caption("Settings  ›  ESP Connection  ›  Scan Hub QR Code",600)
let countdown = caption("Nur mit deinem iPhone scannen",20)
let end = ProcessInfo.processInfo.systemUptime + 117
let observer = NotificationCenter.default.addObserver(forName:NSWindow.willCloseNotification,object:window,queue:.main) { _ in NSApp.terminate(nil) }
Timer.scheduledTimer(withTimeInterval:0.5,repeats:true) { _ in
    let seconds = Int(end - ProcessInfo.processInfo.systemUptime)
    if seconds <= 0 { NSApp.terminate(nil) }
    countdown.stringValue = "Vertraulich · Noch \(seconds) Sekunden"
}
window.center()
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps:true)
app.run()
