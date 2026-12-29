//! C ABI for the single-owner ESP-IDF dispatcher task. Every device slot is
//! local to a validated configuration; transports resolve addresses separately.
use super::*;
use alloc::boxed::Box;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct WireCommand {
    pub kind: u8, // 1=power, 2=level, 3=temperature, 4=RGB
    pub value: u16,
    pub rgb: [u8; 3],
}

impl From<Command> for WireCommand {
    fn from(cmd: Command) -> Self {
        let (kind, value, rgb) = match cmd {
            Command::Power(on) => (1, u16::from(on), [0; 3]),
            Command::Level(level) => (2, u16::from(level), [0; 3]),
            Command::Temperature(mired) => (3, mired, [0; 3]),
            Command::Rgb(rgb) => (4, 0, rgb),
        };
        Self { kind, value, rgb }
    }
}

type Emit = extern "C" fn(slot: u8, command: WireCommand, context: *mut core::ffi::c_void);

#[unsafe(no_mangle)]
pub extern "C" fn lh_engine_new(max_age_ms: u64) -> *mut Engine {
    if max_age_ms == 0 {
        return core::ptr::null_mut();
    }
    Box::into_raw(Box::new(Engine::new(max_age_ms)))
}

// Safety contract for every exported pointer: the caller owns the live handle,
// passes it only from one dispatcher task, and never re-enters it from a callback.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_free(engine: *mut Engine) {
    if !engine.is_null() {
        drop(unsafe { Box::from_raw(engine) });
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_lamp(
    engine: *mut Engine,
    slot: u8,
    enabled: bool,
    on_off_only: bool,
) -> bool {
    unsafe { engine.as_mut() }.is_some_and(|e| {
        e.configure_lamp(
            slot.into(),
            LampConfig {
                enabled,
                on_off_only,
            },
        )
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_wheel(
    engine: *mut Engine,
    slot: u8,
    dim1: u16,
    power1: u16,
    dim2: u16,
    power2: u16,
    dim3: u16,
    power3: u16,
) -> bool {
    unsafe { engine.as_mut() }.is_some_and(|e| {
        e.configure_wheel(
            slot.into(),
            [
                Position {
                    dim: dim1,
                    power: power1,
                },
                Position {
                    dim: dim2,
                    power: power2,
                },
                Position {
                    dim: dim3,
                    power: power3,
                },
            ],
        )
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_disconnect(engine: *mut Engine, slot: u8) {
    if let Some(e) = unsafe { engine.as_mut() } {
        e.disconnect(slot.into());
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_observe_white(
    engine: *mut Engine,
    slot: u8,
    on: bool,
    level: u8,
    mired: u16,
    min: u16,
    max: u16,
    now_ms: u64,
    emit: Option<Emit>,
    context: *mut core::ffi::c_void,
) {
    let (Some(e), Some(emit)) = (unsafe { engine.as_mut() }, emit) else {
        return;
    };
    let profile = if mired == 0 {
        ColorProfile::BrightnessOnly
    } else {
        ColorProfile::White { mired, min, max }
    };
    if let Some(command) = e.observe(slot.into(), on, level, profile, now_ms) {
        emit(slot, command.into(), context);
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_observe_sunset(
    engine: *mut Engine,
    slot: u8,
    on: bool,
    level: u8,
    mired: u16,
    min: u16,
    max: u16,
    now_ms: u64,
    emit: Option<Emit>,
    context: *mut core::ffi::c_void,
) {
    let (Some(e), Some(emit)) = (unsafe { engine.as_mut() }, emit) else {
        return;
    };
    if let Some(command) = e.observe(slot.into(), on, level, sunset_profile(mired, min, max), now_ms) {
        emit(slot, command.into(), context);
    }
}

pub(crate) fn sunset_profile(mired: u16, min: u16, max: u16) -> ColorProfile {
    // The Zigbee transport validates these attributes and verifies exact XY writes.
    ColorProfile::Sunset { white: (min != 0).then_some((mired, min, max)), rgb: None }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_event(
    engine: *mut Engine,
    source: u8,
    endpoint: u16,
    kind: u8,
    number: u64,
    count: u8,
    now_ms: u64,
    emit: Option<Emit>,
    context: *mut core::ffi::c_void,
) {
    let (Some(e), Some(emit)) = (unsafe { engine.as_mut() }, emit) else {
        return;
    };
    e.event(
        WheelEvent {
            source: source.into(),
            endpoint,
            kind,
            number,
            count,
            now_ms,
        },
        |slot, command| emit(slot as u8, command.into(), context),
    );
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_event_at(
    engine: *mut Engine, source: u8, endpoint: u16, kind: u8, number: u64, count: u8,
    received_ms: u64, dispatch_ms: u64, emit: Option<Emit>, context: *mut core::ffi::c_void,
) {
    let (Some(e), Some(emit)) = (unsafe { engine.as_mut() }, emit) else { return; };
    e.event_at(WheelEvent {
        source: source.into(), endpoint, kind, number, count, now_ms: received_ms,
    }, dispatch_ms, |slot, command| emit(slot as u8, command.into(), context));
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_engine_wheel_reset(engine: *mut Engine, source: u8) {
    if let Some(e) = unsafe { engine.as_mut() } { e.wheel_disconnected(source.into()); }
}
