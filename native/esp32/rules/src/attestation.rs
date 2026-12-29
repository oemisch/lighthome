//! Strict production device-attestation gate. The pinned Commissioner helper
//! has no real verification; do not enable its test-attestation bypass.
//! Trust anchors, trusted UTC and fresh revocation evidence MUST be supplied
//! by an independent trusted provider, not by the PASE peer.
#![allow(dead_code)] // integration into the commissioning transaction follows
use der::{Decode, Reader, Tag, TagNumber, Tagged,
    asn1::{AnyRef, BitStringRef, ObjectIdentifier, OctetStringRef}};
use rs_matter::{
    attest::{
        cd::{CertificationElements, CertificationType, DeviceInfoForAttestation},
        trust_store::{AttestationTrustStore, KeyId},
    },
    cert::{der_utils::ecdsa_der_to_raw, x509::{
        AlgorithmIdentifier, cert::{DacCert, PaiCert, PaaCert}, csr::CsrRef,
    }},
    crypto::{CanonPkcPublicKeyRef, CanonPkcSignatureRef, Crypto, CryptoSensitive, PublicKey},
    error::{Error, ErrorCode},
    tlv::{TLVElement, TLVSequence},
};

const MAX_CERT: usize = 600;
const MAX_ELEMENTS: usize = 1024;
const ECDSA_SHA256: ObjectIdentifier = ObjectIdentifier::new_unwrap("1.2.840.10045.4.3.2");

fn invalid() -> Error { ErrorCode::InvalidData.into() }
fn require(ok: bool) -> Result<(), Error> {
    if ok { Ok(()) } else { Err(invalid()) }
}

/// A trusted provider must reject missing, stale, unavailable or revoked
/// evidence. The commissioning peer must never implement this interface.
pub(crate) trait ProductionTrust: AttestationTrustStore {
    fn trusted_unix_seconds(&self) -> Result<u64, Error>;
    fn check_revocation<C: Crypto>(&self, crypto: &C, dac: &[u8], pai: &[u8], paa: &[u8],
                        now: u64) -> Result<(), Error>;
}

pub(crate) struct SignedCert<'a> {
    tbs: &'a [u8],
    signature: [u8; 64],
    pub(crate) issuer: &'a [u8],
    pub(crate) subject: &'a [u8],
    pub(crate) serial: &'a [u8],
}
fn check_algorithm(alg: &AlgorithmIdentifier<'_>) -> Result<(), Error> {
    require(alg.algorithm == ECDSA_SHA256 && alg.parameters.is_none())
}

/// The Matter X509 parser checks the certificate type/extension constraints.
/// Use the DER library to extract the *original* signed TBS bytes and issuer
/// identifiers (no re-encoding), and reject duplicate extension OIDs before
/// verifying with the normal Matter cryptographic backend.
pub(crate) fn signed_cert(bytes: &[u8]) -> Result<SignedCert<'_>, Error> {
    require(!bytes.is_empty() && bytes.len() <= MAX_CERT)?;
    let outer = AnyRef::from_der(bytes).map_err(|_| invalid())?;
    let (tbs, algorithm, signature) = outer.sequence(|r| {
        let tbs = r.tlv_bytes()?;
        let algorithm = AlgorithmIdentifier::decode(r)?;
        let signature = BitStringRef::decode(r)?;
        Ok::<_, der::Error>((tbs, algorithm, signature))
    }).map_err(|_| invalid())?;
    check_algorithm(&algorithm)?;
    let sig = ecdsa_der_to_raw(signature.as_bytes().ok_or_else(invalid)?)?;
    let tbs_any = AnyRef::from_der(tbs).map_err(|_| invalid())?;
    let (inner_alg, issuer, subject, serial, extensions) = tbs_any.sequence(|r| {
        r.tlv_bytes()?; // version (validated by Matter's type parser)
        let serial=der::asn1::UintRef::decode(r)?.as_bytes();
        let algorithm = AlgorithmIdentifier::decode(r)?;
        let issuer = r.tlv_bytes()?;
        r.tlv_bytes()?; // validity
        let subject = r.tlv_bytes()?;
        r.tlv_bytes()?; // subjectPublicKeyInfo
        let extensions = AnyRef::decode(r)?;
        Ok::<_, der::Error>((algorithm, issuer, subject, serial, extensions))
    }).map_err(|_| invalid())?;
    check_algorithm(&inner_alg)?;
    require(extensions.tag() == Tag::ContextSpecific { constructed: true, number: TagNumber(3) })?;
    let extensions = AnyRef::from_der(extensions.value()).map_err(|_| invalid())?;
    extensions.sequence(|r| {
        let mut seen: [Option<ObjectIdentifier>; 24] = [None; 24];
        let mut count = 0;
        while !r.is_finished() {
            let ext = AnyRef::decode(r)?;
            let oid = ext.sequence(|r| {
                let oid = ObjectIdentifier::decode(r)?;
                if !r.is_finished() && Tag::peek(r)? == Tag::Boolean { bool::decode(r)?; }
                <&OctetStringRef>::decode(r)?;
                Ok::<_, der::Error>(oid)
            })?;
            if count == seen.len() || seen[..count].contains(&Some(oid)) {
                return Err(der::ErrorKind::Failed.into());
            }
            seen[count] = Some(oid); count += 1;
        }
        Ok::<_, der::Error>(())
    }).map_err(|_| invalid())?;
    require(!serial.is_empty()&&serial.len()<=20&&serial.iter().any(|b|*b!=0))?;
    Ok(SignedCert { tbs, signature: sig, issuer, subject, serial })
}

pub(crate) fn verify_cert_signature<C: Crypto>(crypto: &C, cert: &SignedCert<'_>, issuer_key: &[u8]) -> Result<(),Error> {
    let key = crypto.pub_key(CanonPkcPublicKeyRef::try_new(issuer_key)?)?;
    require(key.verify(cert.tbs, CanonPkcSignatureRef::new(&cert.signature))?)
}

fn key_id(bytes: &[u8]) -> Result<KeyId,Error> { bytes.try_into().map_err(|_| invalid()) }
fn optional_id(value: Result<u16,Error>) -> Result<u16,Error> {
    match value {
        Ok(id) => Ok(id),
        Err(e) if e.code() == ErrorCode::NotFound => Ok(0),
        Err(e) => Err(e),
    }
}
struct VerifiedChain<'a> { dac: DacCert<'a>, info: DeviceInfoForAttestation }
fn verify_chain<'a,C: Crypto,T: ProductionTrust>(crypto: &C, trust: &T,
    dac_der: &'a [u8], pai_der: &[u8], vid: u16, pid: u16) -> Result<VerifiedChain<'a>,Error> {
    let dac_signed = signed_cert(dac_der)?;
    let pai_signed = signed_cert(pai_der)?;
    let dac = DacCert::new(dac_der)?;
    let pai = PaiCert::new(pai_der)?;
    let paa_id = key_id(pai.authority_key_id()?)?;
    let paa_der = trust.paa(&paa_id)?;
    let paa_signed = signed_cert(paa_der)?;
    let paa = PaaCert::new(paa_der)?;
    let now = trust.trusted_unix_seconds()?;
    require(now > 946684800 && vid != 0 && pid != 0)?;
    require(dac.is_valid_at(now)? && pai.is_valid_at(now)? && paa.is_valid_at(now)?)?;
    require(key_id(dac.authority_key_id()?)? == key_id(pai.subject_key_id()?)?
        && paa_id == key_id(paa.subject_key_id()?)?)?;
    key_id(dac.subject_key_id()?)?;
    require(dac_signed.issuer == pai_signed.subject && pai_signed.issuer == paa_signed.subject
        && paa_signed.issuer == paa_signed.subject)?;
    // The pinned parser validates VID/PID relationship inside each cert;
    // additionally ensure a VID-scoped trusted PAA matches the actual PAI.
    let paa_vid = optional_id(paa.vendor_id())?;
    let pai_vid = pai.vendor_id()?;
    let dac_vid = dac.vendor_id()?;
    let pai_pid = optional_id(pai.product_id())?;
    let dac_pid = dac.product_id()?;
    require((paa_vid == 0 || paa_vid == pai_vid) && pai_vid == dac_vid
        && (pai_pid == 0 || pai_pid == dac_pid))?;
    verify_cert_signature(crypto, &paa_signed, paa.public_key()?)?;
    verify_cert_signature(crypto, &pai_signed, paa.public_key()?)?;
    verify_cert_signature(crypto, &dac_signed, pai.public_key()?)?;
    trust.check_revocation(crypto, dac_der, pai_der, paa_der, now)?;
    Ok(VerifiedChain { dac, info: DeviceInfoForAttestation {
        vendor_id: vid, product_id: pid, dac_vendor_id: dac_vid, dac_product_id: dac_pid,
        pai_vendor_id: pai_vid, pai_product_id: pai_pid, paa_skid: paa_id,
    } })
}

/// Parse one complete anonymous structure, with no trailing data, missing
/// end marker or duplicate context tags. Unknown/vendor-specific fields are
/// intentionally rejected in this initial strict profile.
fn fields<const N: usize>(data: &[u8]) -> Result<[Option<TLVElement<'_>>;N],Error> {
    require(!data.is_empty() && data.len() <= MAX_ELEMENTS)?;
    require(TLVSequence(data).container_len()? == data.len())?;
    let root = TLVElement::new(data);
    root.confirm_anon()?;
    let mut fields = core::array::from_fn(|_| None);
    for field in root.structure()?.iter() {
        let field = field?;
        let tag = field.ctx()? as usize;
        require(tag > 0 && tag <= N && fields[tag-1].is_none())?;
        fields[tag-1] = Some(field);
    }
    Ok(fields)
}

fn verify_message<C: Crypto>(crypto: &C, key: &[u8], elements: &[u8], signature: &[u8],
    challenge: &[u8;16]) -> Result<(), Error> {
    require(!elements.is_empty() && elements.len() <= MAX_ELEMENTS)?;
    let mut signed = CryptoSensitive::<{MAX_ELEMENTS+16}>::new();
    signed.access_mut()[..elements.len()].copy_from_slice(elements);
    signed.access_mut()[elements.len()..elements.len()+16].copy_from_slice(challenge);
    let public = crypto.pub_key(CanonPkcPublicKeyRef::try_new(key)?)?;
    require(public.verify(&signed.access()[..elements.len()+16], CanonPkcSignatureRef::try_new(signature)?)?)
}

/// Only constructible after all production attestation gates succeed.
/// Holds the verified DAC key and the PASE session challenge; a subsequent
/// CSR from a different session cannot be accepted by this token.
pub(crate) struct VerifiedDevice {
    dac_key: [u8;65],
    challenge: CryptoSensitive<16>,
}
/// Verify the local factory material before sealing it for offline use.
pub(crate) fn verify_accessory<C:Crypto,T:ProductionTrust>(crypto:&C,trust:&T,
    dac:&[u8],pai:&[u8],vid:u16,pid:u16,cd:&[u8])->Result<(),Error>{
    let chain=verify_chain(crypto,trust,dac,pai,vid,pid)?;
    let certification=CertificationElements::verify(crypto,cd,false)?;
    require(certification.certification_type==CertificationType::Official)?;
    certification.validate(&chain.info)?;
    Ok(())
}

pub(crate) fn verify_device<C: Crypto,T: ProductionTrust>(crypto: &C, trust: &T,
    dac_der: &[u8], pai_der: &[u8], vid: u16, pid: u16, elements: &[u8],
    signature: &[u8], nonce: &[u8;32], challenge: &[u8;16]) -> Result<VerifiedDevice,Error> {
    let chain = verify_chain(crypto, trust, dac_der, pai_der, vid, pid)?;
    let f = fields::<4>(elements)?;
    let cd = f[0].as_ref().ok_or_else(invalid)?.str()?;
    require(f[1].as_ref().ok_or_else(invalid)?.str()? == nonce)?;
    f[2].as_ref().ok_or_else(invalid)?.u32()?;
    if let Some(firmware) = &f[3] { firmware.str()?; }
    verify_message(crypto, chain.dac.public_key()?, elements, signature, challenge)?;
    let certification = CertificationElements::verify(crypto, cd, false)?;
    require(certification.certification_type == CertificationType::Official)?;
    certification.validate(&chain.info)?;
    let mut token = VerifiedDevice { dac_key: chain.dac.public_key()?.try_into().map_err(|_| invalid())?,
        challenge: CryptoSensitive::new() };
    token.challenge.access_mut().copy_from_slice(challenge);
    Ok(token)
}

impl VerifiedDevice {
    /// Returns only the CSR verified for this session and fresh request nonce.
    /// This token does not authorize issuance to an arbitrary peer node ID.
    pub(crate) fn verify_csr<'a,C: Crypto>(&self, crypto: &C, elements: &'a [u8],
        signature: &[u8], nonce: &[u8;32], current_challenge: &[u8;16]) -> Result<&'a [u8],Error> {
        require(self.challenge.access() == current_challenge)?;
        let f = fields::<5>(elements)?;
        let csr = f[0].as_ref().ok_or_else(invalid)?.str()?;
        require(f[1].as_ref().ok_or_else(invalid)?.str()? == nonce)?;
        for extra in f[2..].iter().flatten() { extra.str()?; }
        verify_message(crypto, &self.dac_key, elements, signature, current_challenge)?;
        CsrRef::new(csr)?.verify(crypto)?;
        Ok(csr)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use rs_matter::{
        crypto::{test_only_crypto, CanonPkcSignature, SigningSecretKey, CSR_MAX_LEN},
        tlv::{TLVTag, TLVWrite},
        utils::storage::WriteBuf,
    };
    const PAA: &[u8] = include_bytes!("../tests/attestation-fixtures/paa.der");
    const PAI: &[u8] = include_bytes!("../tests/attestation-fixtures/pai.der");
    const DAC: &[u8] = include_bytes!("../tests/attestation-fixtures/dac.der");
    const ROGUE: &[u8] = include_bytes!("../tests/attestation-fixtures/rogue.der");
    struct TestTrust { root: Option<&'static [u8]>, now: Option<u64>, revocation_ok: bool }
    impl AttestationTrustStore for TestTrust {
        fn paa(&self, _: &KeyId) -> Result<&[u8],Error> {
            self.root.ok_or(ErrorCode::NotFound.into())
        }
    }
    impl ProductionTrust for TestTrust {
        fn trusted_unix_seconds(&self) -> Result<u64,Error> {
            self.now.ok_or(ErrorCode::NotFound.into())
        }
        fn check_revocation<C: Crypto>(&self, _: &C, _: &[u8], _: &[u8], _: &[u8], _: u64) -> Result<(),Error> {
            require(self.revocation_ok)
        }
    }
    #[test]
    fn accessory_cannot_be_provisioned_with_only_a_valid_chain() {
        let crypto = test_only_crypto();
        let now = DacCert::new(DAC).unwrap().not_before_unix().unwrap()+60;
        let trust = TestTrust { root: Some(PAA), now: Some(now), revocation_ok: true };
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_ok());
        for malformed in [&[][..], &[0x30,0x00], DAC, PAI] {
            assert!(verify_accessory(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000, malformed).is_err());
        }
    }
    #[test]
    fn exact_chain_requires_trusted_root_time_and_revocation() {
        let crypto = test_only_crypto();
        let now = DacCert::new(DAC).unwrap().not_before_unix().unwrap()+60;
        let mut trust = TestTrust { root: Some(PAA), now: Some(now), revocation_ok: true };
        let good = verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).unwrap();
        assert_eq!(good.info.dac_vendor_id, 0xfff1);
        assert_eq!(good.info.dac_product_id, 0x8000);
        // Precisely alter only the final signature byte, leaving valid DER.
        let mut tampered = DAC.to_vec();
        *tampered.last_mut().unwrap() ^= 1;
        assert!(verify_chain(&crypto, &trust, &tampered, PAI, 0xfff1, 0x8000).is_err());
        let mut tampered = PAI.to_vec();
        *tampered.last_mut().unwrap() ^= 1;
        assert!(verify_chain(&crypto, &trust, DAC, &tampered, 0xfff1, 0x8000).is_err());
        let mut tampered_root=PAA.to_vec();
        *tampered_root.last_mut().unwrap() ^= 1;
        let parsed=signed_cert(&tampered_root).unwrap();
        assert!(verify_cert_signature(&crypto,&parsed,PaaCert::new(PAA).unwrap().public_key().unwrap()).is_err());
        trust.root = Some(ROGUE);
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_err());
        trust.root = None;
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_err());
        trust.root = Some(PAA);
        trust.now = None;
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_err());
        trust.now = Some(now+40*365*24*3600);
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_err());
        trust.now = Some(now);
        trust.revocation_ok = false;
        assert!(verify_chain(&crypto, &trust, DAC, PAI, 0xfff1, 0x8000).is_err());
    }
    #[test]
    fn csr_proof_requires_same_session_fresh_nonce_and_exact_tlv() {
        let crypto = test_only_crypto();
        let dac = crypto.generate_secret_key().unwrap();
        let peer = crypto.generate_secret_key().unwrap();
        let mut signature = CanonPkcSignature::new();
        let mut pubkey = CryptoSensitive::<65>::new();
        dac.pub_key().unwrap().write_canon(&mut pubkey).unwrap();
        let mut token = VerifiedDevice { dac_key: *pubkey.access(), challenge: CryptoSensitive::new() };
        let challenge = [0x12;16];
        token.challenge.access_mut().copy_from_slice(&challenge);
        let nonce = [0x34;32];
        let mut csr_buf = [0;CSR_MAX_LEN];
        let csr = peer.csr(&mut csr_buf).unwrap();
        let mut elements_buf = [0;1024];
        let mut wb = WriteBuf::new(&mut elements_buf);
        wb.start_struct(&TLVTag::Anonymous).unwrap();
        wb.str(&TLVTag::Context(1), csr).unwrap();
        wb.str(&TLVTag::Context(2), &nonce).unwrap();
        wb.end_container().unwrap();
        let elements = wb.as_slice();
        let mut signed = elements.to_vec();
        signed.extend_from_slice(&challenge);
        dac.sign(&signed, &mut signature).unwrap();
        assert_eq!(token.verify_csr(&crypto,elements,signature.access(),&nonce,&challenge).unwrap(), csr);
        assert!(token.verify_csr(&crypto,elements,signature.access(),&[0x35;32],&challenge).is_err());
        assert!(token.verify_csr(&crypto,elements,signature.access(),&nonce,&[0x13;16]).is_err());
        let mut bad = *signature.access(); bad[0] ^= 1;
        assert!(token.verify_csr(&crypto,elements,&bad,&nonce,&challenge).is_err());
        // Even a genuinely DAC-signed response cannot authorize a malformed
        // or invalid proof-of-possession CSR.
        let mut bad_csr=csr.to_vec();*bad_csr.last_mut().unwrap()^=1;
        let mut buffer=[0;1024];
        let mut writer=WriteBuf::new(&mut buffer);
        writer.start_struct(&TLVTag::Anonymous).unwrap();
        writer.str(&TLVTag::Context(1),&bad_csr).unwrap();
        writer.str(&TLVTag::Context(2),&nonce).unwrap();
        writer.end_container().unwrap();
        let data=writer.as_slice();
        let mut signed_bad=data.to_vec();signed_bad.extend_from_slice(&challenge);
        let mut sig_bad=CanonPkcSignature::new();
        dac.sign(&signed_bad,&mut sig_bad).unwrap();
        assert!(token.verify_csr(&crypto,data,sig_bad.access(),&nonce,&challenge).is_err());
        let mut trailing = elements.to_vec(); trailing.push(0x18);
        assert!(fields::<5>(&trailing).is_err());
        assert!(fields::<5>(&elements[..elements.len()-1]).is_err());
        let mut duplicate = [0;1024];
        let mut wb = WriteBuf::new(&mut duplicate);
        wb.start_struct(&TLVTag::Anonymous).unwrap();
        wb.str(&TLVTag::Context(1), csr).unwrap();
        wb.str(&TLVTag::Context(2), &nonce).unwrap();
        wb.str(&TLVTag::Context(2), &nonce).unwrap();
        wb.end_container().unwrap();
        assert!(fields::<5>(wb.as_slice()).is_err());
    }
}
