use badlicht::{ColorCurve, Command};
use serde::Deserialize;
use std::path::Path;
use std::sync::mpsc::{self, Receiver, Sender};
use std::time::Duration;

#[derive(Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct LampConfig {
    pub id: String,
    pub peer: Option<String>,
    pub endpoint: Option<u16>,
    pub gateway_id: Option<u32>,
    #[serde(default = "enabled")]
    pub enabled: bool,
    #[serde(default)]
    pub on_off_only: bool,
}

fn enabled() -> bool {
    true
}

pub type PowerStates = std::sync::Arc<std::sync::Mutex<std::collections::BTreeMap<String, bool>>>;

pub struct Job {
    pub lamp: String,
    pub command: Option<Command>,
    pub wheel: Option<(u16, crate::wheel::WheelEvent, u64)>,
    pub received: std::time::Instant,
}

#[derive(Deserialize)]
struct Snapshot {
    revision: String,
    effective: Effective,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct Effective {
    lamps: Vec<LampConfig>,
    wheels: Vec<WheelConfig>,
    color_profile: Profile,
}

#[derive(Clone, Deserialize)]
pub struct WheelConfig {
    pub id: String,
    pub positions: [Option<Position>; 3],
}

#[derive(Clone, Deserialize)]
#[serde(untagged)]
pub enum Targets {
    One(String),
    Many(Vec<String>),
}

impl Targets {
    pub fn ids(&self) -> &[String] {
        match self {
            Self::One(id) => std::slice::from_ref(id),
            Self::Many(ids) => ids,
        }
    }
}

#[derive(Clone, Deserialize)]
#[serde(untagged)]
pub enum Position {
    Both(Targets),
    Split {
        dim: Option<Targets>,
        power: Option<Targets>,
    },
}

impl Position {
    pub fn targets(&self, power_action: bool) -> Option<&Targets> {
        match self {
            Self::Both(targets) => Some(targets),
            Self::Split { dim, power } => {
                if power_action {
                    power.as_ref()
                } else {
                    dim.as_ref()
                }
            }
        }
    }
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct Profile {
    warm_kelvin: Option<u16>,
    bright_kelvin: u16,
    gamma: f64,
    rgb_split: f64,
    rgb: [[u8; 3]; 3],
}

pub struct MatterService {
    pub lamps: Vec<LampConfig>,
    pub wheels: Vec<WheelConfig>,
    pub curve: ColorCurve,
    pub gateway: mpsc::SyncSender<Job>,
    pub ready: Sender<(String, bool)>,
    pub stop: Receiver<()>,
    pub states: PowerStates,
    pub dry_run: bool,
    pub diagnostics: bool,
}

pub enum Mode<'a> {
    Trial { duration: Duration, dry_run: bool },
    Continuous(&'a Path),
}

#[cfg(feature = "service")]
pub fn run(
    state: &Path,
    config: &Path,
    gateway_path: &Path,
    expected: &str,
    mode: Mode<'_>,
) -> Result<(), &'static str> {
    let source = crate::read_export(
        std::fs::File::open(config).map_err(|_| "could not open configuration snapshot")?,
    )?;
    let snapshot: Snapshot =
        serde_json::from_slice(&source).map_err(|_| "invalid agent configuration snapshot")?;
    if snapshot.revision != expected {
        return Err("agent configuration revision changed");
    }
    let (duration, dry_run, mut health) = match mode {
        Mode::Trial { duration, dry_run } => (Some(duration), dry_run, None),
        Mode::Continuous(path) => {
            let health = crate::health::Health::new(
                path,
                expected,
                &snapshot.effective.lamps,
                &snapshot.effective.wheels,
            )
            .map_err(|_| "could not initialize runtime health")?;
            (None, false, Some(health))
        }
    };
    let profile = snapshot.effective.color_profile;
    let curve = ColorCurve::new(
        profile.warm_kelvin.unwrap_or(0),
        profile.bright_kelvin,
        profile.gamma,
        profile.rgb_split,
        profile.rgb,
    )
    .ok_or("invalid color profile")?;
    let (gateway, lamps): (Vec<_>, Vec<_>) = snapshot
        .effective
        .lamps
        .into_iter()
        .filter(|lamp| lamp.enabled)
        .partition(|lamp| lamp.gateway_id.is_some());
    let expected_lamps = gateway.len() + lamps.len();
    let state = crate::read_export(crate::open_state(state)?)?;
    let fabric = crate::matter::FabricExport::parse(&state)?;
    drop(state);
    let (gateway_jobs, jobs) = mpsc::sync_channel(64);
    let (report, reports) = mpsc::channel();
    let states = PowerStates::default();
    let expected_wheels = snapshot.effective.wheels.len();
    let (stop, stop_receiver) = mpsc::channel();
    let matter = MatterService {
        lamps,
        wheels: snapshot.effective.wheels,
        curve,
        gateway: gateway_jobs,
        ready: report.clone(),
        stop: stop_receiver,
        states: states.clone(),
        dry_run,
        diagnostics: duration.is_some(),
    };
    std::thread::scope(|scope| {
        let gateway = scope.spawn(move || {
            if !gateway.is_empty() {
                crate::gateway_service::run(
                    gateway_path,
                    gateway,
                    curve,
                    dry_run,
                    jobs,
                    report,
                    states,
                    duration.is_some(),
                );
            }
        });
        let worker = std::thread::Builder::new()
            .stack_size(8 * 1024 * 1024)
            .spawn_scoped(scope, move || crate::matter::serve(fabric, matter))
            .map_err(|_| "could not start Matter service")?;
        let deadline = duration.map(|duration| std::time::Instant::now() + duration);
        let mut online = std::collections::BTreeSet::new();
        let mut ever_ready = false;
        let mut health_failed = false;
        loop {
            let timeout = match deadline {
                Some(deadline) => {
                    match deadline.checked_duration_since(std::time::Instant::now()) {
                        Some(remaining) => remaining.min(Duration::from_secs(30)),
                        None => break,
                    }
                }
                None => Duration::from_secs(30),
            };
            match reports.recv_timeout(timeout) {
                Ok((id, connected)) => {
                    if connected {
                        online.insert(id.clone());
                    } else {
                        online.remove(&id);
                    }
                    if let Some(health) = health.as_mut() {
                        health.update(&id, connected);
                    }
                    if !ever_ready && online.len() == expected_lamps + expected_wheels {
                        ever_ready = true;
                        println!("Native lighting devices ready");
                        if duration.is_some() {
                            println!("Native trial devices ready");
                        }
                    }
                }
                Err(mpsc::RecvTimeoutError::Disconnected) => break,
                Err(mpsc::RecvTimeoutError::Timeout) => {}
            }
            if let Some(health) = health.as_ref()
                && health.flush().is_err()
            {
                health_failed = true;
                break;
            }
        }
        let _ = stop.send(());
        worker.join().map_err(|_| "Matter service panicked")??;
        gateway.join().map_err(|_| "TRÅDFRI worker panicked")?;
        if health_failed {
            return Err("could not update runtime health");
        }
        if duration.is_none() {
            return Err("native workers exited");
        }
        let wheels = online.iter().filter(|id| id.starts_with("wheel:")).count();
        let lamps = online.len() - wheels;
        println!("Lamp states confirmed: {lamps}/{expected_lamps}");
        println!("Wheel subscriptions established: {wheels}/{expected_wheels}");
        if lamps != expected_lamps || wheels != expected_wheels {
            return Err("some configured lamps did not report");
        }
        Ok(())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn preserves_agent_snapshot_defaults_and_split_wheel_targets() {
        let cfg: Snapshot = serde_json::from_str(
            r#"{
                "revision":"fixture",
                "effective":{
                    "lamps":[
                        {"id":"lamp","peer":"lamp"},
                        {"id":"outlet","gatewayId":123,"enabled":true,"onOffOnly":true}
                    ],
                    "wheels":[{"id":"wheel","positions":[
                        {"dim":"lamp","power":["lamp","outlet"]}, null, "lamp"
                    ]}],
                    "colorProfile":{
                        "warmKelvin":null,"brightKelvin":3000,"gamma":1.2,"rgbSplit":0.4,
                        "rgb":[[255,104,18],[255,152,57],[255,180,119]]
                    },
                    "roles":[]
                }
            }"#,
        )
        .unwrap();
        assert_eq!(cfg.revision, "fixture");
        assert!(cfg.effective.lamps[0].enabled);
        assert!(cfg.effective.lamps[1].on_off_only);
        let first = cfg.effective.wheels[0].positions[0].as_ref().unwrap();
        assert_eq!(first.targets(false).unwrap().ids(), ["lamp"]);
        assert_eq!(first.targets(true).unwrap().ids(), ["lamp", "outlet"]);
    }
}
