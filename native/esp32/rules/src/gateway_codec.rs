//! Original IKEA TRÅDFRI gateway, addressed by gateway instance ID.
#[path = "../../../tradfri/src/codec.rs"]
mod codec;

pub use codec::{Color, Device, Error, decode_device, encode_command};
