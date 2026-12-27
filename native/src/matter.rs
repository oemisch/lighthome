//! An outbound-only Matter controller using the imported operational identity.
use async_io::{Async, Timer};
use getrandom::SysRng;
use rand_core::UnwrapErr;
use rs_matter::Matter;
use rs_matter::attest::DeviceAttestation;
use rs_matter::basic_info::BasicInfoConfig;
use rs_matter::crypto::{
    CanonAeadKeyRef, CanonPkcPublicKeyRef, CanonPkcSecretKeyRef, default_crypto,
};
use rs_matter::dm::clusters::app::on_off::OnOffClient as _;
use rs_matter::pairing::{BasicCommData, Spake2pVerifierPassword};
use rs_matter::sc::case::CaseInitiator;
use rs_matter::transport::exchange::Exchange;
use rs_matter::transport::network::{Address, NoNetwork};
use rs_matter::transport::session::SessionMode;
use rs_matter::utils::futures::{Either, select};
use serde::Deserialize;
use std::collections::BTreeMap;
use std::net::{SocketAddr, UdpSocket};
use std::time::Duration;
use zeroize::{ZeroizeOnDrop, Zeroizing};

#[derive(Deserialize, ZeroizeOnDrop)]
#[serde(rename_all = "camelCase")]
pub struct FabricExport {
    private_key: String,
    root_cert: String,
    operational_cert: String,
    #[serde(default)]
    intermediate_cert: Option<String>,
    identity_protection_key: String,
    vendor_id: u16,
    local_node_id: String,
    #[zeroize(skip)]
    #[serde(default)]
    peers: BTreeMap<String, String>,
}

impl FabricExport {
    pub fn parse(json: &[u8]) -> Result<Self, &'static str> {
        serde_json::from_slice(json).map_err(|_| "invalid fabric export")
    }
}

// This process has no commissioning window or Secure Channel responder.
// The stack requires a device-attestation provider even for outbound-only use.
struct ControllerOnly;

impl DeviceAttestation for ControllerOnly {
    fn cert_declaration(&self) -> &[u8] {
        &[]
    }
    fn pai(&self) -> &[u8] {
        &[]
    }
    fn dac(&self) -> &[u8] {
        &[]
    }
    fn dac_pub_key(&self) -> CanonPkcPublicKeyRef<'_> {
        unreachable!("outbound controller has no device attestation identity")
    }
    fn dac_priv_key(&self) -> CanonPkcSecretKeyRef<'_> {
        unreachable!("outbound controller has no device attestation identity")
    }
}

pub(crate) fn node_id(value: &str) -> Result<u64, &'static str> {
    match value.parse::<u64>() {
        Ok(value @ 1..=0xffff_ffef_ffff_ffff) => Ok(value),
        _ => Err("invalid operational node ID"),
    }
}

pub enum PowerAction {
    Read,
    Set(bool),
}

pub struct PowerRequest<'a> {
    pub role: &'a str,
    pub address: SocketAddr,
    pub endpoint: u16,
    pub action: PowerAction,
}

pub fn run(
    fabric: FabricExport,
    target: Option<PowerRequest<'_>>,
) -> Result<Option<bool>, &'static str> {
    // The stack's async frames are too large for some default thread stacks.
    std::thread::scope(|scope| {
        std::thread::Builder::new()
            .stack_size(8 * 1024 * 1024)
            .spawn_scoped(scope, move || {
                run_inner(
                    fabric,
                    target,
                    #[cfg(feature = "service")]
                    None,
                )
            })
            .map_err(|_| "could not start controller thread")?
            .join()
            .map_err(|_| "controller thread failed")?
    })
}

#[cfg(feature = "service")]
pub fn serve(
    fabric: FabricExport,
    service: crate::service::MatterService,
) -> Result<(), &'static str> {
    run_inner(fabric, None, Some(service)).map(|_| ())
}

fn run_inner(
    fabric: FabricExport,
    target: Option<PowerRequest<'_>>,
    #[cfg(feature = "service")] service: Option<crate::service::MatterService>,
) -> Result<Option<bool>, &'static str> {
    let mut key = Zeroizing::new([0; 32]);
    hex::decode_to_slice(&fabric.private_key, &mut *key).map_err(|_| "invalid private key")?;
    let mut ipk = Zeroizing::new([0; 16]);
    hex::decode_to_slice(&fabric.identity_protection_key, &mut *ipk)
        .map_err(|_| "invalid identity protection key")?;
    let root = hex::decode(&fabric.root_cert).map_err(|_| "invalid root certificate")?;
    let noc =
        hex::decode(&fabric.operational_cert).map_err(|_| "invalid operational certificate")?;
    let icac = hex::decode(fabric.intermediate_cert.as_deref().unwrap_or_default())
        .map_err(|_| "invalid intermediate certificate")?;
    let local_node = node_id(&fabric.local_node_id)?;
    let secret = CanonPkcSecretKeyRef::new(&key);
    let crypto = default_crypto(UnwrapErr(SysRng), secret);
    let details = BasicInfoConfig::new();
    let matter = Matter::new(
        &details,
        BasicCommData {
            password: Spake2pVerifierPassword::new(),
            discriminator: 0,
        }
        .into(),
        &ControllerOnly,
        0,
    );
    let fabric_index = matter.with_state(|state| {
        let imported = state
            .fabrics
            .add(
                &crypto,
                secret,
                &root,
                &noc,
                &icac,
                Some(CanonAeadKeyRef::new(&ipk)),
                fabric.vendor_id,
                local_node,
            )
            .map_err(|_| "Matter rejected the fabric export")?;
        if imported.node_id() != local_node {
            return Err("operational certificate does not match local node ID");
        }
        Ok(imported.fab_idx())
    })?;

    #[cfg(feature = "service")]
    if let Some(service) = service {
        return crate::matter_service::run(&matter, &crypto, fabric_index, &fabric.peers, service)
            .map(|_| None);
    }

    let Some(PowerRequest {
        role,
        address: addr,
        endpoint,
        action,
    }) = target
    else {
        return Ok(None);
    };
    let peer = node_id(
        fabric
            .peers
            .get(role)
            .ok_or("role not found in fabric export")?,
    )?;
    drop(fabric);
    let bind = match addr {
        SocketAddr::V4(_) => SocketAddr::from((std::net::Ipv4Addr::UNSPECIFIED, 0)),
        SocketAddr::V6(_) => SocketAddr::from((std::net::Ipv6Addr::UNSPECIFIED, 0)),
    };
    let socket = Async::<UdpSocket>::bind(bind).map_err(|_| "could not bind Matter UDP socket")?;
    let read = async {
        let exchange =
            Exchange::initiate_plaintext(matter.transport(), &crypto, Address::Udp(addr))
                .await
                .map_err(|_| "could not open Matter exchange")?;
        CaseInitiator::perform(&matter, exchange, &crypto, fabric_index, peer, None)
            .await
            .map_err(|_| "Matter CASE handshake failed")?;
        let session_id = matter
            .transport()
            .with_sessions(|sessions| {
                sessions
                    .iter()
                    .find(|session| {
                        matches!(session.get_session_mode(), SessionMode::Case { .. })
                            && session.get_local_fabric_idx() == fabric_index.get()
                            && session.get_peer_node_id() == Some(peer)
                    })
                    .map(|session| session.id())
            })
            .ok_or("Matter CASE session missing")?;
        if let PowerAction::Set(on) = action {
            let exchange = Exchange::initiate_for_session(matter.transport(), &crypto, session_id)
                .map_err(|_| "could not open secure Matter exchange")?;
            let client = exchange.on_off();
            if on {
                client.on(endpoint).await
            } else {
                client.off(endpoint).await
            }
            .map_err(|_| "could not set Matter OnOff state")?;
        }
        let exchange = Exchange::initiate_for_session(matter.transport(), &crypto, session_id)
            .map_err(|_| "could not open secure Matter exchange")?;
        let on = exchange
            .on_off()
            .on_off_read(endpoint)
            .await
            .map_err(|_| "could not read Matter OnOff state")?;
        Ok(Some(on))
    };
    let transport = matter.run(&crypto, &socket, &socket, NoNetwork);
    async_io::block_on(async {
        match select(
            transport,
            select(read, Timer::after(Duration::from_secs(30))),
        )
        .await
        {
            Either::First(_) => Err("Matter UDP transport stopped"),
            Either::Second(Either::First(result)) => result,
            Either::Second(Either::Second(_)) => Err("Matter request timed out"),
        }
    })
}
