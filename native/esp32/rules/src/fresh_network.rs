//! Network commissioning for an attested, factory-new accessory.
//!
//! The commissioning transaction owns the PASE exchange, remote fail-safe,
//! deadline and recovery. Call this after AddNOC and before operational CASE
//! on that same transaction. The firmware's rs-matter dependency disables
//! payload and builder logging. Keep it disabled for credential-bearing invokes.
#![allow(dead_code)]

use rs_matter::{
    Matter,
    crypto::Crypto,
    dm::{
        ROOT_ENDPOINT_ID,
        clusters::decl::network_commissioning::{
            NetworkCommissioningClient, NetworkCommissioningStatusEnum,
        },
    },
    error::{Error, ErrorCode},
    tlv::OctetStr,
    transport::{exchange::Exchange, session::SessionMode},
};

use crate::attestation::VerifiedDevice;

/// Explicitly selected network material borrowed for one installation attempt.
/// This type never copies or formats credentials. Its owner is responsible
/// for gathering them from an authorized source and wiping their storage.
pub(crate) struct FreshNetwork<'a>(Network<'a>);

enum Network<'a> {
    Wifi { ssid: &'a [u8], credentials: &'a [u8] },
    Thread { dataset: &'a [u8], extended_pan_id: &'a [u8; 8] },
}

impl<'a> FreshNetwork<'a> {
    /// The deployment supports WPA2/WPA3 personal networks, using a
    /// passphrase or a hex-encoded PSK if the accessory supports it.
    pub(crate) fn wifi(ssid: &'a [u8], credentials: &'a [u8]) -> Result<Self, Error> {
        let valid_credentials = match credentials.len() {
            8..=63 => credentials.iter().all(|byte| matches!(byte, 0x20..=0x7e)),
            64 => credentials.iter().all(u8::is_ascii_hexdigit),
            _ => false,
        };
        if !(1..=32).contains(&ssid.len()) || !valid_credentials {
            return Err(ErrorCode::InvalidData.into());
        }
        Ok(Self(Network::Wifi { ssid, credentials }))
    }

    /// Keep the operational dataset unchanged. Matter's ConnectNetwork
    /// identifies a Thread network by the Extended PAN ID in that dataset.
    pub(crate) fn thread(dataset: &'a [u8]) -> Result<Self, Error> {
        Ok(Self(Network::Thread {
            dataset,
            extended_pan_id: thread_network_id(dataset)?,
        }))
    }
}

// A full Active Operational Dataset, using the required fields in the
// pinned OpenThread Dataset::ContainsAllRequiredTlvsFor(kActive). This
// candidate provisions 2.4 GHz Thread; preserve future/unknown TLVs without
// interpreting them, but reject ambiguous framing and Pending Datasets.
fn thread_network_id(dataset: &[u8]) -> Result<&[u8; 8], Error> {
    const REQUIRED: [usize; 10] = [0, 1, 2, 3, 4, 5, 7, 12, 14, 53];
    let invalid = || Error::from(ErrorCode::InvalidData);
    if dataset.len() > 254 {
        return Err(invalid());
    }
    let mut remaining = dataset;
    let mut seen = [false; 256];
    let mut network_id = None;
    let mut channel = None;
    let mut channel_mask = None;
    while !remaining.is_empty() {
        let [kind, length, values @ ..] = remaining else {
            return Err(invalid());
        };
        let kind = *kind as usize;
        if core::mem::replace(&mut seen[kind], true) {
            return Err(invalid());
        }
        let Some((value, rest)) = values.split_at_checked(*length as usize) else {
            return Err(invalid());
        };
        let valid = match kind {
            0 => {
                if let [0, 0, selected @ 11..=26] = value {
                    channel = Some(*selected);
                    true
                } else { false }
            }
            1 => value.len() == 2 && value != [0xff, 0xff],
            2 => {
                network_id = Some(value.try_into().map_err(|_| invalid())?);
                true
            }
            3 => (1..=16).contains(&value.len()) && !value.contains(&0)
                && core::str::from_utf8(value).is_ok(),
            4 | 5 => value.len() == 16,
            7 | 14 => value.len() == 8,
            12 => matches!(value.len(), 3 | 4),
            51 | 52 => false, // Pending Timestamp and Delay Timer
            53 => {
                channel_mask = Some(thread_channel_mask(value)?);
                true
            }
            _ => true,
        };
        if !valid {
            return Err(invalid());
        }
        remaining = rest;
    }
    if !REQUIRED.iter().all(|kind| seen[*kind]) {
        return Err(invalid());
    }
    if channel_mask.ok_or_else(invalid)? & (1u32 << channel.ok_or_else(invalid)?) == 0 {
        return Err(invalid());
    }
    network_id.ok_or_else(invalid)
}

fn thread_channel_mask(mut remaining: &[u8]) -> Result<u32, Error> {
    let invalid = || Error::from(ErrorCode::InvalidData);
    let mut seen = [false; 256];
    let mut mask = None;
    while !remaining.is_empty() {
        let [page, length, values @ ..] = remaining else {
            return Err(invalid());
        };
        if core::mem::replace(&mut seen[*page as usize], true) || *length == 0 {
            return Err(invalid());
        }
        let Some((value, rest)) = values.split_at_checked(*length as usize) else {
            return Err(invalid());
        };
        if *page == 0 {
            // OpenThread ChannelMaskTlv::Entry uses Reverse32 after BE decode.
            mask = Some(u32::from_be_bytes(value.try_into().map_err(|_| invalid())?).reverse_bits());
        }
        remaining = rest;
    }
    mask.ok_or_else(invalid)
}

pub(crate) async fn provision_attested_network<C: Crypto>(
    matter: &Matter<'_>,
    crypto: &C,
    session: u32,
    _verified: &VerifiedDevice,
    network: &FreshNetwork<'_>,
) -> Result<(), Error> {
    let is_pase = matter.transport().with_sessions(|sessions| {
        sessions.iter().any(|entry| {
            entry.id() == session
                && !entry.is_expired()
                && matches!(entry.get_session_mode(), SessionMode::Pase { .. })
        })
    });
    if !is_pase {
        return Err(ErrorCode::NoSession.into());
    }

    let (added, network_id): (_, &[u8]) = match network.0 {
        Network::Wifi { ssid, credentials } => {
            let response = Exchange::initiate_for_session(matter.transport(), crypto, session)?
                .network_commissioning()
                .add_or_update_wi_fi_network(ROOT_ENDPOINT_ID, |request| {
                    request
                        .ssid(OctetStr::new(ssid))?
                        .credentials(OctetStr::new(credentials))?
                        .breadcrumb(None)?
                        .end()
                })
                .await?;
            (response, ssid)
        }
        Network::Thread { dataset, extended_pan_id } => {
            let response = Exchange::initiate_for_session(matter.transport(), crypto, session)?
                .network_commissioning()
                .add_or_update_thread_network(ROOT_ENDPOINT_ID, |request| {
                    request
                        .operational_dataset(OctetStr::new(dataset))?
                        .breadcrumb(None)?
                        .end()
                })
                .await?;
            (response, extended_pan_id)
        }
    };
    let status = added.response()?.networking_status()?;
    added.complete().await?;
    if status != NetworkCommissioningStatusEnum::Success {
        return Err(ErrorCode::Failure.into());
    }

    let connected = Exchange::initiate_for_session(matter.transport(), crypto, session)?
        .network_commissioning()
        .connect_network(ROOT_ENDPOINT_ID, |request| {
            request
                .network_id(OctetStr::new(network_id))?
                .breadcrumb(None)?
                .end()
        })
        .await?;
    let status = connected.response()?.networking_status()?;
    connected.complete().await?;
    if status != NetworkCommissioningStatusEnum::Success {
        return Err(ErrorCode::Failure.into());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wifi_input_matches_personal_network_profile() {
        let test_passphrase = [b'x'; 8];
        assert!(FreshNetwork::wifi(&[b'x'; 32], &test_passphrase).is_ok());
        assert!(FreshNetwork::wifi(&[b'x'; 33], &test_passphrase).is_err());
        assert!(FreshNetwork::wifi(&[], &test_passphrase).is_err());
        assert!(FreshNetwork::wifi(b"fixture", &[b'x'; 7]).is_err());
        assert!(FreshNetwork::wifi(b"fixture", &[0; 8]).is_err());
        assert!(FreshNetwork::wifi(b"fixture", &[b'x'; 64]).is_err());
        assert!(FreshNetwork::wifi(b"fixture", &[b'0'; 64]).is_ok());
    }

    fn dataset() -> Vec<u8> {
        let mut bytes = vec![0, 3, 0, 0, 15, 1, 2, 0x12, 0x34,
            2, 8, 1, 2, 3, 4, 5, 6, 7, 8, 3, 3, b'l', b'a', b'b'];
        for kind in [4, 5] {
            bytes.extend_from_slice(&[kind, 16]);
            bytes.extend_from_slice(&[kind; 16]);
        }
        bytes.extend_from_slice(&[7, 8, 0xfd, 0, 0, 0, 0, 0, 0, 0,
            12, 3, 0, 0, 0, 14, 8, 0, 0, 0, 0, 0, 1, 0, 0,
            53, 6, 0, 4, 0, 1, 0, 0]); // channel 15, reversed bit order
        bytes
    }

    #[test]
    fn thread_requires_complete_unambiguous_active_dataset() {
        let valid = dataset();
        assert_eq!(thread_network_id(&valid).unwrap(), &[1, 2, 3, 4, 5, 6, 7, 8]);
        assert!(FreshNetwork::thread(&valid).is_ok());
        for tail in [&[2, 8, 1, 2, 3, 4, 5, 6, 7, 8][..], &[53, 1, 0],
            &[3], &[51, 8, 0, 0, 0, 0, 0, 0, 0, 0], &[52, 4, 0, 0, 0, 0],
            &[100, 1, 0, 100, 1, 0]] {
            assert!(FreshNetwork::thread(&[valid.as_slice(), tail].concat()).is_err());
        }
        assert!(FreshNetwork::thread(&[valid.as_slice(), &[100, 1, 0]].concat()).is_ok());
        assert!(FreshNetwork::thread(&valid[9..19]).is_err());
        assert!(FreshNetwork::thread(&valid[..valid.len()-1]).is_err());
        assert!(FreshNetwork::thread(&[0; 255]).is_err());
        // Omitting any of the ten mandatory TLVs must fail.
        let mut offset = 0;
        while offset < valid.len() {
            let end = offset + 2 + valid[offset+1] as usize;
            assert!(FreshNetwork::thread(&[&valid[..offset], &valid[end..]].concat()).is_err());
            offset = end;
        }
    }

    #[test]
    fn thread_rejects_bad_channel_name_and_mask() {
        let mut bad = dataset();
        bad[4] = 27;
        assert!(FreshNetwork::thread(&bad).is_err());
        let mut bad = dataset();
        bad[21] = 0xff;
        assert!(FreshNetwork::thread(&bad).is_err());
        let mut bad = dataset();
        let last = bad.len()-3;
        bad[last] = 0; // clear channel 15 bit
        assert!(FreshNetwork::thread(&bad).is_err());
        assert!(thread_channel_mask(&[0, 4, 0, 1, 0, 0, 0, 4, 0, 1, 0, 0]).is_err());
        assert!(thread_channel_mask(&[1, 4, 0, 1, 0, 0]).is_err());
        assert!(thread_channel_mask(&[0, 3, 0, 1, 0]).is_err());
        assert!(thread_channel_mask(&[0, 4, 0, 1, 0, 0, 1, 1, 0]).is_ok());
    }
}
