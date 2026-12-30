//! HomeKit is a client of the managed watches. Never start, stop, rebind or
//! refresh a watch from a HomeKit callback. The controller owns its lifetime.
use crate::{
    MAX_LAMPS,
    config::{Config, Profile},
};
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU32, Ordering};

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Device {
    aid: u16,
    slot: u8,
    endpoint: u8,
    profile: u8,
    ieee: [u8; 8],
    name: [u8; 41],
}
const _: () = assert!(size_of::<Device>() == 54);

fn project(raw: &[u8], expected: u64, revision: u64, capacity: usize) -> Option<Vec<Device>> {
    if expected == 0 || expected != revision {
        return None;
    }
    let config = Config::parse(raw).ok()?;
    let mut devices = Vec::new();
    for item in config
        .bridge_endpoints()
        .ok()?
        .into_iter()
        .filter(|e| e.enabled && config.lamps[usize::from(e.slot)].apple_home)
    {
        // AID 1 belongs to the bridge. The shared projection reserves it.
        if item.matter_endpoint < 2 || devices.len() >= capacity {
            return None;
        }
        let mut name = [0; 41];
        name[..item.role.len()].copy_from_slice(item.role.as_bytes());
        devices.push(Device {
            aid: item.matter_endpoint,
            slot: item.slot,
            endpoint: item.zigbee_endpoint,
            profile: item.profile.wire(),
            ieee: item.ieee,
            name,
        });
    }
    Some(devices)
}

// Lower-priority HAP writers yield while a wheel turn is queued and for
// one short quiet period afterwards. The wheel never waits on these flags.
// The SDK still arbitrates already dispatched operations under its lock.
static LAST_WHEEL: [AtomicU32; MAX_LAMPS] = [const { AtomicU32::new(0) }; MAX_LAMPS];

pub(crate) fn prioritize_wheel(mut mask: u16, now_ms: u64) {
    while mask != 0 {
        let slot = mask.trailing_zeros() as usize;
        LAST_WHEEL[slot].store(now_ms as u32, Ordering::Relaxed);
        mask &= mask - 1;
    }
}

fn wheel_busy(slot: u8, now_ms: u64) -> bool {
    LAST_WHEEL
        .get(usize::from(slot))
        .is_none_or(|last| (now_ms as u32).wrapping_sub(last.load(Ordering::Relaxed)) < 250)
}

fn reading(profile: u8, on: u16, level: u16) -> Option<(u8, u8)> {
    if on > 1 {
        return None;
    }
    if profile == Profile::Outlet.wire() {
        return Some((on as u8, 0));
    }
    // Some devices report zero after fading off.
    if on == 0 && level == 0 {
        return Some((0, 0));
    }
    if !(1..=254).contains(&level) {
        return None;
    }
    // Preserve the last brightness while off. A nonzero level must never
    // round down to the HomeKit "off" value.
    Some((on as u8, ((level * 100 + 127) / 254).max(1) as u8))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Action {
    Power(bool),
    Level(u8),
}

fn action(profile: u8, on: i16, percent: i16) -> Option<Action> {
    if !(-1..=1).contains(&on)
        || !(-1..=100).contains(&percent)
        || (profile == Profile::Outlet.wire() && percent != -1)
    {
        return None;
    }
    // One HomeKit transaction may set both fields. Emit at most one frame.
    match (on, percent) {
        (0, _) | (_, 0) => Some(Action::Power(false)),
        (1, -1) => Some(Action::Power(true)),
        (_, 1..=100) => Some(Action::Level(((percent * 254 + 50) / 100) as u8)),
        _ => None,
    }
}

#[cfg(feature = "homekit")]
mod board {
    use super::*;
    use crate::{bridge_zigbee::*, config::MAX_CONFIG_BYTES};
    use alloc::vec;

    /// Caller supplies capacity writable device records. All or nothing.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn lh_hap_devices(
        expected: u64,
        out: *mut Device,
        capacity: usize,
    ) -> i32 {
        if out.is_null() || expected == 0 {
            return -1;
        }
        let mut raw = vec![0; MAX_CONFIG_BYTES];
        let mut revision = 0;
        let size = unsafe { lh_config_load(raw.as_mut_ptr(), raw.len(), &mut revision) };
        let Some(devices) = raw
            .get(..size as usize)
            .and_then(|bytes| project(bytes, expected, revision, capacity))
        else {
            return -1;
        };
        unsafe { core::ptr::copy_nonoverlapping(devices.as_ptr(), out, devices.len()) };
        devices.len() as i32
    }

    /// The caller owns an immutable projected device and two writable bytes.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn lh_hap_observe(
        device: *const Device,
        on: *mut u8,
        percent: *mut u8,
    ) -> u8 {
        let Some(d) = (unsafe { device.as_ref() }) else {
            return 0;
        };
        if on.is_null() || percent.is_null() || d.slot as usize >= MAX_LAMPS {
            return 0;
        }
        let mut data = [0u16; 8];
        let status = unsafe {
            lh_zigbee_bridge_observe(
                d.slot.into(),
                d.ieee.as_ptr(),
                d.endpoint,
                false,
                data.as_mut_ptr(),
            )
        };
        if status != 1 {
            return status;
        }
        let Some((power, level)) = reading(d.profile, data[0], data[1]) else {
            return 0;
        };
        unsafe {
            *on = power;
            *percent = level;
        }
        1
    }

    /// Caller must still own the matching automatic route. Only the exact
    /// configured IEEE, endpoint and slot can accept a command. Successful
    /// enqueue is not confirmation. Subsequent observations supply feedback.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn lh_hap_write(device: *const Device, on: i16, percent: i16) -> u8 {
        let Some(d) = (unsafe { device.as_ref() }) else {
            return 0;
        };
        let Some(cmd) = action(d.profile, on, percent) else {
            return 0;
        };
        let now = embassy_time::Instant::now().as_millis();
        if wheel_busy(d.slot, now) {
            return 2;
        }
        let mut ticket = 0;
        let mut requested = 0;
        unsafe {
            match cmd {
                Action::Power(power) => lh_zigbee_bridge_power_begin(
                    d.slot.into(),
                    d.ieee.as_ptr(),
                    d.endpoint,
                    power.into(),
                    &mut ticket,
                    &mut requested,
                ),
                Action::Level(level) => lh_zigbee_bridge_level_begin(
                    d.slot.into(),
                    d.ieee.as_ptr(),
                    d.endpoint,
                    level,
                    2,
                    1,
                    &mut ticket,
                ),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exposes_only_enabled_direct_devices_at_the_requested_revision() {
        let raw = br#"{"lamps":[
          {"id":"remote","peer":{"type":"matter","node":"52"},"endpoint":1,"profile":"white"},
          {"id":"lamp","peer":{"type":"zigbee","ieee":"1122334455667788"},"endpoint":2,"profile":"rgb","bridgeEndpoint":40,"appleHome":true},
          {"id":"hidden","peer":{"type":"zigbee","ieee":"1122334455667789"},"endpoint":1,"profile":"white","enabled":false,"appleHome":true},
          {"id":"plug","peer":{"type":"zigbee","ieee":"1122334455667790"},"endpoint":1,"profile":"outlet","bridgeEndpoint":2,"appleHome":true},
          {"id":"legacy","peer":{"type":"zigbee","ieee":"1122334455667791"},"endpoint":1,"profile":"white"},
          {"id":"private","peer":{"type":"zigbee","ieee":"1122334455667792"},"endpoint":1,"profile":"white","appleHome":false},
          {"id":"gateway","peer":{"type":"tradfri","id":45},"endpoint":1,"profile":"outlet"}
        ],"wheels":[]}"#;
        assert!(project(raw, 0, 0, 16).is_none());
        assert!(project(raw, 1, 2, 16).is_none());
        assert!(project(raw, 2, 2, 1).is_none());
        let devices = project(raw, 2, 2, 2).unwrap();
        assert_eq!(devices.len(), 2);
        let mut reserved: serde_json::Value = serde_json::from_slice(raw).unwrap();
        reserved["lamps"][1]["bridgeEndpoint"] = serde_json::json!(1);
        assert!(project(&serde_json::to_vec(&reserved).unwrap(), 2, 2, 2).is_none());
        let plug = devices[0];
        let lamp = devices[1];
        assert_eq!((plug.aid, plug.slot, plug.profile), (2, 3, 3));
        assert_eq!(
            (lamp.aid, lamp.slot, lamp.endpoint, lamp.profile),
            (40, 1, 2, 4)
        );
        assert_eq!(lamp.ieee, 0x1122334455667788u64.to_le_bytes());
        assert_eq!(&lamp.name[..5], b"lamp\0");
    }

    #[test]
    fn coalesces_power_and_level_and_round_trips_all_percentages() {
        for p in [1, 2, 4] {
            for percent in 1..=100 {
                let Some(Action::Level(level)) = action(p, 1, percent) else {
                    panic!()
                };
                assert_eq!(action(p, -1, percent), Some(Action::Level(level)));
                assert_eq!(reading(p, 1, level as u16), Some((1, percent as u8)));
                assert_eq!(action(p, 0, percent), Some(Action::Power(false)));
            }
            assert_eq!(action(p, 1, 0), Some(Action::Power(false)));
            assert_eq!(reading(p, 0, 0), Some((0, 0)));
            assert_eq!(reading(p, 0, 1), Some((0, 1)));
            assert_eq!(reading(p, 1, 255), None);
            assert_eq!(action(p, -1, -1), None);
            assert_eq!(action(p, 2, 20), None);
            assert_eq!(action(p, -1, 101), None);
        }
        assert_eq!(reading(3, 1, 0), Some((1, 0)));
        assert_eq!(action(3, 1, -1), Some(Action::Power(true)));
        assert_eq!(action(3, 0, -1), Some(Action::Power(false)));
        assert_eq!(action(3, 1, 100), None);
    }

    #[test]
    fn wheel_priority_is_per_target_and_wrap_safe() {
        let start = u32::MAX as u64 - 100;
        prioritize_wheel(0x8001, start);
        assert!(wheel_busy(0, start + 249));
        assert!(wheel_busy(15, start + 249));
        assert!(!wheel_busy(1, start + 1));
        assert!(!wheel_busy(0, start + 250));
    }
}
