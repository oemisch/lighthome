//! Board-owned operational PKI. This is not device attestation or commissioning.
//! The root signing key is transient; only the intermediate may issue peer NOCs.
use rs_matter::{
    cert::{CertRef, MAX_CERT_TLV_AND_ASN1_LEN, r#gen::VALID_FOREVER},
    crypto::{CanonPkcSecretKeyRef, Crypto, CryptoSensitive, PublicKey, Rng, SecretKey, SigningSecretKey, CSR_MAX_LEN},
    error::{Error, ErrorCode},
    onboard::{cac::{IcacGenerator, RcacGenerator}, noc::NocGenerator},
    tlv::TLVElement,
};

pub struct Material {
    pub node: u64,
    pub root: [u8;400],
    pub root_len: u16,
    pub noc: [u8;400],
    pub noc_len: u16,
    pub icac: [u8;400],
    pub icac_len: u16,
    pub key: CryptoSensitive<32>,
    pub issuer: CryptoSensitive<32>,
    pub ipk: CryptoSensitive<16>,
}
impl Material {
    pub fn generate<C: Crypto>(crypto: &C) -> Result<Self, Error> {
        let mut fabric_id = crypto.rand()?.next_u64();
        while fabric_id == 0 { fabric_id = crypto.rand()?.next_u64(); }
        let mut node = crypto.rand()?.next_u64() & 0x7fff_ffff_ffff_ffff;
        while node == 0 { node = crypto.rand()?.next_u64() & 0x7fff_ffff_ffff_ffff; }
        let mut root_buf = [0; MAX_CERT_TLV_AND_ASN1_LEN];
        let mut root_gen = RcacGenerator::new(&mut root_buf);
        let (root_key, root) = root_gen.generate(crypto, fabric_id, VALID_FOREVER)?;
        let mut icac_buf = [0; MAX_CERT_TLV_AND_ASN1_LEN];
        let mut icac_gen = IcacGenerator::new(&mut icac_buf);
        let (issuer, icac) = icac_gen.generate(crypto, root_key.reference(), root, VALID_FOREVER)?;
        drop(root_key);
        let key = crypto.generate_secret_key()?;
        let mut csr_buf = [0; CSR_MAX_LEN];
        let csr = key.csr(&mut csr_buf)?;
        let mut noc_buf = [0; MAX_CERT_TLV_AND_ASN1_LEN];
        let mut generator = NocGenerator::create(issuer.reference(), root, icac, &mut noc_buf)?;
        let noc = generator.generate(crypto, csr, node, &[], VALID_FOREVER)?;
        let mut material = Self {
            node, root: [0;400], root_len: root.len() as u16,
            noc: [0;400], noc_len: noc.len() as u16,
            icac: [0;400], icac_len: icac.len() as u16,
            key: CryptoSensitive::new(), issuer: CryptoSensitive::new(), ipk: CryptoSensitive::new(),
        };
        material.root.get_mut(..root.len()).ok_or(ErrorCode::InvalidData)?.copy_from_slice(root);
        material.noc.get_mut(..noc.len()).ok_or(ErrorCode::InvalidData)?.copy_from_slice(noc);
        material.icac.get_mut(..icac.len()).ok_or(ErrorCode::InvalidData)?.copy_from_slice(icac);
        material.issuer.access_mut().copy_from_slice(issuer.access());
        key.write_canon(&mut material.key)?;
        crypto.rand()?.fill_bytes(material.ipk.access_mut());
        verify_issuer(crypto, material.issuer.reference(), icac)?;
        Ok(material)
    }
}
/// Reject a mismatched persisted intermediate before allowing issuance.
pub fn verify_issuer<C: Crypto>(crypto: &C, key: CanonPkcSecretKeyRef<'_>, icac: &[u8]) -> Result<(),Error> {
    let private = crypto.secret_key(key)?;
    let mut public = CryptoSensitive::<65>::new();
    private.pub_key()?.write_canon(&mut public)?;
    if public.access().as_slice() != CertRef::new(TLVElement::new(icac)).pubkey()? {
        return Err(ErrorCode::InvalidData.into());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use rs_matter::{crypto::test_only_crypto, cert::MAX_CERT_ASN1_LEN, utils::epoch::UtcTime};
    #[test]
    fn creates_distinct_operational_keys_and_issues_peer_noc() {
        let crypto = test_only_crypto();
        let m = Material::generate(&crypto).unwrap();
        let root = &m.root[..m.root_len as usize];
        let icac = &m.icac[..m.icac_len as usize];
        let noc = CertRef::new(TLVElement::new(&m.noc[..m.noc_len as usize]));
        assert_eq!(noc.get_node_id().unwrap(), m.node);
        assert_eq!(noc.get_fabric_id().unwrap(), CertRef::new(TLVElement::new(root)).get_fabric_id().unwrap());
        assert_ne!(m.key.access(), m.issuer.access());
        assert!(verify_issuer(&crypto, m.key.reference(), icac).is_err());
        let peer = crypto.generate_secret_key().unwrap();
        let mut csr = [0; CSR_MAX_LEN];
        let csr = peer.csr(&mut csr).unwrap();
        let mut scratch = [0; MAX_CERT_TLV_AND_ASN1_LEN];
        let mut generator = NocGenerator::create(m.issuer.reference(), root, icac, &mut scratch).unwrap();
        let peer_node = if m.node == 2 { 3 } else { 2 };
        let peer_noc = generator.generate(&crypto, csr, peer_node, &[], VALID_FOREVER).unwrap();
        let peer_noc = CertRef::new(TLVElement::new(peer_noc));
        assert_eq!(peer_noc.get_node_id().unwrap(), peer_node);
        assert_eq!(peer_noc.get_fabric_id().unwrap(), noc.get_fabric_id().unwrap());
        let root = CertRef::new(TLVElement::new(root));
        let icac = CertRef::new(TLVElement::new(icac));
        let mut scratch = [0; MAX_CERT_ASN1_LEN];
        for leaf in [noc, peer_noc] {
            leaf.verify_chain_start(&crypto, UtcTime::LastKnown(1_000_000))
                .add_cert(&icac, &mut scratch).unwrap()
                .add_cert(&root, &mut scratch).unwrap()
                .finalise(&mut scratch).unwrap();
        }
    }
}
