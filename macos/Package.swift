// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "LightHome",
    platforms: [.macOS(.v14)],
    targets: [
        .executableTarget(name: "LightHome"),
        .testTarget(name: "LightHomeTests", dependencies: ["LightHome"])
    ]
)
