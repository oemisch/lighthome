//! CSA MainNet PKI response parsing. A JSON parse is not authentication:
//! pass only an HTTP 200 response received by the verified DCL transport,
//! then validate exact PAA issuer/key identity and cryptographic chain.
#![allow(dead_code)]
use alloc::{string::String,vec::Vec};
use serde::Deserialize;
use rs_matter::{attest::trust_store::KeyId,error::{Error,ErrorCode}};

#[derive(Deserialize)]
struct ApprovedResponse {
    #[serde(rename="approvedCertificates")]
    approved:Approved,
}
#[derive(Deserialize)]
struct Approved {certs:Vec<Cert>}
#[derive(Deserialize)]
struct Cert {
    #[serde(rename="isRoot")]
    root:bool,
    #[serde(rename="pemCert")]
    pem:String,
}
pub(crate) fn approved_root_pem(json:&[u8])->Result<String,Error>{
    if json.is_empty()||json.len()>65536{return Err(ErrorCode::InvalidData.into());}
    let mut response:ApprovedResponse=serde_json::from_slice(json).map_err(|_|ErrorCode::InvalidData)?;
    if response.approved.certs.len()!=1{return Err(ErrorCode::InvalidData.into());}
    let cert=response.approved.certs.pop().ok_or(ErrorCode::InvalidData)?;
    if !cert.root||cert.pem.len()>1600||!cert.pem.starts_with("-----BEGIN CERTIFICATE-----")
        ||!cert.pem.trim_end().ends_with("-----END CERTIFICATE-----"){
        return Err(ErrorCode::InvalidData.into());
    }
    Ok(cert.pem)
}

#[derive(Deserialize)]
struct PointResponse {
    #[serde(rename="pkiRevocationDistributionPointsByIssuerSubjectKeyID")]
    issuer_points:IssuerPoints,
}
#[derive(Deserialize)]
struct IssuerPoints {points:Vec<RevocationPoint>}
#[derive(Deserialize)]
#[serde(rename_all="camelCase")]
pub(crate) struct RevocationPoint {
    pub vid:u16,
    pub label:String,
    #[serde(default)]
    pub pid:u16,
    #[serde(rename="issuerSubjectKeyID")]
    pub issuer_subject_key_id:String,
    #[serde(rename="isPAA")]
    pub is_paa:bool,
    pub crl_signer_certificate:String,
    #[serde(rename="dataURL")]
    pub data_url:String,
    #[serde(default)]
    pub data_file_size:String,
    #[serde(default)]
    pub data_digest:String,
    #[serde(default)]
    pub data_digest_type:u32,
    pub revocation_type:u32,
    pub schema_version:u32,
    #[serde(default)]
    pub crl_signer_delegator:String,
}
fn skid(s:&str)->Option<KeyId>{
    let bytes=s.as_bytes();
    if bytes.len()!=40&&bytes.len()!=59{return None;}
    let mut key=[0;20];
    for (i,k) in key.iter_mut().enumerate(){
        let j=if bytes.len()==59{i*3}else{i*2};
        if bytes.len()==59&&i!=19&&bytes[j+2]!=b':'{return None;}
        let nibble=|b:u8|match b{b'0'..=b'9'=>Some(b-b'0'),b'A'..=b'F'=>Some(b-b'A'+10),_=>None};
        *k=nibble(bytes[j])?*16+nibble(bytes[j+1])?;
    }
    Some(key)
}
/// Bounded CRL schema, including the optional exact delegator certificate. For multiple partitions, require unique
/// labels and URLs. The CRL verifier must then validate every signed IDP
/// URI and scan every partition; no selecting a convenient subset.
pub(crate) const MAX_DIRECT_POINTS:usize=3;
pub(crate) fn revocation_points(json:&[u8],issuer:&KeyId,vid:Option<u16>,pid:Option<u16>,is_paa:bool)
    ->Result<Vec<RevocationPoint>,Error>{
    if json.is_empty()||json.len()>65536{return Err(ErrorCode::InvalidData.into());}
    let response:PointResponse=serde_json::from_slice(json).map_err(|_|ErrorCode::InvalidData)?;
    let points=response.issuer_points.points;
    if points.is_empty()||points.len()>MAX_DIRECT_POINTS{return Err(ErrorCode::InvalidData.into());}
    for (i,p) in points.iter().enumerate(){
        // All records must describe the same issuer, vendor and product.
        // Matter schema 0: a signed CRL has its own integrity protection.
        let size_absent=p.data_file_size.is_empty()||p.data_file_size=="0";
        if skid(&p.issuer_subject_key_id).as_ref()!=Some(issuer)||p.vid==0||vid.is_some_and(|expected|p.vid!=expected)||p.pid!=pid.unwrap_or(0)||
            (is_paa&&pid.is_some())||p.vid!=points[0].vid||
            p.is_paa!=is_paa||p.revocation_type!=1||p.schema_version!=0||
            (!p.crl_signer_delegator.is_empty()&&(p.crl_signer_delegator.len()>1600||
                !p.crl_signer_delegator.starts_with("-----BEGIN CERTIFICATE-----")||
                !p.crl_signer_delegator.trim_end().ends_with("-----END CERTIFICATE-----")))||
            p.label.is_empty()||p.label.len()>64||p.label.chars().any(char::is_control)||
            points[..i].iter().any(|other|other.label==p.label||other.data_url==p.data_url)||
            p.crl_signer_certificate.is_empty()||p.crl_signer_certificate.len()>1600||
            !p.data_url.starts_with("https://")||p.data_url.len()>256||!size_absent||
            !p.data_digest.is_empty()||p.data_digest_type!=0{
            return Err(ErrorCode::InvalidData.into());
        }
    }
    Ok(points)
}

#[cfg(test)]
mod tests{
    use super::*;
    #[test]
    fn only_a_single_approved_root_is_returned(){
        let pem="-----BEGIN CERTIFICATE-----\nSYNTHETIC\n-----END CERTIFICATE-----";
        let good=serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":true,"pemCert":pem}]}});
        assert_eq!(approved_root_pem(good.to_string().as_bytes()).unwrap(),pem);
        for bad in [
            serde_json::json!({"approvedCertificates":{"certs":[]}}),
            serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":false,"pemCert":pem}]}}),
            serde_json::json!({"approvedCertificates":{"certs":[{"isRoot":true,"pemCert":pem},{"isRoot":true,"pemCert":pem}]}}),
            serde_json::json!({"proposedCertificates":{"certs":[{"isRoot":true,"pemCert":pem}]}}),
        ]{assert!(approved_root_pem(bad.to_string().as_bytes()).is_err());}
    }
    #[test]
    fn direct_revocation_policy_refuses_ambiguous_or_missing_coverage(){
        let id=[0xAB;20];
        let point=serde_json::json!({"vid":123,"pid":0,"label":"a","issuerSubjectKeyID":"AB".repeat(20),
            "isPAA":false,"crlSignerCertificate":"synthetic","dataURL":"https://example.test/a.crl",
            "dataFileSize":"0","dataDigest":"","dataDigestType":0,
            "revocationType":1,"schemaVersion":0,"crlSignerDelegator":""});
        let make=|points:Vec<serde_json::Value>|serde_json::json!({
            "pkiRevocationDistributionPointsByIssuerSubjectKeyID":{"points":points}});
        assert!(revocation_points(make(vec![point.clone()]).to_string().as_bytes(),&id,Some(123),None,false).is_ok());
        let mut other=point.clone();other["label"]="b".into();other["dataURL"]="https://example.test/b.crl".into();
        assert_eq!(revocation_points(make(vec![point.clone(),other.clone()]).to_string().as_bytes(),&id,Some(123),None,false).unwrap().len(),2);
        other["label"]="a".into();
        assert!(revocation_points(make(vec![point.clone(),other]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        let mut same_url=point.clone();same_url["label"]="b".into();
        assert!(revocation_points(make(vec![point.clone(),same_url]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        assert!(revocation_points(make(vec![point.clone(),point.clone()]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        assert!(revocation_points(make(vec![]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        assert!(revocation_points(make(vec![point.clone()]).to_string().as_bytes(),&[0;20],Some(123),None,false).is_err());
        let mut product=point.clone();product["pid"]=456.into();
        assert!(revocation_points(make(vec![product.clone()]).to_string().as_bytes(),&id,Some(123),Some(456),false).is_ok());
        assert!(revocation_points(make(vec![product.clone()]).to_string().as_bytes(),&id,Some(123),Some(457),false).is_err());
        assert!(revocation_points(make(vec![product]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        let mut root=point.clone();root["isPAA"]=true.into();root["vid"]=321.into();
        assert!(revocation_points(make(vec![root.clone()]).to_string().as_bytes(),&id,None,None,true).is_ok());
        assert!(revocation_points(make(vec![root]).to_string().as_bytes(),&id,Some(123),None,true).is_err());
        let mut delegated=point.clone();delegated["crlSignerDelegator"]="unknown".into();
        assert!(revocation_points(make(vec![delegated]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        let mut future=point.clone();future["schemaVersion"]=1.into();
        assert!(revocation_points(make(vec![future]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
        let mut wrong=point.clone();wrong["dataFileSize"]="100".into();
        assert!(revocation_points(make(vec![wrong]).to_string().as_bytes(),&id,Some(123),None,false).is_err());
    }
}
