//! Matter OnOff backend for a verified managed Zigbee endpoint.
use crate::{
    bridge_color::ColorBackend,
    bridge_color_policy::{Reading, Target},
};
use alloc::{vec, vec::Vec};
use embassy_time::{Duration, Instant, Timer};

use crate::{
    bridge_level::LevelBackend,
    bridge_onoff::{BackendError, OnOffAction, OnOffBackend},
    config::{Config, MAX_CONFIG_BYTES, bridge_projection::BridgeEndpoint},
};

const POLL_INTERVAL: Duration = Duration::from_millis(75);
const PHYSICAL_TIMEOUT: Duration = Duration::from_secs(4);

unsafe extern "C" {
    pub(crate) fn lh_zigbee_bridge_observe(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        rgb: bool,
        out: *mut u16,
    ) -> u8;
    fn lh_zigbee_bridge_rgb_read(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        x: *mut u16,
        y: *mut u16,
        mired: *mut u16,
        min: *mut u16,
        max: *mut u16,
        mode: *mut u8,
        on: *mut u8,
    ) -> u8;
    fn lh_zigbee_bridge_rgb_begin(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        mode: u8,
        first: u16,
        second: u16,
        transition_ds: u16,
        ticket: *mut u64,
    ) -> u8;
    fn lh_zigbee_bridge_rgb_status(slot: u32, ieee: *const u8, endpoint: u8, ticket: u64) -> u8;
    fn lh_zigbee_bridge_white_read(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        mired: *mut u16,
        min: *mut u16,
        max: *mut u16,
        on: *mut u8,
    ) -> u8;
    fn lh_zigbee_bridge_white_begin(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        mired: u16,
        transition_ds: u16,
        ticket: *mut u64,
    ) -> u8;
    fn lh_zigbee_bridge_white_status(slot: u32, ieee: *const u8, endpoint: u8, ticket: u64) -> u8;
    fn lh_zigbee_bridge_level_read(slot: u32, ieee: *const u8, endpoint: u8, level: *mut u8) -> u8;
    pub(crate) fn lh_zigbee_bridge_level_begin(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        level: u8,
        transition_ds: u16,
        with_on_off: u8,
        ticket: *mut u64,
    ) -> u8;
    fn lh_zigbee_bridge_level_status(slot: u32, ieee: *const u8, endpoint: u8, ticket: u64) -> u8;
    pub(crate) fn lh_config_load(out: *mut u8, capacity: usize, revision: *mut u64) -> i32;
    fn lh_zigbee_managed_configure(slot: u32, ieee: *const u8, endpoint: u8, profile: u8) -> bool;
    fn lh_zigbee_managed_stop();
    fn lh_zigbee_bridge_power_read(slot: u32, ieee: *const u8, endpoint: u8, on: *mut u8) -> u8;
    pub(crate) fn lh_zigbee_bridge_power_begin(
        slot: u32,
        ieee: *const u8,
        endpoint: u8,
        operation: u8,
        ticket: *mut u64,
        requested: *mut u8,
    ) -> u8;
    fn lh_zigbee_bridge_power_status(slot: u32, ieee: *const u8, endpoint: u8, ticket: u64) -> u8;
}

pub(crate) struct ZigbeeOnOff {
    slot: u32,
    ieee: [u8; 8],
    endpoint: u8,
    rgb: bool,
}

async fn wait_for_radio(deadline: Instant) -> Result<(), BackendError> {
    if Instant::now() >= deadline {
        return Err(BackendError::Timeout);
    }
    Timer::after(POLL_INTERVAL).await;
    Ok(())
}

impl crate::bridge_reports::Observe for ZigbeeOnOff {
    fn observe(&self) -> crate::bridge_reports::Observation {
        use crate::bridge_reports::Observation::*;
        let mut data = [0u16; 8];
        match unsafe {
            lh_zigbee_bridge_observe(
                self.slot,
                self.ieee.as_ptr(),
                self.endpoint,
                self.rgb,
                data.as_mut_ptr(),
            )
        } {
            1 => Fresh(data),
            2 => Busy,
            _ => Offline,
        }
    }
}
impl OnOffBackend for ZigbeeOnOff {
    async fn read_fresh(&self) -> Result<bool, BackendError> {
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        loop {
            let mut on = 0;
            let status = unsafe {
                lh_zigbee_bridge_power_read(self.slot, self.ieee.as_ptr(), self.endpoint, &mut on)
            };
            match status {
                1 => return Ok(on != 0),
                2 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Offline),
            }
        }
    }

    async fn apply_confirmed(&self, action: OnOffAction) -> Result<bool, BackendError> {
        let operation = match action {
            OnOffAction::Set(on) => u8::from(on),
            OnOffAction::Toggle => 2,
        };
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        let (ticket, requested) = loop {
            let mut ticket = 0;
            let mut requested = 0;
            let status = unsafe {
                lh_zigbee_bridge_power_begin(
                    self.slot,
                    self.ieee.as_ptr(),
                    self.endpoint,
                    operation,
                    &mut ticket,
                    &mut requested,
                )
            };
            match status {
                1 if ticket != 0 => break (ticket, requested != 0),
                2 => wait_for_radio(deadline)
                    .await
                    .map_err(|_| BackendError::Busy)?,
                0 => return Err(BackendError::Offline),
                _ => return Err(BackendError::Unconfirmed),
            }
        };
        // Never submit again after receiving a ticket. It may have actuated the
        // lamp even if the response was lost or the Matter request was cancelled.
        loop {
            let status = unsafe {
                lh_zigbee_bridge_power_status(self.slot, self.ieee.as_ptr(), self.endpoint, ticket)
            };
            match status {
                2 => return Ok(requested),
                1 | 4 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Unconfirmed),
            }
        }
    }
}

impl LevelBackend for ZigbeeOnOff {
    async fn read_level(&self) -> Result<u8, BackendError> {
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        loop {
            let mut value = 255;
            match unsafe {
                lh_zigbee_bridge_level_read(
                    self.slot,
                    self.ieee.as_ptr(),
                    self.endpoint,
                    &mut value,
                )
            } {
                1 if value < 255 => return Ok(value),
                2 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Offline),
            }
        }
    }
    async fn apply_level(
        &self,
        value: u8,
        transition_ds: u16,
        with_on_off: bool,
    ) -> Result<Option<u8>, BackendError> {
        if !(1..=254).contains(&value) {
            return Err(BackendError::Unconfirmed);
        }
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        let ticket = loop {
            let mut ticket = 0;
            match unsafe {
                lh_zigbee_bridge_level_begin(
                    self.slot,
                    self.ieee.as_ptr(),
                    self.endpoint,
                    value,
                    transition_ds,
                    u8::from(with_on_off),
                    &mut ticket,
                )
            } {
                1 if ticket != 0 => break ticket,
                5 if !with_on_off && ticket == 0 => return Ok(None),
                2 => wait_for_radio(deadline)
                    .await
                    .map_err(|_| BackendError::Busy)?,
                0 => return Err(BackendError::Offline),
                _ => return Err(BackendError::Unconfirmed),
            }
        };
        loop {
            match unsafe {
                lh_zigbee_bridge_level_status(self.slot, self.ieee.as_ptr(), self.endpoint, ticket)
            } {
                2 => return Ok(Some(value)),
                1 | 4 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Unconfirmed),
            }
        }
    }
}

impl ColorBackend for ZigbeeOnOff {
    async fn read_color(&self) -> Result<Reading, BackendError> {
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        loop {
            let mut r = Reading::default();
            let mut on = 0;
            let status = unsafe {
                if self.rgb {
                    lh_zigbee_bridge_rgb_read(
                        self.slot,
                        self.ieee.as_ptr(),
                        self.endpoint,
                        &mut r.x,
                        &mut r.y,
                        &mut r.mired,
                        &mut r.min,
                        &mut r.max,
                        &mut r.mode,
                        &mut on,
                    )
                } else {
                    r.mode = 2;
                    lh_zigbee_bridge_white_read(
                        self.slot,
                        self.ieee.as_ptr(),
                        self.endpoint,
                        &mut r.mired,
                        &mut r.min,
                        &mut r.max,
                        &mut on,
                    )
                }
            };
            match status {
                1 if r.active(self.rgb).is_some() && on <= 1 => {
                    r.on = on != 0;
                    return Ok(r);
                }
                2 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Offline),
            }
        }
    }
    async fn apply_color(
        &self,
        target: Target,
        transition_ds: u16,
    ) -> Result<Target, BackendError> {
        let (mode, first, second) = match target {
            Target::Xy(x, y) if self.rgb => (1, x, y),
            Target::Temperature(t) => (2, t, 0),
            _ => return Err(BackendError::Unconfirmed),
        };
        let deadline = Instant::now() + PHYSICAL_TIMEOUT;
        let ticket = loop {
            let mut ticket = 0;
            let status = unsafe {
                if self.rgb {
                    lh_zigbee_bridge_rgb_begin(
                        self.slot,
                        self.ieee.as_ptr(),
                        self.endpoint,
                        mode,
                        first,
                        second,
                        transition_ds,
                        &mut ticket,
                    )
                } else {
                    lh_zigbee_bridge_white_begin(
                        self.slot,
                        self.ieee.as_ptr(),
                        self.endpoint,
                        first,
                        transition_ds,
                        &mut ticket,
                    )
                }
            };
            match status {
                1 if ticket != 0 => break ticket,
                2 => wait_for_radio(deadline)
                    .await
                    .map_err(|_| BackendError::Busy)?,
                0 => return Err(BackendError::Offline),
                _ => return Err(BackendError::Unconfirmed),
            }
        };
        let poll = if self.rgb {
            lh_zigbee_bridge_rgb_status
        } else {
            lh_zigbee_bridge_white_status
        };
        loop {
            match unsafe { poll(self.slot, self.ieee.as_ptr(), self.endpoint, ticket) } {
                2 => return Ok(target),
                1 | 4 => wait_for_radio(deadline).await?,
                _ => return Err(BackendError::Unconfirmed),
            }
        }
    }
}

struct StopProbe;
impl Drop for StopProbe {
    fn drop(&mut self) {
        unsafe { lh_zigbee_managed_stop() };
    }
}

/// A temporary read-only bridge test uses the accepted topology and the same
/// managed lane as production. The C caller owns exclusive Matter maintenance.
pub(crate) async fn with_probe(
    role: &str,
    expected_revision: Option<u64>,
    shared: bool,
    run: impl AsyncFnOnce(Vec<(&BridgeEndpoint<'_>, ZigbeeOnOff)>) -> Result<(), i32>,
) -> Result<(), i32> {
    let mut raw = vec![0; MAX_CONFIG_BYTES];
    let mut revision = 0;
    let size = unsafe { lh_config_load(raw.as_mut_ptr(), raw.len(), &mut revision) };
    let size = usize::try_from(size).map_err(|_| -9)?;
    if size == 0 || expected_revision.is_some_and(|expected| expected == 0 || expected != revision)
    {
        return Err(-9);
    }
    let config = Config::parse(raw.get(..size).ok_or(-9)?).map_err(|_| -9)?;
    let projected = config.bridge_endpoints().map_err(|_| -9)?;
    let mut selected = Vec::new();
    let mut stop = None;
    for endpoint in projected
        .iter()
        .filter(|e| e.enabled && (role == "--all" || e.role == role))
    {
        let backend = ZigbeeOnOff {
            slot: u32::from(endpoint.slot),
            ieee: endpoint.ieee,
            endpoint: endpoint.zigbee_endpoint,
            rgb: endpoint.profile == crate::config::Profile::Rgb,
        };
        if !unsafe {
            lh_zigbee_managed_configure(
                backend.slot,
                backend.ieee.as_ptr(),
                backend.endpoint,
                endpoint.profile.wire(),
            )
        } {
            return Err(-10);
        }
        // A running observer owns its watches beyond this one-shot probe.
        // Standalone probes clean up even when a later bind fails.
        if !shared {
            stop.get_or_insert_with(|| StopProbe);
        }
        selected.push((endpoint, backend));
    }
    if selected.is_empty() {
        return Err(-9);
    }
    run(selected).await
}
