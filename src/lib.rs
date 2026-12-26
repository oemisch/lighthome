//! Single-lamp logic. Only a fresh, complete lamp observation enables commands.
use std::collections::{BTreeMap, VecDeque};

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

pub fn kelvin(level: u8) -> u16 {
    let fraction = f64::from(level.clamp(2, 254) - 2) / 252.0;
    (2202.0 + 798.0 * fraction.powf(1.2)).round() as u16
}

fn mireds(level: u8) -> u16 {
    (1_000_000.0 / f64::from(kelvin(level))).round() as u16
}

fn white_mireds(fraction: f64, min: u16, max: u16) -> Option<u16> {
    if min == 0 || min > max || max > 65_279 {
        return None;
    }
    let warm = 1_000_000.0 / f64::from(max);
    let bright = 3_000.0_f64.clamp(warm, 1_000_000.0 / f64::from(min));
    let kelvin = warm + (bright - warm) * fraction.powf(1.2);
    Some(((1_000_000.0 / kelvin).round() as u16).clamp(min, max))
}

fn sunset(fraction: f64) -> [u8; 3] {
    let (a, b, t) = if fraction <= 0.4 {
        ([255., 104., 18.], [255., 152., 57.], fraction / 0.4)
    } else {
        ([255., 152., 57.], [255., 180., 119.], (fraction - 0.4) / 0.6)
    };
    std::array::from_fn(|i| (a[i] + (b[i] - a[i]) * t).round() as u8)
}

#[derive(Default)]
pub struct Controller {
    observed: Option<(bool, u8)>,
    desired_on: bool,
    // Keep fractions between notches. 20 notches span the full range.
    level_twentieths: i32,
    progress: BTreeMap<(u16, u16), (u8, u64)>,
    seen: VecDeque<(u16, u16, u64)>,
}

impl Controller {
    pub fn disconnect(&mut self) {
        self.observed = None;
        self.reset_wheel();
    }

    pub fn reset_wheel(&mut self) {
        self.progress.clear();
    }

    pub fn reset_wheel_source(&mut self, source: u16) {
        self.progress.retain(|(wheel, _), _| *wheel != source);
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
                let target = white_mireds(fraction, min, max).unwrap_or_else(|| mireds(level));
                (target != mired).then_some(Command::Temperature(target))
            }
            ColorProfile::Sunset { white: Some((mired, min, max)), rgb } if fraction >= 0.4 => {
                let t = (fraction - 0.4) / 0.6;
                let target = white_mireds(t, min, max).unwrap_or_else(|| {
                    let level = (2.0 + 252.0 * t).round() as u8;
                    mireds(level)
                });
                (target != mired || rgb.is_some()).then_some(Command::Temperature(target))
            }
            ColorProfile::Sunset { rgb, .. } => {
                let target = sunset(fraction);
                (rgb != Some(target)).then_some(Command::Rgb(target))
            }
        }
    }

    fn rounded_level(&self) -> u8 {
        (self.level_twentieths as f64 / 20.0).round_ties_even() as u8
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
        if ep % 3 == 0 {
            if kind != 6 || count != 1 {
                return None;
            }
            return self.request_power(!self.desired_on);
        }

        let key = (source, ep);
        let mut prior = self.progress.get(&key).copied()
            .filter(|&(_, stamp)| now_ms.saturating_sub(stamp) <= 1350)
            .map_or(0, |(total, _)| total);
        // InitialPress starts immediately. Further initial presses may precede
        // cumulative reports and must not add another step by themselves.
        let total = if kind == 1 { prior.max(1) } else { count };
        if kind == 5 && total < prior {
            prior = 0;
        }
        if kind == 6 {
            self.progress.remove(&key);
        } else {
            self.progress.insert(key, (total, now_ms));
        }
        let ticks = total.saturating_sub(prior).min(20);
        let up = ep % 3 == 1;
        if ticks == 0 || (!up && !self.desired_on) {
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
