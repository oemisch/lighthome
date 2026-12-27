//! Compile/layout feasibility probe, not a Matter controller or firmware.
#![no_std]

use core::mem::size_of;
use rs_matter::{Matter, transport::Transport};

/// Layout sizes for the target architecture. This does not include allocations,
/// futures, task stacks, networking or device-specific runtime state.
#[used]
#[unsafe(no_mangle)]
pub static LH_MATTER_LAYOUT_BYTES: [u32; 2] = [
    size_of::<Matter<'static>>() as u32,
    size_of::<Transport>() as u32,
];
