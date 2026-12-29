//! Publish the existing agent CLI's runtime snapshot from the native process.
use crate::service::{LampConfig, WheelConfig};
use serde::Serialize;
use std::collections::BTreeMap;
use std::io::{self, Write};
use std::path::{Path, PathBuf};

#[derive(Serialize, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
enum Status {
    Connected,
    Waiting,
    Disabled,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Device {
    id: String,
    kind: &'static str,
    transport: &'static str,
    status: Status,
    status_changed_at: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    last_contact_at: Option<String>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Snapshot<'a> {
    schema_version: u32,
    pid: u32,
    started_at: &'a str,
    updated_at: &'a str,
    config_revision: &'a str,
    devices: Vec<&'a Device>,
}

pub struct Health {
    path: PathBuf,
    revision: String,
    started_at: String,
    devices: BTreeMap<String, Device>,
}

impl Health {
    pub fn new(
        path: &Path,
        revision: &str,
        lamps: &[LampConfig],
        wheels: &[WheelConfig],
    ) -> io::Result<Self> {
        let started_at = stamp()?;
        let devices = lamps
            .iter()
            .map(|lamp| {
                let transport = if lamp.gateway_id.is_some() {
                    "tradfri"
                } else {
                    "matter"
                };
                let status = if lamp.enabled {
                    Status::Waiting
                } else {
                    Status::Disabled
                };
                (
                    lamp.id.clone(),
                    Device {
                        id: lamp.id.clone(),
                        kind: "lamp",
                        transport,
                        status,
                        status_changed_at: started_at.clone(),
                        last_contact_at: None,
                    },
                )
            })
            .chain(wheels.iter().map(|wheel| {
                (
                    format!("wheel:{}", wheel.id),
                    Device {
                        id: wheel.id.clone(),
                        kind: "wheel",
                        transport: "matter",
                        status: Status::Waiting,
                        status_changed_at: started_at.clone(),
                        last_contact_at: None,
                    },
                )
            }))
            .collect();

        let health = Self {
            path: path.into(),
            revision: revision.to_owned(),
            started_at,
            devices,
        };
        health.flush()?;
        Ok(health)
    }

    pub fn update(&mut self, device_key: &str, connected: bool) {
        let Some(device) = self.devices.get_mut(device_key) else {
            return;
        };
        if device.status == Status::Disabled {
            return;
        }

        let Ok(at) = stamp() else {
            return;
        };
        let status = if connected {
            device.last_contact_at = Some(at.clone());
            Status::Connected
        } else {
            Status::Waiting
        };
        if device.status != status {
            device.status = status;
            device.status_changed_at = at;
        }
    }

    pub fn flush(&self) -> io::Result<()> {
        let updated_at = stamp()?;
        let snapshot = Snapshot {
            schema_version: 1,
            pid: std::process::id(),
            started_at: &self.started_at,
            updated_at: &updated_at,
            config_revision: &self.revision,
            devices: self.devices.values().collect(),
        };
        let parent = self
            .path
            .parent()
            .filter(|path| !path.as_os_str().is_empty())
            .unwrap_or(Path::new("."));
        // A private temporary file in the same directory keeps partial output invisible.
        let mut file = tempfile::NamedTempFile::new_in(parent)?;
        serde_json::to_writer(&mut file, &snapshot)?;
        file.write_all(b"\n")?;
        file.persist(&self.path)?;
        Ok(())
    }
}

fn stamp() -> io::Result<String> {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_err(io::Error::other)?;
    let seconds = libc::time_t::try_from(now.as_secs()).map_err(io::Error::other)?;
    let mut utc = std::mem::MaybeUninit::<libc::tm>::uninit();
    // gmtime_r writes a broken-down UTC time to the supplied buffer on success.
    if unsafe { libc::gmtime_r(&seconds, utc.as_mut_ptr()) }.is_null() {
        return Err(io::Error::last_os_error());
    }
    let utc = unsafe { utc.assume_init() };
    Ok(format!(
        "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
        utc.tm_year + 1900,
        utc.tm_mon + 1,
        utc.tm_mday,
        utc.tm_hour,
        utc.tm_min,
        utc.tm_sec,
        now.subsec_millis()
    ))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{fs, os::unix::fs::PermissionsExt};

    #[test]
    fn writes_legacy_compatible_state_and_distinguishes_waiting_from_disabled() {
        let folder = tempfile::tempdir().unwrap();
        let path = folder.path().join("runtime-status.json");
        let lamps = [LampConfig {
            id: "fixture-lamp".into(),
            peer: None,
            endpoint: None,
            gateway_id: Some(1001),
            enabled: false,
            on_off_only: false,
            external_color: false,
        }];
        let wheels = [WheelConfig {
            id: "fixture-wheel".into(),
            positions: [None, None, None],
        }];
        let mut health = Health::new(&path, "missing", &lamps, &wheels).unwrap();
        health.update("fixture-lamp", true);
        health.update("wheel:fixture-wheel", true);
        health.flush().unwrap();

        let raw: serde_json::Value = serde_json::from_slice(&fs::read(&path).unwrap()).unwrap();
        assert_eq!(raw["schemaVersion"], 1);
        assert_eq!(raw["pid"], std::process::id());
        assert_eq!(raw["configRevision"], "missing");
        assert!(raw["updatedAt"].as_str().unwrap().ends_with('Z'));
        assert_eq!(raw["devices"][0]["id"], "fixture-lamp");
        assert_eq!(raw["devices"][0]["transport"], "tradfri");
        assert_eq!(raw["devices"][0]["status"], "disabled");
        assert_eq!(raw["devices"][1]["id"], "fixture-wheel");
        assert_eq!(raw["devices"][1]["status"], "connected");
        assert!(raw["devices"][1]["lastContactAt"].is_string());
        assert_eq!(
            fs::metadata(&path).unwrap().permissions().mode() & 0o777,
            0o600
        );

        health.update("wheel:fixture-wheel", false);
        health.flush().unwrap();
        let raw: serde_json::Value = serde_json::from_slice(&fs::read(&path).unwrap()).unwrap();
        assert_eq!(raw["devices"][1]["status"], "waiting");
        assert!(raw["devices"][1]["lastContactAt"].is_string());
    }
}
