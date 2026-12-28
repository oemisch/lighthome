//! Strict full-scope RFC5280 CRLs for the on-board DCL provider.
//! The caller already authenticated the DCL distribution point response;
//! CRL DER and issuer cert are independently verified and matched. No delta,
//! reason-limited or unknown extension semantics. One-hop delegated signers
//! must use indirect CRLs, with exact issuer-name inheritance per RFC5280.
//! Partitions must bind their issuing distribution point to the DCL URL.
#![allow(dead_code)]
use der::{Decode,Reader,Tag,TagNumber,Tagged,asn1::{
    AnyRef,BitStringRef,GeneralizedTime,ObjectIdentifier,OctetStringRef,UintRef,UtcTime,
}};
use rs_matter::{cert::{der_utils::ecdsa_der_to_raw,x509::{AlgorithmIdentifier,cert::{DacCert,PaiCert,PaaCert}}},
    crypto::{CanonPkcPublicKeyRef,CanonPkcSignatureRef,Crypto,PublicKey},
    error::{Error,ErrorCode}};
use crate::attestation::signed_cert;
const ALGORITHM:ObjectIdentifier=ObjectIdentifier::new_unwrap("1.2.840.10045.4.3.2");
const AKID:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.35");
const ISSUING_DP:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.28");
const CRL_NUMBER:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.20");
const CERTIFICATE_ISSUER:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.29");
const REASON_CODE:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.21");
const INVALIDITY_DATE:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.24");
fn invalid()->Error{ErrorCode::InvalidData.into()}
fn der_failed()->der::Error{der::ErrorKind::Failed.into()}
fn algorithm(a:&AlgorithmIdentifier<'_>)->der::Result<()>{
    if a.algorithm==ALGORITHM&&a.parameters.is_none(){Ok(())}else{Err(der_failed())}
}
fn time<'a,R:Reader<'a>>(r:&mut R)->der::Result<u64>{
    match Tag::peek(r)?{
        Tag::UtcTime=>Ok(UtcTime::decode(r)?.to_unix_duration().as_secs()),
        Tag::GeneralizedTime=>Ok(GeneralizedTime::decode(r)?.to_unix_duration().as_secs()),
        _=>Err(der_failed()),
    }
}
fn extension<'a,R:Reader<'a>>(r:&mut R)->der::Result<(ObjectIdentifier,bool,&'a [u8])>{
    AnyRef::decode(r)?.sequence(|r|{
        let oid=ObjectIdentifier::decode(r)?;
        let critical=if !r.is_finished()&&Tag::peek(r)?==Tag::Boolean{bool::decode(r)?}else{false};
        Ok((oid,critical,<&OctetStringRef>::decode(r)?.as_bytes()))
    })
}
/// Verify full CRL signed by the exact certificate issuer. All entries are
/// scanned; an entry even with a future revocationDate rejects that serial
/// conservatively. Never treat a missing CRL or nextUpdate as good status.
/// Only the two supported Matter CA/leaf relationships are accepted. The key
/// and AKID are derived from the exact parsed CA certificate, never supplied
/// independently by the retrieval layer. The caller must separately validate
/// the chain signatures, DCL authorization and coverage.
#[derive(Clone,Copy)]
pub(crate) enum RevocationTarget { Dac, Pai }

// Restricted RFC5280 IssuingDistributionPoint. Accept only the exact
// authenticated DCL URI and, for a validated delegated signer, indirectCRL.
// Reason masks and CA/user restrictions do not prove full issuer coverage.
fn validate_idp(value:&[u8],uri:Option<&str>,require_uri:bool,indirect:bool)->der::Result<()>{
    let tag=|number|Tag::ContextSpecific{constructed:true,number:TagNumber(number)};
    AnyRef::from_der(value)?.sequence(|r|{
        let mut have_uri=false;let mut have_indirect=false;
        if !r.is_finished()&&Tag::peek(r)?==tag(0){
            let distribution=AnyRef::decode(r)?;
            let full=AnyRef::from_der(distribution.value())?;
            if full.tag()!=tag(0){return Err(der_failed());}
            let name=AnyRef::from_der(full.value())?;
            if name.tag()!=(Tag::ContextSpecific{constructed:false,number:TagNumber(6)})||
                uri.is_none_or(|u|u.is_empty()||name.value()!=u.as_bytes()){return Err(der_failed());}
            have_uri=true;
        }
        let indirect_tag=Tag::ContextSpecific{constructed:false,number:TagNumber(4)};
        if !r.is_finished()&&Tag::peek(r)?==indirect_tag{
            let flag=AnyRef::decode(r)?;
            if flag.value()!=[0xff]{return Err(der_failed());}
            have_indirect=true;
        }
        if have_indirect!=indirect||((require_uri||!indirect)&&!have_uri){return Err(der_failed());}
        Ok(())
    })
}
/// certificateIssuer GeneralNames: restrict to exactly one directoryName,
/// retaining its original DER Name (including the SEQUENCE tag). Other
/// issuer names may be present in an indirect CRL but never match ours.
fn certificate_issuer(value:&[u8])->der::Result<&[u8]>{
    AnyRef::from_der(value)?.sequence(|r|{
        let name=AnyRef::decode(r)?;
        if name.tag()!=(Tag::ContextSpecific{constructed:true,number:TagNumber(4)}){return Err(der_failed());}
        let dn=AnyRef::from_der(name.value())?;
        dn.sequence(|r|{
            if r.is_finished(){return Err(der_failed());}
            while !r.is_finished(){
                let set=AnyRef::decode(r)?;
                if set.tag()!=Tag::Set||set.value().is_empty(){return Err(der_failed());}
                let mut rdns=der::SliceReader::new(set.value())?;
                while !rdns.is_finished(){
                    AnyRef::decode(&mut rdns)?.sequence(|r|{
                        let _:ObjectIdentifier=ObjectIdentifier::decode(r)?;AnyRef::decode(r)?;
                        Ok::<_,der::Error>(())
                    })?;
                }
            }
            Ok::<_,der::Error>(())
        })?;
        Ok(name.value())
    })
}
pub(crate) struct DelegatedSigner<'a>{pub der:&'a [u8],pub vid:u16}
#[cfg(test)]
fn verify_not_revoked<C:Crypto>(crypto:&C,crl:&[u8],
    target_der:&[u8],issuer_der:&[u8],kind:RevocationTarget,now:u64)->Result<(),Error>{
    verify_at_point(crypto,crl,target_der,issuer_der,kind,now,None,false)
}
pub(crate) fn verify_at_point<C:Crypto>(crypto:&C,crl:&[u8],
    target_der:&[u8],issuer_der:&[u8],kind:RevocationTarget,now:u64,uri:Option<&str>,require_idp:bool)->Result<(),Error>{
    verify_with_signer(crypto,crl,target_der,issuer_der,kind,now,uri,require_idp,None,&[])
}
/// A delegated signer has to chain to the exact target CA. Additional
/// same-issuer serials are the delegated signer certificates from the other
/// points: a revocation in any partition must also reject the affected signer.
pub(crate) fn verify_with_signer<C:Crypto>(crypto:&C,crl:&[u8],
    target_der:&[u8],issuer_der:&[u8],kind:RevocationTarget,now:u64,uri:Option<&str>,
    require_idp:bool,delegate:Option<DelegatedSigner<'_>>,additional_serials:&[&[u8]])->Result<(),Error>{
    let (issuer_key,issuer_skid,target_akid,valid)=match kind{
        RevocationTarget::Dac=>{
            let target=DacCert::new(target_der)?;
            let issuer=PaiCert::new(issuer_der)?;
            (issuer.public_key()?,issuer.subject_key_id()?,target.authority_key_id()?,
             target.is_valid_at(now)?&&issuer.is_valid_at(now)?)
        }
        RevocationTarget::Pai=>{
            let target=PaiCert::new(target_der)?;
            let issuer=PaaCert::new(issuer_der)?;
            (issuer.public_key()?,issuer.subject_key_id()?,target.authority_key_id()?,
             target.is_valid_at(now)?&&issuer.is_valid_at(now)?)
        }
    };
    if !valid||issuer_skid.len()!=20||issuer_skid!=target_akid{return Err(invalid());}
    if crl.is_empty()||crl.len()>65536{return Err(invalid());}
    let target=signed_cert(target_der)?;
    let issuer=signed_cert(issuer_der)?;
    if target.issuer!=issuer.subject{return Err(invalid());}
    let indirect=delegate.is_some();
    let (signer_key,signer_skid,signer_subject,signer_serial)=if let Some(d)=delegate{
        let authorized=crate::crl_signer::authorize(crypto,d.der,issuer_der,issuer_key,issuer_skid,
            matches!(kind,RevocationTarget::Pai),d.vid,now)?;
        (authorized.key,authorized.skid,authorized.subject,Some(signed_cert(d.der)?.serial))
    }else{(issuer_key,issuer_skid,issuer.subject,None)};
    let (tbs,sig)=AnyRef::from_der(crl).map_err(|_|invalid())?.sequence(|r|{
        let tbs=r.tlv_bytes()?;
        algorithm(&AlgorithmIdentifier::decode(r)?)?;
        let sig=BitStringRef::decode(r)?;
        Ok::<_,der::Error>((tbs,sig))
    }).map_err(|_|invalid())?;
    let signature=ecdsa_der_to_raw(sig.as_bytes().ok_or_else(invalid)?)?;
    let key=crypto.pub_key(CanonPkcPublicKeyRef::try_new(signer_key)?)?;
    if !key.verify(tbs,CanonPkcSignatureRef::new(&signature))?{return Err(invalid());}
    AnyRef::from_der(tbs).map_err(|_|invalid())?.sequence(|r|{
        // Version 2 (=1) is required because the CRL must carry AKID.
        if UintRef::decode(r)?.as_bytes()!=[1]{return Err(der_failed());}
        algorithm(&AlgorithmIdentifier::decode(r)?)?;
        if r.tlv_bytes()?!=signer_subject{return Err(der_failed());}
        let this_update=time(r)?;
        let next_update=time(r)?; // required for freshness, rejects absent
        if this_update>now||now>=next_update||next_update<=this_update{return Err(der_failed());}
        let mut revoked=false;
        // RFC5280 5.3.3: absent certificateIssuer inherits the preceding
        // entry's issuer; the first entry defaults to the CRL signer.
        let mut entry_issuer=signer_subject;
        if !r.is_finished()&&Tag::peek(r)?==Tag::Sequence{
            AnyRef::decode(r)?.sequence(|r|{
                while !r.is_finished(){
                    AnyRef::decode(r)?.sequence(|r|{
                        let serial=UintRef::decode(r)?.as_bytes();
                        if serial.is_empty()||serial.len()>20||serial.iter().all(|b|*b==0){return Err(der_failed());}
                        time(r)?;
                        if !r.is_finished(){
                            // Reason/invalidity date do not change issuer scope.
                            // Only a critical certificateIssuer on an indirect
                            // CRL may alter the current entry issuer scope.
                            AnyRef::decode(r)?.sequence(|r|{
                                let mut reason=false;let mut date=false;let mut issuer_seen=false;
                                while !r.is_finished(){
                                    let (oid,critical,value)=extension(r)?;
                                    match oid{
                                        REASON_CODE if !critical&&!reason=>{
                                            // ENUMERATED: removeFromCRL (8) is
                                            // delta-only; unsupported reasons reject.
                                            let reason_value=AnyRef::from_der(value)?;
                                            if reason_value.tag()!=Tag::Enumerated||reason_value.value().len()!=1||
                                                !matches!(reason_value.value()[0],0..=6|9|10){return Err(der_failed());}
                                            reason=true;
                                        }
                                        INVALIDITY_DATE if !critical&&!date=>{
                                            GeneralizedTime::from_der(value)?;date=true;
                                        }
                                        CERTIFICATE_ISSUER if indirect&&critical&&!issuer_seen=>{
                                            entry_issuer=certificate_issuer(value)?;issuer_seen=true;
                                        }
                                        _=>return Err(der_failed()),
                                    }
                                }
                                Ok::<_,der::Error>(())
                            })?;
                        }
                        if entry_issuer==issuer.subject{
                            revoked|=serial==target.serial||signer_serial==Some(serial)||
                                additional_serials.contains(&serial);
                        }
                        Ok::<_,der::Error>(())
                    })?;
                }
                Ok::<_,der::Error>(())
            })?;
        }
        let ext=AnyRef::decode(r)?;
        if ext.tag()!=(Tag::ContextSpecific{constructed:true,number:TagNumber(0)}){
            return Err(der_failed());
        }
        AnyRef::from_der(ext.value())?.sequence(|r|{
            let mut have_akid=false;let mut have_number=false;let mut have_idp=false;
            while !r.is_finished(){
                let (oid,critical,value)=extension(r)?;
                match oid{
                    AKID if !critical&&!have_akid=>{
                        AnyRef::from_der(value)?.sequence(|r|{
                            let key=AnyRef::decode(r)?;
                            if key.tag()!=(Tag::ContextSpecific{constructed:false,number:TagNumber(0)})||
                                key.value()!=signer_skid{return Err(der_failed());}
                            Ok::<_,der::Error>(())
                        })?;
                        have_akid=true;
                    }
                    CRL_NUMBER if !critical&&!have_number=>{
                        let value=UintRef::from_der(value)?;
                        if value.as_bytes().len()>20{return Err(der_failed());}
                        have_number=true;
                    }
                    ISSUING_DP if critical&&!have_idp=>{
                        validate_idp(value,uri,require_idp,indirect)?;
                        have_idp=true;
                    }
                    _=>return Err(der_failed()),
                }
            }
            if !have_number||!have_akid||revoked||((require_idp||indirect)&&!have_idp){return Err(der_failed());}
            Ok::<_,der::Error>(())
        })
    }).map_err(|_|invalid())
}

#[cfg(test)]
mod tests{
    use super::*;
    use rs_matter::crypto::test_only_crypto;
    const PAA:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-root-cert.der");
    const PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-cert.der");
    const DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-leaf-cert.der");
    const PAA_GOOD:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-root-good.der");
    const PAA_REVOKED:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-root-revoked.der");
    const PAI_GOOD:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-good.der");
    const PAI_REVOKED:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-revoked.der");

    fn now()->u64{DacCert::new(DAC).unwrap().not_before_unix().unwrap()+60}

    #[test]
    fn exact_chain_requires_signed_current_nonrevoked_lists(){
        let crypto=test_only_crypto();
        let now=now();
        for (target,issuer,kind,good,revoked) in [
            (DAC,PAI,RevocationTarget::Dac,PAI_GOOD,PAI_REVOKED),
            (PAI,PAA,RevocationTarget::Pai,PAA_GOOD,PAA_REVOKED),
        ]{
            let check=|crl,at|verify_not_revoked(&crypto,crl,target,issuer,kind,at);
            assert!(check(good,now).is_ok());
            assert!(check(revoked,now).is_err());
            assert!(check(&[],now).is_err());
            assert!(check(good,now-120).is_err());
            assert!(check(good,now+8*24*3600).is_err());
            assert!(check(&good[..good.len()-1],now).is_err());
            let mut mutated=good.to_vec();
            *mutated.last_mut().unwrap()^=1;
            assert!(check(&mutated,now).is_err());
            let mut trailing=good.to_vec();
            trailing.push(0);
            assert!(check(&trailing,now).is_err());
        }
    }

    #[test]
    fn signed_issuing_distribution_point_is_bound_to_exact_url_and_full_scope(){
        const DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-dac.der");
        const PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-pai.der");
        const A:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-a.der");
        const B:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-b.der");
        const REVOKED:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-b-revoked.der");
        const RESTRICTED:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-restricted.der");
        const PLAIN:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-plain.der");
        let crypto=test_only_crypto();
        let now=DacCert::new(DAC).unwrap().not_before_unix().unwrap()+60;
        let check=|crl,url,required|verify_at_point(&crypto,crl,DAC,PAI,RevocationTarget::Dac,now,url,required);
        let a=Some("https://example.test/a.crl");let b=Some("https://example.test/b.crl");
        assert!(check(A,a,true).is_ok());
        assert!(check(A,a,false).is_ok());
        assert!(check(B,b,true).is_ok());
        assert!(check(A,b,true).is_err());
        assert!(check(A,None,true).is_err());
        assert!(check(REVOKED,b,true).is_err());
        assert!(check(RESTRICTED,a,true).is_err());
        assert!(check(PLAIN,a,true).is_err());
        assert!(check(PLAIN,a,false).is_ok());
    }
    #[test]
    fn delegated_signer_requires_exact_ca_and_correct_indirect_issuer_scope(){
        const DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-dac.der");
        const PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai.der");
        const SIGNER:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai-signer.der");
        const SIGNER_B:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai-signer-b.der");
        const GOOD:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai-good.der");
        let crypto=test_only_crypto();let now=DacCert::new(DAC).unwrap().not_before_unix().unwrap()+60;
        let check=|crl,signer,uri,extra:&[&[u8]]|verify_with_signer(&crypto,crl,DAC,PAI,
            RevocationTarget::Dac,now,uri,true,Some(DelegatedSigner{der:signer,vid:0xfff1}),extra);
        let a=Some("https://example.test/a.crl");let b=Some("https://example.test/b.crl");
        assert!(check(GOOD,SIGNER,a,&[]).is_ok());
        assert!(check(GOOD,SIGNER,b,&[]).is_err());
        assert!(verify_at_point(&crypto,GOOD,DAC,PAI,RevocationTarget::Dac,now,a,true).is_err());
        for signer in [
            include_bytes!("../tests/attestation-fixtures/delegated-wrong-parent.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-wrong-usage.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-missing-akid.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-expired-signer.der").as_slice(),
            SIGNER_B
        ]{assert!(check(GOOD,signer,a,&[]).is_err());}
        for crl in [
            include_bytes!("../tests/attestation-fixtures/delegated-pai-revoked.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-inherited.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-bad-critical.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-self-revoked.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-no-indirect.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-no-idp.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-noncritical-idp.der").as_slice(),
        ]{assert!(check(crl,SIGNER,a,&[]).is_err());}
        // Same serial under another issuer, default issuer or after an
        // explicit issuer switch must not revoke the actual DAC.
        for crl in [
            include_bytes!("../tests/attestation-fixtures/delegated-pai-foreign.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-default.der").as_slice(),
            include_bytes!("../tests/attestation-fixtures/delegated-pai-switch.der").as_slice(),
        ]{assert!(check(crl,SIGNER,a,&[]).is_ok());}
        let other_serial=signed_cert(SIGNER_B).unwrap().serial;
        assert!(check(include_bytes!("../tests/attestation-fixtures/delegated-pai-other-revoked.der"),SIGNER,a,&[other_serial]).is_err());
        assert!(check(include_bytes!("../tests/attestation-fixtures/delegated-pai-b-good.der"),SIGNER_B,b,&[]).is_ok());
        // A direct partition can revoke a delegate used by a different point.
        assert!(verify_with_signer(&crypto,include_bytes!("../tests/attestation-fixtures/delegated-pai-direct-revoked-signer.der"),
            DAC,PAI,RevocationTarget::Dac,now,a,true,None,&[other_serial]).is_err());
    }
    #[test]
    fn paa_delegate_can_omit_akid_but_never_parent_signature_or_vendor_binding(){
        const PAA:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-root.der");
        const PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai.der");
        const SIGNER:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-root-signer.der");
        const GOOD:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-root-good.der");
        let crypto=test_only_crypto();let now=PaiCert::new(PAI).unwrap().not_before_unix().unwrap()+60;
        let check=|crl,vid,partitioned|verify_with_signer(&crypto,crl,PAI,PAA,RevocationTarget::Pai,now,
            Some("https://example.test/root.crl"),partitioned,Some(DelegatedSigner{der:SIGNER,vid}),&[]);
        assert!(check(GOOD,123,false).is_ok());
        assert!(check(GOOD,124,false).is_err());
        assert!(check(GOOD,123,true).is_err()); // no URI for partitioned CRL
        assert!(check(include_bytes!("../tests/attestation-fixtures/delegated-root-revoked.der"),123,false).is_err());
    }
    #[test]
    fn crl_cannot_be_substituted_between_issuers_or_certificate_types(){
        let crypto=test_only_crypto();
        let now=now();
        assert!(verify_not_revoked(&crypto,PAA_GOOD,DAC,PAI,RevocationTarget::Dac,now).is_err());
        assert!(verify_not_revoked(&crypto,PAI_GOOD,PAI,PAA,RevocationTarget::Pai,now).is_err());
        assert!(verify_not_revoked(&crypto,PAI_GOOD,DAC,PAA,RevocationTarget::Dac,now).is_err());
        assert!(verify_not_revoked(&crypto,PAI_GOOD,DAC,PAI,RevocationTarget::Pai,now).is_err());
        let other_pai=include_bytes!("../tests/attestation-fixtures/pai.der");
        assert!(verify_not_revoked(&crypto,PAI_GOOD,DAC,other_pai,RevocationTarget::Dac,now).is_err());
    }
}
