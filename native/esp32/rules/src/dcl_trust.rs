//! On-board MainNet trust lookup. Scoped to full CRLs with bounded URI-bound
//! partitions and exact one-hop delegated signing: all unsupported
//! or unavailable evidence fails closed.
#![allow(dead_code)]
use alloc::{vec::Vec,string::String};
use rs_matter::{attest::trust_store::{AttestationTrustStore,KeyId},
    cert::x509::cert::{PaaCert,PaiCert,DacCert},crypto::Crypto,error::{Error,ErrorCode}};
use crate::{attestation::{ProductionTrust,signed_cert},crl::{verify_with_signer,DelegatedSigner,RevocationTarget},dcl};

fn invalid()->Error{ErrorCode::InvalidData.into()}
fn key_id(bytes:&[u8])->Result<KeyId,Error>{bytes.try_into().map_err(|_|invalid())}
fn revocation_path(id:&KeyId)->String{
    use core::fmt::Write;
    let mut path=String::from("/dcl/pki/revocation-points/");
    // Revocation-point issuerSubjectKeyID is uppercase hex without separators.
    // The certificate lookup endpoint uses the separate colon-delimited SKID form.
    for b in id{let _=write!(path,"{b:02X}");}
    path
}

/// The result owns all evidence for one attempt only. It never trusts a
/// certificate supplied by the accessory as a root, nor caches stale CRLs.
pub(crate) struct Evidence {
    root_id:KeyId,root:Vec<u8>,pai:Vec<u8>,dac:Vec<u8>,
    paa_crl:Vec<AttestationCrl>,pai_crl:Vec<AttestationCrl>,clock:fn()->Result<u64,Error>,progress:fn(u8),
}
impl AttestationTrustStore for Evidence{
    fn paa(&self,id:&KeyId)->Result<&[u8],Error>{
        if id!=&self.root_id{return Err(invalid());}Ok(&self.root)
    }
}
impl ProductionTrust for Evidence{
    fn trusted_unix_seconds(&self)->Result<u64,Error>{(self.clock)()}
    fn check_revocation<C:Crypto>(&self,crypto:&C,dac:&[u8],pai:&[u8],paa:&[u8],now:u64)->Result<(),Error>{
        if dac!=self.dac||pai!=self.pai||paa!=self.root||self.trusted_unix_seconds()?.abs_diff(now)>2{return Err(invalid());}
        (self.progress)(11);
        verify_all(crypto,&self.pai_crl,dac,pai,RevocationTarget::Dac,now)?;
        (self.progress)(12);
        verify_all(crypto,&self.paa_crl,pai,paa,RevocationTarget::Pai,now)?;
        (self.progress)(13);Ok(())
    }
}

pub(crate) trait Lookup {
    fn clock(&self)->fn()->Result<u64,Error>;
    fn progress(&self)->fn(u8){|_|{}}
    fn paa_path(&self,issuer:&[u8],id:&KeyId)->Result<String,Error>;
    fn pem_der(&self,pem:&str)->Result<Vec<u8>,Error>;
    async fn get(&self,route:&str,crl:bool)->Result<Vec<u8>,Error>;
}

/// Fetch outside the Matter poll thread, after receiving the public DAC/PAI
/// and before requesting attestation proof. The provider cannot publish a
/// fabricated good verdict: Evidence verifies both issuer-signed CRLs itself.
pub(crate) async fn prepare<L:Lookup>(lookup:&L,dac:&[u8],pai:&[u8])->Result<Evidence,Error>{
    let progress=lookup.progress();progress(1);
    let clock=lookup.clock();let now=clock()?;
    let dac_cert=DacCert::new(dac)?;let pai_cert=PaiCert::new(pai)?;
    let pai_signed=signed_cert(pai)?;let dac_signed=signed_cert(dac)?;
    let root_id=key_id(pai_cert.authority_key_id()?)?;
    let pai_id=key_id(pai_cert.subject_key_id()?)?;
    if key_id(dac_cert.authority_key_id()?)?!=pai_id||dac_signed.issuer!=pai_signed.subject||
        !dac_cert.is_valid_at(now)?||!pai_cert.is_valid_at(now)?||dac_cert.vendor_id()?!=pai_cert.vendor_id()?{return Err(invalid());}
    progress(2);let path=lookup.paa_path(pai_signed.issuer,&root_id)?;
    let json=lookup.get(&path,false).await?;
    progress(3);let root=lookup.pem_der(&dcl::approved_root_pem(&json)?)?;drop(json);
    let root_cert=PaaCert::new(&root)?;
    if key_id(root_cert.subject_key_id()?)?!=root_id||signed_cert(&root)?.subject!=pai_signed.issuer||!root_cert.is_valid_at(now)?{return Err(invalid());}
    let optional_id=|value:Result<u16,Error>|match value{
        Ok(id) if id!=0=>Ok(Some(id)),
        Err(e) if e.code()==ErrorCode::NotFound=>Ok(None),
        Ok(_)=>Err(invalid()),Err(e)=>Err(e),
    };
    // A non-vendor-scoped PAA's revocation point identifies the operator,
    // not the accessory manufacturer. Exact signer DER and SKID still bind
    // it to the approved PAA. A product-scoped PAI must match its own PID.
    let paa_crl=fetch_crl(lookup,&root_id,optional_id(root_cert.vendor_id())?,None,true,&root).await?;
    let pai_crl=fetch_crl(lookup,&pai_id,Some(pai_cert.vendor_id()?),optional_id(pai_cert.product_id())?,false,pai).await?;
    clock()?;progress(10);
    Ok(Evidence{root_id,root,pai:pai.to_vec(),dac:dac.to_vec(),paa_crl,pai_crl,clock,progress})
}
struct AttestationCrl{url:String,der:Vec<u8>,delegate:Option<Vec<u8>>,vid:u16}
fn verify_all<C:Crypto>(crypto:&C,crls:&[AttestationCrl],target:&[u8],issuer:&[u8],kind:RevocationTarget,now:u64)->Result<(),Error>{
    if crls.is_empty()||crls.len()>dcl::MAX_DIRECT_POINTS{return Err(invalid());}
    // Scan every partition for revocation of any delegated signer as well
    // as of the target. No issuer may retain a revoked signing key by
    // putting that signer's serial in a separate partition.
    let mut signer_serials=Vec::new();
    for crl in crls{
        if let Some(cert)=&crl.delegate{signer_serials.push(signed_cert(cert)?.serial);}
    }
    for crl in crls{
        let delegate=crl.delegate.as_deref().map(|der|DelegatedSigner{der,vid:crl.vid});
        verify_with_signer(crypto,&crl.der,target,issuer,kind,now,Some(&crl.url),
            crls.len()>1,delegate,&signer_serials)?;
    }
    Ok(())
}
async fn fetch_crl<L:Lookup>(lookup:&L,id:&KeyId,vid:Option<u16>,pid:Option<u16>,is_paa:bool,issuer:&[u8])->Result<Vec<AttestationCrl>,Error>{
    let progress=lookup.progress();let base=if is_paa{4}else{7};
    progress(base);let json=lookup.get(&revocation_path(id),false).await?;
    progress(base+1);
    let points=dcl::revocation_points(&json,id,vid,pid,is_paa)?;drop(json);
    let mut result=Vec::new();
    for point in points{
        progress(base+1);let signer=lookup.pem_der(&point.crl_signer_certificate)?;
        let delegator=if point.crl_signer_delegator.is_empty(){None}
            else{Some(lookup.pem_der(&point.crl_signer_delegator)?)};
        let delegate=if signer==issuer{
            if delegator.is_some(){return Err(invalid());}
            None
        }else{
            // For a PAI delegate, DCL must explicitly publish the exact PAI
            // in the delegator field. PAA delegate may omit it, but if
            // supplied it must match the approved PAA byte-for-byte.
            if (!is_paa&&delegator.is_none())||delegator.as_deref().is_some_and(|cert|cert!=issuer){
                return Err(invalid());
            }
            Some(signer)
        };
        progress(base+2);let der=lookup.get(&point.data_url,true).await?;
        result.push(AttestationCrl{url:point.data_url,der,delegate,vid:point.vid});
    }
    Ok(result)
}

#[cfg(feature="matter-firmware")]
mod board{
    use super::*;
    use alloc::vec;
    use core::{ffi::{c_char,c_void},ptr::NonNull};
    use embassy_time::{Duration,Timer,with_timeout};
    unsafe extern "C" {
        fn lh_dcl_trusted_time(out:*mut u64)->bool;
        fn lh_matter_trust_progress(step:u8);
        fn lh_dcl_paa_path(issuer:*const u8,len:usize,skid:*const u8,out:*mut c_char,cap:usize)->bool;
        fn lh_dcl_pem_der(pem:*const c_char,len:usize,out:*mut u8,cap:usize)->i32;
        fn lh_dcl_begin(path:*const c_char,crl:bool)->*mut c_void;
        fn lh_dcl_poll(job:*mut c_void,out:*mut u8,cap:usize)->i32;
        fn lh_dcl_release(job:*mut c_void);
    }
    fn clock()->Result<u64,Error>{let mut now=0;if unsafe{lh_dcl_trusted_time(&mut now)}{Ok(now)}else{Err(ErrorCode::InvalidState.into())}}
    struct Job(NonNull<c_void>);
    impl Drop for Job{fn drop(&mut self){unsafe{lh_dcl_release(self.0.as_ptr())}}}
    pub(crate) struct BoardLookup;
    impl Lookup for BoardLookup{
        fn clock(&self)->fn()->Result<u64,Error>{clock}
        fn progress(&self)->fn(u8){|step|unsafe{lh_matter_trust_progress(step)}}
        fn paa_path(&self,issuer:&[u8],id:&KeyId)->Result<String,Error>{
            let mut out=vec![0u8;2048];
            if !unsafe{lh_dcl_paa_path(issuer.as_ptr(),issuer.len(),id.as_ptr(),out.as_mut_ptr().cast(),out.len())}{return Err(invalid());}
            let end=out.iter().position(|b|*b==0).ok_or_else(invalid)?;out.truncate(end);
            String::from_utf8(out).map_err(|_|invalid())
        }
        fn pem_der(&self,pem:&str)->Result<Vec<u8>,Error>{
            let mut out=vec![0u8;600];
            let n=unsafe{lh_dcl_pem_der(pem.as_ptr().cast(),pem.len(),out.as_mut_ptr(),out.len())};
            if n<=0||n as usize>out.len(){return Err(invalid());}out.truncate(n as usize);Ok(out)
        }
        async fn get(&self,route:&str,crl:bool)->Result<Vec<u8>,Error>{
            if route.as_bytes().contains(&0){return Err(invalid());}
            let mut c=route.as_bytes().to_vec();c.push(0);
            let job=Job(NonNull::new(unsafe{lh_dcl_begin(c.as_ptr().cast(),crl)}).ok_or(ErrorCode::Failure)?);
            let mut data=Vec::new();
            data.try_reserve_exact(65536).map_err(|_|ErrorCode::Failure)?;
            data.resize(65536,0u8);
            with_timeout(Duration::from_secs(18),async{
                loop{
                    let n=unsafe{lh_dcl_poll(job.0.as_ptr(),data.as_mut_ptr(),data.len())};
                    if n<0||n as usize>data.len(){return Err(ErrorCode::Failure.into());}
                    if n>0{data.truncate(n as usize);data.shrink_to_fit();return Ok(data);}
                    Timer::after_millis(25).await;
                }
            }).await.map_err(|_|ErrorCode::RxTimeout)?
        }
    }
}
#[cfg(feature="matter-firmware")]
pub(crate) use board::BoardLookup;

#[cfg(test)]
mod tests{
    use super::*;
    use core::{cell::RefCell,future::Future,task::{Context,Poll,Waker}};
    use rs_matter::crypto::test_only_crypto;
    const PAA:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-root-cert.der");
    const PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-cert.der");
    const DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-leaf-cert.der");
    const PAA_CRL:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-root-good.der");
    const PAI_CRL:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-good.der");
    const REVOKED:&[u8]=include_bytes!("../tests/attestation-fixtures/crl-intermediate-revoked.der");
    const ROOT_PEM:&str="-----BEGIN CERTIFICATE-----\nSYNTHETIC ROOT\n-----END CERTIFICATE-----";
    const PAI_PEM:&str="-----BEGIN CERTIFICATE-----\nSYNTHETIC INTERMEDIATE\n-----END CERTIFICATE-----";
    fn clock()->Result<u64,Error>{Ok(DacCert::new(DAC)?.not_before_unix()?+60)}
    fn run<F:Future>(f:F)->F::Output{
        let mut f=core::pin::pin!(f);
        match f.as_mut().poll(&mut Context::from_waker(Waker::noop())){Poll::Ready(v)=>v,Poll::Pending=>panic!("fixture lookup must be synchronous")}
    }
    #[derive(Default)]
    struct Fixture{requests:RefCell<Vec<String>>,wrong_signer:bool,revoked:bool,missing:bool}
    impl Lookup for Fixture{
        fn clock(&self)->fn()->Result<u64,Error>{clock}
        fn paa_path(&self,issuer:&[u8],id:&KeyId)->Result<String,Error>{
            if issuer!=signed_cert(PAA)?.subject||id!=PaaCert::new(PAA)?.subject_key_id()?{return Err(invalid());}
            Ok("root-fixture".into())
        }
        fn pem_der(&self,pem:&str)->Result<Vec<u8>,Error>{match pem{ROOT_PEM=>Ok(PAA.to_vec()),PAI_PEM=>Ok(PAI.to_vec()),_=>Err(invalid())}}
        async fn get(&self,route:&str,crl:bool)->Result<Vec<u8>,Error>{
            self.requests.borrow_mut().push(route.into());
            if crl{return match route{
                "https://example.test/root.crl"=>Ok(PAA_CRL.to_vec()),
                "https://example.test/pai.crl"=>Ok(if self.revoked{REVOKED}else{PAI_CRL}.to_vec()),_=>Err(invalid())}}
            if route=="root-fixture"{return Ok(serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":true,"pemCert":ROOT_PEM}]}}).to_string().into_bytes());}
            let root_id=key_id(PaaCert::new(PAA)?.subject_key_id()?)?;
            let pai_id=key_id(PaiCert::new(PAI)?.subject_key_id()?)?;
            let (id,root,signer,url)=if route==revocation_path(&root_id){(root_id,true,ROOT_PEM,"https://example.test/root.crl")}
                else if route==revocation_path(&pai_id){(pai_id,false,if self.wrong_signer{ROOT_PEM}else{PAI_PEM},"https://example.test/pai.crl")}
                else{return Err(invalid());};
            let hex=revocation_path(&id);let hex=hex.rsplit('/').next().unwrap();
            let points=if self.missing{serde_json::json!([])}else{serde_json::json!([{"vid":if root{PaaCert::new(PAA)?.vendor_id().unwrap_or(123)}else{PaiCert::new(PAI)?.vendor_id()?},"pid":if root{0}else{PaiCert::new(PAI)?.product_id().unwrap_or(0)},
                "issuerSubjectKeyID":hex,"label":"synthetic","isPAA":root,"crlSignerCertificate":signer,"dataURL":url,
                "revocationType":1,"schemaVersion":0}])};
            Ok(serde_json::json!({"pkiRevocationDistributionPointsByIssuerSubjectKeyID":{"points":points}}).to_string().into_bytes())
        }
    }
    #[test]
    fn exact_evidence_and_crl_signer_binding(){
        let lookup=Fixture::default();let evidence=run(prepare(&lookup,DAC,PAI)).unwrap();
        assert_eq!(lookup.requests.borrow().len(),5);
        let crypto=test_only_crypto();let now=clock().unwrap();
        assert!(evidence.check_revocation(&crypto,DAC,PAI,PAA,now).is_ok());
        assert!(evidence.check_revocation(&crypto,DAC,PAI,PAA,now+60).is_err());
        assert!(evidence.check_revocation(&crypto,PAI,PAI,PAA,now).is_err());
        assert!(evidence.paa(&[0;20]).is_err());
        let wrong=Fixture{wrong_signer:true,..Default::default()};
        assert!(run(prepare(&wrong,DAC,PAI)).is_err());
        assert!(!wrong.requests.borrow().iter().any(|r|r=="https://example.test/pai.crl"));
        let missing=Fixture{missing:true,..Default::default()};
        assert!(run(prepare(&missing,DAC,PAI)).is_err());
        let revoked=Fixture{revoked:true,..Default::default()};
        let evidence=run(prepare(&revoked,DAC,PAI)).unwrap();
        assert!(evidence.check_revocation(&crypto,DAC,PAI,PAA,now).is_err());
    }
    const PART_PAA:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-root.der");
    const PART_PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-pai.der");
    const PART_DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-dac.der");
    const PART_ROOT_CRL:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-root-crl.der");
    const PART_A:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-a.der");
    const PART_B:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-b.der");
    const PART_REVOKED:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-b-revoked.der");
    const PART_PLAIN:&[u8]=include_bytes!("../tests/attestation-fixtures/partition-plain.der");
    fn partition_clock()->Result<u64,Error>{Ok(DacCert::new(PART_DAC)?.not_before_unix()?+60)}
    #[derive(Default)]
    struct Partitions{requests:RefCell<Vec<String>>,revoked:bool,missing:bool,swapped:bool,unbound:bool}
    impl Lookup for Partitions{
        fn clock(&self)->fn()->Result<u64,Error>{partition_clock}
        fn paa_path(&self,issuer:&[u8],id:&KeyId)->Result<String,Error>{
            if issuer!=signed_cert(PART_PAA)?.subject||id!=PaaCert::new(PART_PAA)?.subject_key_id()?{return Err(invalid());}
            Ok("root-fixture".into())
        }
        fn pem_der(&self,pem:&str)->Result<Vec<u8>,Error>{match pem{ROOT_PEM=>Ok(PART_PAA.to_vec()),PAI_PEM=>Ok(PART_PAI.to_vec()),_=>Err(invalid())}}
        async fn get(&self,route:&str,crl:bool)->Result<Vec<u8>,Error>{
            self.requests.borrow_mut().push(route.into());
            if crl{return match route{
                "https://example.test/root.crl"=>Ok(PART_ROOT_CRL.to_vec()),
                "https://example.test/a.crl"=>Ok(if self.swapped{PART_B}else{PART_A}.to_vec()),
                "https://example.test/b.crl" if !self.missing=>Ok(if self.revoked{PART_REVOKED}else if self.unbound{PART_PLAIN}else{PART_B}.to_vec()),
                _=>Err(invalid())}}
            if route=="root-fixture"{return Ok(serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":true,"pemCert":ROOT_PEM}]}}).to_string().into_bytes());}
            let root_id=key_id(PaaCert::new(PART_PAA)?.subject_key_id()?)?;
            let pai_id=key_id(PaiCert::new(PART_PAI)?.subject_key_id()?)?;
            let point=|label:&str,url:&str,root:bool|serde_json::json!({
                "vid":if root{123}else{0xfff1},"pid":0,"issuerSubjectKeyID":route.rsplit('/').next().unwrap(),
                "label":label,"isPAA":root,"crlSignerCertificate":if root{ROOT_PEM}else{PAI_PEM},"dataURL":url,
                "revocationType":1,"schemaVersion":0
            });
            let points=if route==revocation_path(&root_id){alloc::vec![point("root","https://example.test/root.crl",true)]}
                else if route==revocation_path(&pai_id){alloc::vec![point("a","https://example.test/a.crl",false),point("b","https://example.test/b.crl",false)]}
                else{return Err(invalid());};
            Ok(serde_json::json!({"pkiRevocationDistributionPointsByIssuerSubjectKeyID":{"points":points}}).to_string().into_bytes())
        }
    }
    #[test]
    fn all_direct_partitions_are_required_and_checked(){
        let crypto=test_only_crypto();let now=partition_clock().unwrap();
        let assess=|lookup:&Partitions|{
            run(prepare(lookup,PART_DAC,PART_PAI))
                .and_then(|e|e.check_revocation(&crypto,PART_DAC,PART_PAI,PART_PAA,now))
        };
        let good=Partitions::default();assert!(assess(&good).is_ok());
        assert_eq!(good.requests.borrow().len(),6);
        for bad in [
            Partitions{revoked:true,..Default::default()},
            Partitions{missing:true,..Default::default()},
            Partitions{swapped:true,..Default::default()},
            Partitions{unbound:true,..Default::default()},
        ]{assert!(assess(&bad).is_err());}
    }

    const DELEG_PAA:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-root.der");
    const DELEG_PAI:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai.der");
    const DELEG_DAC:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-dac.der");
    const ROOT_SIGN:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-root-signer.der");
    const PAI_SIGN:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai-signer.der");
    const PAI_SIGN_B:&[u8]=include_bytes!("../tests/attestation-fixtures/delegated-pai-signer-b.der");
    const ROOT_SIGN_PEM:&str="-----BEGIN CERTIFICATE-----\nSYNTHETIC ROOT SIGNER\n-----END CERTIFICATE-----";
    const PAI_SIGN_PEM:&str="-----BEGIN CERTIFICATE-----\nSYNTHETIC PAI SIGNER\n-----END CERTIFICATE-----";
    const PAI_SIGN_B_PEM:&str="-----BEGIN CERTIFICATE-----\nSYNTHETIC PAI SIGNER B\n-----END CERTIFICATE-----";
    fn delegate_clock()->Result<u64,Error>{Ok(DacCert::new(DELEG_DAC)?.not_before_unix()?+60)}
    #[derive(Default)]
    struct DelegationFixture{requests:RefCell<Vec<String>>,missing_delegator:bool,wrong_delegator:bool,
        wrong_parent:bool,revoked_other_signer:bool,missing_b:bool}
    static TRUST_STEP:core::sync::atomic::AtomicU8=core::sync::atomic::AtomicU8::new(0);
    impl Lookup for DelegationFixture{
        fn clock(&self)->fn()->Result<u64,Error>{delegate_clock}
        fn progress(&self)->fn(u8){|step|TRUST_STEP.store(step,core::sync::atomic::Ordering::Relaxed)}
        fn paa_path(&self,issuer:&[u8],id:&KeyId)->Result<String,Error>{
            if issuer!=signed_cert(DELEG_PAA)?.subject||id!=PaaCert::new(DELEG_PAA)?.subject_key_id()?{return Err(invalid());}
            Ok("root-fixture".into())
        }
        fn pem_der(&self,pem:&str)->Result<Vec<u8>,Error>{match pem{
            ROOT_PEM=>Ok(DELEG_PAA.to_vec()),PAI_PEM=>Ok(DELEG_PAI.to_vec()),
            ROOT_SIGN_PEM=>Ok(ROOT_SIGN.to_vec()),PAI_SIGN_PEM=>Ok(if self.wrong_parent{
                include_bytes!("../tests/attestation-fixtures/delegated-wrong-parent.der").to_vec()
            }else{PAI_SIGN.to_vec()}),
            PAI_SIGN_B_PEM=>Ok(PAI_SIGN_B.to_vec()),_=>Err(invalid())}}
        async fn get(&self,route:&str,crl:bool)->Result<Vec<u8>,Error>{
            self.requests.borrow_mut().push(route.into());
            if crl{return match route{
                "https://example.test/root.crl"=>Ok(include_bytes!("../tests/attestation-fixtures/delegated-root-good.der").to_vec()),
                "https://example.test/a.crl"=>Ok(if self.revoked_other_signer{
                    include_bytes!("../tests/attestation-fixtures/delegated-pai-other-revoked.der").to_vec()
                }else{include_bytes!("../tests/attestation-fixtures/delegated-pai-good.der").to_vec()}),
                "https://example.test/b.crl" if !self.missing_b=>Ok(include_bytes!("../tests/attestation-fixtures/delegated-pai-b-good.der").to_vec()),
                _=>Err(invalid())}}
            if route=="root-fixture"{return Ok(serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":true,"pemCert":ROOT_PEM}]}}).to_string().into_bytes());}
            let root_id=key_id(PaaCert::new(DELEG_PAA)?.subject_key_id()?)?;
            let pai_id=key_id(PaiCert::new(DELEG_PAI)?.subject_key_id()?)?;
            let point=|label:&str,url:&str,root:bool,signer:&str|serde_json::json!({
                "vid":if root{123}else{0xfff1},"pid":0,"issuerSubjectKeyID":route.rsplit('/').next().unwrap(),
                "label":label,"isPAA":root,"crlSignerCertificate":signer,"dataURL":url,
                "crlSignerDelegator":if root||self.missing_delegator{""}else if self.wrong_delegator{ROOT_PEM}else{PAI_PEM},
                "revocationType":1,"schemaVersion":0
            });
            let points=if route==revocation_path(&root_id){alloc::vec![point("root","https://example.test/root.crl",true,ROOT_SIGN_PEM)]}
                else if route==revocation_path(&pai_id){alloc::vec![
                    point("a","https://example.test/a.crl",false,PAI_SIGN_PEM),
                    point("b","https://example.test/b.crl",false,PAI_SIGN_B_PEM)]}
                else{return Err(invalid());};
            Ok(serde_json::json!({"pkiRevocationDistributionPointsByIssuerSubjectKeyID":{"points":points}}).to_string().into_bytes())
        }
    }
    #[test]
    fn delegated_evidence_requires_exact_dcl_delegator_and_all_signers_nonrevoked(){
        let crypto=test_only_crypto();let now=delegate_clock().unwrap();
        let assess=|lookup:&DelegationFixture|{
            run(prepare(lookup,DELEG_DAC,DELEG_PAI))
                .and_then(|e|e.check_revocation(&crypto,DELEG_DAC,DELEG_PAI,DELEG_PAA,now))
        };
        let good=DelegationFixture::default();assert!(assess(&good).is_ok());
        let step=||TRUST_STEP.load(core::sync::atomic::Ordering::Relaxed);
        assert_eq!(step(),13);
        assert_eq!(good.requests.borrow().len(),6);
        for bad in [
            DelegationFixture{missing_delegator:true,..Default::default()},
            DelegationFixture{wrong_delegator:true,..Default::default()},
            DelegationFixture{wrong_parent:true,..Default::default()},
            DelegationFixture{revoked_other_signer:true,..Default::default()},
            DelegationFixture{missing_b:true,..Default::default()},
        ]{assert!(assess(&bad).is_err());}
        let missing=DelegationFixture{missing_delegator:true,..Default::default()};
        assert!(assess(&missing).is_err());
        assert_eq!(step(),8);
        let invalid=DelegationFixture{wrong_parent:true,..Default::default()};
        assert!(assess(&invalid).is_err());assert_eq!(step(),11);
        let unavailable=DelegationFixture{missing_b:true,..Default::default()};
        assert!(assess(&unavailable).is_err());assert_eq!(step(),9);
        assert!(!missing.requests.borrow().iter().any(|r|r=="https://example.test/a.crl"));
    }

}
