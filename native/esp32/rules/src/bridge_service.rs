//! Writable LAN server for an independently provisioned Matter accessory.
//! The provisioning owner supplies a new node, its matching DAC crypto,
//! and bound sockets. Never reuse controller or loopback credentials here.
use super::*;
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

pub(crate) struct Network<'a> {
    pub name: &'a str,
    pub addresses: &'a [Ipv6Addr],
    pub scope: u32,
    pub service: Udp,
    pub dns: Udp,
}

// This entry point stays unregistered until the provisioning owner has a
// separate attested identity and matching verifier. No implicit pairing.
#[allow(dead_code)]
pub(crate) async fn serve(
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
        select3(Box::pin(service), Box::pin(dns), Box::pin(workers))
            .coalesce()
            .await
            .map_err(|_| -87)
    })
    .await
}
