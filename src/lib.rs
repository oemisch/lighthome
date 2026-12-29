//! Single-lamp logic. Only a fresh, complete lamp observation enables commands.
#![cfg_attr(all(feature = "embedded", not(test)), no_std)]

extern crate alloc;
use alloc::collections::{BTreeMap, VecDeque};

// ESP-IDF provides these standard C math functions. Keep the desktop path
// unchanged and share the actual color and wheel rules with the MCU.
#[cfg(all(feature = "embedded", not(test)))]
mod embedded_math {
    unsafe extern "C" {
        fn pow(x: f64, y: f64) -> f64;
        fn round(x: f64) -> f64;
    }

    pub trait FloatMath {
        fn powf(self, exponent: f64) -> f64;
        fn round(self) -> f64;
    }

    impl FloatMath for f64 {
        fn powf(self, exponent: f64) -> f64 {
            unsafe { pow(self, exponent) }
        }
        fn round(self) -> f64 {
            unsafe { round(self) }
        }
    }
}

#[cfg(all(feature = "embedded", not(test)))]
use embedded_math::FloatMath as _;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Command {
    Power(bool),
    /// Matter MoveToLevelWithOnOff.
    Level(u8),
    /// Matter MoveToColorTemperature in mireds.
    Temperature(u16),
    /// sRGB color, converted to the lamp's native color representation by the transport.
    Rgb([u8; 3]),
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ColorProfile {
    #[default]
    BrightnessOnly,
    White { mired: u16, min: u16, max: u16 },
    Sunset { white: Option<(u16, u16, u16)>, rgb: Option<[u8; 3]> },
}

/// Convert sRGB to Matter's CIE xy coordinates on both controllers.
pub fn rgb_xy(rgb: [u8; 3]) -> (u16, u16) {
    let [r, g, b] = rgb.map(|value| {
        let c = f64::from(value) / 255.0;
        if c <= 0.04045 {
            c / 12.92
        } else {
            ((c + 0.055) / 1.055).powf(2.4)
        }
    });
    let x = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    let y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    let z = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    let total = x + y + z;
    if total == 0.0 {
        return (0, 0);
    }
    ((65536.0 * x / total).round() as u16, (65536.0 * y / total).round() as u16)
}

/// Convert sRGB to the Matter hue and saturation scales.
pub fn rgb_hs(rgb: [u8; 3]) -> (u8, u8) {
    let [r, g, b] = rgb.map(f64::from);
    let high = r.max(g).max(b);
    let span = high - r.min(g).min(b);
    if span == 0.0 {
        (0, 0)
    } else {
        let segment = if high == r {
            (g - b) / span
        } else if high == g {
            2.0 + (b - r) / span
        } else {
            4.0 + (r - g) / span
        };
        (
            ((if segment < 0.0 { segment + 6.0 } else { segment }) * 254.0 / 6.0).round() as u8,
            (span * 254.0 / high).round() as u8,
        )
    }
}

pub fn kelvin(level: u8) -> u16 {
    let fraction = f64::from(level.clamp(2, 254) - 2) / 252.0;
    (2202.0 + 798.0 * fraction.powf(1.2)).round() as u16
}

fn mireds(level: u8) -> u16 {
    (1_000_000.0 / f64::from(kelvin(level))).round() as u16
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ColorCurve {
    warm_kelvin: u16,
    bright_kelvin: u16,
    gamma: f64,
    rgb_split: f64,
    anchors: [[u8; 3]; 3],
}

impl Default for ColorCurve {
    fn default() -> Self {
        Self {
            warm_kelvin: 0,
            bright_kelvin: 3000,
            gamma: 1.2,
            rgb_split: 0.4,
            anchors: [[255, 104, 18], [255, 152, 57], [255, 180, 119]],
        }
    }
}

impl ColorCurve {
    /// A zero warm endpoint selects the warmest temperature supported by each lamp.
    pub fn new(
        warm_kelvin: u16,
        bright_kelvin: u16,
        gamma: f64,
        rgb_split: f64,
        anchors: [[u8; 3]; 3],
    ) -> Option<Self> {
        if (warm_kelvin != 0 && !(1000..=6500).contains(&warm_kelvin))
            || !(1000..=6500).contains(&bright_kelvin)
            || warm_kelvin > bright_kelvin
            || !(0.1..=5.0).contains(&gamma)
            || !(0.05..=0.95).contains(&rgb_split)
            || anchors.contains(&[0, 0, 0])
        {
            return None;
        }
        Some(Self { warm_kelvin, bright_kelvin, gamma, rgb_split, anchors })
    }

    fn white_mireds(self, fraction: f64, min: u16, max: u16) -> u16 {
        let factor = fraction.powf(self.gamma);
        if min != 0 && min <= max && max <= 65_279 {
            let physical_warm = 1_000_000.0 / f64::from(max);
            let physical_bright = 1_000_000.0 / f64::from(min);
            let warm = if self.warm_kelvin == 0 { physical_warm } else {
                f64::from(self.warm_kelvin).clamp(physical_warm, physical_bright)
            };
            let bright = f64::from(self.bright_kelvin).clamp(warm, physical_bright);
            let kelvin = warm + (bright - warm) * factor;
            return ((1_000_000.0 / kelvin).round() as u16).clamp(min, max);
        }

        if self.warm_kelvin == 0 && self.bright_kelvin == 3000 && self.gamma == 1.2 {
            // The original fallback rounds the effective brightness to a level and Kelvin to
            // an integer before converting to mireds. Keep both roundings for existing lamps.
            let level = (2.0 + 252.0 * fraction).round() as u8;
            return mireds(level);
        }
        let warm = if self.warm_kelvin == 0 { 2202.0 } else { f64::from(self.warm_kelvin) };
        let bright = f64::from(self.bright_kelvin).max(warm);
        let kelvin = (warm + (bright - warm) * factor).round();
        (1_000_000.0 / kelvin).round() as u16
    }

    fn sunset(self, fraction: f64) -> [u8; 3] {
        let [low, middle, high] = self.anchors;
        let (a, b, t) = if fraction <= self.rgb_split {
            (low, middle, fraction / self.rgb_split)
        } else {
            (middle, high, self.upper_fraction(fraction))
        };
        core::array::from_fn(|i| {
            let start = f64::from(a[i]);
            (start + (f64::from(b[i]) - start) * t).round() as u8
        })
    }

    fn upper_fraction(self, fraction: f64) -> f64 {
        (fraction - self.rgb_split) / (1.0 - self.rgb_split)
    }
}

/// Decode deduplicated Switch reports into relative input steps without
/// reading or changing any lamp. Reset when a subscription is replaced.
#[derive(Default)]
pub struct WheelProgress {
    bursts: BTreeMap<(u16, u16), (u8, u64)>,
}

impl WheelProgress {
    pub fn steps(&mut self, source: u16, ep: u16, kind: u8, now_ms: u64, count: u8) -> u8 {
        if !(1..=9).contains(&ep) || !matches!(kind, 1 | 5 | 6) || (kind != 1 && count == 0) {
            return 0;
        }
        if ep % 3 == 0 {
            return u8::from(kind == 6 && count == 1);
        }
        let key = (source, ep);
        let mut prior = self.bursts.get(&key).copied()
            .filter(|&(_, stamp)| now_ms.saturating_sub(stamp) <= 1350)
            .map_or(0, |(total, _)| total);
        // InitialPress starts immediately. Further initial presses may precede
        // cumulative reports and must not add another step by themselves.
        let total = if kind == 1 { prior.max(1) } else { count };
        if kind == 5 && total < prior {
            prior = 0;
        }
        if kind == 6 {
            self.bursts.remove(&key);
        } else {
            self.bursts.insert(key, (total, now_ms));
        }
        total.saturating_sub(prior).min(20)
    }
}

#[derive(Default)]
pub struct Controller {
    curve: ColorCurve,
    observed: Option<(bool, u8)>,
    desired_on: bool,
    // Keep fractions between notches. 20 notches span the full range.
    level_twentieths: i32,
    progress: WheelProgress,
    seen: VecDeque<(u16, u16, u64)>,
}

impl Controller {
    pub fn set_color_curve(&mut self, curve: ColorCurve) {
        self.curve = curve;
    }

    pub fn disconnect(&mut self) {
        self.observed = None;
        self.reset_wheel();
    }

    pub fn reset_wheel(&mut self) {
        self.progress.bursts.clear();
    }

    pub fn reset_wheel_source(&mut self, source: u16) {
        self.progress.bursts.retain(|(wheel, _), _| *wheel != source);
    }

    /// An explicitly rebound input is a new identity, after transport priming
    /// has been discarded. Do not retain event numbers from the old binding.
    pub fn rebind_wheel_source(&mut self, source: u16) {
        self.reset_wheel_source(source);
        self.seen.retain(|(wheel, _, _)| *wheel != source);
    }

    pub fn request_power(&mut self, on: bool) -> Option<Command> {
        let (_, actual) = self.observed?;
        self.desired_on = on;
        if on && self.level_twentieths == 0 {
            self.level_twentieths = i32::from(actual) * 20;
        }
        Some(Command::Power(on))
    }

    pub fn observe(&mut self, on: bool, level: u8, mired: u16) -> Option<Command> {
        self.observe_with_profile(on, level, ColorProfile::White { mired, min: 0, max: 0 })
    }

    /// The first reading establishes a baseline without changing the lamp.
    /// A color-only report must never overwrite a manual adjustment.
    pub fn observe_with_profile(&mut self, on: bool, level: u8, profile: ColorProfile) -> Option<Command> {
        if level == 255 {
            self.disconnect();
            return None;
        }
        let previous = self.observed.replace((on, level));
        if previous == Some((on, level)) {
            return None;
        }
        if !on || !self.desired_on || self.rounded_level() != level {
            self.level_twentieths = if on { i32::from(level) * 20 } else { 0 };
        }
        self.desired_on = on;
        if previous.is_none() || !on || level == 0 {
            return None;
        }
        let fraction = f64::from(level.clamp(2, 254) - 2) / 252.0;
        match profile {
            ColorProfile::BrightnessOnly => None,
            ColorProfile::White { mired, min, max } => {
                let target = self.curve.white_mireds(fraction, min, max);
                (target != mired).then_some(Command::Temperature(target))
            }
            ColorProfile::Sunset { white: Some((mired, min, max)), rgb } if fraction >= self.curve.rgb_split => {
                let target = self.curve.white_mireds(self.curve.upper_fraction(fraction), min, max);
                (target != mired || rgb.is_some()).then_some(Command::Temperature(target))
            }
            ColorProfile::Sunset { rgb, .. } => {
                let target = self.curve.sunset(fraction);
                (rgb != Some(target)).then_some(Command::Rgb(target))
            }
        }
    }

    fn rounded_level(&self) -> u8 {
        // This value is always nonnegative; integer rounding preserves ties-to-even.
        let whole = self.level_twentieths / 20;
        let remainder = self.level_twentieths % 20;
        (whole + i32::from(remainder > 10 || (remainder == 10 && whole % 2 != 0))) as u8
    }

    /// Feed live Matter Switch reports in order. Time is monotonic milliseconds.
    /// count is currentNumberOfPressesCounted (5) or totalNumberOfPressesCounted (6).
    pub fn event(
        &mut self,
        ep: u16,
        kind: u8,
        number: u64,
        now_ms: u64,
        count: u8,
    ) -> Option<Command> {
        self.event_from(0, ep, kind, number, now_ms, count)
    }

    pub fn event_from(
        &mut self,
        source: u16,
        ep: u16,
        kind: u8,
        number: u64,
        now_ms: u64,
        count: u8,
    ) -> Option<Command> {
        if !(1..=9).contains(&ep)
            || !matches!(kind, 1 | 5 | 6)
            || (kind != 1 && count == 0)
            || self.seen.contains(&(source, ep, number))
        {
            return None;
        }
        if self.seen.len() == 128 {
            self.seen.pop_front();
        }
        self.seen.push_back((source, ep, number));
        self.observed?;
        let ticks = self.progress.steps(source, ep, kind, now_ms, count);
        if ticks == 0 {
            return None;
        }
        if ep % 3 == 0 {
            return self.request_power(!self.desired_on);
        }

        let up = ep % 3 == 1;
        if !up && !self.desired_on {
            return None;
        }
        let old = if self.desired_on { self.level_twentieths } else { 0 };
        let delta = i32::from(ticks) * 255;
        let next = if up { old + delta } else { old - delta };
        let before = self.rounded_level();
        self.level_twentieths = next.clamp(2 * 20, 254 * 20);
        let after = self.rounded_level();
        if self.desired_on && before == after {
            return None;
        }
        self.desired_on = true;
        Some(Command::Level(after))
    }
}

#[cfg(test)]
mod tests {
    use super::{Command::*, *};

    #[test]
    fn passive_and_active_wheels_share_cumulative_step_decoding() {
        let mut progress = WheelProgress::default();
        for ep in 1..=9 {
            let switch = ep % 3 == 0;
            assert_eq!(progress.steps(0, ep, 1, 100, 0), u8::from(!switch));
            assert_eq!(progress.steps(0, ep, 1, 101, 0), 0);
            assert_eq!(progress.steps(0, ep, 5, 102, 3), if switch { 0 } else { 2 });
            assert_eq!(progress.steps(0, ep, 6, 103, 3), 0);
            assert_eq!(progress.steps(0, ep, 6, 104, 1), 1);
        }
        assert_eq!(progress.steps(0, 1, 1, 110, 0), 1);
        assert_eq!(progress.steps(1, 1, 1, 111, 0), 1);
        assert_eq!(progress.steps(0, 1, 1, 1461, 0), 1);
        assert_eq!(progress.steps(0, 1, 5, 1462, 255), 20);
        for (ep, kind, count) in [(0, 1, 0), (10, 1, 0), (1, 5, 0), (2, 4, 1)] {
            assert_eq!(progress.steps(0, ep, kind, 1500, count), 0);
        }
    }

    #[test]
    fn default_curve_preserves_every_previous_level() {
        let curve = ColorCurve::default();
        for level in 2u8..=254 {
            let fraction = f64::from(level - 2) / 252.0;
            assert_eq!(curve.white_mireds(fraction, 0, 0), mireds(level));
            let (warm, bright) = (1_000_000.0 / 490.0, 3_000.0);
            let kelvin = warm + (bright - warm) * fraction.powf(1.2);
            assert_eq!(curve.white_mireds(fraction, 220, 490), (1_000_000.0 / kelvin).round() as u16);

            let (a, b, t) = if fraction <= 0.4 {
                ([255., 104., 18.], [255., 152., 57.], fraction / 0.4)
            } else {
                let t = (fraction - 0.4) / 0.6;
                assert_eq!(
                    curve.white_mireds(curve.upper_fraction(fraction), 0, 0),
                    mireds((2.0 + 252.0 * t).round() as u8),
                );
                ([255., 152., 57.], [255., 180., 119.], t)
            };
            let old_rgb = core::array::from_fn(|i| (a[i] + (b[i] - a[i]) * t).round() as u8);
            assert_eq!(curve.sunset(fraction), old_rgb);
        }
    }

    #[test]
    fn customized_curve_obeys_physical_limits_and_uses_its_rgb_split() {
        let anchors = [[10, 20, 30], [20, 30, 40], [40, 50, 60]];
        let curve = ColorCurve::new(2600, 4200, 2.0, 0.5, anchors).unwrap();
        assert_eq!(curve.white_mireds(0.0, 250, 450), 385);
        assert_eq!(curve.white_mireds(0.5, 250, 450), 339);
        assert_eq!(curve.white_mireds(1.0, 250, 450), 250);
        assert_eq!(curve.white_mireds(1.0, 0, 0), 238);
        assert_eq!(curve.sunset(0.0), anchors[0]);
        assert_eq!(curve.sunset(0.5), anchors[1]);
        assert_eq!(curve.sunset(1.0), anchors[2]);

        let mut controller = Controller::default();
        controller.set_color_curve(curve);
        let lamp = ColorProfile::Sunset { rgb: Some([1, 2, 3]), white: Some((300, 250, 450)) };
        assert_eq!(controller.observe_with_profile(false, 127, lamp), None);
        assert_eq!(controller.observe_with_profile(true, 127, lamp), Some(Rgb(anchors[1])));
        assert_eq!(controller.observe_with_profile(true, 128, lamp), Some(Temperature(385)));
        assert_eq!(controller.observe_with_profile(true, 254, lamp), Some(Temperature(250)));

        let auto = ColorCurve::new(0, 4100, 0.7, 0.5, anchors).unwrap();
        assert_eq!(auto.white_mireds(0.0, 250, 490), 490);
        assert_eq!(auto.white_mireds(0.0, 0, 0), 454);
        assert_eq!(auto.white_mireds(1.0, 350, 400), 350);
    }

    #[test]
    fn color_profiles_respect_lamp_capability_and_brightness() {
        let mut white = Controller::default();
        let profile = ColorProfile::White { mired: 370, min: 220, max: 490 };
        assert_eq!(white.observe_with_profile(false, 254, profile), None);
        assert_eq!(white.observe_with_profile(true, 2, profile), Some(Temperature(490)));
        assert_eq!(white.observe_with_profile(true, 254, profile), Some(Temperature(333)));

        let mut rgb = Controller::default();
        let profile = ColorProfile::Sunset { rgb: None, white: None };
        assert_eq!(rgb.observe_with_profile(false, 2, profile), None);
        assert_eq!(rgb.observe_with_profile(true, 3, profile), Some(Rgb([255, 104, 18])));
        assert_eq!(rgb.observe_with_profile(true, 254, profile), Some(Rgb([255, 180, 119])));
        assert_eq!(rgb.observe_with_profile(true, 254, profile), None);
    }

    #[test]
    fn two_wheels_can_use_identical_event_numbers_independently() {
        let mut controller = Controller::default();
        controller.observe(false, 99, 333);
        assert_eq!(controller.event_from(0, 1, 1, 1, 10, 0), Some(Level(13)));
        assert_eq!(controller.event_from(1, 1, 1, 1, 11, 0), Some(Level(26)));
        assert_eq!(controller.event_from(0, 1, 5, 2, 12, 2), Some(Level(38)));
        assert_eq!(controller.event_from(1, 1, 5, 2, 13, 2), Some(Level(51)));
    }

    #[test]
    fn immediate_then_incremental() {
        let mut c = Controller::default();
        assert_eq!(c.observe(false, 99, 333), None);
        assert_eq!(c.event(1, 1, 1, 10, 0), Some(Level(13)));
        assert_eq!(c.event(1, 1, 1, 11, 0), None);
        assert_eq!(c.event(1, 1, 2, 70, 0), None);
        assert_eq!(c.event(1, 5, 3, 135, 2), Some(Level(26)));
        assert_eq!(c.event(1, 5, 4, 200, 4), Some(Level(51)));
        assert_eq!(c.event(1, 6, 5, 300, 4), None);
        assert_eq!(c.event(1, 6, 5, 301, 4), None);
        assert_eq!(c.event(1, 1, 6, 400, 0), Some(Level(64)));
    }

    #[test]
    fn all_three_positions_share_one_lamp() {
        for ep in [1, 4, 7] {
            let mut c = Controller::default();
            c.observe(false, 99, 333);
            assert_eq!(c.event(ep + 1, 6, 1, 0, 1), None);
            assert_eq!(c.event(ep, 6, 2, 1, 20), Some(Level(254)));
            assert_eq!(c.event(ep, 6, 3, 2, 1), None);
            assert_eq!(c.event(ep + 1, 6, 4, 3, 20), Some(Level(2)));
            assert_eq!(c.event(ep + 2, 1, 5, 4, 0), None);
            assert_eq!(c.event(ep + 2, 6, 6, 5, 2), None);
            assert_eq!(c.event(ep + 2, 6, 7, 6, 1), Some(Power(false)));
            assert_eq!(c.event(ep + 2, 6, 7, 7, 1), None);
            assert_eq!(c.event(ep + 2, 6, 8, 8, 1), Some(Power(true)));
        }
    }

    #[test]
    fn independent_counters_and_missing_completion() {
        let mut c = Controller::default();
        c.observe(true, 100, 333);
        assert_eq!(c.event(1, 5, 1, 0, 4), Some(Level(151)));
        assert_eq!(c.event(2, 1, 2, 10, 0), Some(Level(138)));
        assert_eq!(c.event(1, 5, 3, 20, 2), Some(Level(164)));
        assert_eq!(c.event(1, 1, 4, 1371, 0), Some(Level(176)));
    }

    #[test]
    fn external_brightness_and_manual_white() {
        let mut c = Controller::default();
        assert_eq!(c.observe(true, 80, 333), None);
        assert_eq!(c.observe(true, 2, 333), Some(Temperature(454)));
        assert_eq!(c.observe(true, 2, 400), None);
        assert_eq!(c.observe(true, 254, 400), Some(Temperature(333)));
        assert_eq!(c.observe(false, 254, 400), None);
        assert_eq!(c.observe(true, 254, 333), None);
        assert_eq!(c.event(2, 1, 8, 0, 0), Some(Level(241)));
    }

    #[test]
    fn curve_matches_white_spectrum() {
        assert_eq!(kelvin(2), 2202);
        assert_eq!(kelvin(128), 2549);
        assert_eq!(kelvin(254), 3000);
        for level in 1..=254 {
            assert!(kelvin(level - 1) <= kelvin(level));
        }
    }

    #[test]
    fn reconnect_needs_a_fresh_baseline() {
        let mut c = Controller::default();
        c.observe(true, 100, 333);
        assert_eq!(c.event(1, 1, 1, 1, 0), Some(Level(113)));
        c.disconnect();
        assert_eq!(c.event(3, 6, 2, 2, 1), None);
        assert_eq!(c.observe(true, 200, 333), None);
        assert_eq!(c.event(1, 1, 1, 3, 0), None);
        assert_eq!(c.event(1, 1, 3, 4, 0), Some(Level(213)));
    }
}
