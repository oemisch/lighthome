//! Transport-neutral, bounded device routing for the ESP32 bench prototype.
//! Only the existing Rust Controller decides which lamp commands to emit.
#![cfg_attr(feature = "firmware", no_std)]

extern crate alloc;
mod ffi;
mod peer_journal;
#[cfg(any(test,feature="matter-firmware"))]
mod cancel_poll;
pub mod config;
pub mod motion;
pub mod gateway_codec;
mod gateway_coap;
#[cfg(any(test,feature="matter-firmware"))]
mod hub_policy;
#[cfg(any(test,feature="matter-firmware"))]
mod discovery_policy;
#[cfg(any(test,feature="matter-firmware"))]
mod matter_rgb_policy;
#[cfg(any(test,feature="matter-firmware"))]
mod managed_policy;
#[cfg(any(test,feature="matter-firmware"))]
mod wheel_trial;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod fabric;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod attestation;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod dcl;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod dcl_trust;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod crl;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod crl_signer;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod onboarding;
#[cfg(any(feature = "matter-firmware", all(test, feature = "discovery-tests")))]
mod fresh_network;
#[cfg(feature = "matter-ble")]
mod ble_commissioning;
#[cfg(feature = "matter-firmware")]
mod commission;
#[cfg(feature = "matter-firmware")]
mod matter;
#[cfg(feature = "matter-firmware")]
mod bridge_onoff;
#[cfg(feature = "matter-firmware")]
mod bridge_level;
#[cfg(feature = "matter-firmware")]
mod bridge_color;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_color_policy;
#[cfg(feature = "matter-firmware")]
mod bridge_router;
#[cfg(feature = "matter-firmware")]
mod bridge_reports;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_store;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_start;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_control;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_network;
#[cfg(any(test,feature="matter-firmware"))]
mod bridge_identity;
#[cfg(feature = "matter-firmware")]
mod bridge_mdns;
#[cfg(feature = "matter-firmware")]
mod bridge_test;
#[cfg(feature = "matter-firmware")]
mod bridge_zigbee;
#[cfg(any(test, feature = "homekit"))]
mod homekit;
#[cfg(feature = "matter-firmware")]
#[path = "../../../src/wheel.rs"]
mod wheel;

use badlicht::Controller;
pub use badlicht::{ColorCurve, ColorProfile, Command};

pub const MAX_LAMPS: usize = 16;
pub const MAX_WHEELS: usize = 8;
/// A target mask uses stable, explicitly configured slots, not network addresses.
pub type Targets = u16;

#[derive(Clone, Copy, Default)]
pub struct Position {
    pub dim: Targets,
    pub power: Targets,
}

#[derive(Clone, Copy)]
pub struct LampConfig {
    pub enabled: bool,
    pub on_off_only: bool,
}

struct Lamp {
    config: LampConfig,
    controller: Controller,
    observed_at: Option<u64>,
    observed_on: bool,
}

#[derive(Clone, Copy)]
pub struct WheelEvent {
    pub source: usize,
    pub endpoint: u16,
    pub kind: u8,
    pub number: u64,
    pub count: u8,
    pub now_ms: u64,
}

pub struct Engine {
    lamps: [Option<Lamp>; MAX_LAMPS],
    wheels: [Option<[Position; 3]>; MAX_WHEELS],
    curve: ColorCurve,
    max_age_ms: u64,
    last_group_power: [Option<u64>;MAX_WHEELS],
}

impl Engine {
    /// The caller sets freshness according to the actual transport subscription/poll SLA.
    pub fn new(max_age_ms: u64) -> Self {
        Self {
            lamps: core::array::from_fn(|_| None),
            wheels: [None; MAX_WHEELS],
            curve: ColorCurve::default(),
            max_age_ms,
            last_group_power: [None;MAX_WHEELS],
        }
    }

    pub fn set_curve(&mut self, curve: ColorCurve) {
        self.curve = curve;
        for lamp in self.lamps.iter_mut().flatten() {
            lamp.controller.set_color_curve(curve);
        }
    }

    pub fn configure_lamp(&mut self, slot: usize, config: LampConfig) -> bool {
        let Some(entry) = self.lamps.get_mut(slot) else {
            return false;
        };
        let mut controller = Controller::default();
        controller.set_color_curve(self.curve);
        *entry = Some(Lamp {
            config,
            controller,
            observed_at: None,
            observed_on: false,
        });
        true
    }

    pub fn configure_wheel(&mut self, slot: usize, positions: [Position; 3]) -> bool {
        if slot >= MAX_WHEELS {
            return false;
        }
        for position in positions {
            for (index, lamp) in self.lamps.iter().enumerate() {
                let bit = 1 << index;
                if (position.dim | position.power) & bit == 0 {
                    continue;
                }
                let Some(lamp) = lamp else {
                    return false;
                };
                if position.dim & bit != 0 && lamp.config.on_off_only {
                    return false;
                }
            }
        }
        self.wheels[slot] = Some(positions);
        self.last_group_power[slot]=None;
        for lamp in self.lamps.iter_mut().flatten() {
            lamp.controller.rebind_wheel_source(slot as u16);
        }
        true
    }

    pub fn disconnect(&mut self, slot: usize) {
        if let Some(Some(lamp)) = self.lamps.get_mut(slot) {
            lamp.observed_at = None;
            lamp.controller.disconnect();
        }
    }

    pub fn wheel_disconnected(&mut self, slot: usize) {
        if slot >= MAX_WHEELS {
            return;
        }
        for lamp in self.lamps.iter_mut().flatten() {
            lamp.controller.reset_wheel_source(slot as u16);
        }
    }

    /// Feed a complete observation, never a partial report or a guessed lamp state.
    /// Returned commands are not confirmations; the transport must read back actual state.
    pub fn observe(
        &mut self,
        slot: usize,
        on: bool,
        level: u8,
        profile: ColorProfile,
        now_ms: u64,
    ) -> Option<Command> {
        let lamp = self.lamps.get_mut(slot)?.as_mut()?;
        if !lamp.config.enabled || (!lamp.config.on_off_only && level == 255) {
            self.disconnect(slot);
            return None;
        }
        if !lamp
            .observed_at
            .is_some_and(|prior| now_ms >= prior && now_ms - prior <= self.max_age_ms)
        {
            lamp.controller.disconnect();
        }
        lamp.observed_at = Some(now_ms);
        lamp.observed_on = on;
        let (level, profile) = if lamp.config.on_off_only {
            (if on { 254 } else { 0 }, ColorProfile::BrightnessOnly)
        } else {
            (level, profile)
        };
        lamp.controller.observe_with_profile(on, level, profile)
    }

    /// Enabled targets for readiness checking before dispatch. A group never
    /// guesses a missing member's power state.
    pub fn targets(&self,source:usize,endpoint:u16)->Targets {
        if !(1..=9).contains(&endpoint) {return 0;}
        let Some(Some(positions))=self.wheels.get(source) else{return 0;};
        let p=positions[usize::from((endpoint-1)/3)];
        let power=endpoint%3==0;
        let mask=if power{p.power}else{p.dim};
        self.lamps.iter().enumerate().fold(0,|bits,(slot,l)|{
            if mask&(1<<slot)!=0 && l.as_ref().is_some_and(|l|l.config.enabled && (power||!l.config.on_off_only)){bits|(1<<slot)}else{bits}
        })
    }

    /// Call from a single owner task. The transport must queue commands without blocking.
    /// Stale, disabled, disconnected or unknown targets never receive commands.
    pub fn event(&mut self, event: WheelEvent, mut emit: impl FnMut(usize, Command)) {
        self.event_at(event, event.now_ms, &mut emit);
    }

    /// Keep gesture timing distinct from dispatch timing for queued transport events.
    /// The caller must invalidate the lane on queue loss; old input never drives a lamp.
    pub fn event_at(&mut self, event: WheelEvent, dispatch_ms: u64, emit: impl FnMut(usize, Command)) {
        self.event_for(event, dispatch_ms, Targets::MAX, emit);
    }

    /// The dispatcher may split a turn across transport lanes. Only the
    /// selected lanes advance gesture state. Never advance a blocked lamp
    /// and then filter its output, since that would lose its pending steps.
    fn event_for(&mut self, event: WheelEvent, dispatch_ms: u64, selected: Targets,
                 mut emit: impl FnMut(usize, Command)) {
        if dispatch_ms < event.now_ms || dispatch_ms - event.now_ms > 3000 ||
            !(1..=9).contains(&event.endpoint) {
            return;
        }
        let Some(Some(positions)) = self.wheels.get(event.source) else {
            return;
        };
        let position = positions[usize::from((event.endpoint - 1) / 3)];
        let power = event.endpoint % 3 == 0;
        let mask = selected & if power { position.power } else { position.dim };
        let enabled=self.targets(event.source,event.endpoint);
        if power && enabled.count_ones()>1 {
            if event.kind!=6 || event.count!=1 ||
                self.last_group_power[event.source].is_some_and(|n|event.number<=n) {return;}
            self.last_group_power[event.source]=Some(event.number);
            let fresh=|l:&Lamp|l.observed_at.is_some_and(|prior|dispatch_ms>=prior && dispatch_ms-prior<=self.max_age_ms);
            // One common decision from the participating lamps only. A
            // missing member is neither an implicit off nor a veto.
            let enabled = self.lamps.iter().enumerate().fold(enabled & selected, |bits,(i,l)| {
                if l.as_ref().is_some_and(fresh) { bits } else { bits & !(1<<i) }
            });
            let on=!self.lamps.iter().enumerate().any(|(i,l)|enabled&(1<<i)!=0 && l.as_ref().is_some_and(|l|l.observed_on));
            for (i,lamp) in self.lamps.iter_mut().enumerate() {
                if enabled&(1<<i)!=0 {
                    if let Some(cmd)=lamp.as_mut().and_then(|l|l.controller.request_power(on)){emit(i,cmd);}
                }
            }
            return;
        }
        for (slot, entry) in self.lamps.iter_mut().enumerate() {
            if mask & (1 << slot) == 0 {
                continue;
            }
            let Some(lamp) = entry else {
                continue;
            };
            if !lamp.config.enabled || (!power && lamp.config.on_off_only) {
                continue;
            }
            if !lamp.observed_at.is_some_and(|prior| {
                dispatch_ms >= prior && dispatch_ms - prior <= self.max_age_ms
            }) {
                lamp.controller.disconnect();
                lamp.observed_at = None;
                continue;
            }
            if let Some(command) = lamp.controller.event_from(
                event.source as u16,
                event.endpoint,
                event.kind,
                event.number,
                event.now_ms,
                event.count,
            ) {
                emit(slot, command);
            }
        }
    }
}

/// A real rule execution used by the firmware at boot, with synthetic lamps only.
/// No radio, private configuration, credentials or hardware are accessed.
#[unsafe(no_mangle)]
pub extern "C" fn lh_rules_self_test() -> u32 {
    let mut engine = Engine::new(30_000);
    if !engine.configure_lamp(
        0,
        LampConfig {
            enabled: true,
            on_off_only: false,
        },
    ) || !engine.configure_wheel(0, [Position { dim: 1, power: 1 }; 3])
    {
        return 1;
    }
    let white = ColorProfile::White {
        mired: 333,
        min: 220,
        max: 490,
    };
    if engine.observe(0, false, 99, white, 0).is_some() {
        return 2;
    }
    let mut result = None;
    engine.event(
        WheelEvent {
            source: 0,
            endpoint: 1,
            kind: 1,
            number: 1,
            count: 0,
            now_ms: 10,
        },
        |slot, cmd| result = Some((slot, cmd)),
    );
    if result != Some((0, Command::Level(13))) {
        return 3;
    }
    if engine.observe(0, true, 2, white, 20) != Some(Command::Temperature(490)) {
        return 4;
    }
    0
}

#[cfg(feature = "firmware")]
mod firmware {
    use core::alloc::{GlobalAlloc, Layout};

    unsafe extern "C" {
        fn lh_alloc(size: usize, align: usize) -> *mut u8;
        fn lh_free(ptr: *mut u8);
        fn lh_abort() -> !;
    }

    struct EspAllocator;
    unsafe impl GlobalAlloc for EspAllocator {
        unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
            unsafe { lh_alloc(layout.size(), layout.align()) }
        }
        unsafe fn dealloc(&self, ptr: *mut u8, _layout: Layout) {
            unsafe { lh_free(ptr) }
        }
    }
    #[global_allocator]
    static ALLOCATOR: EspAllocator = EspAllocator;

    #[panic_handler]
    fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
        unsafe { lh_abort() }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn event(endpoint: u16, number: u64, now_ms: u64) -> WheelEvent {
        WheelEvent {
            source: 0,
            endpoint,
            kind: if endpoint % 3 == 0 { 6 } else { 1 },
            number,
            count: 1,
            now_ms,
        }
    }

    fn fixture() -> Engine {
        let mut engine = Engine::new(100);
        for slot in 0..3 {
            assert!(engine.configure_lamp(
                slot,
                LampConfig {
                    enabled: slot != 2,
                    on_off_only: slot == 1
                }
            ));
        }
        assert!(engine.configure_wheel(
            0,
            [
                Position {
                    dim: 0b101,
                    power: 0b111
                },
                Position::default(),
                Position::default()
            ]
        ));
        engine
    }

    #[test]
    fn boot_self_test() {
        assert_eq!(lh_rules_self_test(), 0);
    }

    #[test]
    fn split_targets_require_fresh_observations_and_filter_disabled_devices() {
        let mut engine = fixture();
        for slot in 0..3 {
            assert_eq!(
                engine.observe(slot, false, 100, ColorProfile::BrightnessOnly, 0),
                None
            );
        }
        let mut commands = Vec::new();
        engine.event(event(1, 1, 1), |slot, cmd| commands.push((slot, cmd)));
        assert_eq!(commands, [(0, Command::Level(13))]);
        commands.clear();
        engine.event(event(3, 2, 2), |slot, cmd| commands.push((slot, cmd)));
        assert_eq!(
            commands,
            [(0, Command::Power(true)), (1, Command::Power(true))]
        );
        commands.clear();
        engine.event(event(3, 3, 101), |slot, cmd| commands.push((slot, cmd)));
        assert!(commands.is_empty());
        // Refresh establishes a baseline without applying a color command.
        assert_eq!(
            engine.observe(
                0,
                true,
                50,
                ColorProfile::White {
                    mired: 333,
                    min: 220,
                    max: 490
                },
                102
            ),
            None
        );
        engine.event(event(2, 4, 103), |slot, cmd| commands.push((slot, cmd)));
        assert_eq!(commands, [(0, Command::Level(37))]);
    }

    #[test]
    fn unknown_targets_and_outlet_dimming_rejected() {
        let mut engine = fixture();
        assert!(!engine.configure_wheel(0, [Position { dim: 2, power: 0 }; 3]));
        assert!(!engine.configure_wheel(
            0,
            [Position {
                dim: 0,
                power: 1 << 15
            }; 3]
        ));
        assert!(!engine.configure_wheel(MAX_WHEELS, [Position::default(); 3]));
    }

    #[test]
    fn disconnect_and_duplicate_reports_do_not_actuate() {
        let mut engine = fixture();
        engine.observe(0, false, 100, ColorProfile::BrightnessOnly, 0);
        let mut commands = Vec::new();
        engine.event(event(1, 1, 1), |slot, cmd| commands.push((slot, cmd)));
        engine.event(event(1, 1, 2), |slot, cmd| commands.push((slot, cmd)));
        engine.disconnect(0);
        engine.event(event(1, 2, 3), |slot, cmd| commands.push((slot, cmd)));
        assert_eq!(commands, [(0, Command::Level(13))]);
    }
    #[test]
    fn queued_event_uses_receipt_for_gesture_and_dispatch_for_freshness() {
        let mut engine=fixture();
        engine.observe(0,true,100,ColorProfile::BrightnessOnly,1000);
        let mut commands=Vec::new();
        // Received before a newer complete observation; still a live input.
        engine.event_at(event(1,1,950),1001,|slot,cmd|commands.push((slot,cmd)));
        assert_eq!(commands,[(0,Command::Level(113))]);
        engine.observe(0,true,113,ColorProfile::BrightnessOnly,1050);
        let mut cumulative=event(1,2,1000);
        cumulative.kind=5;
        cumulative.count=3;
        engine.event_at(cumulative,1051,|slot,cmd|commands.push((slot,cmd)));
        assert_eq!(commands.last(),Some(&(0,Command::Level(138))));
        engine.observe(0,true,138,ColorProfile::BrightnessOnly,4000);
        engine.event_at(event(1,3,1000),4001,|slot,cmd|commands.push((slot,cmd)));
        assert_eq!(commands.len(),2); // expired even though lamp is fresh
    }
    #[test]
    fn explicit_rebind_can_accept_reused_event_numbers_after_priming() {
        let mut engine=fixture();
        engine.observe(0,true,100,ColorProfile::BrightnessOnly,0);
        let mut commands=Vec::new();
        engine.event(event(1,1,1),|slot,cmd|commands.push((slot,cmd)));
        engine.observe(0,true,113,ColorProfile::BrightnessOnly,2);
        engine.wheel_disconnected(0);
        engine.event(event(1,1,3),|slot,cmd|commands.push((slot,cmd)));
        assert_eq!(commands.len(),1); // ordinary disconnect retains dedup
        assert!(engine.configure_wheel(0,[Position{dim:1,power:1};3]));
        engine.event(event(1,1,4),|slot,cmd|commands.push((slot,cmd)));
        assert_eq!(commands.len(),2);
    }

    #[test]
    fn grouped_power_uses_any_on_among_fresh_members() {
        let mut engine=fixture();
        engine.observe(0,true,120,ColorProfile::BrightnessOnly,10);
        let mut commands=Vec::new();
        engine.event(event(3,10,11),|i,c|commands.push((i,c)));
        assert_eq!(commands,[(0,Command::Power(false))]);
        commands.clear();
        engine.observe(1,false,0,ColorProfile::BrightnessOnly,12);
        engine.event(event(3,11,13),|i,c|commands.push((i,c)));
        assert_eq!(commands,[(0,Command::Power(false)),(1,Command::Power(false))]);
        commands.clear();
        engine.event(event(3,11,14),|i,c|commands.push((i,c)));
        assert!(commands.is_empty());
        engine.observe(0,false,120,ColorProfile::BrightnessOnly,15);
        engine.observe(1,false,0,ColorProfile::BrightnessOnly,15);
        engine.event(event(3,12,16),|i,c|commands.push((i,c)));
        assert_eq!(commands,[(0,Command::Power(true)),(1,Command::Power(true))]);
    }

}
