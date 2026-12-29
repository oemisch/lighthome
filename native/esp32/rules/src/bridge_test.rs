//! Synthetic ESP-side Matter bridge contract test. The C harness binds
//! both sockets to IPv6 loopback before calling this entry point.
use crate::bridge_reports::{Observation, Observe};
use alloc::{boxed::Box, vec::Vec};
use core::net::SocketAddr;
use core::sync::atomic::{AtomicBool, AtomicU8, AtomicU16, Ordering};

use crate::bridge_store::BridgeStore;
use embassy_time::{Duration, Timer};
use rand_core::Rng;
use rs_matter::basic_info::BasicInfoConfig;
use rs_matter::cert::{MAX_CERT_TLV_AND_ASN1_LEN, r#gen::VALID_FOREVER};
use rs_matter::crypto::{
    CanonAeadKey, CanonPkcSecretKey, CanonPkcSecretKeyRef, Crypto, SecretKey, SigningSecretKey,
    default_crypto,
};
use rs_matter::dm::clusters::decl::bridged_device_basic_information as basic;
use rs_matter::dm::clusters::decl::on_off::{self, OnOffClient};
use rs_matter::dm::clusters::desc::{self, ClusterHandler as _, DescriptorClient};
use rs_matter::dm::devices::{
    DEV_TYPE_AGGREGATOR, DEV_TYPE_BRIDGED_NODE, DEV_TYPE_COLOR_TEMPERATURE_LIGHT,
    DEV_TYPE_DIMMABLE_LIGHT, DEV_TYPE_EXTENDED_COLOR_LIGHT, DEV_TYPE_ON_OFF_PLUG_IN_UNIT,
};
use rs_matter::dm::{
    Async, Cluster, DataModel, Dataver, Endpoint, InvokeContext, Node, ReadContext, endpoints,
};
use rs_matter::error::{Error, ErrorCode};
use rs_matter::fabric::FabricPersist;
use rs_matter::im::{InteractionModel, InteractionModelState};
use rs_matter::onboard::{cac::RcacGenerator, noc::NocGenerator};
use rs_matter::pairing::{BasicCommData, Spake2pVerifierPassword};
use rs_matter::respond::DefaultResponder;
use rs_matter::sc::{ExchangeInitiator as _, case::CaseInitiator};
use rs_matter::tlv::{TLVBuilderParent, Utf8StrBuilder};
use rs_matter::transport::{
    MatterBuffers,
    exchange::Exchange,
    network::{Address, NoNetwork},
};
use rs_matter::utils::futures::{Coalesce, Either, select, select3};
use rs_matter::utils::init::InitMaybeUninit;
use rs_matter::{Matter, clusters, devices, root_endpoint};

use crate::bridge_level::{BridgeLevel, LEVEL_CLUSTER, LevelBackend};
use crate::bridge_onoff::{BackendError, BridgeOnOff, ON_OFF_CLUSTER, OnOffAction, OnOffBackend};
use crate::matter::{ControllerOnly, EspRng, Udp, block_on};
use crate::{
    bridge_color::{BridgeColor, COLOR_CLUSTER, ColorBackend, WHITE_CLUSTER, XY_CLUSTER},
    bridge_color_policy::{Reading, Target},
};
use rs_matter::dm::clusters::decl::color_control::{self, ColorControlClient};
use rs_matter::dm::clusters::decl::level_control::{self, LevelControlClient};
use rs_matter::tlv::Nullable;

#[derive(Default)]
struct RamOnOff {
    on: AtomicBool,
    level: AtomicU8,
    mired: AtomicU16,
    x: AtomicU16,
    y: AtomicU16,
    mode: AtomicU8,
    transition_ds: AtomicU8,
    mismatch_next_write: AtomicBool,
}

impl Observe for &RamOnOff {
    fn observe(&self) -> Observation {
        Observation::Fresh([
            self.on.load(Ordering::Relaxed) as u16,
            self.level.load(Ordering::Relaxed) as u16,
            self.mode.load(Ordering::Relaxed) as u16,
            self.x.load(Ordering::Relaxed),
            self.y.load(Ordering::Relaxed),
            self.mired.load(Ordering::Relaxed),
            0,
            0,
        ])
    }
}
impl<B: Observe> Observe for ReadOnly<B> {
    fn observe(&self) -> Observation {
        self.0.observe()
    }
}
impl OnOffBackend for &RamOnOff {
    async fn read_fresh(&self) -> Result<bool, BackendError> {
        Timer::after_millis(10).await;
        Ok(self.on.load(Ordering::Relaxed))
    }

    async fn apply_confirmed(&self, action: OnOffAction) -> Result<bool, BackendError> {
        // Force a Pending poll before the simulated command acknowledgment.
        Timer::after_millis(20).await;
        if self.mismatch_next_write.swap(false, Ordering::Relaxed) {
            return self.read_fresh().await;
        }
        match action {
            OnOffAction::Set(on) => self.on.store(on, Ordering::Relaxed),
            OnOffAction::Toggle => {
                self.on.fetch_xor(true, Ordering::Relaxed);
            }
        }
        self.read_fresh().await
    }
}

impl LevelBackend for &RamOnOff {
    async fn read_level(&self) -> Result<u8, BackendError> {
        Timer::after_millis(10).await;
        Ok(self.level.load(Ordering::Relaxed))
    }
    async fn apply_level(
        &self,
        value: u8,
        transition_ds: u16,
        with_on_off: bool,
    ) -> Result<Option<u8>, BackendError> {
        Timer::after_millis(20).await;
        if !with_on_off && !self.on.load(Ordering::Relaxed) {
            return Ok(None);
        }
        if !self.mismatch_next_write.swap(false, Ordering::Relaxed) {
            if with_on_off {
                self.on.store(true, Ordering::Relaxed);
            }
            self.level.store(value, Ordering::Relaxed);
            self.transition_ds
                .store(transition_ds as u8, Ordering::Relaxed);
        }
        self.read_level().await.map(Some)
    }
}

impl ColorBackend for &RamOnOff {
    async fn read_color(&self) -> Result<Reading, BackendError> {
        Timer::after_millis(10).await;
        let mode = self.mode.load(Ordering::Relaxed);
        Ok(Reading {
            mode,
            x: self.x.load(Ordering::Relaxed),
            y: self.y.load(Ordering::Relaxed),
            mired: if mode == 2 {
                self.mired.load(Ordering::Relaxed)
            } else {
                0
            },
            min: 211,
            max: 413,
            on: self.on.load(Ordering::Relaxed),
        })
    }
    async fn apply_color(&self, target: Target, ds: u16) -> Result<Target, BackendError> {
        Timer::after_millis(20).await;
        let mismatch = self.mismatch_next_write.swap(false, Ordering::Relaxed);
        match target {
            Target::Xy(x, y) => {
                // Simulate stale matching XY attributes with CT still active.
                self.x.store(x, Ordering::Relaxed);
                self.y.store(y, Ordering::Relaxed);
                if !mismatch {
                    self.mode.store(1, Ordering::Relaxed);
                }
            }
            Target::Temperature(t) if !mismatch => {
                self.mired.store(t, Ordering::Relaxed);
                self.mode.store(2, Ordering::Relaxed);
            }
            _ => {}
        }
        self.transition_ds.store(ds as u8, Ordering::Relaxed);
        self.read_color()
            .await?
            .active(true)
            .ok_or(BackendError::Unconfirmed)
    }
}
impl<B: ColorBackend> ColorBackend for ReadOnly<B> {
    async fn read_color(&self) -> Result<Reading, BackendError> {
        self.0.read_color().await
    }
    async fn apply_color(&self, _: Target, _: u16) -> Result<Target, BackendError> {
        Err(BackendError::Unconfirmed)
    }
}
const AGGREGATOR: u16 = 1;
const LIGHT: u16 = 2;
const FABRIC_ID: u64 = 123;
const BRIDGE_NODE: u64 = 200;
const CONTROLLER_NODE: u64 = 100;
const UNIQUE_ID: &str = "lighthome-bridge-probe-light";

struct ProbeLeaf<'a> {
    endpoint: u16,
    dimmable: bool,
    white: bool,
    xy: bool,
    unique_id: &'a str,
    synthetic_backend: Option<&'a RamOnOff>,
}

struct ReadOnly<B>(B);

impl<B: OnOffBackend> OnOffBackend for ReadOnly<B> {
    async fn read_fresh(&self) -> Result<bool, BackendError> {
        self.0.read_fresh().await
    }

    async fn apply_confirmed(&self, _action: OnOffAction) -> Result<bool, BackendError> {
        Err(BackendError::Unconfirmed)
    }
}

impl<B: LevelBackend> LevelBackend for ReadOnly<B> {
    async fn read_level(&self) -> Result<u8, BackendError> {
        self.0.read_level().await
    }
    async fn apply_level(&self, _: u8, _: u16, _: bool) -> Result<Option<u8>, BackendError> {
        Err(BackendError::Unconfirmed)
    }
}

const BDBI_CLUSTER: Cluster<'static> = basic::FULL_CLUSTER
    .with_attrs(|attribute, _, _| {
        attribute.is_system()
            || matches!(
                basic::AttributeId::try_from(attribute.id),
                Ok(basic::AttributeId::Reachable | basic::AttributeId::UniqueID)
            )
    })
    .with_cmds(|_, _, _| false)
    .with_events(|_, _, _| false);
const READ_ONLY_POWER_CLUSTER: Cluster<'static> = ON_OFF_CLUSTER.with_cmds(|_, _, _| false);

struct BridgedInfo<'a, B> {
    dataver: Dataver,
    unique_id: &'a str,
    power: &'a BridgeOnOff<B>,
}

impl<B: OnOffBackend + Observe> basic::ClusterAsyncHandler for BridgedInfo<'_, B> {
    const CLUSTER: Cluster<'static> = BDBI_CLUSTER;

    fn dataver(&self) -> u32 {
        self.dataver.get()
    }
    fn dataver_changed(&self) {
        self.dataver.changed();
    }

    async fn reachable(&self, _ctx: impl ReadContext) -> Result<bool, Error> {
        match self.power.backend.observe() {
            Observation::Fresh(_) => Ok(true),
            Observation::Offline => Ok(self.power.read().await.is_ok()),
            Observation::Busy => self.power.read().await.map(|_| true),
        }
    }

    async fn unique_id<P: TLVBuilderParent>(
        &self,
        _ctx: impl ReadContext,
        builder: Utf8StrBuilder<P>,
    ) -> Result<P, Error> {
        Ok(builder.set(self.unique_id)?)
    }

    async fn handle_keep_active(
        &self,
        _ctx: impl InvokeContext,
        _request: basic::KeepActiveRequest<'_>,
    ) -> Result<(), Error> {
        Err(ErrorCode::CommandNotFound.into())
    }
}

const WRITABLE_OUTLET: &[Cluster<'static>] =
    clusters!(desc::DescHandler::CLUSTER, BDBI_CLUSTER, ON_OFF_CLUSTER);
const WRITABLE_DIMMER: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    ON_OFF_CLUSTER,
    LEVEL_CLUSTER
);
const WRITABLE_WHITE: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    ON_OFF_CLUSTER,
    LEVEL_CLUSTER,
    WHITE_CLUSTER
);
const WRITABLE_XY: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    ON_OFF_CLUSTER,
    LEVEL_CLUSTER,
    XY_CLUSTER
);
const WRITABLE_COLOR: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    ON_OFF_CLUSTER,
    LEVEL_CLUSTER,
    COLOR_CLUSTER
);
const READ_ONLY_COLOR: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    READ_ONLY_POWER_CLUSTER,
    LEVEL_CLUSTER.with_cmds(|_, _, _| false),
    COLOR_CLUSTER.with_cmds(|_, _, _| false)
);
const READ_ONLY_XY: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    READ_ONLY_POWER_CLUSTER,
    LEVEL_CLUSTER.with_cmds(|_, _, _| false),
    XY_CLUSTER.with_cmds(|_, _, _| false)
);
const READ_ONLY_WHITE: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    READ_ONLY_POWER_CLUSTER,
    LEVEL_CLUSTER.with_cmds(|_, _, _| false),
    WHITE_CLUSTER.with_cmds(|_, _, _| false)
);
const READ_ONLY_LIGHT: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    READ_ONLY_POWER_CLUSTER,
    LEVEL_CLUSTER.with_cmds(|_, _, _| false)
);
const READ_ONLY_CLUSTERS: &[Cluster<'static>] = clusters!(
    desc::DescHandler::CLUSTER,
    BDBI_CLUSTER,
    READ_ONLY_POWER_CLUSTER
);

const ROOT_ENDPOINT: Endpoint<'static> = root_endpoint!(eth);

fn make_endpoints(leaves: &[ProbeLeaf<'_>], operational: bool) -> Vec<Endpoint<'static>> {
    let mut list = alloc::vec![
        ROOT_ENDPOINT,
        Endpoint::new(
            AGGREGATOR,
            devices!(DEV_TYPE_AGGREGATOR),
            clusters!(desc::DescHandler::CLUSTER)
        )
    ];
    for leaf in leaves {
        list.push(
            // Matter 1.4 Extended Color Light rev 4 requires both XY and CT.
            // An XY-only lamp keeps its extra ColorControl cluster without
            // claiming support for temperature commands.
            Endpoint::new(
                leaf.endpoint,
                if leaf.xy && leaf.white {
                    devices!(DEV_TYPE_EXTENDED_COLOR_LIGHT, DEV_TYPE_BRIDGED_NODE)
                } else if leaf.white {
                    devices!(DEV_TYPE_COLOR_TEMPERATURE_LIGHT, DEV_TYPE_BRIDGED_NODE)
                } else if leaf.dimmable {
                    devices!(DEV_TYPE_DIMMABLE_LIGHT, DEV_TYPE_BRIDGED_NODE)
                } else {
                    devices!(DEV_TYPE_ON_OFF_PLUG_IN_UNIT, DEV_TYPE_BRIDGED_NODE)
                },
                if operational || leaf.synthetic_backend.is_some() {
                    if leaf.xy && leaf.white {
                        WRITABLE_COLOR
                    } else if leaf.xy {
                        WRITABLE_XY
                    } else if leaf.white {
                        WRITABLE_WHITE
                    } else if leaf.dimmable {
                        WRITABLE_DIMMER
                    } else {
                        WRITABLE_OUTLET
                    }
                } else if leaf.xy && leaf.white {
                    READ_ONLY_COLOR
                } else if leaf.xy {
                    READ_ONLY_XY
                } else if leaf.white {
                    READ_ONLY_WHITE
                } else if leaf.dimmable {
                    READ_ONLY_LIGHT
                } else {
                    READ_ONLY_CLUSTERS
                },
            ),
        );
    }
    list
}

fn data_model<'a, B: OnOffBackend + LevelBackend + ColorBackend + Observe + 'a>(
    bridge: &'a Matter<'a>,
    mut random: impl Rng + Copy,
    powers: &'a [BridgeOnOff<B>],
    endpoints: &'a [Endpoint<'a>],
    leaves: &'a [ProbeLeaf<'a>],
) -> impl DataModel + 'a {
    let aggregator = desc::DescHandler::new_aggregator(Dataver::new_rand(&mut random));
    let routes = leaves
        .iter()
        .zip(powers)
        .map(|(leaf, power)| {
            let descriptor = desc::DescHandler::new(Dataver::new_rand(&mut random));
            let information = BridgedInfo {
                dataver: Dataver::new_rand(&mut random),
                unique_id: leaf.unique_id,
                power,
            };
            let handler = rs_matter::dm::EmptyHandler
                .chain(
                    |e, c| e > AGGREGATOR && c == desc::DescHandler::CLUSTER.id,
                    Async(descriptor.adapt()),
                )
                .chain(
                    |e, c| e > AGGREGATOR && c == BDBI_CLUSTER.id,
                    basic::HandlerAsyncAdaptor(information),
                )
                .chain(
                    |e, c| e > AGGREGATOR && c == ON_OFF_CLUSTER.id,
                    on_off::HandlerAsyncAdaptor(power),
                )
                .chain(
                    if leaf.dimmable {
                        |e, c| e > AGGREGATOR && c == LEVEL_CLUSTER.id
                    } else {
                        |_, _| false
                    },
                    level_control::HandlerAsyncAdaptor(BridgeLevel {
                        dataver: Dataver::new_rand(&mut random),
                        backend: &power.backend,
                    }),
                )
                .chain(
                    if leaf.white || leaf.xy {
                        |e, c| e > AGGREGATOR && c == WHITE_CLUSTER.id
                    } else {
                        |_, _| false
                    },
                    color_control::HandlerAsyncAdaptor(BridgeColor {
                        xy: leaf.xy,
                        ct: leaf.white,
                        dataver: Dataver::new_rand(&mut random),
                        backend: &power.backend,
                    }),
                );
            (leaf.endpoint, handler)
        })
        .collect();
    (
        Node { endpoints },
        endpoints::EthSysHandlerBuilder::new()
            .build(bridge, random)
            .chain(
                |e, c| e == AGGREGATOR && c == desc::DescHandler::CLUSTER.id,
                Async(aggregator.adapt()),
            )
            .chain(
                |e, _| e > AGGREGATOR,
                crate::bridge_router::LeafRouter(routes),
            ),
    )
}

fn install_fabric(
    crypto: &impl Crypto,
    bridge: &Matter<'_>,
    controller: &Matter<'_>,
) -> Result<core::num::NonZeroU8, Error> {
    let mut root_buffer = [0; MAX_CERT_TLV_AND_ASN1_LEN];
    let mut root_generator = RcacGenerator::new(&mut root_buffer);
    let (root_key, root_cert) = root_generator.generate(crypto, FABRIC_ID, VALID_FOREVER)?;
    let mut noc_buffer = [0; MAX_CERT_TLV_AND_ASN1_LEN];
    let mut issuer = NocGenerator::create(root_key.reference(), root_cert, &[], &mut noc_buffer)?;
    let mut ipk = CanonAeadKey::new();
    crypto.rand()?.fill_bytes(ipk.access_mut());

    let mut install = |matter: &Matter<'_>, node| -> Result<_, Error> {
        let key = crypto.generate_secret_key()?;
        let mut canonical = CanonPkcSecretKey::new();
        key.write_canon(&mut canonical)?;
        let mut csr_buffer = [0; 256];
        let csr = key.csr(&mut csr_buffer)?;
        let cert = issuer.generate(crypto, csr, node, &[], VALID_FOREVER)?;
        matter.with_state(|state| {
            state
                .fabrics
                .add(
                    crypto,
                    canonical.reference(),
                    root_cert,
                    cert,
                    &[],
                    Some(ipk.reference()),
                    0xfff1,
                    CONTROLLER_NODE,
                )
                .map(|fabric| fabric.fab_idx())
        })
    };
    install(bridge, BRIDGE_NODE)?;
    install(controller, CONTROLLER_NODE)
}

// Responder loopback needs only one CASE session and one subscription. Small
// buffer pools keep this diagnostic's footprint separate from production.
type LoopbackBuffers = MatterBuffers<4, 0>;
type LoopbackState = InteractionModelState<1, 0>;

#[inline(never)]
fn make_node<'a>(info: &'a BasicInfoConfig<'a>, port: u16) -> Box<Matter<'a>> {
    let mut node = Box::<Matter>::new_uninit();
    node.init_with(Matter::init(
        info,
        BasicCommData {
            password: Spake2pVerifierPassword::new(),
            discriminator: 0,
        }
        .into(),
        &ControllerOnly,
        port,
    ));
    // Matter::init initialized the complete destination above.
    unsafe { node.assume_init() }
}

fn serialize_node(node: &Matter<'_>, fabric: core::num::NonZeroU8) -> Result<BridgeStore, i32> {
    let mut store = BridgeStore::empty();
    {
        let kv = node.kv(&mut store);
        let mut persist = FabricPersist::new(&kv);
        node.with_state(|state| {
            let f = state.fabrics.fabric(fabric)?;
            persist.store(f)?;
            Ok::<_, Error>(())
        })
        .map_err(|_| -59)?;
        persist.run().map_err(|_| -59)?;
    }
    Ok(store)
}

#[inline(never)]
async fn run_loopback(
    mode: u8,
    bridge_fd: i32,
    bridge_port: u16,
    controller_fd: i32,
    entries: Vec<(
        ProbeLeaf<'_>,
        impl OnOffBackend + LevelBackend + ColorBackend + Observe,
    )>,
) -> Result<(), i32> {
    let info = BasicInfoConfig::new();
    let bridge = make_node(&info, bridge_port);
    let controller = make_node(&info, 0);
    // This provider's singleton key is only used for PASE attestation, which
    // is never exposed. The installed operational keys use hardware entropy.
    let crypto = default_crypto(EspRng, CanonPkcSecretKeyRef::new(&[1; 32]));
    // Mode 0 remains RAM-only. Mode 1 creates an isolated encrypted pair.
    // Mode 2 must never generate fallback credentials on a missing record.
    let fabric = core::num::NonZeroU8::MIN;
    let mut restored = if mode == 2 {
        let (store, mut client) = BridgeStore::load_probe()
            .and_then(|p| p.split_probe())
            .map_err(|_| -77)?;
        controller
            .startup(controller.kv(&mut client))
            .map_err(|_| -78)?;
        store
    } else {
        if install_fabric(&crypto, &bridge, &controller).map_err(|_| -2)? != fabric {
            return Err(-62);
        }
        let store = serialize_node(&bridge, fabric)?;
        if mode == 1 {
            let client = serialize_node(&controller, fabric)?;
            let pair = BridgeStore::probe_pair(&store, &client).map_err(|_| -60)?;
            pair.save_probe().map_err(|_| -76)?;
        }
        BridgeStore::decode(store.snapshot()).map_err(|_| -60)?
    };
    // Both nodes were initialized with the same controller-admin ACL.
    let acl = controller.with_state(|state| {
        let f = state.fabrics.fabric(fabric).map_err(|_| -62)?;
        if state.fabrics.iter().count() != 1
            || f.node_id() != CONTROLLER_NODE
            || f.fabric_id() != FABRIC_ID
        {
            return Err(-62);
        }
        Ok(f.acl().to_vec())
    })?;
    drop(bridge);
    let bridge = make_node(&info, bridge_port);
    bridge.startup(bridge.kv(&mut restored)).map_err(|_| -61)?;
    if !bridge.with_state(|state| {
        state.fabrics.iter().count() == 1
            && !acl.is_empty()
            && state.fabrics.fabric(fabric).is_ok_and(|f| {
                f.node_id() == BRIDGE_NODE
                    && f.fabric_id() == FABRIC_ID
                    && f.acl() == acl.as_slice()
            })
    }) {
        return Err(-62);
    }
    let compressed_fabric_id = controller
        .with_state(|s| s.fabrics.fabric(fabric).map(|f| f.compressed_fabric_id()))
        .map_err(|_| -62)?;
    let target = rs_matter::transport::network::MatterRemoteService::Operational {
        compressed_fabric_id,
        node_id: BRIDGE_NODE,
    };
    let address = Box::pin(crate::bridge_mdns::discover(
        &bridge,
        &controller,
        &crypto,
        target,
        bridge_port,
    ))
    .await?;
    let mut random = crypto.rand().map_err(|_| -2)?;
    if entries.is_empty() || entries.len() > crate::MAX_LAMPS {
        return Err(-9);
    }
    let (leaves, powers): (Vec<_>, Vec<_>) = entries
        .into_iter()
        .map(|(leaf, b)| (leaf, BridgeOnOff::new(Dataver::new_rand(&mut random), b)))
        .unzip();
    for (i, leaf) in leaves.iter().enumerate() {
        if !(2..u16::MAX).contains(&leaf.endpoint)
            || leaves[..i]
                .iter()
                .any(|other| other.endpoint == leaf.endpoint || other.unique_id == leaf.unique_id)
        {
            return Err(-9);
        }
    }
    let endpoints = make_endpoints(&leaves, false);
    let mut buffers = Box::<LoopbackBuffers>::new_uninit();
    buffers.init_with(LoopbackBuffers::init());
    // Both large protocol pools are initialized directly in their heap slots.
    let buffers = unsafe { buffers.assume_init() };
    let mut state = Box::<LoopbackState>::new_uninit();
    state.init_with(LoopbackState::init());
    let state = unsafe { state.assume_init() };
    let storage = bridge.kv(restored);
    let model = InteractionModel::new(
        &bridge,
        &crypto,
        &*buffers,
        data_model(&bridge, random, &powers, &endpoints, &leaves),
        &storage,
        &*state,
    );
    let responder = DefaultResponder::new(&model);
    let bridge_net = Udp(bridge_fd);
    let controller_net = Udp(controller_fd);
    let watched: Vec<_> = leaves
        .iter()
        .map(|l| (l.endpoint, l.dimmable, l.white || l.xy))
        .collect();
    let reports = crate::bridge_reports::publish(&model, &watched, &powers);
    let bridge_runtime = select3(
        Box::pin(bridge.run(&crypto, bridge_net, bridge_net, NoNetwork)),
        Box::pin(responder.run::<1, 1>()),
        Box::pin(select(model.run(), reports).coalesce()),
    )
    .coalesce();
    let controller_runtime =
        Box::pin(controller.run(&crypto, controller_net, controller_net, NoNetwork));
    let assertions = Box::pin(async {
        check_contract(&controller, &crypto, fabric, address, &leaves).await?;
        // Test the production stop path against the remote session table.
        // A successful local send alone does not establish peer cleanup.
        let connected = || {
            bridge.transport().with_sessions(|sessions| {
                sessions.iter().any(|s| {
                    matches!(
                        s.get_session_mode(),
                        rs_matter::transport::session::SessionMode::Case { .. }
                    ) && s.get_local_fabric_idx() == fabric.get()
                        && s.get_peer_node_id() == Some(CONTROLLER_NODE)
                })
            })
        };
        if !connected() {
            return Err(-73);
        }
        if crate::matter::close_operational_sessions(&controller, &crypto, fabric).await != (1, 1) {
            return Err(-74);
        }
        let removed = async {
            while connected() {
                Timer::after_millis(10).await;
            }
        };
        match select(removed, Timer::after_millis(750)).await {
            Either::First(()) => Ok(()),
            Either::Second(()) => Err(-75),
        }
    });
    let runtime = Box::pin(select3(bridge_runtime, controller_runtime, assertions));
    match select(runtime, Timer::after(Duration::from_secs(30))).await {
        Either::First(rs_matter::utils::futures::Either3::Third(result)) => result,
        Either::First(_) => Err(-3),
        Either::Second(()) => Err(-8),
    }
}

async fn read_xy(
    controller: &Matter<'_>,
    crypto: &impl Crypto,
    fabric: core::num::NonZeroU8,
    ep: u16,
) -> Result<(u16, u16), Error> {
    let ex = || Exchange::initiate(controller, crypto, fabric, BRIDGE_NODE);
    Ok((
        ex().await?.color_control().current_x_read(ep).await?,
        ex().await?.color_control().current_y_read(ep).await?,
    ))
}

async fn check_contract(
    controller: &Matter<'_>,
    crypto: &impl Crypto,
    fabric: core::num::NonZeroU8,
    discovered: SocketAddr,
    leaves: &[ProbeLeaf<'_>],
) -> Result<(), i32> {
    use basic::BridgedDeviceBasicInformationClient;
    let address = Address::Udp(discovered);
    let bootstrap = Exchange::initiate_plaintext(controller.transport(), crypto, address)
        .await
        .map_err(|_| -4)?;
    CaseInitiator::perform(controller, bootstrap, crypto, fabric, BRIDGE_NODE, None)
        .await
        .map_err(|_| -4)?;
    let exchange = || Exchange::initiate(controller, crypto, fabric, BRIDGE_NODE);
    let parts = exchange()
        .await
        .map_err(|_| -5)?
        .descriptor()
        .parts_list_read_with(AGGREGATOR, |value| -> Result<Vec<_>, Error> {
            Ok(value?.iter().collect::<Result<Vec<_>, _>>()?)
        })
        .await
        .map_err(|_| -5)?
        .map_err(|_| -5)?;

    if !parts.iter().copied().eq(leaves.iter().map(|l| l.endpoint)) {
        return Err(-5);
    }
    for leaf in leaves {
        let descriptor = async {
            let types = exchange()
                .await?
                .descriptor()
                .device_type_list_read_with(leaf.endpoint, |value| -> Result<Vec<_>, Error> {
                    Ok(value?
                        .iter()
                        .map(|kind| {
                            let kind = kind?;
                            Ok::<_, Error>((kind.device_type()?, kind.revision()?))
                        })
                        .collect::<Result<Vec<_>, _>>()?)
                })
                .await??;
            let primary = match (leaf.dimmable, leaf.xy, leaf.white) {
                (true, true, true) => DEV_TYPE_EXTENDED_COLOR_LIGHT,
                (true, false, true) => DEV_TYPE_COLOR_TEMPERATURE_LIGHT,
                (true, _, false) => DEV_TYPE_DIMMABLE_LIGHT,
                (false, false, false) => DEV_TYPE_ON_OFF_PLUG_IN_UNIT,
                _ => return Ok::<_, Error>(false),
            };
            let expected =
                [primary, DEV_TYPE_BRIDGED_NODE].map(|kind| (u32::from(kind.dtype), kind.drev));
            let servers = exchange()
                .await?
                .descriptor()
                .server_list_read_with(leaf.endpoint, |value| -> Result<Vec<_>, Error> {
                    Ok(value?.iter().collect::<Result<Vec<_>, _>>()?)
                })
                .await??;
            let color = leaf.white || leaf.xy;
            Ok::<_, Error>(
                types == expected
                    && servers.len() == 3 + usize::from(leaf.dimmable) + usize::from(color)
                    && servers.contains(&desc::DescHandler::CLUSTER.id)
                    && servers.contains(&BDBI_CLUSTER.id)
                    && servers.contains(&ON_OFF_CLUSTER.id)
                    && servers.contains(&LEVEL_CLUSTER.id) == leaf.dimmable
                    && servers.contains(&COLOR_CLUSTER.id) == color,
            )
        };
        if !descriptor.await.map_err(|_| -5)? {
            return Err(-5);
        }
        let identity = async {
            let reachable = exchange()
                .await?
                .bridged_device_basic_information()
                .reachable_read(leaf.endpoint)
                .await?;
            let id_matches = exchange()
                .await?
                .bridged_device_basic_information()
                .unique_id_read_with(leaf.endpoint, |value| {
                    value.map(|value| value == leaf.unique_id)
                })
                .await??;
            Ok::<_, Error>(reachable && id_matches)
        };
        if !identity.await.map_err(|_| -6)? {
            return Err(-6);
        }
        let on_off = async {
            let initial = exchange()
                .await?
                .on_off()
                .on_off_read(leaf.endpoint)
                .await?;
            let Some(backend) = leaf.synthetic_backend else {
                return Ok::<_, Error>(true);
            };
            exchange().await?.on_off().toggle(leaf.endpoint).await?;
            let toggled = exchange()
                .await?
                .on_off()
                .on_off_read(leaf.endpoint)
                .await?;
            if !backend.on.load(Ordering::Relaxed)
                || leaves.iter().any(|other| {
                    other.endpoint != leaf.endpoint
                        && other
                            .synthetic_backend
                            .is_some_and(|b| b.on.load(Ordering::Relaxed))
                })
            {
                return Ok(false);
            }
            // Simulate a Set that did not achieve the requested physical state.
            backend.mismatch_next_write.store(true, Ordering::Relaxed);
            let mismatch_reported = exchange().await?.on_off().off(leaf.endpoint).await.is_err();
            let value_after_mismatch = exchange()
                .await?
                .on_off()
                .on_off_read(leaf.endpoint)
                .await?;
            exchange().await?.on_off().off(leaf.endpoint).await?;
            let recovered = !exchange()
                .await?
                .on_off()
                .on_off_read(leaf.endpoint)
                .await?;
            Ok::<_, Error>(
                !initial && toggled && mismatch_reported && value_after_mismatch && recovered,
            )
        };
        if !on_off.await.map_err(|_| -7)? {
            return Err(-7);
        }
        if leaf.dimmable {
            let read = || async {
                exchange()
                    .await?
                    .level_control()
                    .current_level_read(leaf.endpoint)
                    .await?
                    .into_option()
                    .ok_or_else(|| Error::from(ErrorCode::InvalidData))
            };
            let initial = read().await.map_err(|_| -11)?;
            if let Some(backend) = leaf.synthetic_backend {
                let set = |target: u8, transition_ds: u16| async move {
                    let options = level_control::OptionsBitmap::empty();
                    exchange()
                        .await?
                        .level_control()
                        .move_to_level_with_on_off(leaf.endpoint, |r| {
                            r.level(target)?
                                .transition_time(Nullable::some(transition_ds))?
                                .options_mask(options)?
                                .options_override(options)?
                                .end()
                        })
                        .await
                };
                let dim = |target: u8, transition_ds: u16| async move {
                    let options = level_control::OptionsBitmap::empty();
                    exchange()
                        .await?
                        .level_control()
                        .move_to_level(leaf.endpoint, |r| {
                            r.level(target)?
                                .transition_time(Nullable::some(transition_ds))?
                                .options_mask(options)?
                                .options_override(options)?
                                .end()
                        })
                        .await
                };
                if dim(123, 2).await.is_err()
                    || backend.on.load(Ordering::Relaxed)
                    || read().await.ok() != Some(initial)
                {
                    return Err(-70);
                }
                if initial != 64
                    || set(100, 11).await.is_ok()
                    || set(0, 2).await.is_ok()
                    || set(255, 2).await.is_ok()
                    || read().await.ok() != Some(initial)
                {
                    return Err(-12);
                }
                backend.mismatch_next_write.store(true, Ordering::Relaxed);
                if set(96, 2).await.is_ok() || read().await.ok() != Some(initial) {
                    return Err(-13);
                }
                set(143, 0).await.map_err(|_| -14)?;
                if backend.transition_ds.load(Ordering::Relaxed) != 0
                    || read().await.ok() != Some(143)
                    || !exchange()
                        .await
                        .map_err(|_| -15)?
                        .on_off()
                        .on_off_read(leaf.endpoint)
                        .await
                        .map_err(|_| -15)?
                {
                    return Err(-15);
                }
                set(73, 10).await.map_err(|_| -16)?;
                if backend.transition_ds.load(Ordering::Relaxed) != 10
                    || read().await.ok() != Some(73)
                {
                    return Err(-16);
                }
                backend.mismatch_next_write.store(true, Ordering::Relaxed);
                if dim(121, 3).await.is_ok() || read().await.ok() != Some(73) {
                    return Err(-71);
                }
                if dim(121, 3).await.is_err()
                    || read().await.ok() != Some(121)
                    || backend.transition_ds.load(Ordering::Relaxed) != 3
                    || !backend.on.load(Ordering::Relaxed)
                {
                    return Err(-72);
                }
                // WithOnOff powered this leaf. Color tests switch it off after
                // their writes, but a level-only light has no color test.
                if !leaf.white && !leaf.xy {
                    exchange()
                        .await
                        .map_err(|_| -69)?
                        .on_off()
                        .off(leaf.endpoint)
                        .await
                        .map_err(|_| -69)?;
                    if backend.on.load(Ordering::Relaxed) {
                        return Err(-69);
                    }
                }
            }
        }
        if leaf.white || leaf.xy {
            let expected = match (leaf.white, leaf.xy) {
                (true, true) => {
                    color_control::ColorCapabilitiesBitmap::XY
                        | color_control::ColorCapabilitiesBitmap::COLOR_TEMPERATURE
                }
                (true, false) => color_control::ColorCapabilitiesBitmap::COLOR_TEMPERATURE,
                _ => color_control::ColorCapabilitiesBitmap::XY,
            };
            let observed = async {
                let client = exchange()
                    .await?
                    .color_control()
                    .color_capabilities_read(leaf.endpoint)
                    .await?;
                let mode = exchange()
                    .await?
                    .color_control()
                    .color_mode_read(leaf.endpoint)
                    .await?;
                let features = exchange()
                    .await?
                    .color_control()
                    .feature_map_read(leaf.endpoint)
                    .await?;
                let remaining = exchange()
                    .await?
                    .color_control()
                    .remaining_time_read(leaf.endpoint)
                    .await?;
                Ok::<_, Error>((client, mode, features, remaining))
            }
            .await
            .map_err(|_| -27)?;
            if observed.0 != expected || observed.2 != u32::from(expected.bits()) || observed.3 != 0
            {
                return Err(-27);
            }
            if observed.1 == color_control::ColorModeEnum::CurrentXAndCurrentY && leaf.xy {
                let (x, y) = read_xy(controller, crypto, fabric, leaf.endpoint)
                    .await
                    .map_err(|_| -28)?;
                if !Reading::default().accepts(Target::Xy(x, y), true) {
                    return Err(-28);
                }
            } else if observed.1 != color_control::ColorModeEnum::ColorTemperatureMireds
                || !leaf.white
            {
                return Err(-29);
            }
        }
        if leaf.white {
            let read = || async {
                exchange()
                    .await?
                    .color_control()
                    .color_temperature_mireds_read(leaf.endpoint)
                    .await
            };
            let details = async {
                let min = exchange()
                    .await?
                    .color_control()
                    .color_temp_physical_min_mireds_read(leaf.endpoint)
                    .await?;
                let max = exchange()
                    .await?
                    .color_control()
                    .color_temp_physical_max_mireds_read(leaf.endpoint)
                    .await?;
                let mode = exchange()
                    .await?
                    .color_control()
                    .color_mode_read(leaf.endpoint)
                    .await?;
                Ok::<_, Error>((min, max, read().await?, mode))
            };
            let (min, max, initial, mode) = details.await.map_err(|_| -17)?;
            if min == 0
                || max > 65279
                || min > max
                || (mode == color_control::ColorModeEnum::ColorTemperatureMireds
                    && !(min..=max).contains(&initial))
            {
                return Err(-18);
            }
            if let Some(backend) = leaf.synthetic_backend {
                let set = |target: u16, ds: u16| async move {
                    let opts = color_control::OptionsBitmap::empty();
                    exchange()
                        .await?
                        .color_control()
                        .move_to_color_temperature(leaf.endpoint, |r| {
                            r.color_temperature_mireds(target)?
                                .transition_time(ds)?
                                .options_mask(opts)?
                                .options_override(opts)?
                                .end()
                        })
                        .await
                };
                if (min, max, initial) != (211, 413, 310)
                    || set(210, 0).await.is_ok()
                    || set(414, 0).await.is_ok()
                    || set(300, 11).await.is_ok()
                    || read().await.ok() != Some(initial)
                {
                    return Err(-19);
                }
                backend.mismatch_next_write.store(true, Ordering::Relaxed);
                if set(340, 2).await.is_ok() || read().await.ok() != Some(initial) {
                    return Err(-20);
                }
                for (target, ds) in [(min, 0), (max, 10)] {
                    set(target, ds).await.map_err(|_| -21)?;
                    if read().await.ok() != Some(target)
                        || backend.transition_ds.load(Ordering::Relaxed) != ds as u8
                    {
                        return Err(-22);
                    }
                }
                let xy = |x: u16, y: u16, ds: u16| async move {
                    let opts = color_control::OptionsBitmap::empty();
                    exchange()
                        .await?
                        .color_control()
                        .move_to_color(leaf.endpoint, |r| {
                            r.color_x(x)?
                                .color_y(y)?
                                .transition_time(ds)?
                                .options_mask(opts)?
                                .options_override(opts)?
                                .end()
                        })
                        .await
                };
                if leaf.xy {
                    let mode = || async {
                        exchange()
                            .await?
                            .color_control()
                            .color_mode_read(leaf.endpoint)
                            .await
                    };
                    if xy(0, 0, 0).await.is_ok()
                        || xy(33000, 33000, 0).await.is_ok()
                        || xy(30000, 20000, 11).await.is_ok()
                    {
                        return Err(-30);
                    }
                    backend.mismatch_next_write.store(true, Ordering::Relaxed);
                    if xy(30000, 20000, 0).await.is_ok()
                        || mode().await.ok()
                            != Some(color_control::ColorModeEnum::ColorTemperatureMireds)
                    {
                        return Err(-31);
                    }
                    xy(30000, 20000, 3).await.map_err(|_| -32)?;
                    if mode().await.ok() != Some(color_control::ColorModeEnum::CurrentXAndCurrentY)
                        || read_xy(controller, crypto, fabric, leaf.endpoint)
                            .await
                            .ok()
                            != Some((30000, 20000))
                        || backend.transition_ds.load(Ordering::Relaxed) != 3
                        || read().await.ok() != Some(0)
                    {
                        return Err(-33);
                    }
                    set(max, 0).await.map_err(|_| -34)?;
                    if mode().await.ok()
                        != Some(color_control::ColorModeEnum::ColorTemperatureMireds)
                        || read().await.ok() != Some(max)
                    {
                        return Err(-35);
                    }
                } else if xy(30000, 20000, 0).await.is_ok() || read().await.ok() != Some(max) {
                    return Err(-68);
                }
                exchange()
                    .await
                    .map_err(|_| -23)?
                    .on_off()
                    .off(leaf.endpoint)
                    .await
                    .map_err(|_| -23)?;
                if leaf.xy {
                    xy(16000, 22000, 2).await.map_err(|_| -36)?;
                }
                set(300, 2).await.map_err(|_| -24)?;
                if read().await.ok() != Some(max) || backend.on.load(Ordering::Relaxed) {
                    return Err(-25);
                }
            }
        }
    }
    if let Some(backend) = leaves[0].synthetic_backend {
        check_reports(controller, crypto, fabric, backend).await?;
    }
    Ok(())
}

/// The caller owns the two IPv6 loopback sockets and must provide hardware
/// entropy by keeping Wi-Fi active for the lifetime of the test task.
#[unsafe(no_mangle)]
pub extern "C" fn lh_matter_bridge_self_test(
    bridge_fd: i32,
    bridge_port: u16,
    controller_fd: i32,
    mode: u8,
) -> i32 {
    if mode > 2 {
        return -1;
    }
    if bridge_fd < 0 || controller_fd < 0 || bridge_fd == controller_fd || bridge_port == 0 {
        return -1;
    }
    block_on(Box::pin(synthetic(
        bridge_fd,
        bridge_port,
        controller_fd,
        mode,
    )))
}

async fn synthetic(bridge_fd: i32, bridge_port: u16, controller_fd: i32, mode: u8) -> i32 {
    let backend = RamOnOff {
        level: AtomicU8::new(64),
        mired: AtomicU16::new(310),
        mode: AtomicU8::new(2),
        ..Default::default()
    };
    let leaf = ProbeLeaf {
        endpoint: LIGHT,
        dimmable: true,
        white: true,
        xy: true,
        unique_id: UNIQUE_ID,
        synthetic_backend: Some(&backend),
    };
    let extras: [RamOnOff; 5] = core::array::from_fn(|_| RamOnOff {
        level: AtomicU8::new(64),
        mired: AtomicU16::new(310),
        mode: AtomicU8::new(2),
        ..Default::default()
    });
    let mut entries = alloc::vec![(leaf, &backend)];
    for ((id, name), extra) in [
        (7, "probe-a"),
        (29, "probe-b"),
        (250, "probe-c"),
        (1750, "probe-d"),
        (60000, "probe-e"),
    ]
    .into_iter()
    .zip(&extras)
    {
        entries.push((
            ProbeLeaf {
                endpoint: id,
                white: id == 7,
                xy: false,
                dimmable: matches!(id, 7 | 29 | 250),
                unique_id: name,
                synthetic_backend: Some(extra),
            },
            extra,
        ));
    }
    Box::pin(run_loopback(
        mode,
        bridge_fd,
        bridge_port,
        controller_fd,
        entries,
    ))
    .await
    .err()
    .unwrap_or(0)
}

/// The caller supplies live Wi-Fi entropy, privately bound IPv6 loopback
/// sockets, and exclusive access to the configured Zigbee probe.
///
/// # Safety
/// `role` points to `role_len` initialized bytes for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_matter_bridge_zigbee_test(
    bridge_fd: i32,
    bridge_port: u16,
    controller_fd: i32,
    role: *const u8,
    role_len: usize,
) -> i32 {
    if bridge_fd < 0
        || controller_fd < 0
        || bridge_fd == controller_fd
        || bridge_port == 0
        || role.is_null()
        || !(1..=40).contains(&role_len)
    {
        return -1;
    }
    let Ok(role) = core::str::from_utf8(unsafe { core::slice::from_raw_parts(role, role_len) })
    else {
        return -1;
    };
    block_on(Box::pin(physical(
        bridge_fd,
        bridge_port,
        controller_fd,
        role,
        None,
        false,
    )))
}

async fn physical(
    bridge_fd: i32,
    bridge_port: u16,
    controller_fd: i32,
    role: &str,
    revision: Option<u64>,
    shared: bool,
) -> i32 {
    crate::bridge_zigbee::with_probe(role, revision, shared, async |selected| {
        let mut entries = Vec::with_capacity(selected.len());
        for (endpoint, backend) in selected {
            let xy = endpoint.profile == crate::config::Profile::Rgb;
            let white = if xy {
                backend.read_color().await.map_err(|_| -26)?.supports_ct()
            } else {
                endpoint.profile == crate::config::Profile::White
            };
            let leaf = ProbeLeaf {
                endpoint: endpoint.matter_endpoint,
                white,
                xy,
                dimmable: endpoint.profile != crate::config::Profile::Outlet,
                unique_id: &endpoint.unique_id,
                synthetic_backend: None,
            };
            entries.push((leaf, ReadOnly(backend)));
        }
        Box::pin(run_loopback(
            0,
            bridge_fd,
            bridge_port,
            controller_fd,
            entries,
        ))
        .await
    })
    .await
    .err()
    .unwrap_or(0)
}

// On a private CASE session, change the simulated lamp behind the bridge.
// An independent controller must get both transitions without polling.
async fn check_reports(
    controller: &Matter<'_>,
    crypto: &impl Crypto,
    fabric: core::num::NonZeroU8,
    backend: &RamOnOff,
) -> Result<(), i32> {
    use rs_matter::im::{
        AttrPath, AttrResp, GenericPath, IMStatusCode, ImClient, OpCode,
        PROTO_ID_INTERACTION_MODEL, ReportDataResp, StatusResp, SubscribeOutcome,
    };
    use rs_matter::tlv::{FromTLV, TLVElement};
    fn power(report: ReportDataResp<'_>) -> Result<(bool, u32), i32> {
        let reports = report.attr_reports.ok_or(-40)?;
        let mut iter = reports.iter();
        let Some(Ok(AttrResp::Data(d))) = iter.next() else {
            return Err(-41);
        };
        if iter.next().is_some()
            || d.path.endpoint != Some(LIGHT)
            || d.path.cluster != Some(ON_OFF_CLUSTER.id)
            || d.path.attr != Some(on_off::AttributeId::OnOff as _)
        {
            return Err(-42);
        }
        Ok((d.data.bool().map_err(|_| -43)?, d.data_ver.ok_or(-44)?))
    }
    Timer::after_millis(500).await;
    let paths = [AttrPath::from_gp(&GenericPath::new(
        Some(LIGHT),
        Some(ON_OFF_CLUSTER.id),
        Some(on_off::AttributeId::OnOff as _),
    ))];
    let exchange = Exchange::initiate(controller, crypto, fabric, BRIDGE_NODE)
        .await
        .map_err(|_| -37)?;
    let prime = exchange
        .subscribe_with(|b| {
            b.keep_subs(false)?
                .min_int_floor(0)?
                .max_int_ceil(60)?
                .attr_requests_from(&paths)?
                .fabric_filtered(true)?
                .end()
        })
        .await
        .map_err(|_| -38)?;
    let (initial, mut version) = power(prime.response().map_err(|_| -39)?)?;
    if initial {
        return Err(-45);
    }
    let SubscribeOutcome::Established(sub) = prime.complete().await.map_err(|_| -46)? else {
        return Err(-47);
    };
    for expected in [true, false] {
        backend.on.store(expected, Ordering::Relaxed);
        let mut inbound = embassy_time::with_timeout(
            Duration::from_secs(4),
            Exchange::accept(controller.transport()),
        )
        .await
        .map_err(|_| -48)?
        .map_err(|_| -49)?;
        let suppress = {
            let rx = inbound.recv().await.map_err(|_| -50)?;
            if rx.meta().proto_id != PROTO_ID_INTERACTION_MODEL
                || rx.meta().proto_opcode != OpCode::ReportData as u8
            {
                return Err(-51);
            }
            let report =
                ReportDataResp::from_tlv(&TLVElement::new(rx.payload())).map_err(|_| -52)?;
            if report.subscription_id != Some(sub.subscription_id)
                || report.more_chunks.unwrap_or(false)
            {
                return Err(-53);
            }
            let suppress = report.suppress_response.unwrap_or(false);
            let (on, next) = power(report)?;
            if on != expected || next == version {
                return Err(-54);
            }
            version = next;
            suppress
        };
        if !suppress {
            inbound
                .send_with(|_, buffer| {
                    StatusResp::write(buffer, IMStatusCode::Success)?;
                    Ok(Some(OpCode::StatusResponse.into()))
                })
                .await
                .map_err(|_| -55)?;
        }
        inbound.acknowledge().await.map_err(|_| -56)?;
    }
    Ok(())
}

unsafe extern "C" {
    fn lh_bridge_loopback_open(port: *mut u16) -> i32;
    fn lh_bridge_loopback_close(fd: i32);
}

pub(crate) struct LoopbackSocket(pub(crate) i32);
impl LoopbackSocket {
    pub(crate) fn bind() -> Result<(Self, u16), i32> {
        let mut port = 0;
        let fd = unsafe { lh_bridge_loopback_open(&mut port) };
        if fd < 0 {
            return Err(-63);
        }
        let socket = Self(fd);
        if port == 0 {
            return Err(-63);
        }
        Ok((socket, port))
    }
}
impl Drop for LoopbackSocket {
    fn drop(&mut self) {
        unsafe { lh_bridge_loopback_close(self.0) }
    }
}

// Dropping this future on Wi-Fi loss or user cancellation also drops both
// private sockets. It shares the controller's clock, never its credentials.
pub(crate) async fn alongside_controller(revision: Option<u64>, shared: bool) -> i32 {
    let mut port = 0;
    let bridge = LoopbackSocket(unsafe { lh_bridge_loopback_open(&mut port) });
    if bridge.0 < 0 || port == 0 {
        return -57;
    }
    let client = LoopbackSocket(unsafe { lh_bridge_loopback_open(core::ptr::null_mut()) });
    if client.0 < 0 {
        return -58;
    }
    match revision {
        Some(rev) => {
            Box::pin(physical(
                bridge.0,
                port,
                client.0,
                "--all",
                Some(rev),
                shared,
            ))
            .await
        }
        None => Box::pin(synthetic(bridge.0, port, client.0, 0)).await,
    }
}

#[path="bridge_service.rs"]
pub(crate) mod service;
