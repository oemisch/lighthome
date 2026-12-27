use crate::service::{Job, LampConfig, PowerStates};
use badlicht::{ColorCurve, ColorProfile, Command, Controller};
use lighthome_tradfri::{Color, Credentials, Device, Error, Gateway};
use std::collections::BTreeMap;
use std::path::Path;
use std::sync::mpsc::{Receiver, RecvTimeoutError, Sender};
use std::time::{Duration, Instant};

const POLL_INTERVAL: Duration = Duration::from_secs(2);
const RETRY_DELAY: Duration = Duration::from_secs(10);

struct Lamp {
    gateway_id: u32,
    on_off_only: bool,
    controller: Controller,
    reported_ready: bool,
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
    ready: &Sender<String>,
    power_states: &PowerStates,
) -> Result<Option<Device>, Error> {
    let device = gateway.read(lamp.gateway_id);
    if let Ok(mut states) = power_states.lock() {
        match device {
            Ok(Some(Device::Light { on, .. } | Device::Plug { on })) => {
                states.insert(id.to_owned(), on);
            }
            _ => {
                states.remove(id);
            }
        }
    }
    match device {
        Ok(Some(state)) => {
            if !lamp.reported_ready {
                let _ = ready.send(id.to_owned());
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

fn poll(
    gateway: &mut Gateway,
    lamps: &mut BTreeMap<String, Lamp>,
    dry_run: bool,
    ready: &Sender<String>,
    power_states: &PowerStates,
) -> Result<(), Error> {
    for (id, lamp) in lamps {
        match read_lamp(gateway, id, lamp, ready, power_states) {
            Ok(Some(state)) => {
                if let Some(command) = lamp.observe(state)
                    && !dry_run
                {
                    write(gateway, lamp, state, command)?;
                }
            }
            Ok(None) => {}
            Err(Error::Connection) => return Err(Error::Connection),
            Err(error) => eprintln!("{error}"),
        }
    }
    Ok(())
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
    ready: &Sender<String>,
    power_states: &PowerStates,
) -> Result<(), Error> {
    let mut next_poll = Instant::now();
    loop {
        if Instant::now() >= next_poll {
            poll(&mut gateway, lamps, dry_run, ready, power_states)?;
            next_poll = Instant::now() + POLL_INTERVAL;
        }

        let job = match jobs.recv_timeout(next_poll.saturating_duration_since(Instant::now())) {
            Ok(job) => job,
            Err(RecvTimeoutError::Disconnected) => return Ok(()),
            Err(RecvTimeoutError::Timeout) => continue,
        };
        let Some(lamp) = lamps.get_mut(&job.lamp) else {
            continue;
        };
        if dry_run {
            continue;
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
            && (!lamp.on_off_only || matches!(command, Command::Power(_)))
        {
            if write(&mut gateway, lamp, state, command)? {
                println!("Wheel command acknowledged");
            } else {
                println!("Wheel command failed");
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
    ready: Sender<String>,
    power_states: PowerStates,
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
            .and_then(|gateway| serve(gateway, &mut lamps, dry_run, &jobs, &ready, &power_states));
        if let Ok(mut states) = power_states.lock() {
            for id in lamps.keys() {
                states.remove(id);
            }
        }
        match result {
            Ok(()) => return,
            Err(error) => eprintln!("{error}"),
        }
        for lamp in lamps.values_mut() {
            lamp.controller.disconnect();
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
