#![cfg(unix)]

//! Native client for the original IKEA gateway. Drive all requests on one I/O thread.
use badlicht::Command;
use serde::Deserialize;
mod codec;
pub use codec::{Color, Device};
use codec::{decode_device, encode_command};
use std::collections::BTreeMap;
use std::ffi::{CString, c_char, c_int, c_void};
use std::fs::OpenOptions;
use std::io::Read;
use std::net::{Ipv4Addr, ToSocketAddrs};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::ptr::NonNull;
use std::sync::Once;

const MAX_CREDENTIAL_BYTES: u64 = 4096;
const MAX_REPLY_BYTES: usize = 16 * 1024;
const MAX_PENDING_REQUESTS: usize = 8;
const PORT: u16 = 5684;
unsafe extern "C" {
    fn tradfri_coap_init();
    fn tradfri_coap_open(
        host: *const u8,
        port: u16,
        identity: *const u8,
        identity_length: usize,
        key: *const u8,
        key_length: usize,
    ) -> *mut c_void;
    fn tradfri_coap_close(client: *mut c_void);
    fn tradfri_coap_request(
        client: *mut c_void,
        id: *const c_char,
        payload: *const u8,
        payload_size: usize,
        reply: *mut u8,
        reply_size: *mut usize,
        timeout_ms: u32,
    ) -> c_int;
    fn tradfri_coap_start(
        client: *mut c_void,
        id: *const c_char,
        payload: *const u8,
        payload_size: usize,
        reply: *mut u8,
        reply_size: usize,
        timeout_ms: u32,
    ) -> *mut c_void;
    fn tradfri_coap_process(client: *mut c_void) -> c_int;
    fn tradfri_coap_result(request: *mut c_void, reply_size: *mut usize) -> c_int;
    fn tradfri_coap_finish(client: *mut c_void, request: *mut c_void);
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Error {
    Credentials,
    Resolve,
    Connection,
    Timeout,
    Busy,
    InvalidResponse,
    Rejected(u8),
    UnsupportedCommand,
}

impl std::fmt::Display for Error {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Credentials => formatter.write_str("Invalid private TRÅDFRI credentials"),
            Self::Resolve => formatter.write_str("TRÅDFRI gateway address did not resolve"),
            Self::Connection => formatter.write_str("TRÅDFRI connection or request failed"),
            Self::Timeout => formatter.write_str("TRÅDFRI device request timed out"),
            Self::Busy => formatter.write_str("TRÅDFRI gateway request queue is full"),
            Self::InvalidResponse => formatter.write_str("Invalid TRÅDFRI gateway response"),
            Self::Rejected(code) => write!(
                formatter,
                "TRÅDFRI gateway returned {}.{:02}",
                code >> 5,
                code & 31
            ),
            Self::UnsupportedCommand => formatter.write_str("Unsupported TRÅDFRI command"),
        }
    }
}

impl std::error::Error for Error {}

#[derive(Deserialize)]
pub struct Credentials {
    version: u8,
    host: String,
    identity: String,
    psk: String,
}

fn valid_host(host: &str) -> bool {
    if host.parse::<Ipv4Addr>().is_ok() {
        return true;
    }
    let Some(name) = host.strip_suffix(".local") else {
        return false;
    };
    host.len() <= 253
        && name.split('.').all(|label| {
            let bytes = label.as_bytes();
            (1..=63).contains(&bytes.len())
                && bytes[0].is_ascii_alphanumeric()
                && bytes[bytes.len() - 1].is_ascii_alphanumeric()
                && bytes
                    .iter()
                    .all(|byte| byte.is_ascii_alphanumeric() || *byte == b'-')
        })
}

impl Credentials {
    pub fn load(path: &Path) -> Result<Self, Error> {
        let file = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(path)
            .map_err(|_| Error::Credentials)?;
        let metadata = file.metadata().map_err(|_| Error::Credentials)?;
        if !metadata.is_file()
            || metadata.mode() & 0o077 != 0
            || metadata.uid() != unsafe { libc::geteuid() }
            || metadata.len() > MAX_CREDENTIAL_BYTES
        {
            return Err(Error::Credentials);
        }

        let mut bytes = Vec::new();
        file.take(MAX_CREDENTIAL_BYTES + 1)
            .read_to_end(&mut bytes)
            .map_err(|_| Error::Credentials)?;
        if bytes.len() as u64 > MAX_CREDENTIAL_BYTES {
            return Err(Error::Credentials);
        }
        let credentials: Self = serde_json::from_slice(&bytes).map_err(|_| Error::Credentials)?;
        if credentials.version != 1
            || !valid_host(&credentials.host)
            || credentials.identity.is_empty()
            || credentials.identity.as_bytes().contains(&0)
            || credentials.psk.is_empty()
        {
            return Err(Error::Credentials);
        }
        Ok(credentials)
    }
}

#[derive(Clone, Copy, Debug, Eq, Ord, PartialEq, PartialOrd)]
pub struct RequestId(u64);

pub enum Response {
    Read(Option<Device>),
    Written,
}

enum RequestKind {
    Read(u32),
    Write,
}

struct Pending {
    request: NonNull<c_void>,
    reply: Vec<u8>,
    kind: RequestKind,
}

pub struct Gateway {
    session: Option<NonNull<c_void>>,
    reply: Vec<u8>,
    pending: BTreeMap<RequestId, Pending>,
    spare_replies: Vec<Vec<u8>>,
    next_id: u64,
    // libcoap's PSK setup may retain pointers into these allocations.
    _credentials: Credentials,
}

impl Gateway {
    pub fn connect(credentials: Credentials) -> Result<Self, Error> {
        let address = (credentials.host.as_str(), PORT)
            .to_socket_addrs()
            .map_err(|_| Error::Resolve)?
            .find_map(|address| match address.ip() {
                std::net::IpAddr::V4(address) => Some(address),
                _ => None,
            })
            .ok_or(Error::Resolve)?;
        Self::connect_at(credentials, address, PORT)
    }

    fn connect_at(credentials: Credentials, address: Ipv4Addr, port: u16) -> Result<Self, Error> {
        static COAP_STARTUP: Once = Once::new();
        COAP_STARTUP.call_once(|| unsafe { tradfri_coap_init() });
        let session = unsafe {
            tradfri_coap_open(
                address.octets().as_ptr(),
                port,
                credentials.identity.as_ptr(),
                credentials.identity.len(),
                credentials.psk.as_ptr(),
                credentials.psk.len(),
            )
        };
        Ok(Self {
            session: Some(NonNull::new(session).ok_or(Error::Connection)?),
            reply: Vec::new(),
            pending: BTreeMap::new(),
            spare_replies: Vec::new(),
            next_id: 0,
            _credentials: credentials,
        })
    }

    pub fn inventory(&mut self) -> Result<Vec<u32>, Error> {
        let bytes = self.request(None, &[], 69)?;
        let ids: Vec<u32> = serde_json::from_slice(bytes).map_err(|_| Error::InvalidResponse)?;
        if ids.contains(&0) {
            return Err(Error::InvalidResponse);
        }
        Ok(ids)
    }

    /// Unsupported or offline accessories return None.
    pub fn read(&mut self, id: u32) -> Result<Option<Device>, Error> {
        let bytes = self.request(Some(id), &[], 69)?;
        decode_device(bytes, id).map_err(|_| Error::InvalidResponse)
    }

    /// Commands use a fresh state from the caller to validate capabilities.
    pub fn write(&mut self, id: u32, state: Device, command: Command) -> Result<(), Error> {
        let bytes = encode_command(state, command).map_err(|_| Error::UnsupportedCommand)?;
        self.request(Some(id), &bytes, 68)?;
        Ok(())
    }

    fn request(&mut self, id: Option<u32>, payload: &[u8], expected: u8) -> Result<&[u8], Error> {
        if id == Some(0) {
            return Err(Error::UnsupportedCommand);
        }
        let id = id.map(|id| CString::new(id.to_string()).expect("numeric device id"));
        let id = id.as_ref().map_or(std::ptr::null(), |id| id.as_ptr());
        let session = self.session.ok_or(Error::Connection)?;
        self.reply.clear();
        self.reply.reserve(MAX_REPLY_BYTES);
        let mut size = MAX_REPLY_BYTES;
        // SAFETY: the reply has at least MAX_REPLY_BYTES of writable capacity.
        // The C shim only uses these buffers synchronously, writes at most size
        // bytes and returns the number of initialized reply bytes through size.
        let result = unsafe {
            tradfri_coap_request(
                session.as_ptr(),
                id,
                payload.as_ptr(),
                payload.len(),
                self.reply.as_mut_ptr(),
                &mut size,
                6000,
            )
        };
        if result < 0 {
            self.close();
        }
        match result {
            -2 => Err(Error::InvalidResponse),
            result if result < 0 => Err(Error::Connection),
            code if code == i32::from(expected) && size <= MAX_REPLY_BYTES => {
                // SAFETY: the successful call initialized the reported prefix.
                unsafe { self.reply.set_len(size) };
                Ok(&self.reply)
            }
            code => Err(Error::Rejected(code as u8)),
        }
    }
    pub fn start_read(&mut self, id: u32) -> Result<RequestId, Error> {
        self.start(id, &[], RequestKind::Read(id))
    }

    pub fn start_write(
        &mut self,
        id: u32,
        state: Device,
        command: Command,
    ) -> Result<RequestId, Error> {
        let bytes = encode_command(state, command).map_err(|_| Error::UnsupportedCommand)?;
        self.start(id, &bytes, RequestKind::Write)
    }

    fn start(&mut self, id: u32, payload: &[u8], kind: RequestKind) -> Result<RequestId, Error> {
        if id == 0 {
            return Err(Error::UnsupportedCommand);
        }
        if self.pending.len() >= MAX_PENDING_REQUESTS {
            return Err(Error::Busy);
        }
        let session = self.session.ok_or(Error::Connection)?;
        let id = CString::new(id.to_string()).expect("numeric device id");
        let mut reply = self
            .spare_replies
            .pop()
            .unwrap_or_else(|| Vec::with_capacity(MAX_REPLY_BYTES));
        // SAFETY: the C request borrows the reply allocation until finish().
        // Moving the Vec into the pending table leaves that allocation stable.
        let request = unsafe {
            tradfri_coap_start(
                session.as_ptr(),
                id.as_ptr(),
                payload.as_ptr(),
                payload.len(),
                reply.as_mut_ptr(),
                MAX_REPLY_BYTES,
                6000,
            )
        };
        let request = NonNull::new(request).ok_or(Error::Connection)?;
        self.next_id += 1;
        let key = RequestId(self.next_id);
        self.pending.insert(
            key,
            Pending {
                request,
                reply,
                kind,
            },
        );
        Ok(key)
    }

    /// Drive the context once without waiting for any given request.
    pub fn process(&mut self) -> Result<(), Error> {
        let session = self.session.ok_or(Error::Connection)?;
        if unsafe { tradfri_coap_process(session.as_ptr()) } < 0 {
            return Err(Error::Connection);
        }
        Ok(())
    }

    /// Consume a response once available, leaving other in-flight requests intact.
    pub fn response(&mut self, key: RequestId) -> Option<Result<Response, Error>> {
        let session = self.session?;
        let entry = self.pending.get(&key)?;
        let mut size = 0;
        let result = unsafe { tradfri_coap_result(entry.request.as_ptr(), &mut size) };
        if result == 0 {
            return None;
        }
        let mut entry = self.pending.remove(&key).expect("known request");
        // Finish detaches the pointer before Rust recycles its allocation.
        unsafe { tradfri_coap_finish(session.as_ptr(), entry.request.as_ptr()) };
        let response = match result {
            -3 => Err(Error::Timeout),
            -2 => Err(Error::InvalidResponse),
            result if result < 0 => Err(Error::Connection),
            code if size > MAX_REPLY_BYTES => Err(Error::Rejected(code as u8)),
            69 if matches!(entry.kind, RequestKind::Read(_)) => {
                let RequestKind::Read(id) = entry.kind else {
                    unreachable!()
                };
                // SAFETY: libcoap initialized exactly this prefix and can no longer write.
                unsafe { entry.reply.set_len(size) };
                decode_device(&entry.reply, id)
                    .map(Response::Read)
                    .map_err(|_| Error::InvalidResponse)
            }
            68 if matches!(entry.kind, RequestKind::Write) => Ok(Response::Written),
            code => Err(Error::Rejected(code as u8)),
        };
        entry.reply.clear();
        self.spare_replies.push(entry.reply);
        Some(response)
    }

    /// Discard a background read before taking a fresh snapshot for a command.
    pub fn cancel(&mut self, key: RequestId) {
        if let (Some(session), Some(entry)) = (self.session, self.pending.remove(&key)) {
            unsafe { tradfri_coap_finish(session.as_ptr(), entry.request.as_ptr()) };
            self.spare_replies.push(entry.reply);
        }
    }

    fn close(&mut self) {
        if let Some(session) = self.session.take() {
            for (_, entry) in std::mem::take(&mut self.pending) {
                unsafe { tradfri_coap_finish(session.as_ptr(), entry.request.as_ptr()) };
            }
            unsafe { tradfri_coap_close(session.as_ptr()) };
        }
    }
}

impl Drop for Gateway {
    fn drop(&mut self) {
        self.close();
    }
}
