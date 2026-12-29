//! Validate one batched Matter read, using only the currently active channels.
//! The wire adapter filters unsupported channels before constructing this report.
use crate::{ColorProfile, Command};

#[derive(Clone, Copy)]
pub(crate) enum Mode {
    Xy,
    HueSaturation,
    Temperature,
}

#[derive(Clone, Copy, Default)]
pub(crate) struct Report {
    pub on: Option<bool>,
    pub level: Option<u8>,
    pub mode: Option<Mode>,
    pub xy: Option<(u16, u16)>,
    pub hs: Option<(u8, u8)>,
    pub temperature: Option<u16>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Active {
    Xy(u16, u16),
    HueSaturation(u8, u8),
    Temperature(u16),
}

impl Report {
    pub fn validate(self, min: u16, max: u16) -> Option<(bool, u8, Active)> {
        let on = self.on?;
        let level = self.level.filter(|v| *v <= 254)?;
        let active = match self.mode? {
            Mode::Xy => {
                let (x, y) = self.xy.filter(|&(x, y)| x <= 65279 && y <= 65279)?;
                Active::Xy(x, y)
            }
            Mode::HueSaturation => {
                let (h, s) = self.hs.filter(|&(h, s)| h <= 254 && s <= 254)?;
                Active::HueSaturation(h, s)
            }
            Mode::Temperature if min > 0 => {
                Active::Temperature(self.temperature.filter(|v| (min..=max).contains(v))?)
            }
            _ => return None,
        };
        Some((on, level, active))
    }
}

impl Active {
    pub fn profile(self, min: u16, max: u16) -> ColorProfile {
        // Match the Pi. An inactive temperature must never confirm white.
        let mired = match self {
            Self::Temperature(value) => value,
            _ => 0,
        };
        ColorProfile::Sunset {
            white: (min != 0).then_some((mired, min, max)),
            rgb: None,
        }
    }

    pub fn target(rgb: [u8; 3], supports_xy: bool) -> Self {
        if supports_xy {
            let (x, y) = badlicht::rgb_xy(rgb);
            Self::Xy(x, y)
        } else {
            let (h, s) = badlicht::rgb_hs(rgb);
            Self::HueSaturation(h, s)
        }
    }

    pub fn confirms(self, command: Command, on: bool, level: u8, supports_xy: bool) -> bool {
        match command {
            Command::Power(value) => on == value,
            Command::Level(value) => on && level == value,
            Command::Temperature(value) => self == Self::Temperature(value),
            Command::Rgb(rgb) => self == Self::target(rgb, supports_xy),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn report(mode: Mode) -> Report {
        Report {
            on: Some(true),
            level: Some(87),
            mode: Some(mode),
            xy: Some((41943, 21627)),
            hs: Some((0, 254)),
            temperature: Some(320),
        }
    }

    #[test]
    fn brightness_and_color_follow_the_active_mode_across_changes() {
        for (mode, expected, mired) in [
            (Mode::Xy, Active::Xy(41943, 21627), 0),
            (Mode::HueSaturation, Active::HueSaturation(0, 254), 0),
            (Mode::Temperature, Active::Temperature(320), 320),
        ] {
            let (on, level, active) = report(mode).validate(150, 450).unwrap();
            assert_eq!((on, level, active), (true, 87, expected));
            assert_eq!(
                active.profile(150, 450),
                ColorProfile::Sunset {
                    white: Some((mired, 150, 450)),
                    rgb: None,
                }
            );
            assert_eq!(
                active.confirms(Command::Temperature(320), on, level, true),
                mired == 320
            );
            assert!(active.confirms(Command::Level(87), on, level, true));
            assert!(!active.confirms(Command::Level(87), false, level, true));
        }
    }

    #[test]
    fn missing_or_reserved_values_do_not_reuse_inactive_channels() {
        let xy = report(Mode::Xy);
        let hs = report(Mode::HueSaturation);
        let ct = report(Mode::Temperature);
        for invalid in [
            Report { on: None, ..xy },
            Report { level: None, ..xy },
            Report {
                level: Some(255),
                ..xy
            },
            Report { mode: None, ..xy },
            Report { xy: None, ..xy },
            Report {
                xy: Some((65280, 1)),
                ..xy
            },
            Report { hs: None, ..hs },
            Report {
                hs: Some((1, 255)),
                ..hs
            },
            Report {
                temperature: None,
                ..ct
            },
            Report {
                temperature: Some(451),
                ..ct
            },
        ] {
            assert!(invalid.validate(150, 450).is_none());
        }
        assert!(ct.validate(0, 0).is_none());
        let (_, _, active) = xy.validate(0, 0).unwrap();
        assert_eq!(
            active.profile(0, 0),
            ColorProfile::Sunset {
                white: None,
                rgb: None
            }
        );
    }

    #[test]
    fn target_requires_the_selected_mode_and_exact_channels() {
        let red = Command::Rgb([255, 0, 0]);
        let xy = Active::Xy(41943, 21627);
        let hs = Active::HueSaturation(0, 254);
        assert!(xy.confirms(red, true, 87, true));
        assert!(hs.confirms(red, true, 87, false));
        assert!(!hs.confirms(red, true, 87, true));
        assert!(!Active::Xy(41943, 21628).confirms(red, true, 87, true));
        assert!(!Active::Temperature(320).confirms(red, true, 87, true));
    }
}
