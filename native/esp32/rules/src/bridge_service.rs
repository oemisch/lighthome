//! Writable LAN server for an independently provisioned Matter accessory.
//! The provisioning owner supplies a verified accessory identity, verifier,
//! and hostname. Never reuse controller or loopback credentials here.
use super::*;
use crate::bridge_control::{self as control, Phase};
use crate::{
    bridge_start::{Start, valid_network},
    bridge_store::ProtectedStore,
    config::Profile,
};
use core::net::{Ipv4Addr, Ipv6Addr};
use rs_matter::{
    pairing::DevCommData,
    transport::network::mdns::builtin::{BuiltinMdns, Host},
};

struct Network<'a> {
    pub name: &'a str,
    pub addresses: &'a [Ipv6Addr],
    pub scope: u32,
    pub service: Udp,
    pub dns: Udp,
}

pub(crate) struct Accessory<'a> {
    pub info: &'a BasicInfoConfig<'a>,
    pub attestation: &'a dyn rs_matter::attest::DeviceAttestation,
    pub verifier: rs_matter::pairing::VerifierCommData<'a>,
    pub hostname: &'a str,
    pub port: u16,
}

// The factory provisioning owner must verify the chain and declaration.
// Also check local key consistency before binding or advertising on the LAN.
impl Accessory<'_> {
    pub(crate) fn check(&self, crypto: &impl Crypto) -> Result<(), i32> {
        use rs_matter::{
            cert::x509::cert::DacCert,
            crypto::{CryptoSensitive, PublicKey},
        };
        if self.info.serial_no.is_empty()
            || self.info.unique_id.is_empty()
            || self.verifier.discriminator() > 0xfff
            || self.attestation.pai().is_empty()
            || self.attestation.cert_declaration().is_empty()
        {
            return Err(-91);
        }
        let dac = DacCert::new(self.attestation.dac()).map_err(|_| -91)?;
        let key = crypto
            .secret_key(self.attestation.dac_priv_key())
            .map_err(|_| -91)?;
        let mut public = CryptoSensitive::<65>::new();
        key.pub_key()
            .and_then(|k| k.write_canon(&mut public))
            .map_err(|_| -91)?;
        if dac.vendor_id().map_err(|_| -91)? != self.info.vid
            || dac.product_id().map_err(|_| -91)? != self.info.pid
            || dac.public_key().map_err(|_| -91)? != public.access().as_slice()
            || self.attestation.dac_pub_key().access().as_slice() != public.access().as_slice()
        {
            return Err(-91);
        }
        Ok(())
    }

    // Only the operator can request the initial window. On a network change
    // discard every session and reload persisted fabrics into a fresh node.
    pub(crate) async fn supervise(&self, revision: u64) -> Result<(), i32> {
        if revision == 0 || self.attestation.dac().is_empty() {
            return Err(-80);
        }
        let crypto = default_crypto(EspRng, self.attestation.dac_priv_key());
        self.check(&crypto)?;
        loop {
            control::set(Phase::Starting);
            // Do not bind a LAN socket or hold the vault while awaiting an
            // operator. Check the store again after obtaining the sockets.
            let saved = ProtectedStore::open()
                .and_then(|store| store.has_records())
                .map_err(|_| -81)?;
            let intent = if saved {
                Start::Resume
            } else {
                control::wait().await;
                Start::FirstWindow
            };
            let (result, has_fabric) = {
                let mut node = Box::<Matter>::new_uninit();
                node.init_with(Matter::init(
                    self.info,
                    self.verifier.into(),
                    self.attestation,
                    self.port,
                ));
                // Matter::init initializes the complete allocation.
                let node = unsafe { node.assume_init() };
                let result = serve(&node, &crypto, self.hostname, revision, intent).await;
                (result, node.has_fabrics())
            };
            control::set(Phase::Starting);
            if intent == Start::FirstWindow
                && !has_fabric
                && matches!(result, Err(-94 | -90..=-87 | -85))
            {
                // Expiry, cancellation or loss of the interface consumes
                // the grant. Only an empty store may accept a new request.
                continue;
            }
            if !intent.retry(&result, has_fabric) {
                return result;
            }
            Timer::after_secs(5).await;
        }
    }
}

async fn serve(
    node: &Matter<'_>,
    crypto: &impl Crypto,
    hostname: &str,
    revision: u64,
    intent: Start,
) -> Result<(), i32> {
    use crate::bridge_network::{Esp, Sockets};
    let sockets = Sockets::open(Esp, hostname, node.port())?;
    let network = Network {
        name: hostname,
        addresses: sockets.station.addresses(),
        scope: sockets.station.scope,
        service: Udp(sockets.service),
        dns: Udp(sockets.dns),
    };
    let changed = async {
        loop {
            Timer::after_millis(500).await;
            if intent == Start::FirstWindow
                && !control::can_open()
                && !node.comm_window_state().is_open()
                && !node.has_fabrics()
                && !node.with_state(|s| s.failsafe.is_armed())
            {
                return Err(-94);
            }
            if !sockets.current() {
                return Err(-88);
            }
        }
    };
    select(
        changed,
        Box::pin(run(node, crypto, network, revision, intent)),
    )
    .coalesce()
    .await
}

async fn run(
    node: &Matter<'_>,
    crypto: &impl Crypto,
    network: Network<'_>,
    revision: u64,
    intent: Start,
) -> Result<(), i32> {
    if revision == 0
        || !valid_network(network.name, network.addresses, network.scope, node.port())
        || network.service.0 < 0
        || network.dns.0 < 0
        || network.service.0 == network.dns.0
        || !matches!(node.dev_comm(), DevCommData::Verifier(_))
        || node.dev_att().dac().is_empty()
        || node.dev_att().pai().is_empty()
        || node.dev_att().cert_declaration().is_empty()
        || node.has_fabrics()
        || node.comm_window_state().is_open()
    {
        return Err(-80);
    }
    let mut store = ProtectedStore::open().map_err(|_| -81)?;
    let saved = store.has_records().map_err(|_| -81)?;
    node.startup(node.kv(&mut store)).map_err(|_| -82)?;
    let window = intent.window(node.has_fabrics(), saved).map_err(|_| -83)?;
    crate::bridge_zigbee::with_probe("--all", Some(revision), true, async |selected| {
        let mut random = crypto.rand().map_err(|_| -84)?;
        let mut leaves = Vec::with_capacity(selected.len());
        let mut powers = Vec::with_capacity(selected.len());
        for (binding, backend) in selected {
            // Profile support must be observed before advertising commands.
            backend.read_fresh().await.map_err(|_| -85)?;
            let dimmable = binding.profile != Profile::Outlet;
            if dimmable {
                backend.read_level().await.map_err(|_| -85)?;
            }
            let xy = binding.profile == Profile::Rgb;
            let white = if xy || binding.profile == Profile::White {
                backend.read_color().await.map_err(|_| -85)?.supports_ct()
            } else {
                false
            };
            if binding.profile == Profile::White && !white {
                return Err(-85);
            }
            leaves.push(ProbeLeaf {
                endpoint: binding.matter_endpoint,
                unique_id: &binding.unique_id,
                dimmable,
                white,
                xy,
                synthetic_backend: None,
            });
            powers.push(BridgeOnOff::new(Dataver::new_rand(&mut random), backend));
        }
        let endpoints = make_endpoints(&leaves, true);
        let watched: Vec<_> = leaves
            .iter()
            .map(|l| (l.endpoint, l.dimmable, l.white || l.xy))
            .collect();
        type Buffers = MatterBuffers<8, 0>;
        type State = InteractionModelState<4, 0>;
        let mut buffers = Box::<Buffers>::new_uninit();
        buffers.init_with(Buffers::init());
        // Both in-place initializers write the complete type before use.
        let buffers = unsafe { buffers.assume_init() };
        let mut state = Box::<State>::new_uninit();
        state.init_with(State::init());
        let state = unsafe { state.assume_init() };
        let storage = node.kv(&mut store);
        let model = InteractionModel::new(
            node,
            crypto,
            &*buffers,
            data_model(node, random, &powers, &endpoints, &leaves),
            &storage,
            &*state,
        );
        let responder = DefaultResponder::new(&model);
        let host = Host {
            hostname: network.name,
            ip: Ipv4Addr::UNSPECIFIED,
            ipv6: network.addresses,
        };
        let mut mdns = Box::new(BuiltinMdns::new());
        if let Some(seconds) = window {
            if !control::can_open() {
                return Err(-94);
            }
            model.open_basic_comm_window(seconds).map_err(|_| -86)?;
        }
        let dns = mdns.run(
            network.dns,
            network.dns,
            &host,
            None,
            Some(network.scope),
            node,
            crypto,
        );
        let service = node.run(crypto, network.service, network.service, NoNetwork);
        let reports = crate::bridge_reports::publish(&model, &watched, &powers);
        let workers = select3(
            Box::pin(responder.run::<2, 1>()),
            Box::pin(model.run()),
            Box::pin(reports),
        )
        .coalesce();
        // Cancel all siblings if any socket or worker fails. The owner must
        // discard this node and refresh addresses before a new invocation.
        let monitor = async {
            loop {
                let open = node.comm_window_state().is_open();
                let armed = node.with_state(|s| s.failsafe.is_armed());
                let fabric = node.has_fabrics();
                if control::observe(open, armed, fabric) {
                    model.close_comm_window().map_err(|_| -86)?;
                    return Err(-94);
                }
                if !open && !armed && !fabric {
                    return Err(-94);
                }
                Timer::after_millis(100).await;
            }
        };
        let runtime = async {
            select3(Box::pin(service), Box::pin(dns), Box::pin(workers))
                .coalesce()
                .await
                .map_err(|_| -87)
        };
        select(monitor, Box::pin(runtime)).coalesce().await
    })
    .await
}
