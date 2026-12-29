use badlicht::{ColorCurve, ColorProfile, Command, Controller};
use lighthome_capabilities::{Action, Capability};
use serde::Deserialize;
use std::collections::BTreeSet;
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
    #[serde(skip)]
    pub external_color: bool,
}

impl LampConfig {
    pub(crate) fn capability(&self) -> Capability {
        Capability::from_on_off_only(self.on_off_only)
    }

    pub fn observe_matter(
        &self,
        controller: &mut Controller,
        on: bool,
        level: u8,
        profile: ColorProfile,
    ) -> Option<Command> {
        // Keep the wheel's baseline in sync even when another controller owns color.
        let profile = if self.external_color {
            ColorProfile::BrightnessOnly
        } else {
            profile
        };
        controller.observe_with_profile(on, level, profile)
    }
}

fn delegate_color(lamps: &mut [LampConfig], id: &str) -> Result<(), &'static str> {
    let lamp = lamps
        .iter_mut()
        .find(|lamp| {
            lamp.id == id
                && lamp.gateway_id.is_none()
                && lamp.capability().eligible(Action::Dim, lamp.enabled)
        })
        .ok_or("LIGHTHOME_EXTERNAL_COLOR_LAMP must name an enabled dimmable Matter lamp")?;
    lamp.external_color = true;
    Ok(())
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

// Capture explicit exclusions before the transport split. Missing routes or
// observations do not imply that a configured device is disabled.
pub(crate) fn disabled_ids(lamps: &[LampConfig]) -> BTreeSet<String> {
    lamps
        .iter()
        .filter(|lamp| !lamp.enabled)
        .map(|lamp| lamp.id.clone())
        .collect()
}

pub struct MatterService {
    pub disabled: BTreeSet<String>,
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
    let mut snapshot: Snapshot =
        serde_json::from_slice(&source).map_err(|_| "invalid agent configuration snapshot")?;
    if snapshot.revision != expected {
        return Err("agent configuration revision changed");
    }
    if let Some(id) = std::env::var_os("LIGHTHOME_EXTERNAL_COLOR_LAMP") {
        let id = id.to_str().ok_or("invalid external color lamp ID")?;
        delegate_color(&mut snapshot.effective.lamps, id)?;
        eprintln!("External color control enabled for Matter lamp {id}");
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
    let disabled = disabled_ids(&snapshot.effective.lamps);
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
        disabled,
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
    fn delegated_lamp_still_tracks_brightness_for_wheel_and_group_power() {
        let mut lamps: Vec<LampConfig> = serde_json::from_str(
            r#"[
                {"id":"desk","peer":"bridge","endpoint":1},
                {"id":"floor","peer":"bridge","endpoint":2},
                {"id":"outlet","onOffOnly":true},
                {"id":"gateway","gatewayId":42},
                {"id":"disabled","enabled":false}
            ]"#,
        )
        .unwrap();
        for invalid in ["", "unknown", "bridge", "outlet", "gateway", "disabled"] {
            assert!(delegate_color(&mut lamps, invalid).is_err());
        }
        assert!(lamps.iter().all(|lamp| !lamp.external_color));
        delegate_color(&mut lamps, "desk").unwrap();
        assert!(lamps[0].external_color);
        assert!(lamps[1..].iter().all(|lamp| !lamp.external_color));
        let white = ColorProfile::White {
            mired: 333,
            min: 250,
            max: 454,
        };
        let rgb = ColorProfile::Sunset {
            white: None,
            rgb: None,
        };
        for (index, lamp) in lamps[..2].iter().enumerate() {
            let mut controller = Controller::default();
            assert_eq!(lamp.observe_matter(&mut controller, true, 100, white), None);
            let correction = lamp.observe_matter(&mut controller, true, 75, white);
            let rgb_correction = lamp.observe_matter(&mut controller, true, 50, rgb);
            if index == 0 {
                assert_eq!(correction, None);
                assert_eq!(rgb_correction, None);
            } else {
                assert!(matches!(correction, Some(Command::Temperature(_))));
                assert!(matches!(rgb_correction, Some(Command::Rgb(_))));
            }
            assert_eq!(controller.event(1, 1, 1, 1000, 0), Some(Command::Level(63)));
            assert_eq!(controller.request_power(false), Some(Command::Power(false)));
            assert_eq!(controller.request_power(true), Some(Command::Power(true)));
        }
    }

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
