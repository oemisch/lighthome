// Uses the library's device and pre-provisioned CASE public APIs. The two
// nodes get their own ephemeral operational keys on a synthetic test fabric.
mod mdns;

use std::net::{Ipv6Addr, SocketAddrV6, UdpSocket};

use async_io::{Async as AsyncSocket, Timer};
use rand_core::Rng;
use rs_matter::cert::{MAX_CERT_TLV_AND_ASN1_LEN, r#gen::VALID_FOREVER};
use rs_matter::crypto::{
    CanonAeadKey, CanonPkcSecretKey, Crypto, SecretKey, SigningSecretKey, test_only_crypto,
};
use rs_matter::dm::clusters::app::on_off::{
    self, OnOffClient, OnOffHooks, test::TestOnOffDeviceLogic,
};
use rs_matter::dm::clusters::decl::bridged_device_basic_information as basic;
use rs_matter::dm::clusters::desc::{self, ClusterHandler as _, DescriptorClient};
use rs_matter::dm::devices::{
    DEV_TYPE_AGGREGATOR, DEV_TYPE_BRIDGED_NODE, DEV_TYPE_ON_OFF_LIGHT,
    test::{TEST_DEV_ATT, TEST_DEV_COMM, TEST_DEV_DET},
};
use rs_matter::dm::{
    Async, Cluster, DataModel, Dataver, Endpoint, InvokeContext, Node, ReadContext, endpoints,
};
use rs_matter::error::{Error, ErrorCode};
use rs_matter::im::{
    InteractionModel, InteractionModelState, subscriptions::DEFAULT_MAX_SUBSCRIPTIONS,
};
use rs_matter::onboard::{cac::RcacGenerator, noc::NocGenerator};
use rs_matter::persist::DummyKvBlobStore;
use rs_matter::respond::DefaultResponder;
use rs_matter::sc::{ExchangeInitiator as _, case::CaseInitiator};
use rs_matter::tlv::{TLVBuilderParent, Utf8StrBuilder};
use rs_matter::transport::{
    MatterBuffers,
    exchange::Exchange,
    network::{Address, MatterRemoteService, NoNetwork},
};
use rs_matter::utils::futures::{Coalesce, Either, Either3, select, select3};
use rs_matter::{Matter, clusters, devices, root_endpoint};

const AGGREGATOR: u16 = 1;
const LIGHT: u16 = 2;
const FABRIC_ID: u64 = 123;
const BRIDGE_NODE: u64 = 200;
const CONTROLLER_NODE: u64 = 100;
const UNIQUE_ID: &str = "lighthome-bridge-probe-light";

struct BridgedInfo(Dataver);

impl basic::ClusterHandler for BridgedInfo {
    const CLUSTER: Cluster<'static> = basic::FULL_CLUSTER
        .with_attrs(|attribute, _, _| {
            matches!(
                basic::AttributeId::try_from(attribute.id),
                Ok(basic::AttributeId::Reachable | basic::AttributeId::UniqueID)
            )
        })
        .with_cmds(|_, _, _| false)
        .with_events(|_, _, _| false);

    fn dataver(&self) -> u32 {
        self.0.get()
    }
    fn dataver_changed(&self) {
        self.0.changed();
    }
    fn reachable(&self, _ctx: impl ReadContext) -> Result<bool, Error> {
        Ok(true)
    }

    fn unique_id<P: TLVBuilderParent>(
        &self,
        _ctx: impl ReadContext,
        builder: Utf8StrBuilder<P>,
    ) -> Result<P, Error> {
        Ok(builder.set(UNIQUE_ID)?)
    }

    fn handle_keep_active(
        &self,
        _ctx: impl InvokeContext,
        _request: basic::KeepActiveRequest<'_>,
    ) -> Result<(), Error> {
        Err(ErrorCode::CommandNotFound.into())
    }
}

const NODE: Node<'static> = Node {
    endpoints: &[
        root_endpoint!(eth),
        Endpoint::new(
            AGGREGATOR,
            devices!(DEV_TYPE_AGGREGATOR),
            clusters!(desc::DescHandler::CLUSTER),
        ),
        Endpoint::new(
            LIGHT,
            devices!(DEV_TYPE_ON_OFF_LIGHT, DEV_TYPE_BRIDGED_NODE),
            clusters!(
                desc::DescHandler::CLUSTER,
                <BridgedInfo as basic::ClusterHandler>::CLUSTER,
                TestOnOffDeviceLogic::CLUSTER
            ),
        ),
    ],
};

fn data_model<'a>(
    bridge: &'a Matter<'a>,
    mut random: impl Rng + Copy,
    light: &'a on_off::OnOffHandler<'a, TestOnOffDeviceLogic, on_off::NoLevelControl>,
) -> impl DataModel + 'a {
    let aggregator = desc::DescHandler::new_aggregator(Dataver::new_rand(&mut random));
    let leaf = desc::DescHandler::new(Dataver::new_rand(&mut random));
    let information = BridgedInfo(Dataver::new_rand(&mut random));
    (
        NODE,
        endpoints::EthSysHandlerBuilder::new()
            .build(bridge, random)
            .chain(
                |e, c| e == AGGREGATOR && c == desc::DescHandler::CLUSTER.id,
                Async(aggregator.adapt()),
            )
            .chain(
                |e, c| e == LIGHT && c == desc::DescHandler::CLUSTER.id,
                Async(leaf.adapt()),
            )
            .chain(
                |e, c| e == LIGHT && c == basic::FULL_CLUSTER.id,
                Async(basic::HandlerAdaptor(information)),
            )
            .chain(
                |e, c| e == LIGHT && c == TestOnOffDeviceLogic::CLUSTER.id,
                Async(on_off::HandlerAdaptor(light)),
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

#[test]
fn separate_controller_enumerates_and_switches_bridged_light_over_case() {
    // The pinned library's host debug tests use a larger stack for IM futures.
    std::thread::Builder::new()
        .stack_size(12 * 1024 * 1024)
        .spawn(|| {
            futures_lite::future::block_on(async {
                match select(
                    test_bridge(),
                    Timer::after(std::time::Duration::from_secs(30)),
                )
                .await
                {
                    Either::First(result) => result.unwrap(),
                    Either::Second(_) => panic!("bridge probe timed out"),
                }
            })
        })
        .unwrap()
        .join()
        .unwrap();
}

async fn test_bridge() -> Result<(), Error> {
    use basic::BridgedDeviceBasicInformationClient;

    let bind = SocketAddrV6::new(Ipv6Addr::LOCALHOST, 0, 0, 0);
    let bridge_socket = AsyncSocket::<UdpSocket>::bind(bind)?;
    let controller_socket = AsyncSocket::<UdpSocket>::bind(bind)?;
    let bridge_address = bridge_socket.get_ref().local_addr()?;
    let bridge = Matter::new(
        &TEST_DEV_DET,
        TEST_DEV_COMM,
        &TEST_DEV_ATT,
        bridge_address.port(),
    );
    let controller = Matter::new(&TEST_DEV_DET, TEST_DEV_COMM, &TEST_DEV_ATT, 0);
    let crypto = test_only_crypto();
    let service = |compressed_fabric_id| MatterRemoteService::Operational {
        compressed_fabric_id,
        node_id: BRIDGE_NODE,
    };
    bridge.mdns_services(|_| panic!("unexpected service before commissioning"))?;
    assert!(
        mdns::resolve(
            &bridge,
            &controller,
            &crypto,
            Ipv6Addr::LOCALHOST,
            service(1)
        )
        .await?
        .is_empty()
    );
    let fabric = install_fabric(&crypto, &bridge, &controller)?;
    let id =
        controller.with_state(|s| s.fabrics.fabric(fabric).map(|f| f.compressed_fabric_id()))?;
    assert!(
        mdns::resolve(
            &bridge,
            &controller,
            &crypto,
            Ipv6Addr::LOCALHOST,
            service(id ^ 1)
        )
        .await?
        .is_empty()
    );
    let old_ip = "2001:db8::42".parse::<Ipv6Addr>().unwrap();
    let old = mdns::resolve(&bridge, &controller, &crypto, old_ip, service(id)).await?;
    assert_eq!(
        old,
        [std::net::SocketAddr::from((old_ip, bridge_address.port()))]
    );
    let current = mdns::resolve(
        &bridge,
        &controller,
        &crypto,
        Ipv6Addr::LOCALHOST,
        service(id),
    )
    .await?;
    assert_eq!(current, [bridge_address]);
    let mut random = crypto.rand()?;
    let light = on_off::OnOffHandler::new_standalone(
        Dataver::new_rand(&mut random),
        LIGHT,
        rs_matter::persist::VENDOR_KEYS_START,
        TestOnOffDeviceLogic::new(false),
    );
    let buffers: MatterBuffers = MatterBuffers::new();
    let state: InteractionModelState<DEFAULT_MAX_SUBSCRIPTIONS, 0> = InteractionModelState::new();
    let storage = bridge.kv(DummyKvBlobStore);
    let model = InteractionModel::new(
        &bridge,
        &crypto,
        &buffers,
        data_model(&bridge, random, &light),
        &storage,
        &state,
    );
    let responder = DefaultResponder::new(&model);
    let bridge_runtime = select3(
        bridge.run(&crypto, &bridge_socket, &bridge_socket, NoNetwork),
        responder.run::<4, 4>(),
        model.run(),
    )
    .coalesce();
    let controller_runtime =
        controller.run(&crypto, &controller_socket, &controller_socket, NoNetwork);
    let assertions = async {
        let bootstrap =
            Exchange::initiate_plaintext(controller.transport(), &crypto, Address::Udp(current[0]))
                .await?;
        CaseInitiator::perform(&controller, bootstrap, &crypto, fabric, BRIDGE_NODE, None).await?;
        let exchange = || Exchange::initiate(&controller, &crypto, fabric, BRIDGE_NODE);
        let parts = exchange()
            .await?
            .descriptor()
            .parts_list_read_with(AGGREGATOR, |value| -> Result<Vec<_>, Error> {
                Ok(value?.iter().collect::<Result<Vec<_>, _>>()?)
            })
            .await??;
        assert_eq!(parts, [LIGHT]);
        let device_types = exchange()
            .await?
            .descriptor()
            .device_type_list_read_with(LIGHT, |value| -> Result<Vec<_>, Error> {
                Ok(value?
                    .iter()
                    .map(|kind| kind?.device_type())
                    .collect::<Result<Vec<_>, _>>()?)
            })
            .await??;
        assert!(device_types.contains(&u32::from(DEV_TYPE_BRIDGED_NODE.dtype)));
        assert!(device_types.contains(&u32::from(DEV_TYPE_ON_OFF_LIGHT.dtype)));
        assert!(
            exchange()
                .await?
                .bridged_device_basic_information()
                .reachable_read(LIGHT)
                .await?
        );
        let identity_matches = exchange()
            .await?
            .bridged_device_basic_information()
            .unique_id_read_with(LIGHT, |value| value.map(|value| value == UNIQUE_ID))
            .await??;
        assert!(identity_matches);
        assert!(!exchange().await?.on_off().on_off_read(LIGHT).await?);
        exchange().await?.on_off().toggle(LIGHT).await?;
        assert!(exchange().await?.on_off().on_off_read(LIGHT).await?);
        Ok(())
    };
    match select3(bridge_runtime, controller_runtime, assertions).await {
        Either3::Third(result) => result,
        Either3::First(result) | Either3::Second(result) => {
            result.and(Err(ErrorCode::Failure.into()))
        }
    }
}
