//! TRÅDFRI device resource decoding and command payloads shared by both transports.
//! The caller owns the CoAP session and checks the response code.
extern crate alloc;

use alloc::vec::Vec;
use badlicht::Command;
use serde_json::{Value, json};

const MAX_COLOR: f64 = 65_279.0;
const COLD_MIREDS: u16 = 250;
const WARM_MIREDS: u16 = 454;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Device {
    Plug { on: bool },
    Light { on: bool, level: u8, color: Color },
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Color {
    Fixed,
    White(u16),
    Rgb([u8; 3]),
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Error {
    InvalidResponse,
    UnsupportedCommand,
}

/// A matching but offline or unsupported accessory yields no usable reading.
pub fn decode_device(bytes: &[u8], id: u32) -> Result<Option<Device>, Error> {
    if id == 0 {
        return Err(Error::InvalidResponse);
    }
    let value = serde_json::from_slice(bytes).map_err(|_| Error::InvalidResponse)?;
    parse_device(&value, id)
}

/// Use the latest confirmed state to reject unsupported operations.
pub fn encode_command(state: Device, command: Command) -> Result<Vec<u8>, Error> {
    let value = command_payload(state, command).ok_or(Error::UnsupportedCommand)?;
    serde_json::to_vec(&value).map_err(|_| Error::UnsupportedCommand)
}

// All TRÅDFRI channels are nonnegative and at most 65279. Keep half-up
// rounding identical on targets without std's floating point methods.
fn round_channel(value: f64) -> u16 {
    let whole = value as u16;
    whole + u16::from(value - f64::from(whole) >= 0.5)
}

fn parse_device(value: &Value, id: u32) -> Result<Option<Device>, Error> {
    if value["9003"].as_u64() != Some(u64::from(id)) {
        return Err(Error::InvalidResponse);
    }
    if value["9019"].as_u64() == Some(0) || value["9019"].as_bool() == Some(false) {
        return Ok(None);
    }
    let (key, light) = match value["5750"].as_u64() {
        Some(2) => ("3311", true),
        Some(3) => ("3312", false),
        _ => return Ok(None),
    };
    let Some([item]) = value[key].as_array().map(Vec::as_slice) else {
        return Ok(None);
    };
    let on = match item["5850"].as_u64() {
        Some(0) => false,
        Some(1) => true,
        _ => return Err(Error::InvalidResponse),
    };
    if !light {
        return Ok(Some(Device::Plug { on }));
    }
    let level = item["5851"]
        .as_u64()
        .filter(|level| *level <= 254)
        .ok_or(Error::InvalidResponse)? as u8;
    let color = match (
        item["5707"].as_u64(),
        item["5708"].as_u64(),
        item["5711"].as_u64(),
    ) {
        (Some(hue), Some(saturation), _)
            if hue <= MAX_COLOR as u64 && saturation <= MAX_COLOR as u64 =>
        {
            Color::Rgb(decode_color(hue as f64, saturation as f64))
        }
        (_, _, Some(mired))
            if (u64::from(COLD_MIREDS)..=u64::from(WARM_MIREDS)).contains(&mired) =>
        {
            Color::White(mired as u16)
        }
        _ => Color::Fixed,
    };
    Ok(Some(Device::Light { on, level, color }))
}

fn decode_color(hue: f64, saturation: f64) -> [u8; 3] {
    let sector = (hue / MAX_COLOR * 6.0) % 6.0;
    let chroma = saturation / MAX_COLOR;
    let intermediate = chroma * (1.0 - (sector % 2.0 - 1.0).abs());
    let channels = [
        [chroma, intermediate, 0.0],
        [intermediate, chroma, 0.0],
        [0.0, chroma, intermediate],
        [0.0, intermediate, chroma],
        [intermediate, 0.0, chroma],
        [chroma, 0.0, intermediate],
    ];
    channels[sector as usize].map(|channel| round_channel((channel + 1.0 - chroma) * 255.0) as u8)
}

fn encode_color([r, g, b]: [u8; 3]) -> (u16, u16) {
    let [r, g, b] = [r, g, b].map(f64::from);
    let max = r.max(g).max(b);
    let delta = max - r.min(g).min(b);
    if delta == 0.0 {
        return (0, 0);
    }
    let sector = if max == r {
        let ratio = (g - b) / delta;
        if ratio < 0.0 { ratio + 6.0 } else { ratio }
    } else if max == g {
        (b - r) / delta + 2.0
    } else {
        (r - g) / delta + 4.0
    };
    (
        round_channel(MAX_COLOR * sector / 6.0),
        round_channel(MAX_COLOR * delta / max),
    )
}

fn command_payload(state: Device, command: Command) -> Option<Value> {
    match (state, command) {
        (Device::Plug { .. }, Command::Power(on)) => {
            Some(json!({"3312": [{"5850": u8::from(on)}]}))
        }
        (Device::Light { .. }, Command::Power(on)) => {
            Some(json!({"3311": [{"5850": u8::from(on), "5712": 0}]}))
        }
        (Device::Light { .. }, Command::Level(level)) if (1..=254).contains(&level) => {
            Some(json!({"3311": [{"5850": 1, "5851": level, "5712": 0}]}))
        }
        (
            Device::Light {
                color: Color::White(_),
                ..
            },
            Command::Temperature(value),
        ) => Some(json!({"3311": [{"5711": value.clamp(COLD_MIREDS, WARM_MIREDS), "5712": 0}]})),
        (
            Device::Light {
                color: Color::Rgb(_),
                ..
            },
            Command::Rgb(color),
        ) => {
            let (hue, saturation) = encode_color(color);
            Some(json!({"3311": [{"5707": hue, "5708": saturation, "5712": 0}]}))
        }
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encoded_writes_preserve_capabilities_and_transition_time() {
        let state = decode_device(br#"{"9003":18,"5750":2,"3311":[{"5850":0,"5851":0}]}"#, 18)
            .unwrap()
            .unwrap();
        let bytes = encode_command(state, Command::Level(254)).unwrap();
        assert_eq!(
            serde_json::from_slice::<Value>(&bytes).unwrap(),
            json!({"3311":[{"5850":1,"5851":254,"5712":0}]})
        );
        for cmd in [
            Command::Level(0),
            Command::Level(255),
            Command::Temperature(270),
            Command::Rgb([0, 255, 0]),
        ] {
            assert_eq!(encode_command(state, cmd), Err(Error::UnsupportedCommand));
        }
        let outlet = Device::Plug { on: true };
        assert_eq!(
            encode_command(outlet, Command::Power(false)).unwrap(),
            br#"{"3312":[{"5850":0}]}"#
        );
        assert_eq!(
            encode_command(outlet, Command::Level(70)),
            Err(Error::UnsupportedCommand)
        );
    }

    #[test]
    fn reject_invalid_or_mismatched_reports_and_ignore_unsupported_devices() {
        for data in [
            r#"{"9003":18,"5750":2,"3311":[{"5850":1,"5851":255}]}"#,
            r#"{"9003":18,"5750":2,"3311":[{"5850":1}]}"#,
            r#"{"9003":18,"5750":3,"3312":[{"5850":2}]}"#,
            r#"{"9003":19,"5750":3,"3312":[{"5850":1}]}"#,
            "{",
        ] {
            assert_eq!(
                decode_device(data.as_bytes(), 18),
                Err(Error::InvalidResponse)
            );
        }
        assert_eq!(
            decode_device(br#"{"9003":0}"#, 0),
            Err(Error::InvalidResponse)
        );
        for data in [
            r#"{"9003":18,"5750":2,"9019":false}"#,
            r#"{"9003":18,"5750":3,"3312":[{"5850":1},{"5850":0}]}"#,
            r#"{"9003":18,"5750":4}"#,
        ] {
            assert_eq!(decode_device(data.as_bytes(), 18), Ok(None));
        }
    }

    #[test]
    fn hue_sectors_and_wraparound_preserve_full_brightness_rgb() {
        for rgb in [
            [255, 0, 0],
            [255, 0, 127],
            [255, 255, 0],
            [0, 255, 0],
            [0, 255, 255],
            [0, 0, 255],
            [255, 0, 255],
            [255, 255, 255],
        ] {
            let (hue, saturation) = encode_color(rgb);
            assert_eq!(decode_color(f64::from(hue), f64::from(saturation)), rgb);
        }
    }

    #[test]
    fn white_lamp_commands_and_offline_report() {
        let mut fixture = json!({"9003": 123, "5750": 2, "9019": 1,
                                 "3311": [{"5850": 1, "5851": 80, "5711": 350}]});
        let device = parse_device(&fixture, 123).unwrap().unwrap();
        assert_eq!(
            device,
            Device::Light {
                on: true,
                level: 80,
                color: Color::White(350)
            }
        );
        assert_eq!(
            command_payload(device, Command::Temperature(500)),
            Some(json!({"3311": [{"5711": 454, "5712": 0}]}))
        );
        assert_eq!(command_payload(device, Command::Rgb([255, 0, 0])), None);
        fixture["9019"] = json!(0);
        assert_eq!(parse_device(&fixture, 123).unwrap(), None);
        assert_eq!(parse_device(&fixture, 12), Err(Error::InvalidResponse));
    }

    #[test]
    fn plug_and_color_controls() {
        let plug = parse_device(
            &json!({"9003": 123, "5750": 3,
                                       "3312": [{"5850": 0}]}),
            123,
        )
        .unwrap()
        .unwrap();
        assert_eq!(
            command_payload(plug, Command::Power(true)),
            Some(json!({"3312": [{"5850": 1}]}))
        );
        assert_eq!(command_payload(plug, Command::Level(40)), None);
        let fixture = json!({"9003": 123, "5750": 2,
                             "3311": [{"5850": 1, "5851": 80, "5707": 0, "5708": 65279}]});
        assert!(matches!(
            parse_device(&fixture, 123).unwrap(),
            Some(Device::Light {
                color: Color::Rgb([255, 0, 0]),
                ..
            })
        ));
        let (hue, saturation) = encode_color([255, 104, 18]);
        assert_eq!(
            decode_color(f64::from(hue), f64::from(saturation)),
            [255, 104, 18]
        );
    }
}
