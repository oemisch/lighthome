//! Read-only bridge identities derived from the accepted topology.
//!
//! The caller must independently verify a live Zigbee baseline before
//! exposing an enabled endpoint. This module does not operate any radio.
use alloc::{format, string::String, vec::Vec};

use super::{Config, Lamp, Peer, Profile};

const FIRST_BRIDGED_ENDPOINT: u16 = 2; // The root and aggregator use 0 and 1.
const LAST_BRIDGED_ENDPOINT: u16 = u16::MAX - 1;

#[derive(Debug, PartialEq, Eq)]
pub struct BridgeEndpoint<'a> {
    pub role: &'a str,
    /// Index in the current configuration, for managed Zigbee calls only.
    pub slot: u8,
    /// IEEE bytes in the Zigbee SDK's least-significant-first order.
    pub ieee: [u8; 8],
    pub zigbee_endpoint: u8,
    pub matter_endpoint: u16,
    pub unique_id: String,
    pub profile: Profile,
    pub enabled: bool,
}

fn default_endpoint(ieee: [u8; 8], zigbee_endpoint: u8) -> u16 {
    // FNV-1a over the canonical, MSB-first IEEE bytes and one endpoint
    // byte. The constants, byte order and range are part of the identity.
    let hash = ieee.into_iter().rev().chain([zigbee_endpoint]).fold(
        0x811c9dc5u32,
        |hash, byte| (hash ^ u32::from(byte)).wrapping_mul(0x01000193),
    );
    let span = u32::from(LAST_BRIDGED_ENDPOINT - FIRST_BRIDGED_ENDPOINT + 1);
    FIRST_BRIDGED_ENDPOINT + (hash % span) as u16
}

fn endpoint_number(lamp: &Lamp) -> Option<u16> {
    let Peer::Zigbee(ieee) = lamp.peer else { return None };
    Some(lamp.bridge_endpoint.unwrap_or_else(|| default_endpoint(ieee, lamp.endpoint as u8)))
}

pub(super) fn validate_explicit_mappings(lamps: &[Lamp]) -> Result<(), &'static str> {
    for (index, lamp) in lamps.iter().enumerate() {
        let Some(endpoint) = lamp.bridge_endpoint else { continue };
        if !matches!(lamp.peer, Peer::Zigbee(_)) {
            return Err("bridgeEndpoint requires a Zigbee lamp");
        }
        if !(FIRST_BRIDGED_ENDPOINT..=LAST_BRIDGED_ENDPOINT).contains(&endpoint) {
            return Err("invalid bridgeEndpoint");
        }
        if lamps.iter().enumerate().any(|(i, other)| i != index && endpoint_number(other) == Some(endpoint)) {
            return Err("duplicate bridge endpoint");
        }
    }
    Ok(())
}

impl Config {
    /// Project all direct Zigbee roles, including disabled ones so their IDs
    /// remain reserved. Sort by Matter endpoint, not by topology or watch order.
    pub fn bridge_endpoints(&self) -> Result<Vec<BridgeEndpoint<'_>>, &'static str> {
        validate_explicit_mappings(&self.lamps)?;
        let mut endpoints = Vec::new();
        for (slot, lamp) in self.lamps.iter().enumerate() {
            let Peer::Zigbee(ieee) = lamp.peer else { continue };
            let zigbee_endpoint = lamp.endpoint as u8;
            let matter_endpoint = lamp.bridge_endpoint.unwrap_or_else(|| default_endpoint(ieee, zigbee_endpoint));
            endpoints.push(BridgeEndpoint {
                role: &lamp.id,
                slot: slot as u8,
                ieee,
                zigbee_endpoint,
                matter_endpoint,
                unique_id: format!("zb-{:016x}-{:02x}", u64::from_le_bytes(ieee), zigbee_endpoint),
                profile: lamp.profile,
                enabled: lamp.enabled,
            });
        }
        endpoints.sort_unstable_by_key(|endpoint| endpoint.matter_endpoint);
        if endpoints.windows(2).any(|pair| pair[0].matter_endpoint == pair[1].matter_endpoint) {
            return Err("bridge endpoint collision; set bridgeEndpoint explicitly");
        }
        Ok(endpoints)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{Value, json};

    fn zigbee(role: &str, ieee: &str, endpoint: u8) -> Value {
        json!({"id":role,"peer":{"type":"zigbee","ieee":ieee},"endpoint":endpoint,"profile":"white"})
    }

    fn matter() -> Value {
        json!({"id":"matter","peer":{"type":"matter","node":"52"},"endpoint":1,"profile":"white"})
    }

    fn parse(lamps: &[Value]) -> Result<Config, &'static str> {
        Config::parse(&serde_json::to_vec(&json!({"lamps":lamps,"wheels":[]})).unwrap())
    }

    #[test]
    fn preserves_physical_identities_and_disabled_roles_under_reordering() {
        let first = zigbee("first", "1020304050607080", 1);
        let mut second = zigbee("second", "1020304050607080", 2);
        second["bridgeEndpoint"] = json!(42);
        second["enabled"] = json!(false);
        let a = parse(&[first.clone(), matter(), second.clone()]).unwrap();
        let b = parse(&[second, first, matter()]).unwrap();
        let left = a.bridge_endpoints().unwrap();
        let right = b.bridge_endpoints().unwrap();
        assert_eq!(left.len(), 2);
        assert_eq!(left[0].role, "second");
        assert_eq!(left[0].matter_endpoint, 42);
        assert!(!left[0].enabled);
        assert_eq!(left[0].unique_id, "zb-1020304050607080-02");
        assert_eq!(left[1].ieee, [0x80, 0x70, 0x60, 0x50, 0x40, 0x30, 0x20, 0x10]);
        assert_eq!(left[1].unique_id, "zb-1020304050607080-01");
        for (x, y) in left.iter().zip(right.iter()) {
            assert_eq!(x.role, y.role);
            assert_eq!(x.unique_id, y.unique_id);
            assert_eq!(x.matter_endpoint, y.matter_endpoint);
            assert_eq!(x.enabled, y.enabled);
            assert_ne!(x.slot, y.slot);
        }
    }

    #[test]
    fn rejects_invalid_and_duplicate_explicit_ids_in_normal_config_parser() {
        let mut first = zigbee("first", "1020304050607080", 1);
        for reserved in [0, 1, 65535] {
            first["bridgeEndpoint"] = json!(reserved);
            assert!(parse(&[first.clone()]).is_err());
        }
        let mut remote = matter();
        remote["bridgeEndpoint"] = json!(2);
        assert!(parse(&[remote]).is_err());
        first["bridgeEndpoint"] = json!(2);
        let mut second = zigbee("second", "1122334455667788", 1);
        second["bridgeEndpoint"] = json!(2);
        second["enabled"] = json!(false);
        assert!(parse(&[first, second]).is_err());
    }

    #[test]
    fn rejects_implicit_collision_only_in_bridge_and_allows_explicit_resolution() {
        let first = zigbee("first", "000000000000096b", 1);
        let mut second = zigbee("second", "0000000000002080", 1);
        let existing = parse(&[first.clone(), second.clone()]).unwrap();
        assert!(existing.bridge_endpoints().is_err());
        second["bridgeEndpoint"] = json!(40910); // Also collides with first's default.
        assert!(parse(&[first.clone(), second.clone()]).is_err());
        second["bridgeEndpoint"] = json!(2);
        let explicit = parse(&[first, second]).unwrap();
        let endpoints = explicit.bridge_endpoints().unwrap();
        assert_eq!(endpoints[0].matter_endpoint, 2);
        assert_eq!(endpoints[1].matter_endpoint, 40910);
    }
}
