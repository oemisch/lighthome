use crate::service::{Job, LampConfig, PowerStates};
use badlicht::{ColorCurve, ColorProfile, Command, Controller};
use lighthome_capabilities::{Action, Capability};
use lighthome_tradfri::{Color, Credentials, Device, Error, Gateway, RequestId, Response};
use std::collections::BTreeMap;
use std::path::Path;
use std::sync::mpsc::{Receiver, RecvTimeoutError, Sender};
use std::time::{Duration, Instant};

const POLL_INTERVAL: Duration = Duration::from_secs(2);
const RETRY_DELAY: Duration = Duration::from_secs(10);
const PUMP_INTERVAL: Duration = Duration::from_millis(4);

enum Background {
    Read,
    Write,
}

struct Lamp {
    gateway_id: u32,
    on_off_only: bool,
    controller: Controller,
    reported_ready: bool,
    next_poll: Instant,
    pending: Option<(RequestId, Background)>,
}

impl Lamp {
    fn observe(&mut self, device: Device) -> Option<Command> {
        let (on, level, color) = match device {
            Device::Plug { on } => (on, 254, Color::Fixed),
            Device::Light { on, level, color } => (on, level, color),
        };
        if self.on_off_only {
            return self
                .controller
                .observe_with_profile(on, level, ColorProfile::BrightnessOnly);
        }
        let profile = match color {
            Color::Fixed => ColorProfile::BrightnessOnly,
            Color::White(mired) => ColorProfile::White {
                mired,
                min: 250,
                max: 454,
            },
            Color::Rgb(rgb) => ColorProfile::Sunset {
                white: None,
                rgb: Some(rgb),
            },
        };
        self.controller.observe_with_profile(on, level, profile)
    }
}

fn read_lamp(
    gateway: &mut Gateway,
    id: &str,
    lamp: &mut Lamp,
    ready: &Sender<(String, bool)>,
    power_states: &PowerStates,
) -> Result<Option<Device>, Error> {
    observe_state(id, lamp, gateway.read(lamp.gateway_id), ready, power_states)
}

fn observe_state(
    id: &str,
    lamp: &mut Lamp,
    device: Result<Option<Device>, Error>,
    ready: &Sender<(String, bool)>,
    power_states: &PowerStates,
) -> Result<Option<Device>, Error> {
    if let Ok(mut states) = power_states.lock() {
        match device {
            Ok(Some(Device::Light { on, .. } | Device::Plug { on })) => {
                if let Some(state) = states.get_mut(id) {
                    *state = on;
                } else {
                    states.insert(id.to_owned(), on);
                }
            }
            _ => {
                states.remove(id);
            }
        }
    }
    if !matches!(device, Ok(Some(_))) && lamp.reported_ready {
        let _ = ready.send((id.to_owned(), false));
        lamp.reported_ready = false;
    }
    match device {
        Ok(Some(state)) => {
            if !lamp.reported_ready {
                let _ = ready.send((id.to_owned(), true));
                lamp.reported_ready = true;
            }
            Ok(Some(state))
        }
        Ok(None) | Err(Error::Rejected(132)) => {
            lamp.controller.disconnect();
            Ok(None)
        }
        Err(error) => {
            lamp.controller.disconnect();
            Err(error)
        }
    }
}

fn write(
    gateway: &mut Gateway,
    lamp: &mut Lamp,
    state: Device,
    command: Command,
) -> Result<bool, Error> {
    match gateway.write(lamp.gateway_id, state, command) {
        Ok(()) => Ok(true),
        Err(Error::Connection) => Err(Error::Connection),
        Err(error) => {
            lamp.controller.disconnect();
            eprintln!("{error}");
            Ok(false)
        }
    }
}

fn serve(
    mut gateway: Gateway,
    lamps: &mut BTreeMap<String, Lamp>,
    dry_run: bool,
    jobs: &Receiver<Job>,
    ready: &Sender<(String, bool)>,
    power_states: &PowerStates,
    diagnostics: bool,
) -> Result<(), Error> {
    let mut last_gateway_contact = Instant::now();
    loop {
        gateway.process()?;
        for (id, lamp) in lamps.iter_mut() {
            if let Some((key, _)) = lamp.pending
                && let Some(reply) = gateway.response(key)
            {
                if matches!(
                    &reply,
                    Ok(_) | Err(Error::Rejected(_) | Error::InvalidResponse)
                ) {
                    last_gateway_contact = Instant::now();
                }
                let (_, phase) = lamp.pending.take().expect("completed background request");
                lamp.next_poll = Instant::now() + POLL_INTERVAL;
                if matches!(reply, Err(Error::Connection))
                    || (matches!(reply, Err(Error::Timeout))
                        && last_gateway_contact.elapsed() >= Duration::from_secs(6))
                {
                    return Err(Error::Connection);
                }
                match (phase, reply) {
                    (Background::Read, reply) => {
                        let device = reply.and_then(|response| match response {
                            Response::Read(device) => Ok(device),
                            _ => Err(Error::InvalidResponse),
                        });
                        match observe_state(id, lamp, device, ready, power_states) {
                            Ok(Some(state)) => {
                                if let Some(command) = lamp.observe(state)
                                    && !dry_run
                                {
                                    let key =
                                        gateway.start_write(lamp.gateway_id, state, command)?;
                                    lamp.pending = Some((key, Background::Write));
                                }
                            }
                            Ok(None) => {}
                            Err(error) => eprintln!("{error}"),
                        }
                    }
                    (Background::Write, Err(error)) => {
                        lamp.controller.disconnect();
                        eprintln!("{error}");
                    }
                    (Background::Write, Ok(_)) => {}
                }
            }
        }

        // Give any queued wheel input priority over launching new background polls.
        let job = match jobs.try_recv() {
            Ok(job) => job,
            Err(std::sync::mpsc::TryRecvError::Disconnected) => return Ok(()),
            Err(std::sync::mpsc::TryRecvError::Empty) => {
                for lamp in lamps.values_mut() {
                    if lamp.pending.is_none() && Instant::now() >= lamp.next_poll {
                        match gateway.start_read(lamp.gateway_id) {
                            Ok(key) => lamp.pending = Some((key, Background::Read)),
                            Err(Error::Busy) => break,
                            Err(error) => return Err(error),
                        }
                    }
                }
                let timeout = if lamps.values().any(|lamp| lamp.pending.is_some()) {
                    PUMP_INTERVAL
                } else {
                    lamps
                        .values()
                        .map(|lamp| lamp.next_poll.saturating_duration_since(Instant::now()))
                        .min()
                        .unwrap_or(POLL_INTERVAL)
                };
                match jobs.recv_timeout(timeout) {
                    Ok(job) => job,
                    Err(RecvTimeoutError::Disconnected) => return Ok(()),
                    Err(RecvTimeoutError::Timeout) => continue,
                }
            }
        };
        let Some(lamp) = lamps.get_mut(&job.lamp) else {
            continue;
        };
        if dry_run {
            continue;
        }
        if let Some((key, phase)) = lamp.pending.take() {
            match phase {
                Background::Read => gateway.cancel(key),
                Background::Write => loop {
                    gateway.process()?;
                    match gateway.response(key) {
                        None => std::thread::sleep(PUMP_INTERVAL),
                        Some(Ok(_)) => break,
                        Some(Err(Error::Connection)) => return Err(Error::Connection),
                        Some(Err(error)) => {
                            lamp.controller.disconnect();
                            eprintln!("{error}");
                            break;
                        }
                    }
                },
            }
            lamp.next_poll = Instant::now() + POLL_INTERVAL;
        }
        let state = match read_lamp(&mut gateway, &job.lamp, lamp, ready, power_states) {
            Ok(Some(state)) => state,
            Ok(None) => continue,
            Err(Error::Connection) => return Err(Error::Connection),
            Err(error) => {
                eprintln!("{error}");
                continue;
            }
        };
        if let Some(color) = lamp.observe(state) {
            write(&mut gateway, lamp, state, color)?;
        }
        let command = if let Some((source, event, stamp)) = job.wheel {
            lamp.controller.event_from(
                source,
                event.endpoint,
                event.kind,
                event.number,
                stamp,
                event.count,
            )
        } else {
            job.command
        };
        if let Some(command) = command
            && (matches!(command, Command::Power(_))
                || Capability::from_on_off_only(lamp.on_off_only).supports(Action::Dim))
        {
            let queued = diagnostics.then(|| job.received.elapsed().as_millis());
            let acknowledged = write(&mut gateway, lamp, state, command)?;
            if acknowledged && let Some(queued) = queued {
                println!(
                    "Wheel timing TRADFRI: {queued} {} ms",
                    job.received.elapsed().as_millis()
                );
            }
            if diagnostics {
                println!(
                    "{}",
                    if acknowledged {
                        "Wheel command acknowledged"
                    } else {
                        "Wheel command failed"
                    }
                );
            }
            if matches!(command, Command::Power(_) | Command::Level(_)) {
                let _ = read_lamp(&mut gateway, &job.lamp, lamp, ready, power_states)?;
            }
        }
    }
}

pub fn run(
    path: &Path,
    lamps: Vec<LampConfig>,
    curve: ColorCurve,
    dry_run: bool,
    jobs: Receiver<Job>,
    ready: Sender<(String, bool)>,
    power_states: PowerStates,
    diagnostics: bool,
) {
    let mut lamps: BTreeMap<_, _> = lamps
        .into_iter()
        .filter_map(|config| {
            let gateway_id = config.gateway_id.filter(|id| config.enabled && *id > 0)?;
            let mut controller = Controller::default();
            controller.set_color_curve(curve);
            Some((
                config.id,
                Lamp {
                    gateway_id,
                    on_off_only: config.on_off_only,
                    controller,
                    reported_ready: false,
                    next_poll: Instant::now(),
                    pending: None,
                },
            ))
        })
        .collect();
    if lamps.is_empty() {
        return;
    }

    loop {
        let result = Credentials::load(path)
            .and_then(Gateway::connect)
            .and_then(|gateway| {
                serve(
                    gateway,
                    &mut lamps,
                    dry_run,
                    &jobs,
                    &ready,
                    &power_states,
                    diagnostics,
                )
            });
        if let Ok(mut states) = power_states.lock() {
            for id in lamps.keys() {
                states.remove(id);
            }
        }
        match result {
            Ok(()) => return,
            Err(error) => eprintln!("{error}"),
        }
        for (id, lamp) in &mut lamps {
            lamp.controller.disconnect();
            lamp.pending = None;
            lamp.next_poll = Instant::now();
            if lamp.reported_ready {
                let _ = ready.send((id.clone(), false));
                lamp.reported_ready = false;
            }
        }
        // Pending commands must not be replayed after a gateway outage.
        let retry = Instant::now() + RETRY_DELAY;
        while Instant::now() < retry {
            match jobs.recv_timeout(retry.saturating_duration_since(Instant::now())) {
                Ok(_) => {}
                Err(RecvTimeoutError::Disconnected) => return,
                Err(RecvTimeoutError::Timeout) => break,
            }
        }
    }
}
