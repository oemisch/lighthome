use crate::service::{LampConfig, MatterService};
use async_io::{Async, Timer};
use badlicht::{ColorProfile, Command, Controller};
use rs_matter::clusters::desc::DescriptorClient as _;
use rs_matter::dm::clusters::app::color_control::{
    self, ColorCapabilitiesBitmap as Cap, ColorControlClient as _,
};
use rs_matter::dm::clusters::app::{
    level_control, level_control::LevelControlClient as _, on_off::OnOffClient as _,
};
use rs_matter::error::{Error, ErrorCode};
use rs_matter::sc::case::CaseInitiator;
use rs_matter::tlv::Nullable;
use rs_matter::transport::{
    exchange::Exchange,
    network::{Address, NoNetwork},
    session::SessionMode,
};
use rs_matter::utils::futures::{Either, select};
use rs_matter::{Matter, crypto::Crypto};
use std::cell::RefCell;
use std::collections::{BTreeMap, VecDeque};
use std::net::{SocketAddr, UdpSocket};
use std::num::NonZeroU8;
use std::time::{Duration, Instant};

struct Lamp {
    config: LampConfig,
    peer: u64,
    address: SocketAddr,
    endpoint: Option<u16>,
    capabilities: Option<Cap>,
    temperature_bounds: Option<(u16, u16)>,
    controller: Controller,
    online: bool,
}

struct Client<'a, C> {
    matter: &'a Matter<'a>,
    crypto: &'a C,
    fabric: NonZeroU8,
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
        let on = self
            .exchange(session)?
            .on_off()
            .on_off_read(endpoint)
            .await?;
        if lamp.config.on_off_only {
            return Ok((on, u8::from(on), ColorProfile::BrightnessOnly));
        }
        let level = *self
            .exchange(session)?
            .level_control()
            .current_level_read(endpoint)
            .await?
            .as_opt_ref()
            .ok_or(ErrorCode::Invalid)?;
        let capabilities = match lamp.capabilities {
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
        let mut white = None;
        if capabilities.contains(Cap::COLOR_TEMPERATURE) {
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
            let current = self
                .exchange(session)?
                .color_control()
                .color_temperature_mireds_read(endpoint)
                .await?;
            let in_rgb = rgb
                && self
                    .exchange(session)?
                    .color_control()
                    .color_mode_read(endpoint)
                    .await?
                    != color_control::ColorModeEnum::ColorTemperatureMireds;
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
            Command::Level(level) if !lamp.config.on_off_only => {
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
            Command::Temperature(value) if !lamp.config.on_off_only => {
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
                let [r, g, b] = rgb.map(|value| {
                    let c = f64::from(value) / 255.0;
                    if c <= 0.04045 {
                        c / 12.92
                    } else {
                        ((c + 0.055) / 1.055).powf(2.4)
                    }
                });
                let x = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
                let y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
                let z = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
                let total = x + y + z;
                exchange
                    .color_control()
                    .move_to_color(endpoint, |request| {
                        request
                            .color_x((65536.0 * x / total).round() as u16)?
                            .color_y((65536.0 * y / total).round() as u16)?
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
                let [r, g, b] = rgb.map(f64::from);
                let high = r.max(g).max(b);
                let span = high - r.min(g).min(b);
                let (hue, saturation) = if span == 0.0 {
                    (0, 0)
                } else {
                    let segment = if high == r {
                        (g - b) / span
                    } else if high == g {
                        2.0 + (b - r) / span
                    } else {
                        4.0 + (r - g) / span
                    };
                    (
                        (segment.rem_euclid(6.0) * 254.0 / 6.0).round() as u8,
                        (span * 254.0 / high).round() as u8,
                    )
                };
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
    let subscriptions =
        RefCell::new(BTreeMap::<u64, (crate::wheel::WheelSubscription, Instant)>::new());
    let events = RefCell::new(VecDeque::new());
    let received_numbers = RefCell::new(BTreeMap::new());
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
                    let mut events = events.borrow_mut();
                    let mut received_numbers = received_numbers.borrow_mut();
                    println!("Wheel report received");
                    if events.len() < 128
                        && received_numbers
                            .get(&peer)
                            .is_none_or(|number| event.number > *number)
                    {
                        received_numbers.insert(peer, event.number);
                        events.push_back((peer, event, Instant::now()));
                    }
                },
            )
            .await;
        }
    };
    let work = async {
        let start = Instant::now();
        let mut wheels: Vec<_> = service
            .wheels
            .into_iter()
            .enumerate()
            .filter_map(|(index, config)| {
                let source = u16::try_from(index).ok()?;
                let peer = crate::matter::node_id(peers.get(&config.id)?).ok()?;
                Some((source, config, peer, None))
            })
            .collect();
        let mut lamps: Vec<_> = service
            .lamps
            .into_iter()
            .map(|config| {
                let peer = peers
                    .get(config.peer.as_deref().unwrap_or(&config.id))
                    .and_then(|id| crate::matter::node_id(id).ok());
                (config, peer, None)
            })
            .collect();
        macro_rules! stopped {
            () => {
                if !matches!(
                    service.stop.try_recv(),
                    Err(std::sync::mpsc::TryRecvError::Empty)
                ) {
                    return Ok(());
                }
            };
        }
        loop {
            stopped!();
            for (config, peer, state) in &mut lamps {
                let Some(peer) = *peer else { continue };
                if state.is_none() {
                    let Ok(address) = crate::discovery::resolve(compressed, peer) else {
                        continue;
                    };
                    let mut controller = Controller::default();
                    controller.set_color_curve(service.curve);
                    *state = Some(Lamp {
                        endpoint: config.endpoint,
                        config: config.clone(),
                        peer,
                        address: mapped(address),
                        capabilities: None,
                        temperature_bounds: None,
                        controller,
                        online: false,
                    });
                }
                let lamp = state.as_mut().unwrap();
                let poll = async {
                    let session = client.connect(peer, lamp.address).await?;
                    let (on, level, profile) = client.read(session, lamp).await?;
                    service.states.lock().unwrap().insert(config.id.clone(), on);
                    let command = lamp.controller.observe_with_profile(on, level, profile);
                    if !service.dry_run
                        && let Some(command) = command
                    {
                        client.write(session, lamp, command).await?;
                    }
                    Ok::<_, Error>(())
                };
                match select(poll, Timer::after(Duration::from_secs(8))).await {
                    Either::First(Ok(())) => {
                        if !lamp.online {
                            let _ = service.ready.send(config.id.clone());
                        }
                        lamp.online = true;
                    }
                    Either::First(Err(error)) => {
                        eprintln!("Matter lamp {}: {:?}", config.id, error.code());
                        client.disconnect(lamp);
                        service.states.lock().unwrap().remove(&config.id);
                        *state = None;
                    }
                    Either::Second(_) => {
                        eprintln!("Matter lamp {}: timed out", config.id);
                        client.disconnect(lamp);
                        service.states.lock().unwrap().remove(&config.id);
                        *state = None;
                    }
                }
                stopped!();
            }
            for (source, config, peer, next) in &mut wheels {
                let active = subscriptions.borrow().get(peer).is_some_and(|(sub, last)| {
                    last.elapsed() <= Duration::from_secs(u64::from(sub.max_interval) + 10)
                });
                if active || next.is_some_and(|when| Instant::now() < when) {
                    continue;
                }
                subscriptions.borrow_mut().remove(peer);
                received_numbers.borrow_mut().remove(peer);
                for (_, _, lamp) in &mut lamps {
                    if let Some(lamp) = lamp {
                        lamp.controller.reset_wheel_source(*source);
                    }
                }
                *next = Some(Instant::now() + Duration::from_secs(15));
                if let Ok(address) = crate::discovery::resolve(compressed, *peer) {
                    let subscribe = async {
                        let session = client.connect(*peer, mapped(address)).await?;
                        crate::wheel::subscribe(client.exchange(session)?).await
                    };
                    if let Either::First(Ok(subscription)) =
                        select(subscribe, Timer::after(Duration::from_secs(8))).await
                    {
                        subscriptions
                            .borrow_mut()
                            .insert(*peer, (subscription, Instant::now()));
                        let _ = service.ready.send(format!("wheel:{}", config.id));
                    } else {
                        matter.transport().with_sessions(|sessions| {
                            sessions.remove_case_for_peer(fabric, *peer);
                        });
                    }
                }
                stopped!();
            }
            loop {
                let Some((peer, event, received)) = events.borrow_mut().pop_front() else {
                    break;
                };
                let Some((source, wheel, _, _)) = wheels.iter().find(|(_, _, id, _)| *id == peer)
                else {
                    continue;
                };
                let power = event.endpoint % 3 == 0;
                let Some(targets) = wheel.positions[usize::from((event.endpoint - 1) / 3)]
                    .as_ref()
                    .and_then(|position| position.targets(power))
                else {
                    continue;
                };
                let targets = targets.ids();
                println!("Wheel event matched assigned targets");
                if service.dry_run {
                    continue;
                }
                let command = if power && targets.len() > 1 {
                    if event.kind != 6 || event.count != 1 {
                        continue;
                    }
                    let states = service.states.lock().unwrap();
                    let Some(on) = targets
                        .iter()
                        .map(|id| states.get(id).copied())
                        .collect::<Option<Vec<_>>>()
                    else {
                        continue;
                    };
                    Some(Command::Power(!on.into_iter().any(|value| value)))
                } else {
                    None
                };
                let age = received.elapsed();
                if age > Duration::from_secs(2) {
                    continue;
                }
                let stamp = received.duration_since(start).as_millis() as u64;
                for id in targets {
                    if let Some((_, _, lamp)) = lamps.iter_mut().find(|(cfg, _, _)| &cfg.id == id) {
                        let Some(lamp) = lamp else { continue };
                        let action = match command {
                            Some(Command::Power(on)) => lamp.controller.request_power(on),
                            _ => lamp.controller.event_from(
                                *source,
                                event.endpoint,
                                event.kind,
                                event.number,
                                stamp,
                                event.count,
                            ),
                        };
                        if let (Some(action), Some(session)) = (action, client.session(lamp.peer)) {
                            if matches!(
                                select(
                                    client.write(session, lamp, action),
                                    Timer::after(Duration::from_secs(4))
                                )
                                .await,
                                Either::First(Ok(()))
                            ) {
                                println!("Wheel command acknowledged");
                            } else {
                                println!("Wheel command failed");
                                client.disconnect(lamp);
                                service.states.lock().unwrap().remove(id);
                            }
                        }
                    } else {
                        let _ = service.gateway.try_send(crate::service::Job {
                            lamp: id.clone(),
                            command,
                            wheel: command.is_none().then_some((*source, event, stamp)),
                        });
                    }
                }
            }
            Timer::after(Duration::from_millis(250)).await;
        }
    };
    async_io::block_on(async {
        match select(select(transport, reports), work).await {
            Either::First(_) => Err("Matter transport failed"),
            Either::Second(result) => result,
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
