//! TRÅDFRI device resource exchange on a caller-owned, authenticated DTLS session.
use alloc::{string::ToString, vec::Vec};
use coap_lite::{
    CoapOption, ContentFormat, MessageClass, MessageType, Packet, RequestType, ResponseType,
};

pub struct Exchange {
    mid: u16,
    token: [u8; 8],
    write: bool,
}
impl Exchange {
    pub fn new(mid: u16, token: [u8; 8], write: bool) -> Self {
        Self { mid, token, write }
    }
    pub fn request(&self, id: u32, payload: Option<Vec<u8>>) -> Result<Vec<u8>, ()> {
        if id == 0 || self.write != payload.is_some() {
            return Err(());
        }
        let mut p = Packet::new();
        p.header.set_type(MessageType::Confirmable);
        p.header.code = MessageClass::Request(if self.write {
            RequestType::Put
        } else {
            RequestType::Get
        });
        p.header.message_id = self.mid;
        p.set_token(self.token.to_vec());
        p.add_option(CoapOption::UriPath, b"15001".to_vec());
        p.add_option(CoapOption::UriPath, id.to_string().into_bytes());
        if let Some(data) = payload {
            p.set_content_format(ContentFormat::ApplicationJSON);
            p.payload = data;
        }
        p.to_bytes().map_err(|_| ())
    }

    // Reject incomplete/segmented data. Never accept a delayed reply for
    // a previous request as the state of a different lamp.
    pub fn reply(&self, data: &[u8]) -> Result<Option<Vec<u8>>, ()> {
        let p = Packet::from_bytes(data).map_err(|_| ())?;
        if p.header.get_version() != 1
            || p.header.get_type() != MessageType::Acknowledgement
            || p.header.message_id != self.mid
            || p.get_token() != self.token
        {
            return Ok(None);
        }
        let want = if self.write {
            ResponseType::Changed
        } else {
            ResponseType::Content
        };
        if p.header.code != MessageClass::Response(want)
            || p.get_option(CoapOption::Block2).is_some()
        {
            return Err(());
        }
        Ok(Some(p.payload))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn read_response_matches_both_token_and_message_id() {
        let x = Exchange::new(4, [8; 8], false);
        let mut p = Packet::from_bytes(&x.request(17, None).unwrap()).unwrap();
        assert_eq!(
            p.get_option(CoapOption::UriPath)
                .unwrap()
                .iter()
                .cloned()
                .collect::<Vec<_>>(),
            [b"15001".to_vec(), b"17".to_vec()]
        );
        assert!(x.request(0, None).is_err());
        p.header.set_type(MessageType::Acknowledgement);
        p.header.code = MessageClass::Response(ResponseType::Content);
        p.payload = b"{}".to_vec();
        let data = p.to_bytes().unwrap();
        assert_eq!(x.reply(&data), Ok(Some(p.payload.clone())));
        assert_eq!(Exchange::new(3, [8; 8], false).reply(&data), Ok(None));
        assert_eq!(Exchange::new(4, [9; 8], false).reply(&data), Ok(None));
        assert!(Exchange::new(4, [8; 8], true).reply(&data).is_err());
        p.add_option(CoapOption::Block2, vec![8]);
        assert!(x.reply(&p.to_bytes().unwrap()).is_err());
    }
}

#[cfg(feature = "matter-firmware")]
mod esp {
    use super::*;
    use crate::gateway_codec::{Color, Device, decode_device};
    use core::ffi::c_void;
    unsafe extern "C" {
        fn lh_gateway_write(ctx: *mut c_void, data: *const u8, len: usize) -> i32;
        fn lh_gateway_read(ctx: *mut c_void, data: *mut u8, len: usize, timeout: u32) -> i32;
        fn esp_fill_random(dest: *mut u8, len: usize);
    }
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn lh_gateway_probe(ctx: *mut c_void, id: u32, mid: u16) -> i32 {
        if ctx.is_null() || id == 0 {
            return -1;
        }
        let mut token = [0; 8];
        unsafe { esp_fill_random(token.as_mut_ptr(), token.len()) };
        let exchange = Exchange::new(mid, token, false);
        let Ok(req) = exchange.request(id, None) else {
            return -2;
        };
        let mut buf = alloc::vec![0u8;4096];
        for _ in 0..2 {
            if unsafe { lh_gateway_write(ctx, req.as_ptr(), req.len()) } != req.len() as i32 {
                return -3;
            }
            for _ in 0..3 {
                let n = unsafe { lh_gateway_read(ctx, buf.as_mut_ptr(), buf.len(), 2500) };
                if n == 0 {
                    break;
                }
                if n < 0 || n as usize > buf.len() {
                    return -4;
                }
                let payload = match exchange.reply(&buf[..n as usize]) {
                    Ok(Some(v)) => v,
                    Ok(None) => continue,
                    Err(()) => return -5,
                };
                return match decode_device(&payload, id) {
                    Ok(Some(Device::Light {
                        color: Color::Rgb(_),
                        ..
                    })) => 1,
                    Ok(Some(Device::Light {
                        color: Color::White(_),
                        ..
                    })) => 2,
                    Ok(Some(Device::Light {
                        color: Color::Fixed,
                        ..
                    })) => 3,
                    Ok(Some(Device::Plug { .. })) => 4,
                    Ok(None) => 0,
                    Err(_) => -6,
                };
            }
        }
        -7
    }
}
