import SwiftUI

@main
struct LightHomeApp: App {
    var body: some Scene {
        WindowGroup("LightHome") {
            Dashboard()
                .frame(minWidth: 760, minHeight: 540)
        }
        .defaultSize(width: 940, height: 660)
    }
}
