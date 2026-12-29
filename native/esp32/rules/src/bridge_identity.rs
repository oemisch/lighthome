//! Versioned, borrowed accessory material. The commissioning credential is
//! a verifier only. No fallback to a controller, test DAC or setup password.
use core::str;
const LIMIT: usize = 3072;
const INVALID: i32 = -91;

struct Record<'a> {
    serial: &'a str,
    vendor: &'a str,
    product: &'a str,
    key: &'a [u8; 32],
    discriminator: u16,
    iterations: u32,
    verifier: &'a [u8],
    salt: &'a [u8],
    dac: &'a [u8],
    pai: &'a [u8],
    declaration: &'a [u8],
}

fn take<'a>(input: &mut &'a [u8], n: usize) -> Result<&'a [u8], i32> {
    let (value, rest) = input.split_at_checked(n).ok_or(INVALID)?;
    *input = rest;
    Ok(value)
}
fn short(input: &mut &[u8]) -> Result<u16, i32> {
    Ok(u16::from_le_bytes(
        take(input, 2)?.try_into().map_err(|_| INVALID)?,
    ))
}
fn field<'a>(input: &mut &'a [u8], min: usize, max: usize) -> Result<&'a [u8], i32> {
    let len = usize::from(short(input)?);
    if !(min..=max).contains(&len) {
        return Err(INVALID);
    }
    take(input, len)
}
fn label<'a>(input: &mut &'a [u8]) -> Result<&'a str, i32> {
    let value = str::from_utf8(field(input, 1, 32)?).map_err(|_| INVALID)?;
    if value.trim() != value || value.chars().any(char::is_control) {
        return Err(INVALID);
    }
    Ok(value)
}

impl<'a> Record<'a> {
    fn parse(mut input: &'a [u8]) -> Result<Self, i32> {
        if input.len() > LIMIT || take(&mut input, 4)? != b"LHAI" || short(&mut input)? != 1 {
            return Err(INVALID);
        }
        let record = Self {
            serial: label(&mut input)?,
            vendor: label(&mut input)?,
            product: label(&mut input)?,
            key: take(&mut input, 32)?.try_into().map_err(|_| INVALID)?,
            discriminator: short(&mut input)?,
            iterations: u32::from_le_bytes(take(&mut input, 4)?.try_into().map_err(|_| INVALID)?),
            verifier: take(&mut input, 97)?,
            salt: field(&mut input, 16, 32)?,
            dac: field(&mut input, 1, 600)?,
            pai: field(&mut input, 1, 600)?,
            declaration: field(&mut input, 1, 1024)?,
        };
        if !input.is_empty()
            || record.discriminator > 4095
            || !(1000..=100000).contains(&record.iterations)
            || record.key.iter().all(|b| *b == 0)
            || record.verifier[32] != 4
            || record.verifier[..32].iter().all(|b| *b == 0)
            || record.salt.iter().all(|b| *b == 0)
            || !record
                .serial
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'-')
            || record.vendor.is_empty()
            || record.product.is_empty()
            || record.dac == record.pai
            || record.declaration.is_empty()
        {
            return Err(INVALID);
        }
        Ok(record)
    }
}

#[cfg(feature = "matter-firmware")]
mod board {
    use super::*;
    use crate::{bridge_test::service::Accessory, matter::EspRng};
    use alloc::{boxed::Box, format, vec, vec::Vec};
    use rs_matter::{
        attest::DeviceAttestation,
        basic_info::BasicInfoConfig,
        cert::x509::cert::DacCert,
        crypto::{CanonPkcPublicKeyRef, CanonPkcSecretKeyRef, Crypto, default_crypto},
        pairing::VerifierCommData,
    };
    use sha2::{Digest, Sha256};
    unsafe extern "C" {
        fn lh_accessory_load(data: *mut u8, cap: usize) -> i32;
        fn lh_accessory_create(data: *const u8, len: usize) -> bool;
    }
    struct Secret(Vec<u8>);
    impl Drop for Secret {
        fn drop(&mut self) {
            for b in &mut self.0 {
                unsafe { core::ptr::write_volatile(b, 0) }
            }
        }
    }
    struct Identity<'a> {
        record: Record<'a>,
        public: &'a [u8; 65],
        info: BasicInfoConfig<'a>,
        verifier: VerifierCommData<'a>,
    }
    impl DeviceAttestation for Identity<'_> {
        fn dac(&self) -> &[u8] {
            self.record.dac
        }
        fn pai(&self) -> &[u8] {
            self.record.pai
        }
        fn cert_declaration(&self) -> &[u8] {
            self.record.declaration
        }
        fn dac_pub_key(&self) -> CanonPkcPublicKeyRef<'_> {
            CanonPkcPublicKeyRef::new(self.public)
        }
        fn dac_priv_key(&self) -> CanonPkcSecretKeyRef<'_> {
            CanonPkcSecretKeyRef::new(self.record.key)
        }
    }
    impl<'a> Identity<'a> {
        fn load(bytes: &'a [u8], uid: &'a str) -> Result<Self, i32> {
            let record = Record::parse(bytes)?;
            let dac = DacCert::new(record.dac).map_err(|_| INVALID)?;
            let public = dac
                .public_key()
                .map_err(|_| INVALID)?
                .try_into()
                .map_err(|_| INVALID)?;
            let info = BasicInfoConfig {
                serial_no: record.serial,
                unique_id: uid,
                vendor_name: record.vendor,
                product_name: record.product,
                device_name: "LightHome Bridge",
                device_type: Some(0x000e),
                vid: dac.vendor_id().map_err(|_| INVALID)?,
                pid: dac.product_id().map_err(|_| INVALID)?,
                ..BasicInfoConfig::new()
            };
            let verifier = VerifierCommData::new(
                record.discriminator,
                record.verifier,
                record.salt,
                record.iterations,
            )
            .map_err(|_| INVALID)?;
            let crypto = default_crypto(EspRng, CanonPkcSecretKeyRef::new(record.key));
            let point =
                CanonPkcPublicKeyRef::try_new(&record.verifier[32..]).map_err(|_| INVALID)?;
            crypto.pub_key(point).map_err(|_| INVALID)?;
            // SPAKE2+ w0 is encoded as a nonzero canonical P-256 scalar.
            crypto
                .secret_key(
                    CanonPkcSecretKeyRef::try_new(&record.verifier[..32]).map_err(|_| INVALID)?,
                )
                .map_err(|_| INVALID)?;
            Ok(Self {
                record,
                public,
                info,
                verifier,
            })
        }
        fn accessory<'s>(&'s self, hostname: &'s str) -> Accessory<'s> {
            Accessory {
                info: &self.info,
                attestation: self,
                verifier: self.verifier,
                hostname,
                port: 5540,
            }
        }
    }
    fn uid(bytes: &[u8]) -> Result<alloc::string::String, i32> {
        let digest = Sha256::digest(Record::parse(bytes)?.dac);
        Ok(format!(
            "{:032x}",
            u128::from_be_bytes(digest[..16].try_into().map_err(|_| INVALID)?)
        ))
    }

    // Called only by the authenticated admin worker while it owns the
    // maintenance lease. The C caller retains and wipes the input buffer.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn lh_accessory_import(data: *const u8, len: usize) -> bool {
        use embassy_time::{Duration, with_timeout};
        if data.is_null() || len == 0 || len > LIMIT {
            return false;
        }
        let bytes = unsafe { core::slice::from_raw_parts(data, len) };
        let work = Box::pin(provision(bytes));
        matches!(
            crate::matter::block_on(with_timeout(Duration::from_secs(120), work)),
            Ok(Ok(()))
        )
    }

    async fn provision(bytes: &[u8]) -> Result<(), i32> {
        // Never attach existing controller state to a different accessory.
        let store = crate::bridge_store::ProtectedStore::open().map_err(|_| -93)?;
        if store.has_records().map_err(|_| -93)? {
            return Err(-93);
        }
        let id = uid(bytes)?;
        let identity = Identity::load(bytes, &id)?;
        let crypto = default_crypto(EspRng, identity.dac_priv_key());
        identity.accessory(&id).check(&crypto)?;
        let trust = crate::dcl_trust::prepare(
            &crate::dcl_trust::BoardLookup,
            identity.dac(),
            identity.pai(),
        )
        .await
        .map_err(|_| -92)?;
        crate::attestation::verify_accessory(
            &crypto,
            &trust,
            identity.dac(),
            identity.pai(),
            identity.info.vid,
            identity.info.pid,
            identity.cert_declaration(),
        )
        .map_err(|_| -92)?;
        if !unsafe { lh_accessory_create(bytes.as_ptr(), bytes.len()) } {
            return Err(-93);
        }
        let mut readback = Secret(vec![0; LIMIT]);
        let len = unsafe { lh_accessory_load(readback.0.as_mut_ptr(), LIMIT) };
        if len != bytes.len() as i32 || readback.0[..bytes.len()] != *bytes {
            return Err(-93);
        }
        Ok(())
    }

    pub(crate) async fn resume(revision: u64) -> Result<(), i32> {
        let mut bytes = Secret(vec![0; LIMIT]);
        let len = unsafe { lh_accessory_load(bytes.0.as_mut_ptr(), LIMIT) };
        if len == 0 {
            return Ok(());
        }
        let data = bytes
            .0
            .get(..usize::try_from(len).map_err(|_| -93)?)
            .ok_or(-93)?;
        let id = uid(data)?;
        let hostname = format!("lighthome-{id}");
        let identity = Identity::load(data, &id)?;
        Box::pin(identity.accessory(&hostname).supervise(revision)).await
    }
}
#[cfg(feature = "matter-firmware")]
pub(crate) use board::resume;

#[cfg(test)]
mod tests {
    use super::*;
    fn field(out: &mut Vec<u8>, bytes: &[u8]) {
        out.extend_from_slice(&(bytes.len() as u16).to_le_bytes());
        out.extend_from_slice(bytes);
    }
    // Framing only. These dummy bytes cannot be parsed as certificates.
    fn synthetic() -> Vec<u8> {
        let mut data = b"LHAI\x01\x00".to_vec();
        for label in ["unit-1", "Vendor", "Bridge"] {
            field(&mut data, label.as_bytes());
        }
        data.extend_from_slice(&[42; 32]);
        data.extend_from_slice(&9u16.to_le_bytes());
        data.extend_from_slice(&1000u32.to_le_bytes());
        data.extend_from_slice(&[4; 97]);
        for bytes in [&[7u8; 16][..], b"leaf", b"issuer", b"declaration"] {
            field(&mut data, bytes);
        }
        data
    }
    #[test]
    fn exact_framing_only() {
        let mut data = synthetic();
        assert!(Record::parse(&data).is_ok());
        for len in 0..data.len() {
            assert!(Record::parse(&data[..len]).is_err());
        }
        data.push(0);
        assert!(Record::parse(&data).is_err());
    }
    #[test]
    fn rejects_invalid_version_lengths_and_injected_labels() {
        for (i, b) in [(0, 0), (4, 2), (6, 255), (8, b'\n'), (9, b'/'), (10, 255)] {
            let mut data = synthetic();
            data[i] = b;
            assert!(Record::parse(&data).is_err());
        }
    }
}
