//! Validate one additive Zigbee binding operation against the current topology.
//! The transport owns the revision, network identity and source endpoint checks.
use super::{Config, MAX_CONFIG_BYTES, Peer, Profile};

const POWER: u8 = 1;
const LEVEL: u8 = 2;
const COLOR: u8 = 4;
const KNOWN: u8 = POWER | LEVEL | COLOR;
const WIRE_BYTES: usize = 40;

fn valid(config: &Config, wire: &[u8; WIRE_BYTES], observed: u8) -> bool {
    // Coordinator, extended PAN, source and destination are MSB first on
    // the wire. Config::parse stores Zigbee addresses in SDK byte order.
    let address = |start: usize| {
        let mut bytes = [0; 8];
        bytes.copy_from_slice(&wire[start..start + 8]);
        bytes.reverse();
        bytes
    };
    let coordinator = address(0);
    let pan = address(8);
    let source = address(16);
    let target = address(25);
    if [coordinator, pan, source, target]
        .iter()
        .any(|a| *a == [0; 8] || *a == [255; 8])
        || source == coordinator
        || target == coordinator
        || source == target
        || !(1..=240).contains(&wire[24])
        || config.lamps.iter().any(|l| l.peer == Peer::Zigbee(source))
    {
        return false;
    }

    let group = u16::from_be_bytes([wire[34], wire[35]]);
    let cluster = u16::from_be_bytes([wire[36], wire[37]]);
    let desired = wire[38];
    let allowed = match wire[39] {
        1 => KNOWN, // Switch
        2 => POWER, // Motion sensor sending On With Timed Off
        _ => return false,
    };
    if group > 0xfff7
        || desired & POWER == 0
        || observed & !KNOWN != 0
        || desired & !(observed & allowed) != 0
    {
        return false;
    }

    // Check *all* requested capabilities before even adding a group member.
    // This prevents a partial enrollment of a plug in a dimming group.
    let Some(lamp) = config
        .lamps
        .iter()
        .find(|l| l.enabled && l.peer == Peer::Zigbee(target) && l.endpoint == u16::from(wire[33]))
    else {
        return false;
    };
    let supported = match lamp.profile {
        Profile::Outlet => POWER,
        Profile::Level => POWER | LEVEL,
        Profile::White | Profile::Rgb => KNOWN,
    };
    if desired & !supported != 0 {
        return false;
    }
    match cluster {
        0x0004 => group != 0, // Groups Add
        0x0006 => true,       // On/Off is mandatory
        0x0008 => desired & LEVEL != 0,
        0x0300 => desired & COLOR != 0,
        _ => false,
    }
}

/// # Safety
/// The caller supplies live read-only buffers for `len` topology bytes and
/// 40 request bytes. The observed mask comes from a fresh source descriptor.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_binding_valid(
    json: *const u8,
    len: usize,
    wire: *const u8,
    observed_mask: u8,
) -> bool {
    if json.is_null() || wire.is_null() || !(1..=MAX_CONFIG_BYTES).contains(&len) {
        return false;
    }
    let bytes = unsafe { core::slice::from_raw_parts(json, len) };
    let request = unsafe { &*wire.cast::<[u8; WIRE_BYTES]>() };
    Config::parse(bytes).is_ok_and(|config| valid(&config, request, observed_mask))
}

#[cfg(test)]
mod tests {
    use super::*;
    const CONFIG: &[u8] = br#"{"lamps":[
        {"id":"lamp","peer":{"type":"zigbee","ieee":"1122334455667788"},"endpoint":3,"profile":"rgb"},
        {"id":"plug","peer":{"type":"zigbee","ieee":"1122334455667788"},"endpoint":4,"profile":"outlet"},
        {"id":"plain","peer":{"type":"zigbee","ieee":"1122334455667788"},"endpoint":5,"profile":"level"},
        {"id":"disabled","peer":{"type":"zigbee","ieee":"2122232425262728"},"endpoint":1,"profile":"white","enabled":false},
        {"id":"gateway","peer":{"type":"tradfri","id":43},"endpoint":1,"profile":"white"},
        {"id":"matter","peer":{"type":"matter","node":"123"},"endpoint":1,"profile":"white"}
    ],"wheels":[]}"#;

    fn request(group: u16, cluster: u16, desired: u8, kind: u8) -> [u8; WIRE_BYTES] {
        let mut wire = [0; WIRE_BYTES];
        wire[..8].fill(1);
        wire[8..16].fill(2);
        wire[16..24].fill(3);
        wire[24] = 1;
        wire[25..33].copy_from_slice(&0x1122334455667788_u64.to_be_bytes());
        wire[33] = 3;
        wire[34..36].copy_from_slice(&group.to_be_bytes());
        wire[36..38].copy_from_slice(&cluster.to_be_bytes());
        wire[38] = desired;
        wire[39] = kind;
        wire
    }

    fn check(wire: &[u8; WIRE_BYTES], observed: u8) -> bool {
        unsafe { lh_binding_valid(CONFIG.as_ptr(), CONFIG.len(), wire.as_ptr(), observed) }
    }

    #[test]
    fn accepts_direct_and_group_switches_and_group_motion() {
        for group in [0, 1, 0xfff7] {
            for cluster in [6, 8, 0x0300] {
                assert!(check(&request(group, cluster, KNOWN, 1), KNOWN));
            }
            assert!(check(&request(group, 6, POWER, 2), POWER));
            assert_eq!(check(&request(group, 4, POWER, 2), POWER), group != 0);
        }
    }

    #[test]
    fn rejects_invalid_source_network_or_destination() {
        let base = request(0, 6, POWER, 1);
        for start in [0, 8, 16, 25] {
            for invalid in [0, 255] {
                let mut wire = base;
                wire[start..start + 8].fill(invalid);
                assert!(!check(&wire, POWER));
            }
        }
        for (index, value) in [(24, 0), (24, 241), (33, 0), (33, 1), (33, 241), (39, 3)] {
            let mut wire = base;
            wire[index] = value;
            assert!(!check(&wire, POWER));
        }
        for (from, to) in [(0, 16), (25, 16), (25, 0)] {
            let mut wire = base;
            wire.copy_within(from..from + 8, to);
            assert!(!check(&wire, POWER));
        }
        let mut disabled = base;
        disabled[25..33].copy_from_slice(&0x2122232425262728_u64.to_be_bytes());
        disabled[33] = 1;
        assert!(!check(&disabled, POWER));
        let mut hidden_lamp = base;
        hidden_lamp[16..24].copy_from_slice(&disabled[25..33]);
        assert!(!check(&hidden_lamp, POWER));
    }

    #[test]
    fn rejects_unsupported_modes_and_incompatible_groups_before_first_write() {
        for wire in [
            request(0xfff8, 6, POWER, 1),
            request(0, 5, POWER, 1),
            request(0, 8, POWER, 1),
            request(0, 0x0300, POWER | LEVEL, 1),
            request(0, 6, LEVEL, 1),
            request(0, 6, POWER | LEVEL, 2),
            request(1, 4, POWER | COLOR, 2),
            request(1, 4, POWER | 8, 1),
        ] {
            assert!(!check(&wire, KNOWN));
        }
        assert!(!check(&request(1, 4, KNOWN, 1), POWER | LEVEL));
        assert!(!check(&request(1, 4, POWER, 1), 255));
        for group in [0, 1] {
            let mut wire = request(group, if group == 0 { 6 } else { 4 }, POWER, 1);
            wire[33] = 4;
            assert!(check(&wire, KNOWN));
            wire[38] |= LEVEL;
            assert!(!check(&wire, KNOWN));
            wire[33] = 5;
            assert!(check(&wire, KNOWN));
            wire[38] |= COLOR;
            assert!(!check(&wire, KNOWN));
        }
    }

    #[test]
    fn invalid_config_and_null_buffers_fail_closed() {
        let wire = request(0, 6, POWER, 1);
        unsafe {
            assert!(!lh_binding_valid(
                core::ptr::null(),
                8,
                wire.as_ptr(),
                POWER
            ));
            assert!(!lh_binding_valid(
                CONFIG.as_ptr(),
                CONFIG.len(),
                core::ptr::null(),
                POWER
            ));
            assert!(!lh_binding_valid(
                CONFIG.as_ptr(),
                MAX_CONFIG_BYTES + 1,
                wire.as_ptr(),
                POWER
            ));
            assert!(!lh_binding_valid(CONFIG.as_ptr(), 12, wire.as_ptr(), POWER));
        }
    }
}
