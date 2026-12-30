use crate::{
    ColorProfile, Command,
    config::Profile,
    gateway_codec::{Color, Device},
};

pub fn observation(expected: Profile, device: Device) -> Option<(bool, u8, ColorProfile)> {
    match (expected, device) {
        (Profile::Outlet, Device::Plug { on }) => {
            Some((on, if on { 254 } else { 0 }, ColorProfile::BrightnessOnly))
        }
        (
            Profile::Rgb,
            Device::Light {
                on,
                level,
                color: Color::Rgb(rgb),
            },
        ) => Some((
            on,
            level,
            ColorProfile::Sunset {
                white: None,
                rgb: Some(rgb),
            },
        )),
        (
            Profile::White,
            Device::Light {
                on,
                level,
                color: Color::White(mired),
            },
        ) => Some((
            on,
            level,
            ColorProfile::White {
                mired,
                min: 250,
                max: 454,
            },
        )),
        (
            Profile::Level,
            Device::Light {
                on,
                level,
                color: Color::Fixed,
            },
        ) => Some((on, level, ColorProfile::BrightnessOnly)),
        _ => None,
    }
}
pub fn confirmed(device: Device, cmd: Command) -> bool {
    match (device, cmd) {
        (Device::Plug { on } | Device::Light { on, .. }, Command::Power(target)) => on == target,
        (
            Device::Light {
                on: true, level, ..
            },
            Command::Level(target),
        ) => level == target,
        (
            Device::Light {
                on: true,
                color: Color::White(mired),
                ..
            },
            Command::Temperature(target),
        ) => mired == target.clamp(250, 454),
        (
            Device::Light {
                on: true,
                color: Color::Rgb(rgb),
                ..
            },
            Command::Rgb(target),
        ) => rgb.iter().zip(target).all(|(a, b)| a.abs_diff(b) <= 2),
        _ => false,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn verify_profile_and_physical_state() {
        let light = Device::Light {
            on: true,
            level: 42,
            color: Color::Rgb([255, 90, 30]),
        };
        assert_eq!(
            observation(Profile::Rgb, light),
            Some((
                true,
                42,
                ColorProfile::Sunset {
                    white: None,
                    rgb: Some([255, 90, 30])
                }
            ))
        );
        assert!(observation(Profile::Outlet, light).is_none());
        assert!(confirmed(light, Command::Level(42)));
        assert!(!confirmed(light, Command::Level(41)));
        assert!(confirmed(light, Command::Rgb([255, 91, 30])));
        assert!(!confirmed(Device::Plug { on: true }, Command::Level(254)));
        assert!(confirmed(Device::Plug { on: true }, Command::Power(true)));
    }
}
