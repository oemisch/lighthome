//! One bounded snapshot for rs-matter bridge records. No controller keys
//! or Wi-Fi records share this format. Commit only from an explicit owner.
use alloc::{vec, vec::Vec};
use core::sync::atomic::{AtomicBool, Ordering};

const CAP: usize = 8192;
const MAGIC: &[u8; 4] = b"LHB1";

pub(crate) struct BridgeStore {
    bytes: Vec<u8>,
}

impl Drop for BridgeStore {
    fn drop(&mut self) {
        for byte in &mut self.bytes {
            unsafe { core::ptr::write_volatile(byte, 0) }
        }
    }
}

impl BridgeStore {
    pub fn empty() -> Self {
        let mut bytes = Vec::with_capacity(CAP);
        bytes.extend_from_slice(MAGIC);
        Self { bytes }
    }

    fn entry(&self, at: usize) -> Option<(u16, usize)> {
        let h = self.bytes.get(at..at + 4)?;
        let key = u16::from_le_bytes([h[0], h[1]]);
        let end = at + 4 + usize::from(u16::from_le_bytes([h[2], h[3]]));
        (end <= self.bytes.len()).then_some((key, end))
    }

    fn valid(&self) -> bool {
        if !self.bytes.starts_with(MAGIC) || self.bytes.len() > CAP {
            return false;
        }
        let mut at = 4;
        let mut previous = None;
        while at < self.bytes.len() {
            let Some((key, end)) = self.entry(at) else {
                return false;
            };
            if previous.is_some_and(|p| p >= key) {
                return false;
            }
            previous = Some(key);
            at = end;
        }
        true
    }

    fn position(&self, key: u16) -> (usize, usize) {
        let mut at = 4;
        while let Some((current, end)) = self.entry(at) {
            if current == key {
                return (at, end);
            }
            if current > key {
                break;
            }
            at = end;
        }
        (at, at)
    }

    fn replace(&mut self, key: u16, value: Option<&[u8]>) -> Result<(), ()> {
        let (start, end) = self.position(key);
        let old = self.bytes.len();
        let size = match value {
            Some(v) if v.len() <= CAP => 4 + v.len(),
            Some(_) => return Err(()),
            None => 0,
        };
        let new = old - (end - start) + size;
        if new > CAP {
            return Err(());
        }
        if new > old {
            self.bytes.resize(new, 0);
        }
        self.bytes.copy_within(end..old, start + size);
        if new < old {
            for byte in &mut self.bytes[new..] {
                unsafe { core::ptr::write_volatile(byte, 0) }
            }
            self.bytes.truncate(new);
        }
        if let Some(data) = value {
            self.bytes[start..start + 2].copy_from_slice(&key.to_le_bytes());
            self.bytes[start + 2..start + 4].copy_from_slice(&(data.len() as u16).to_le_bytes());
            self.bytes[start + 4..start + size].copy_from_slice(data);
        }
        Ok(())
    }

    // One atomic test record holds both ends of a synthetic CASE session.
    // These are fresh operational identities, never the active house controller.
    pub fn probe_pair(bridge: &Self, controller: &Self) -> Result<Self, ()> {
        let mut outer = Self::empty();
        outer.replace(1, Some(bridge.snapshot()))?;
        outer.replace(2, Some(controller.snapshot()))?;
        Ok(outer)
    }

    pub fn split_probe(&self) -> Result<(Self, Self), ()> {
        let (key, end) = self.entry(4).ok_or(())?;
        let (second, last) = self.entry(end).ok_or(())?;
        if key != 1 || second != 2 || last != self.bytes.len() {
            return Err(());
        }
        Ok((
            Self::decode(&self.bytes[8..end])?,
            Self::decode(&self.bytes[end + 4..last])?,
        ))
    }

    pub fn snapshot(&self) -> &[u8] {
        &self.bytes
    }

    pub fn decode(input: &[u8]) -> Result<Self, ()> {
        if input.len() > CAP {
            return Err(());
        }
        let mut result = Self::empty();
        result.bytes.clear();
        result.bytes.extend_from_slice(input);
        if !result.valid() {
            return Err(());
        }
        Ok(result)
    }
}

/// Own the one bridge_v1 snapshot. Each KV mutation commits the whole
/// snapshot and must pass authenticated readback before becoming visible.
/// A failed commit may already be durable. In that case drop the owner and
/// reopen from flash before allowing any more reads or mutations.
pub(crate) struct ProtectedStore {
    current: Option<BridgeStore>,
    lease: &'static AtomicBool,
}

#[derive(Debug, PartialEq, Eq)]
enum StoreError {
    Unavailable,
    Capacity,
}

impl Drop for ProtectedStore {
    fn drop(&mut self) {
        drop(self.current.take());
        self.lease.store(false, Ordering::Release);
    }
}

impl ProtectedStore {
    pub(crate) fn has_records(&self) -> Result<bool, ()> {
        self.current
            .as_ref()
            .map(|s| s.bytes.len() > MAGIC.len())
            .ok_or(())
    }
    fn acquire(
        lease: &'static AtomicBool,
        load: impl FnOnce() -> Result<Option<BridgeStore>, ()>,
    ) -> Result<Self, ()> {
        lease
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| ())?;
        let mut owner = Self {
            current: None,
            lease,
        };
        let snapshot = load()?.unwrap_or_else(BridgeStore::empty);
        if !snapshot.valid() {
            return Err(());
        }
        owner.current = Some(snapshot);
        Ok(owner)
    }

    fn read(&self, key: u16) -> Result<Option<&[u8]>, StoreError> {
        let current = self.current.as_ref().ok_or(StoreError::Unavailable)?;
        let (start, end) = current.position(key);
        Ok((start != end).then(|| &current.bytes[start + 4..end]))
    }

    fn update(
        &mut self,
        key: u16,
        value: Option<&[u8]>,
        commit_and_verify: impl FnOnce(&BridgeStore) -> Result<(), ()>,
    ) -> Result<(), StoreError> {
        if self.read(key)? == value {
            return Ok(());
        }
        // replace checks size before modifying any data. Taking ownership
        // avoids a third 8 KiB snapshot during readback.
        let mut candidate = self.current.take().ok_or(StoreError::Unavailable)?;
        if candidate.replace(key, value).is_err() {
            self.current = Some(candidate);
            return Err(StoreError::Capacity);
        }
        commit_and_verify(&candidate).map_err(|_| StoreError::Unavailable)?;
        self.current = Some(candidate);
        Ok(())
    }
}

#[cfg(feature = "matter-firmware")]
mod firmware {
    use super::*;
    use rs_matter::{
        error::{Error, ErrorCode},
        persist::KvBlobStore,
    };

    impl ProtectedStore {
        pub(crate) fn open() -> Result<Self, ()> {
            static OWNED: AtomicBool = AtomicBool::new(false);
            Self::acquire(&OWNED, BridgeStore::load_protected)
        }
    }

    impl From<StoreError> for Error {
        fn from(error: StoreError) -> Self {
            match error {
                StoreError::Unavailable => ErrorCode::Failure,
                StoreError::Capacity => ErrorCode::ResourceExhausted,
            }
            .into()
        }
    }

    impl KvBlobStore for ProtectedStore {
        fn load<'a>(&mut self, key: u16, buf: &'a mut [u8]) -> Result<Option<&'a [u8]>, Error> {
            let Some(data) = self.read(key)? else {
                return Ok(None);
            };
            let out = buf
                .get_mut(..data.len())
                .ok_or(ErrorCode::ResourceExhausted)?;
            out.copy_from_slice(data);
            Ok(Some(out))
        }

        fn store(&mut self, key: u16, data: &[u8], _: &mut [u8]) -> Result<(), Error> {
            self.update(key, Some(data), BridgeStore::commit_protected)?;
            Ok(())
        }

        fn remove(&mut self, key: u16, _: &mut [u8]) -> Result<(), Error> {
            self.update(key, None, BridgeStore::commit_protected)?;
            Ok(())
        }
    }

    impl KvBlobStore for BridgeStore {
        fn load<'a>(&mut self, key: u16, buf: &'a mut [u8]) -> Result<Option<&'a [u8]>, Error> {
            let (start, end) = self.position(key);
            if start == end {
                return Ok(None);
            }
            let data = &self.bytes[start + 4..end];
            let out = buf
                .get_mut(..data.len())
                .ok_or(ErrorCode::ResourceExhausted)?;
            out.copy_from_slice(data);
            Ok(Some(out))
        }
        fn store(&mut self, key: u16, data: &[u8], _: &mut [u8]) -> Result<(), Error> {
            self.replace(key, Some(data))
                .map_err(|_| ErrorCode::ResourceExhausted.into())
        }
        fn remove(&mut self, key: u16, _: &mut [u8]) -> Result<(), Error> {
            self.replace(key, None)
                .map_err(|_| ErrorCode::InvalidData.into())
        }
    }

    unsafe extern "C" {
        fn lh_bridge_probe_load(out: *mut u8, cap: usize) -> i32;
        fn lh_bridge_probe_save(data: *const u8, len: usize) -> bool;
        fn lh_bridge_vault_load(out: *mut u8, cap: usize) -> i32;
        fn lh_bridge_vault_save(data: *const u8, len: usize) -> bool;
    }
    // Not called by temporary loopback probes. A missing hardware key is an
    // error, distinct from an empty provisioned vault.
    #[allow(dead_code)]
    impl BridgeStore {
        pub fn save_probe(&self) -> Result<(), ()> {
            if self.split_probe().is_err()
                || !unsafe { lh_bridge_probe_save(self.bytes.as_ptr(), self.bytes.len()) }
            {
                return Err(());
            }
            if Self::load_probe()?.bytes != self.bytes {
                return Err(());
            }
            Ok(())
        }
        pub fn load_probe() -> Result<Self, ()> {
            Self::read_slot(lh_bridge_probe_load)?.ok_or(())
        }
        fn load_protected() -> Result<Option<Self>, ()> {
            Self::read_slot(lh_bridge_vault_load)
        }
        fn read_slot(
            load: unsafe extern "C" fn(*mut u8, usize) -> i32,
        ) -> Result<Option<Self>, ()> {
            let mut store = Self {
                bytes: vec![0; CAP],
            };
            let n = unsafe { load(store.bytes.as_mut_ptr(), CAP) };
            if n == 0 {
                return Ok(None);
            }
            if n < 0 || n as usize > CAP {
                return Err(());
            }
            store.bytes.truncate(n as usize);
            if !store.valid() {
                return Err(());
            }
            Ok(Some(store))
        }
        fn commit_protected(&self) -> Result<(), ()> {
            if !self.valid()
                || !unsafe { lh_bridge_vault_save(self.bytes.as_ptr(), self.bytes.len()) }
            {
                return Err(());
            }
            let check = Self::load_protected()?.ok_or(())?;
            if self.bytes != check.bytes {
                return Err(());
            }
            Ok(())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn protected_open_distinguishes_absence_errors_and_exclusive_ownership() {
        static LEASE: AtomicBool = AtomicBool::new(false);
        assert!(ProtectedStore::acquire(&LEASE, || Err(())).is_err());
        let malformed = BridgeStore { bytes: vec![0] };
        assert!(ProtectedStore::acquire(&LEASE, || Ok(Some(malformed))).is_err());
        let owner = ProtectedStore::acquire(&LEASE, || Ok(None)).unwrap();
        assert_eq!(owner.read(1), Ok(None));
        assert!(!owner.has_records().unwrap());
        assert!(ProtectedStore::acquire(&LEASE, || panic!("duplicate owner")).is_err());
        drop(owner);
        assert!(ProtectedStore::acquire(&LEASE, || Ok(None)).is_ok());
    }

    #[test]
    fn protected_snapshot_skips_redundant_writes_and_survives_capacity_errors() {
        static LEASE: AtomicBool = AtomicBool::new(false);
        let mut owner = ProtectedStore::acquire(&LEASE, || Ok(None)).unwrap();
        owner.update(1, None, |_| panic!()).unwrap();
        owner.update(1, Some(b""), |_| Ok(())).unwrap();
        assert_eq!(owner.read(1), Ok(Some(b"".as_slice())));
        owner.update(1, Some(b""), |_| panic!()).unwrap();
        owner.update(2, Some(b"two"), |_| Ok(())).unwrap();
        assert_eq!(
            owner.update(2, Some(&vec![1; CAP]), |_| panic!()),
            Err(StoreError::Capacity)
        );
        assert_eq!(owner.read(2), Ok(Some(b"two".as_slice())));
        owner.update(1, None, |_| Ok(())).unwrap();
        owner.update(1, None, |_| panic!()).unwrap();
        assert_eq!(owner.read(1), Ok(None));
        assert_eq!(owner.read(2), Ok(Some(b"two".as_slice())));
    }

    #[test]
    fn failed_verification_requires_reopen_even_when_write_reached_flash() {
        static LEASE: AtomicBool = AtomicBool::new(false);
        let mut owner = ProtectedStore::acquire(&LEASE, || Ok(None)).unwrap();
        owner.update(9, Some(b"other"), |_| Ok(())).unwrap();
        let mut flash = None;
        let result = owner.update(3, Some(b"new"), |snapshot| {
            flash = Some(BridgeStore::decode(snapshot.snapshot())?);
            Err(())
        });
        assert_eq!(result, Err(StoreError::Unavailable));
        assert_eq!(owner.read(9), Err(StoreError::Unavailable));
        assert_eq!(
            owner.update(3, None, |_| panic!()),
            Err(StoreError::Unavailable)
        );
        assert!(ProtectedStore::acquire(&LEASE, || Ok(None)).is_err());
        drop(owner);
        let reopened = ProtectedStore::acquire(&LEASE, || Ok(flash)).unwrap();
        assert_eq!(reopened.read(3), Ok(Some(b"new".as_slice())));
        assert_eq!(reopened.read(9), Ok(Some(b"other".as_slice())));
    }

    #[test]
    fn probe_pair_rejects_missing_extra_and_oversized_records() {
        let mut a = BridgeStore::empty();
        let mut b = BridgeStore::empty();
        a.replace(1, Some(b"bridge")).unwrap();
        b.replace(1, Some(b"controller")).unwrap();
        let mut pair = BridgeStore::probe_pair(&a, &b).unwrap();
        let (x, y) = pair.split_probe().unwrap();
        assert_eq!(x.snapshot(), a.snapshot());
        assert_eq!(y.snapshot(), b.snapshot());
        pair.replace(3, Some(b"extra")).unwrap();
        assert!(pair.split_probe().is_err());
        pair.replace(3, None).unwrap();
        pair.replace(2, None).unwrap();
        assert!(pair.split_probe().is_err());
        a.replace(1, Some(&vec![1; CAP - 8])).unwrap();
        assert!(BridgeStore::probe_pair(&a, &b).is_err());
    }
    #[test]
    fn snapshot_preserves_distinct_records_and_bounds() {
        let mut s = BridgeStore::empty();
        s.replace(42, Some(b"three")).unwrap();
        s.replace(1, Some(b"first")).unwrap();
        s.replace(7, Some(b"second")).unwrap();
        s.replace(1, Some(b"x")).unwrap();
        s.replace(7, None).unwrap();
        let mut restored = BridgeStore::decode(s.snapshot()).unwrap();
        let (a, b) = restored.position(42);
        assert_eq!(&restored.bytes[a + 4..b], b"three");
        assert!(restored.replace(42, Some(&vec![0; CAP])).is_err());
        assert_eq!(restored.snapshot(), s.snapshot());
        for malformed in [
            b"".as_slice(),
            b"LHB1x",
            b"LHB1aaaa",
            b"LHB1aabb",
            b"LHB1aa\0\0aa\0\0",
            b"LHB1bb\0\0aa\0\0",
        ] {
            assert!(BridgeStore::decode(malformed).is_err());
        }
    }
}
