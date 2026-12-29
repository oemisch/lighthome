use crate::service::{LampConfig, MatterService};
use async_io::{Async, Timer};
use badlicht::{ColorProfile, Command, Controller};
use lighthome_capabilities::{Action, group_power};
use rs_matter::clusters::desc::DescriptorClient as _;
use rs_matter::dm::clusters::app::color_control::{
    self, ColorCapabilitiesBitmap as Cap, ColorControlClient as _,
};
use rs_matter::dm::clusters::app::{
    level_control, level_control::LevelControlClient as _, on_off::OnOffClient as _,
};
use rs_matter::error::{Error, ErrorCode};
use rs_matter::im::{AttrPath, GenericPath, ImClient, ImReadChunk, ReportDataResp};
use rs_matter::sc::case::CaseInitiator;
use rs_matter::tlv::Nullable;
use rs_matter::transport::{
    exchange::Exchange,
    network::{Address, NoNetwork},
    session::SessionMode,
};
use rs_matter::utils::futures::{Either, select};
use rs_matter::{Matter, crypto::Crypto};
use std::cell::{Cell, RefCell};
use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::future::{Future, poll_fn};
use std::net::{SocketAddr, UdpSocket};
use std::num::NonZeroU8;
use std::pin::Pin;
use std::task::{Poll, Waker};
use std::time::{Duration, Instant};

struct Lamp {
    config: LampConfig,
    peer: u64,
    address: SocketAddr,
    endpoint: Option<u16>,
    capabilities: Option<Cap>,
    temperature_bounds: Option<(u16, u16)>,
    single_attribute_reads: bool,
    controller: Controller,
    online: bool,
}

struct Client<'a, C> {
    matter: &'a Matter<'a>,
    crypto: &'a C,
    fabric: NonZeroU8,
}

#[derive(Default)]
struct LampReading {
    on: Option<bool>,
    level: Option<u8>,
    temperature: Option<u16>,
    mode: Option<color_control::ColorModeEnum>,
}

impl LampReading {
    fn merge(
        &mut self,
        response: &ReportDataResp<'_>,
        endpoint: u16,
        temperature: bool,
        mode: bool,
    ) -> Result<(), Error> {
        macro_rules! read_attribute {
            ($slot:ident, $ty:ty, $cluster:expr, $attr:expr) => {
                for (reported_endpoint, value) in response.attrs::<$ty>($cluster, $attr) {
                    if reported_endpoint == endpoint {
                        self.$slot = Some(value?);
                    }
                }
            };
        }
        read_attribute!(on, bool, 0x0006, 0);
        for (reported_endpoint, value) in response.attrs::<Nullable<u8>>(0x0008, 0) {
            if reported_endpoint == endpoint {
                self.level = value?.into_option();
            }
        }
        if temperature {
            read_attribute!(temperature, u16, 0x0300, 7);
        }
        if mode {
            read_attribute!(mode, color_control::ColorModeEnum, 0x0300, 8);
        }
        Ok(())
    }
}

async fn read_batched(
    exchange: impl ImClient,
    endpoint: u16,
    temperature: bool,
    mode: bool,
) -> Result<LampReading, Error> {
    let path = |cluster, attr| {
        AttrPath::from_gp(&GenericPath::new(Some(endpoint), Some(cluster), Some(attr)))
    };
    let paths = [
        path(0x0006, 0),
        path(0x0008, 0),
        path(0x0300, 7),
        path(0x0300, 8),
    ];
    let count = 2 + usize::from(temperature) + usize::from(mode);
    let mut chunk = exchange
        .read_with(|request| {
            request
                .attr_requests_from(&paths[..count])?
                .fabric_filtered(true)?
                .end()
        })
        .await?;
    let mut reading = LampReading::default();
    loop {
        reading.merge(&chunk.response()?, endpoint, temperature, mode)?;
        match chunk.complete().await? {
            Some(next) => chunk = next,
            None => break,
        }
    }
    if reading.on.is_none()
        || reading.level.is_none()
        || (temperature && reading.temperature.is_none())
        || (mode && reading.mode.is_none())
    {
        return Err(ErrorCode::Invalid.into());
    }
    Ok(reading)
}

impl<C: Crypto> Client<'_, C> {
    fn session(&self, peer: u64) -> Option<u32> {
        self.matter.transport().with_sessions(|sessions| {
            sessions
                .iter()
                .find(|session| {
                    matches!(session.get_session_mode(), SessionMode::Case { .. })
                        && session.get_local_fabric_idx() == self.fabric.get()
                        && session.get_peer_node_id() == Some(peer)
                })
                .map(|session| session.id())
        })
    }

    async fn connect(&self, peer: u64, address: SocketAddr) -> Result<u32, Error> {
        if let Some(session) = self.session(peer) {
            return Ok(session);
        }
        let exchange = Exchange::initiate_plaintext(
            self.matter.transport(),
            self.crypto,
            Address::Udp(address),
        )
        .await?;
        CaseInitiator::perform(self.matter, exchange, self.crypto, self.fabric, peer, None).await?;
        self.session(peer).ok_or_else(|| ErrorCode::NotFound.into())
    }

    fn exchange(&self, session: u32) -> Result<Exchange<'_>, Error> {
        Exchange::initiate_for_session(self.matter.transport(), self.crypto, session)
    }

    async fn endpoint(&self, session: u32, on_off_only: bool) -> Result<u16, Error> {
        let parts = self
            .exchange(session)?
            .descriptor()
            .parts_list_read_with(0, |list| {
                Ok::<_, Error>(list?.iter().collect::<Result<Vec<_>, _>>()?)
            })
            .await??;
        let mut selected = None;
        for endpoint in parts {
            let compatible = self
                .exchange(session)?
                .descriptor()
                .server_list_read_with(endpoint, |list| {
                    let mut on = false;
                    let mut level = false;
                    for cluster in list?.iter() {
                        match cluster? {
                            0x0006 => on = true,
                            0x0008 => level = true,
                            _ => {}
                        }
                    }
                    Ok::<_, Error>(on && (level || on_off_only))
                })
                .await??;
            if compatible && selected.replace(endpoint).is_some() {
                return Err(ErrorCode::Invalid.into());
            }
        }
        selected.ok_or_else(|| ErrorCode::NotFound.into())
    }

    async fn read(&self, session: u32, lamp: &mut Lamp) -> Result<(bool, u8, ColorProfile), Error> {
        let endpoint = match lamp.endpoint {
            Some(endpoint) => endpoint,
            None => {
                let endpoint = self.endpoint(session, lamp.config.on_off_only).await?;
                lamp.endpoint = Some(endpoint);
                endpoint
            }
        };
        if lamp.config.on_off_only {
            let on = self
                .exchange(session)?
                .on_off()
                .on_off_read(endpoint)
                .await?;
            return Ok((on, u8::from(on), ColorProfile::BrightnessOnly));
        }
        let capabilities = match lamp.capabilities {
            _ if lamp.config.external_color => Cap::empty(),
            Some(capabilities) => capabilities,
            None => {
                let capabilities = self
                    .exchange(session)?
                    .color_control()
                    .color_capabilities_read(endpoint)
                    .await
                    .unwrap_or_default();
                lamp.capabilities = Some(capabilities);
                capabilities
            }
        };
        let rgb = capabilities.intersects(Cap::XY | Cap::HUE_SATURATION);
        let temperature = capabilities.contains(Cap::COLOR_TEMPERATURE);
        let mode = rgb && temperature;
        let mut batched = None;
        if !lamp.single_attribute_reads {
            match select(
                read_batched(self.exchange(session)?, endpoint, temperature, mode),
                Timer::after(Duration::from_secs(2)),
            )
            .await
            {
                Either::First(Ok(reading)) => batched = Some(reading),
                _ => lamp.single_attribute_reads = true,
            }
        }
        let (on, level) = if let Some(reading) = &batched {
            (
                reading.on.ok_or(ErrorCode::Invalid)?,
                reading.level.ok_or(ErrorCode::Invalid)?,
            )
        } else {
            let on = self
                .exchange(session)?
                .on_off()
                .on_off_read(endpoint)
                .await?;
            let level = self
                .exchange(session)?
                .level_control()
                .current_level_read(endpoint)
                .await?
                .into_option()
                .ok_or(ErrorCode::Invalid)?;
            (on, level)
        };
        let mut white = None;
        if temperature {
            let (min, max) = match lamp.temperature_bounds {
                Some(range) => range,
                None => {
                    let min = self
                        .exchange(session)?
                        .color_control()
                        .color_temp_physical_min_mireds_read(endpoint)
                        .await
                        .ok()
                        .filter(|v| *v > 0)
                        .unwrap_or(333);
                    let max = self
                        .exchange(session)?
                        .color_control()
                        .color_temp_physical_max_mireds_read(endpoint)
                        .await
                        .ok()
                        .filter(|v| *v >= min)
                        .unwrap_or(454u16.max(min));
                    lamp.temperature_bounds = Some((min, max));
                    (min, max)
                }
            };
            let (current, color_mode) = if let Some(reading) = &batched {
                (reading.temperature.ok_or(ErrorCode::Invalid)?, reading.mode)
            } else {
                let current = self
                    .exchange(session)?
                    .color_control()
                    .color_temperature_mireds_read(endpoint)
                    .await?;
                let color_mode = if mode {
                    Some(
                        self.exchange(session)?
                            .color_control()
                            .color_mode_read(endpoint)
                            .await?,
                    )
                } else {
                    None
                };
                (current, color_mode)
            };
            let in_rgb = color_mode
                .is_some_and(|mode| mode != color_control::ColorModeEnum::ColorTemperatureMireds);
            white = Some((if in_rgb { 0 } else { current }, min, max));
        }
        let profile = if rgb {
            ColorProfile::Sunset { white, rgb: None }
        } else if let Some((mired, min, max)) = white {
            ColorProfile::White { mired, min, max }
        } else {
            ColorProfile::BrightnessOnly
        };
        Ok((on, level, profile))
    }

    async fn write(&self, session: u32, lamp: &Lamp, command: Command) -> Result<(), Error> {
        let endpoint = lamp.endpoint.ok_or(ErrorCode::NotFound)?;
        let exchange = self.exchange(session)?;
        let color = color_control::OptionsBitmap::empty();
        match command {
            Command::Power(true) => exchange.on_off().on(endpoint).await,
            Command::Power(false) => exchange.on_off().off(endpoint).await,
            Command::Level(level) if lamp.config.capability().supports(Action::Dim) => {
                let options = level_control::OptionsBitmap::empty();
                exchange
                    .level_control()
                    .move_to_level_with_on_off(endpoint, |request| {
                        request
                            .level(level)?
                            .transition_time(Nullable::some(0))?
                            .options_mask(options)?
                            .options_override(options)?
                            .end()
                    })
                    .await
            }
            // This preserves the outlet exclusion only; actual color support
            // is still determined by the Matter transport.
            Command::Temperature(value) if lamp.config.capability().supports(Action::Dim) => {
                exchange
                    .color_control()
                    .move_to_color_temperature(endpoint, |request| {
                        request
                            .color_temperature_mireds(value)?
                            .transition_time(0)?
                            .options_mask(color)?
                            .options_override(color)?
                            .end()
                    })
                    .await
            }
            Command::Rgb(rgb) if lamp.capabilities.is_some_and(|cap| cap.contains(Cap::XY)) => {
                let (x, y) = badlicht::rgb_xy(rgb);
                exchange
                    .color_control()
                    .move_to_color(endpoint, |request| {
                        request
                            .color_x(x)?
                            .color_y(y)?
                            .transition_time(0)?
                            .options_mask(color)?
                            .options_override(color)?
                            .end()
                    })
                    .await
            }
            Command::Rgb(rgb)
                if lamp
                    .capabilities
                    .is_some_and(|cap| cap.contains(Cap::HUE_SATURATION)) =>
            {
                let (hue, saturation) = badlicht::rgb_hs(rgb);
                exchange
                    .color_control()
                    .move_to_hue_and_saturation(endpoint, |request| {
                        request
                            .hue(hue)?
                            .saturation(saturation)?
                            .transition_time(0)?
                            .options_mask(color)?
                            .options_override(color)?
                            .end()
                    })
                    .await
            }
            _ => Err(ErrorCode::Invalid.into()),
        }
    }

    fn disconnect(&self, lamp: &mut Lamp) {
        self.matter.transport().with_sessions(|sessions| {
            sessions.remove_case_for_peer(self.fabric, lamp.peer);
        });
        lamp.online = false;
        lamp.controller.disconnect();
    }
}

const EVENT_MAX_AGE: Duration = Duration::from_secs(2);
const POLL_INTERVAL: Duration = Duration::from_millis(250);
const MAX_PENDING_ACTIONS: usize = 128;

#[derive(Clone, Copy)]
struct Input {
    source: u16,
    event: crate::wheel::WheelEvent,
    stamp: u64,
    received: Instant,
}

struct LampAction {
    id: String,
    command: Option<Command>,
    input: Input,
}

#[derive(Default)]
struct Actions {
    queue: RefCell<VecDeque<LampAction>>,
    resets: RefCell<BTreeSet<u16>>,
    wake: RefCell<Option<Waker>>,
}

impl Actions {
    fn notify(&self) {
        if let Some(waker) = self.wake.borrow_mut().take() {
            waker.wake();
        }
    }

    async fn wait_until(&self, deadline: Instant) {
        let signal = poll_fn(|cx| {
            if self.queue.borrow().is_empty() && self.resets.borrow().is_empty() {
                self.wake.replace(Some(cx.waker().clone()));
                Poll::Pending
            } else {
                Poll::Ready(())
            }
        });
        let _ = select(signal, Timer::at(deadline)).await;
        self.wake.replace(None);
    }
}

struct Lane {
    peer: u64,
    lamps: Vec<LampConfig>,
    actions: Actions,
}

impl<C: Crypto> Client<'_, C> {
    async fn poll_lamp(&self, lamp: &mut Lamp, service: &MatterService) -> Result<(), Error> {
        let session = self.connect(lamp.peer, lamp.address).await?;
        let (on, level, profile) = self.read(session, lamp).await?;
        {
            let mut states = service.states.lock().unwrap();
            if let Some(state) = states.get_mut(&lamp.config.id) {
                *state = on;
            } else {
                states.insert(lamp.config.id.clone(), on);
            }
        }
        let adjustment = lamp
            .config
            .observe_matter(&mut lamp.controller, on, level, profile);
        if !service.dry_run
            && let Some(command) = adjustment
        {
            self.write(session, lamp, command).await?;
        }
        Ok(())
    }

    fn set_offline(&self, lamp: &mut Lamp, service: &MatterService) {
        if lamp.online {
            let _ = service.ready.send((lamp.config.id.clone(), false));
        }
        self.disconnect(lamp);
        service.states.lock().unwrap().remove(&lamp.config.id);
    }

    async fn apply_action(&self, lamp: &mut Lamp, job: LampAction, service: &MatterService) {
        let Input {
            source,
            event,
            stamp,
            received,
        } = job.input;
        if received.elapsed() > EVENT_MAX_AGE {
            return;
        }
        let Some(session) = self.session(lamp.peer) else {
            return;
        };
        let action = match job.command {
            Some(Command::Power(on)) => lamp.controller.request_power(on),
            _ => lamp.controller.event_from(
                source,
                event.endpoint,
                event.kind,
                event.number,
                stamp,
                event.count,
            ),
        };
        let Some(action) = action else { return };
        let queued = service.diagnostics.then(|| received.elapsed().as_millis());
        match select(
            self.write(session, lamp, action),
            Timer::after(Duration::from_secs(4)),
        )
        .await
        {
            Either::First(Ok(())) => {
                if let Some(queued) = queued {
                    println!("Wheel command acknowledged");
                    println!(
                        "Wheel timing Matter: {queued} {} ms",
                        received.elapsed().as_millis()
                    );
                }
            }
            _ => {
                if service.diagnostics {
                    println!("Wheel command failed");
                }
                self.set_offline(lamp, service);
            }
        }
    }
}

async fn lamp_lane<C: Crypto>(
    client: &Client<'_, C>,
    lane: &Lane,
    resolver: &crate::discovery::Resolver,
    compressed: u64,
    pending_actions: &Cell<usize>,
    service: &MatterService,
) {
    let mut lamps: Vec<_> = lane
        .lamps
        .iter()
        .map(|config| (config, None::<Lamp>))
        .collect();
    let mut next_poll = Instant::now();
    loop {
        // Reset wheel progress before consuming events from a replacement
        // subscription. Other physical peers keep running while this lane waits.
        let resets = std::mem::take(&mut *lane.actions.resets.borrow_mut());
        for source in resets {
            for (_, lamp) in &mut lamps {
                if let Some(lamp) = lamp {
                    lamp.controller.reset_wheel_source(source);
                }
            }
        }
        // Pending input takes precedence over a fresh poll on this peer.
        let action = lane.actions.queue.borrow_mut().pop_front();
        if let Some(action) = action {
            pending_actions.set(pending_actions.get() - 1);
            if let Some((_, Some(lamp))) = lamps.iter_mut().find(|(cfg, _)| cfg.id == action.id) {
                client.apply_action(lamp, action, service).await;
            }
        }

        if Instant::now() >= next_poll && lane.actions.queue.borrow().is_empty() {
            for (config, state) in &mut lamps {
                if state.is_none() {
                    let Ok(address) = resolver.resolve(compressed, lane.peer).await else {
                        continue;
                    };
                    let mut controller = Controller::default();
                    controller.set_color_curve(service.curve);
                    *state = Some(Lamp {
                        config: (*config).clone(),
                        peer: lane.peer,
                        address: mapped(address),
                        endpoint: config.endpoint,
                        capabilities: None,
                        temperature_bounds: None,
                        single_attribute_reads: false,
                        controller,
                        online: false,
                    });
                }
                let lamp = state.as_mut().unwrap();
                match select(
                    client.poll_lamp(lamp, service),
                    Timer::after(Duration::from_secs(8)),
                )
                .await
                {
                    Either::First(Ok(())) => {
                        if !lamp.online {
                            let _ = service.ready.send((config.id.clone(), true));
                            lamp.online = true;
                        }
                    }
                    Either::First(Err(error)) => {
                        eprintln!("Matter lamp {}: {:?}", config.id, error.code());
                        client.set_offline(lamp, service);
                        *state = None;
                    }
                    Either::Second(_) => {
                        eprintln!("Matter lamp {}: timed out", config.id);
                        client.set_offline(lamp, service);
                        *state = None;
                    }
                }
            }
            next_poll = Instant::now() + POLL_INTERVAL;
        }

        lane.actions.wait_until(next_poll).await;
    }
}

type SubscriptionMap = RefCell<BTreeMap<u64, (crate::wheel::WheelSubscription, Instant)>>;

struct PairedWheel {
    source: u16,
    config: crate::service::WheelConfig,
    peer: u64,
}

async fn subscribe_wheel<C: Crypto>(
    client: &Client<'_, C>,
    wheel: &PairedWheel,
    lanes: &[Lane],
    compressed: u64,
    resolver: &crate::discovery::Resolver,
    subscriptions: &SubscriptionMap,
    received_numbers: &RefCell<BTreeMap<u64, u64>>,
    service: &MatterService,
) {
    loop {
        let expires = subscriptions
            .borrow()
            .get(&wheel.peer)
            .map(|(sub, last)| *last + Duration::from_secs(u64::from(sub.max_interval) + 10));
        if let Some(expires) = expires.filter(|expires| *expires > Instant::now()) {
            Timer::at(expires).await;
            continue;
        }
        if subscriptions.borrow_mut().remove(&wheel.peer).is_some() {
            let _ = service
                .ready
                .send((format!("wheel:{}", wheel.config.id), false));
        }
        received_numbers.borrow_mut().remove(&wheel.peer);
        for lane in lanes {
            lane.actions.resets.borrow_mut().insert(wheel.source);
            lane.actions.notify();
        }
        if let Ok(address) = resolver.resolve(compressed, wheel.peer).await {
            let subscribe = async {
                let session = client.connect(wheel.peer, mapped(address)).await?;
                crate::wheel::subscribe(client.exchange(session)?).await
            };
            if let Either::First(Ok(subscription)) =
                select(subscribe, Timer::after(Duration::from_secs(8))).await
            {
                subscriptions
                    .borrow_mut()
                    .insert(wheel.peer, (subscription, Instant::now()));
                let _ = service
                    .ready
                    .send((format!("wheel:{}", wheel.config.id), true));
                continue;
            }
            client.matter.transport().with_sessions(|sessions| {
                sessions.remove_case_for_peer(client.fabric, wheel.peer);
            });
        }
        Timer::after(Duration::from_secs(15)).await;
    }
}

fn route_event(
    service: &MatterService,
    lanes: &[Lane],
    routes: &BTreeMap<&str, usize>,
    pending: &Cell<usize>,
    wheel: &PairedWheel,
    event: crate::wheel::WheelEvent,
    start: Instant,
) {
    let received = Instant::now();
    if service.diagnostics {
        println!("Wheel report received");
    }
    let power = event.endpoint % 3 == 0;
    let Some(targets) = wheel.config.positions[usize::from((event.endpoint - 1) / 3)]
        .as_ref()
        .and_then(|position| position.targets(power))
    else {
        return;
    };
    if service.diagnostics {
        println!("Wheel event matched assigned targets");
    }
    if service.dry_run {
        return;
    }

    let targets = targets
        .ids()
        .iter()
        .filter(|id| !power || !service.disabled.contains(*id));
    let command = if power && targets.clone().nth(1).is_some() {
        if event.kind != 6 || event.count != 1 {
            return;
        }
        let states = service.states.lock().unwrap();
        let Some(on) = group_power(targets.clone().map(|id| states.get(id).copied())) else {
            return;
        };
        Some(Command::Power(on))
    } else {
        None
    };

    let stamp = received.duration_since(start).as_millis() as u64;
    let input = Input {
        source: wheel.source,
        event,
        stamp,
        received,
    };
    for id in targets {
        if let Some(&lane) = routes.get(id.as_str()) {
            if pending.get() >= MAX_PENDING_ACTIONS {
                if service.diagnostics {
                    println!("Wheel command failed");
                }
                continue;
            }
            let actions = &lanes[lane].actions;
            actions.queue.borrow_mut().push_back(LampAction {
                id: id.clone(),
                command,
                input,
            });
            pending.set(pending.get() + 1);
            actions.notify();
        } else {
            let result = service.gateway.try_send(crate::service::Job {
                lamp: id.clone(),
                command,
                wheel: command.is_none().then_some((wheel.source, event, stamp)),
                received,
            });
            if result.is_err() && service.diagnostics {
                println!("Wheel command failed");
            }
        }
    }
}

// These tasks borrow the same controller on a single thread. Keeping independent
// peer futures here lets a pending poll or command yield to every other peer.
type Worker<'a> = Pin<Box<dyn Future<Output = ()> + 'a>>;

async fn drive_workers(workers: &mut [Worker<'_>]) {
    poll_fn(|cx| {
        for worker in &mut *workers {
            if worker.as_mut().poll(cx).is_ready() {
                return Poll::Ready(());
            }
        }
        Poll::Pending
    })
    .await;
}

pub fn run<C: Crypto>(
    matter: &Matter<'_>,
    crypto: &C,
    fabric: NonZeroU8,
    peers: &BTreeMap<String, String>,
    service: MatterService,
) -> Result<(), &'static str> {
    let compressed = matter
        .with_state(|state| {
            state
                .fabrics
                .iter()
                .find(|entry| entry.fab_idx() == fabric)
                .map(|entry| entry.compressed_fabric_id())
        })
        .ok_or("missing local fabric")?;
    let client = Client {
        matter,
        crypto,
        fabric,
    };
    let socket = Async::<UdpSocket>::bind(SocketAddr::from((std::net::Ipv6Addr::UNSPECIFIED, 0)))
        .map_err(|_| "could not bind service Matter socket")?;
    let transport = matter.run(crypto, &socket, &socket, NoNetwork);
    let subscriptions = SubscriptionMap::default();
    let received_numbers = RefCell::new(BTreeMap::new());
    let pending_actions = Cell::new(0);
    let resolver = crate::discovery::Resolver::default();
    let start = Instant::now();

    let mut per_peer = BTreeMap::<_, Vec<_>>::new();
    for config in &service.lamps {
        if let Some(peer) = peers
            .get(config.peer.as_deref().unwrap_or(&config.id))
            .and_then(|id| crate::matter::node_id(id).ok())
        {
            per_peer.entry(peer).or_default().push(config.clone());
        }
    }
    let lanes: Vec<_> = per_peer
        .into_iter()
        .map(|(peer, lamps)| Lane {
            peer,
            lamps,
            actions: Actions::default(),
        })
        .collect();
    let routes = lanes
        .iter()
        .enumerate()
        .flat_map(|(index, lane)| {
            lane.lamps
                .iter()
                .map(move |config| (config.id.as_str(), index))
        })
        .collect();
    let wheels: BTreeMap<_, _> = service
        .wheels
        .iter()
        .enumerate()
        .filter_map(|(index, config)| {
            let source = u16::try_from(index).ok()?;
            let peer = crate::matter::node_id(peers.get(&config.id)?).ok()?;
            Some((
                peer,
                PairedWheel {
                    source,
                    config: config.clone(),
                    peer,
                },
            ))
        })
        .collect();

    let reports = async {
        loop {
            let _ = crate::wheel::receive(
                matter.transport(),
                fabric,
                |peer, id| {
                    let mut subscriptions = subscriptions.borrow_mut();
                    let Some((subscription, last)) = subscriptions.get_mut(&peer) else {
                        return false;
                    };
                    if subscription.id != id {
                        return false;
                    }
                    *last = Instant::now();
                    true
                },
                |peer, event| {
                    let mut numbers = received_numbers.borrow_mut();
                    if let Some(wheel) = wheels.get(&peer)
                        && numbers
                            .get(&peer)
                            .is_none_or(|number| event.number > *number)
                    {
                        numbers.insert(peer, event.number);
                        route_event(
                            &service,
                            &lanes,
                            &routes,
                            &pending_actions,
                            wheel,
                            event,
                            start,
                        );
                    }
                },
            )
            .await;
        }
    };

    let mut workers: Vec<Worker<'_>> = Vec::new();
    for lane in &lanes {
        workers.push(Box::pin(lamp_lane(
            &client,
            lane,
            &resolver,
            compressed,
            &pending_actions,
            &service,
        )));
    }
    for wheel in wheels.values() {
        workers.push(Box::pin(subscribe_wheel(
            &client,
            wheel,
            &lanes,
            compressed,
            &resolver,
            &subscriptions,
            &received_numbers,
            &service,
        )));
    }
    let stop = async {
        loop {
            if !matches!(
                service.stop.try_recv(),
                Err(std::sync::mpsc::TryRecvError::Empty)
            ) {
                break;
            }
            Timer::after(POLL_INTERVAL).await;
        }
    };
    async_io::block_on(async {
        match select(
            stop,
            select(transport, select(reports, drive_workers(&mut workers))),
        )
        .await
        {
            Either::First(()) => Ok(()),
            Either::Second(_) => Err("Matter transport or peer worker stopped"),
        }
    })
}

fn mapped(address: SocketAddr) -> SocketAddr {
    match address {
        SocketAddr::V4(address) => {
            SocketAddr::new(address.ip().to_ipv6_mapped().into(), address.port())
        }
        address => address,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use rs_matter::im::{AttrData, AttrResp, ReportDataRespTag};
    use rs_matter::tlv::{FromTLV, TLVElement, TLVTag, TLVWrite, ToTLV};
    use rs_matter::utils::storage::WriteBuf;

    fn merge_report(reading: &mut LampReading, rows: &[(u16, u32, u32, &[u8])]) {
        let mut bytes = [0; 256];
        let mut output = WriteBuf::new(&mut bytes);
        output.start_struct(&TLVTag::Anonymous).unwrap();
        output
            .start_array(&TLVTag::Context(ReportDataRespTag::AttributeReports as u8))
            .unwrap();
        for &(endpoint, cluster, attribute, value) in rows {
            let path = AttrPath::from_gp(&GenericPath::new(
                Some(endpoint),
                Some(cluster),
                Some(attribute),
            ));
            AttrResp::Data(AttrData::new(None, path, TLVElement::new(value)))
                .to_tlv(&TLVTag::Anonymous, &mut output)
                .unwrap();
        }
        output.end_container().unwrap();
        output.end_container().unwrap();
        let response = ReportDataResp::from_tlv(&TLVElement::new(output.as_slice())).unwrap();
        reading.merge(&response, 1, true, true).unwrap();
    }

    type Queue = Vec<(String, Option<Command>)>;

    fn characterize_route(
        position: serde_json::Value,
        endpoint: u16,
        states: &[(&str, bool)],
    ) -> (Queue, Queue) {
        route_with_gateway_capacity(position, endpoint, states, 16)
    }

    // Invoke the production router and inspect its actual Matter and gateway
    // queues. No transport connection or guessed device state is involved.
    fn route_with_gateway_capacity(
        position: serde_json::Value,
        endpoint: u16,
        states: &[(&str, bool)],
        capacity: usize,
    ) -> (Queue, Queue) {
        let configs: Vec<LampConfig> = serde_json::from_value(serde_json::json!([
            {"id":"matter-lamp", "enabled":true},
            {"id":"matter-outlet", "onOffOnly":true, "enabled":true},
            {"id":"gateway-lamp", "gatewayId":42, "enabled":true},
            {"id":"gateway-outlet", "gatewayId":43, "onOffOnly":true, "enabled":true},
            {"id":"disabled", "enabled":false},
            {"id":"disabled-gateway", "gatewayId":44, "enabled":false}
        ]))
        .unwrap();
        let disabled = crate::service::disabled_ids(&configs);
        let lamps: Vec<_> = configs
            .into_iter()
            .filter(|lamp| lamp.enabled && lamp.gateway_id.is_none())
            .collect();
        let lanes: Vec<_> = lamps
            .iter()
            .enumerate()
            .map(|(i, lamp)| Lane {
                peer: i as u64 + 1,
                lamps: vec![lamp.clone()],
                actions: Actions::default(),
            })
            .collect();
        let routes = lanes
            .iter()
            .enumerate()
            .map(|(i, lane)| (lane.lamps[0].id.as_str(), i))
            .collect();
        let (gateway, jobs) = std::sync::mpsc::sync_channel(capacity);
        let (ready, _reports) = std::sync::mpsc::channel();
        let (_stop, stop) = std::sync::mpsc::channel();
        let config: crate::service::WheelConfig = serde_json::from_value(serde_json::json!({
            "id":"wheel", "positions":[position,null,null]
        }))
        .unwrap();
        let wheel = PairedWheel {
            source: 0,
            peer: 90,
            config: config.clone(),
        };
        let service = MatterService {
            disabled,
            lamps,
            wheels: vec![config],
            curve: badlicht::ColorCurve::default(),
            gateway,
            ready,
            stop,
            states: Default::default(),
            dry_run: false,
            diagnostics: false,
        };
        service
            .states
            .lock()
            .unwrap()
            .extend(states.iter().map(|(id, on)| (id.to_string(), *on)));
        let pending = Cell::new(0);
        route_event(
            &service,
            &lanes,
            &routes,
            &pending,
            &wheel,
            crate::wheel::WheelEvent {
                endpoint,
                kind: if endpoint == 3 { 6 } else { 1 },
                number: 1,
                count: 1,
            },
            Instant::now(),
        );
        let matter: Vec<_> = lanes
            .iter()
            .flat_map(|lane| {
                lane.actions
                    .queue
                    .borrow_mut()
                    .drain(..)
                    .map(|job| (job.id, job.command))
                    .collect::<Vec<_>>()
            })
            .collect();
        assert_eq!(pending.get(), matter.len());
        let gateway = jobs
            .try_iter()
            .map(|job| {
                assert_eq!(job.wheel.is_some(), job.command.is_none());
                (job.lamp, job.command)
            })
            .collect();
        (matter, gateway)
    }

    #[test]
    fn native_power_router_characterizes_zero_single_and_multiple_targets() {
        use serde_json::json;
        assert_eq!(
            characterize_route(serde_json::Value::Null, 3, &[]),
            (vec![], vec![])
        );
        assert_eq!(
            characterize_route(json!({"power":"matter-lamp"}), 3, &[]),
            (vec![("matter-lamp".into(), None)], vec![])
        );
        assert_eq!(
            characterize_route(json!({"power":"gateway-outlet"}), 3, &[]),
            (vec![], vec![("gateway-outlet".into(), None)])
        );
        for (states, expected) in [
            ([("matter-lamp", false), ("gateway-outlet", false)], true),
            ([("matter-lamp", true), ("gateway-outlet", false)], false),
            ([("matter-lamp", false), ("gateway-outlet", true)], false),
        ] {
            assert_eq!(
                characterize_route(
                    json!({"power":["matter-lamp","gateway-outlet"]}),
                    3,
                    &states
                ),
                (
                    vec![("matter-lamp".into(), Some(Command::Power(expected)))],
                    vec![("gateway-outlet".into(), Some(Command::Power(expected)))]
                )
            );
        }
    }

    #[test]
    fn native_power_router_characterizes_disabled_and_missing_members() {
        use serde_json::json;
        for position in [
            json!({"power":["disabled","disabled-gateway"]}),
            json!({"power":"disabled"}),
            json!({"power":["matter-lamp","gateway-lamp"]}),
        ] {
            assert_eq!(
                characterize_route(position, 3, &[("matter-lamp", false)]),
                (vec![], vec![])
            );
        }
    }

    #[test]
    fn legacy_power_ignores_disabled_states_but_keeps_unknown_or_unobserved_members() {
        use serde_json::json;
        let states = [("disabled", true), ("disabled-gateway", true)];
        assert_eq!(
            characterize_route(json!(["disabled", "disabled-gateway"]), 3, &states),
            (vec![], vec![])
        );
        // A single eligible target still takes the gesture path without a router observation.
        assert_eq!(
            characterize_route(json!(["disabled", "matter-lamp"]), 3, &states),
            (vec![("matter-lamp".into(), None)], vec![])
        );
        for missing in ["unknown", "gateway-lamp"] {
            assert_eq!(
                characterize_route(
                    json!(["matter-lamp", "disabled", missing]),
                    3,
                    &[("matter-lamp", true), ("disabled", false)]
                ),
                (vec![], vec![])
            );
        }
    }

    #[test]
    fn disabled_member_preserves_single_active_target_on_either_transport() {
        use serde_json::json;
        for (active, healthy_queue) in [
            ("matter-lamp", (vec![("matter-lamp".into(), None)], vec![])),
            (
                "gateway-lamp",
                (vec![], vec![("gateway-lamp".into(), None)]),
            ),
        ] {
            for on in [false, true] {
                // Control: a single active assignment dispatches a gesture.
                let states = [(active, on)];
                assert_eq!(
                    characterize_route(json!({"power":active}), 3, &states),
                    healthy_queue
                );
                for disabled in ["disabled", "disabled-gateway"] {
                    for targets in [[active, disabled], [disabled, active]] {
                        assert_eq!(
                            characterize_route(json!({"power":targets}), 3, &states),
                            healthy_queue,
                            "active={active}, disabled={disabled}, on={on}, targets={targets:?}"
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn disabled_member_preserves_healthy_mixed_group_regardless_of_order() {
        use serde_json::json;
        for (matter_on, gateway_on) in [(false, false), (true, false), (false, true), (true, true)]
        {
            let states = [("matter-lamp", matter_on), ("gateway-outlet", gateway_on)];
            let command = Some(Command::Power(!(matter_on || gateway_on)));
            let healthy = (
                vec![("matter-lamp".into(), command)],
                vec![("gateway-outlet".into(), command)],
            );
            assert_eq!(
                characterize_route(
                    json!({"power":["matter-lamp","gateway-outlet"]}),
                    3,
                    &states
                ),
                healthy
            );
            for disabled in ["disabled", "disabled-gateway"] {
                for targets in [
                    [disabled, "matter-lamp", "gateway-outlet"],
                    ["matter-lamp", disabled, "gateway-outlet"],
                    ["gateway-outlet", "matter-lamp", disabled],
                ] {
                    assert_eq!(
                        characterize_route(json!({"power":targets}), 3, &states),
                        healthy,
                        "disabled={disabled}, targets={targets:?}, states={states:?}"
                    );
                }
            }
        }
    }

    #[test]
    fn enabled_but_unavailable_group_member_requires_state_on_both_transports() {
        use serde_json::json;
        for targets in [
            ["matter-lamp", "gateway-lamp"],
            ["gateway-lamp", "matter-lamp"],
        ] {
            for states in [
                vec![],
                vec![("matter-lamp", false)],
                vec![("gateway-lamp", true)],
            ] {
                assert_eq!(
                    characterize_route(json!({"power":targets}), 3, &states),
                    (vec![], vec![])
                );
            }
            assert_eq!(
                characterize_route(
                    json!({"power":targets}),
                    3,
                    &[("matter-lamp", false), ("gateway-lamp", true)]
                ),
                (
                    vec![("matter-lamp".into(), Some(Command::Power(false)))],
                    vec![("gateway-lamp".into(), Some(Command::Power(false)))]
                )
            );
        }
    }

    #[test]
    fn group_with_disabled_members_is_not_blocked_in_dim_path() {
        use serde_json::json;
        // Unlike power group selection, dim routing does not consult the shared
        // group state map. Disabled IDs still fall through into the gateway queue,
        // where no configured worker exists; this is queue behavior, not a write.
        assert_eq!(
            characterize_route(
                json!({"dim":["matter-lamp","disabled","gateway-lamp","disabled-gateway"]}),
                1,
                &[]
            ),
            (
                vec![("matter-lamp".into(), None)],
                vec![
                    ("disabled".into(), None),
                    ("gateway-lamp".into(), None),
                    ("disabled-gateway".into(), None)
                ]
            )
        );
    }

    #[test]
    fn disabled_dim_assignment_can_take_last_gateway_slot() {
        use serde_json::json;
        // A one-slot channel models one remaining slot with no concurrent drain.
        for endpoint in [1, 2] {
            for disabled in ["disabled", "disabled-gateway"] {
                for targets in [[disabled, "gateway-lamp"], ["gateway-lamp", disabled]] {
                    for position in [json!(targets), json!({"dim":targets})] {
                        assert_eq!(
                            route_with_gateway_capacity(position, endpoint, &[], 1),
                            (vec![], vec![(targets[0].into(), None)]),
                            "endpoint={endpoint}, targets={targets:?}"
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn native_dim_router_characterizes_split_and_invalid_outlet_assignments() {
        use serde_json::json;
        assert_eq!(
            characterize_route(
                json!({"dim":["matter-lamp","gateway-lamp"],"power":["matter-outlet","gateway-outlet"]}),
                1,
                &[]
            ),
            (
                vec![("matter-lamp".into(), None)],
                vec![("gateway-lamp".into(), None)]
            )
        );
        // The Node validator rejects outlet dim assignments. If an invalid
        // effective snapshot reaches the native router, it queues both jobs:
        // the command guards are downstream, not in this hot path.
        assert_eq!(
            characterize_route(json!({"dim":["matter-outlet","gateway-outlet"]}), 1, &[]),
            (
                vec![("matter-outlet".into(), None)],
                vec![("gateway-outlet".into(), None)]
            )
        );
    }

    #[test]
    fn ready_action_is_served_while_another_peer_poll_is_pending() {
        let started = Cell::new(false);
        let actions = Actions::default();
        let slow_peer = async {
            started.set(true);
            std::future::pending::<()>().await;
        };
        let healthy_peer = async {
            actions
                .wait_until(Instant::now() + Duration::from_secs(30))
                .await;
            let handled = actions.queue.borrow_mut().pop_front().unwrap();
            assert_eq!(handled.id, "fixture-lamp");
        };
        let mut workers: Vec<Worker<'_>> = vec![Box::pin(slow_peer), Box::pin(healthy_peer)];
        let input = async {
            poll_fn(|cx| {
                if started.get() {
                    Poll::Ready(())
                } else {
                    cx.waker().wake_by_ref();
                    Poll::Pending
                }
            })
            .await;
            actions.queue.borrow_mut().push_back(LampAction {
                id: "fixture-lamp".into(),
                command: None,
                input: Input {
                    source: 0,
                    event: crate::wheel::WheelEvent {
                        endpoint: 1,
                        kind: 1,
                        number: 1,
                        count: 0,
                    },
                    stamp: 0,
                    received: Instant::now(),
                },
            });
            actions.notify();
            Timer::after(Duration::from_secs(1)).await;
        };
        let result = async_io::block_on(select(drive_workers(&mut workers), input));
        assert!(matches!(result, Either::First(())));
    }

    #[test]
    fn combines_report_chunks_without_using_another_endpoints_attributes() {
        let mut reading = LampReading::default();
        merge_report(&mut reading, &[(1, 6, 0, &[0x09]), (2, 8, 0, &[0x04, 100])]);
        assert_eq!(reading.on, Some(true));
        assert_eq!(reading.level, None);
        merge_report(
            &mut reading,
            &[
                (1, 8, 0, &[0x04, 60]),
                (1, 0x300, 7, &[0x05, 0x2c, 1]),
                (1, 0x300, 8, &[0x04, 2]),
            ],
        );
        assert_eq!(reading.on, Some(true));
        assert_eq!(reading.level, Some(60));
        assert_eq!(reading.temperature, Some(300));
        assert_eq!(
            reading.mode,
            Some(color_control::ColorModeEnum::ColorTemperatureMireds)
        );
    }
}
