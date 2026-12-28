#if os(macOS)
import AppKit
#else
import UIKit
#endif
import SwiftUI

struct ColorProfileView: View {
    @Binding var profile: ColorProfile
    @Binding var reset: Bool
    let review: () -> Void
    @State private var brightness = 0.45

    private var displayed: ColorProfile { reset ? ColorProfile() : profile }
    private var warmth: Color {
        let start = displayed.warmKelvin ?? 2202
        let ratio = pow(brightness, displayed.gamma)
        let temperature = Double(start) + Double(displayed.brightKelvin - start) * ratio
        let coolness = min(1, max(0, (temperature - 1800) / 3900))
        return Color(red: 1 - 0.14 * coolness, green: 0.53 + 0.39 * coolness, blue: 0.23 + 0.69 * coolness)
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 22) {
                preview
                VStack(alignment: .leading, spacing: 12) {
                    Text("White light").font(.title3.bold())
                    Text("Choose how your lights feel at low and full brightness.").foregroundStyle(.secondary)
                    Toggle("Use the lamp’s warmest white when dim", isOn: Binding(
                        get: { profile.warmKelvin == nil },
                        set: { profile.warmKelvin = $0 ? nil : min(2202, profile.brightKelvin) }
                    ))
                    Text("At full brightness").font(.subheadline.weight(.medium))
                    if (displayed.warmKelvin ?? 1000) < 6500 {
                        Slider(value: Binding(
                            get: { Double(displayed.brightKelvin) },
                            set: { profile.brightKelvin = Int($0.rounded()) }
                        ), in: Double(displayed.warmKelvin ?? 1000)...6500)
                            .accessibilityLabel("Warmth at full brightness")
                    }
                    HStack {
                        Text("Warmer")
                        Spacer()
                        Text("Cooler")
                    }.font(.caption).foregroundStyle(.secondary)
                }
                .disabled(reset)
                .padding(18)
                .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 22))

                DisclosureGroup("Fine-tune colors") {
                    VStack(alignment: .leading, spacing: 12) {
                        if profile.warmKelvin != nil {
                            Stepper("Dim light: \(profile.warmKelvin ?? 2202) K", value: Binding(
                                get: { profile.warmKelvin ?? 2202 },
                                set: { profile.warmKelvin = $0 }
                            ), in: 1000...profile.brightKelvin, step: 50)
                        }
                        Stepper("Full brightness: \(displayed.brightKelvin) K", value: $profile.brightKelvin,
                                in: (profile.warmKelvin ?? 1000)...6500, step: 50)
                        Text("Warmth transition").font(.headline)
                        Slider(value: $profile.gamma, in: 0.1...5, step: 0.05)
                            .accessibilityLabel("Warmth transition curve")
                        Text("Color-to-white transition").font(.headline)
                        Slider(value: $profile.rgbSplit, in: 0.05...0.95, step: 0.01)
                            .accessibilityLabel("Color-to-white transition brightness")
                        ForEach(Array(["Dim color", "Transition color", "Bright color"].enumerated()), id: \.offset) { index, label in
                            ColorPicker(label, selection: anchor(index), supportsOpacity: false)
                        }
                    }.padding(.top, 12).disabled(reset)
                }
                .padding(18)
                .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 22))
                Toggle("Restore factory colors", isOn: $reset).font(.subheadline)
                Button(action: review) {
                    Text("Review Changes").frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent).controlSize(.large)
            }
            .padding(20)
            .frame(maxWidth: 720)
            .frame(maxWidth: .infinity)
        }
    }

    private var preview: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(alignment: .center) {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Dim to warm").font(.title.bold())
                    Text("Try the brightness preview.").font(.subheadline)
                }
                Spacer()
                Image(systemName: "lightbulb.fill")
                    .font(.system(size: 44, weight: .light))
                    .foregroundStyle(warmth)
                    .shadow(color: warmth.opacity(0.8), radius: 16)
                    .accessibilityHidden(true)
            }
            HStack {
                Image(systemName: "sun.min")
                Slider(value: $brightness).tint(warmth).accessibilityLabel("Preview brightness")
                Image(systemName: "sun.max.fill")
            }
            .font(.subheadline)
            Text(brightness.formatted(.percent.precision(.fractionLength(0))) + " brightness")
                .font(.caption.monospacedDigit())
        }
        .padding(22)
        .foregroundStyle(.white)
        .background {
            RoundedRectangle(cornerRadius: 24).fill(
                LinearGradient(colors: [Color(red: 0.16, green: 0.10, blue: 0.24),
                                        warmth.opacity(0.8)],
                               startPoint: .bottomLeading, endPoint: .topTrailing)
            )
            .background(Color(red: 0.15, green: 0.09, blue: 0.20), in: RoundedRectangle(cornerRadius: 24))
        }
    }

    private func anchor(_ index: Int) -> Binding<Color> {
        Binding {
            let rgb = displayed.rgb[index].map { Double($0) / 255 }
            return Color(red: rgb[0], green: rgb[1], blue: rgb[2])
        } set: { color in
            #if os(macOS)
            guard let rgb = NSColor(color).usingColorSpace(.sRGB) else { return }
            let components = [rgb.redComponent, rgb.greenComponent, rgb.blueComponent]
            #else
            var red: CGFloat = 0, green: CGFloat = 0, blue: CGFloat = 0, alpha: CGFloat = 0
            guard UIColor(color).getRed(&red, green: &green, blue: &blue, alpha: &alpha) else { return }
            let components = [red, green, blue]
            #endif
            profile.rgb[index] = components.map {
                Int((max(0, min(1, $0)) * 255).rounded())
            }
        }
    }
}
