//! One-hop delegated CRL signing certificates. Reuse the pinned Matter
//! X509Cert parser for v3/subject/validity/P-256 constraints and its crypto
//! backend for signature verification. The extension profile differs from
//! DAC certificates: CRLSign is required, certSign is forbidden.
use der::{Decode,DecodeValue,EncodeValue,FixedTag,Header,Reader,Tag,TagNumber,Tagged,
    asn1::{AnyRef,BitStringRef,ObjectIdentifier,OctetStringRef}};
use rs_matter::{cert::x509::cert::{CertType,MatterDnAttrs,X509Cert},
    crypto::Crypto,error::{Error,ErrorCode}};
use crate::attestation::{signed_cert,verify_cert_signature};

const BC:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.19");
const KU:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.15");
const SKID:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.14");
const AKID:ObjectIdentifier=ObjectIdentifier::new_unwrap("2.5.29.35");
fn bad()->der::Error{der::ErrorKind::Failed.into()}
fn invalid()->Error{ErrorCode::InvalidData.into()}

pub(crate) struct Extensions<'a>{skid:&'a [u8],akid:Option<&'a [u8]>}
impl FixedTag for Extensions<'_>{const TAG:Tag=Tag::Sequence;}
impl EncodeValue for Extensions<'_>{
    // Read-only certificate parser; encoding not supported.
    fn value_len(&self)->der::Result<der::Length>{Err(bad())}
    fn encode_value(&self,_:&mut impl der::Writer)->der::Result<()>{Err(bad())}
}
impl<'a> DecodeValue<'a> for Extensions<'a>{
    type Error=der::Error;
    fn decode_value<R:Reader<'a>>(reader:&mut R,header:Header)->der::Result<Self>{
        reader.read_nested(header.length(),|r|{
            let mut bc=false;let mut ku=false;let mut skid=None;let mut akid=None;
            while !r.is_finished(){
                let (oid,critical,value)=AnyRef::decode(r)?.sequence(|r|{
                    let oid=ObjectIdentifier::decode(r)?;
                    let critical=if !r.is_finished()&&Tag::peek(r)?==Tag::Boolean{bool::decode(r)?}else{false};
                    Ok::<_,der::Error>((oid,critical,<&OctetStringRef>::decode(r)?.as_bytes()))
                })?;
                match oid{
                    // DER encodes the default CA=false as an empty sequence.
                    BC if critical&&!bc=>{
                        let basic=AnyRef::from_der(value)?;
                        if basic.tag()!=Tag::Sequence||!basic.value().is_empty(){return Err(bad());}
                        bc=true;
                    }
                    KU if critical&&!ku=>{
                        let bits=BitStringRef::from_der(value)?;
                        if bits.unused_bits()!=1||!matches!(bits.raw_bytes(),[0x02]|[0x82]){return Err(bad());}
                        ku=true;
                    }
                    SKID if !critical&&skid.is_none()=>{
                        let key=<&OctetStringRef>::from_der(value)?.as_bytes();
                        if key.len()!=20{return Err(bad());}skid=Some(key);
                    }
                    AKID if !critical&&akid.is_none()=>{
                        akid=Some(AnyRef::from_der(value)?.sequence(|r|{
                            let key=AnyRef::decode(r)?;
                            if key.tag()!=(Tag::ContextSpecific{constructed:false,number:TagNumber(0)})||key.value().len()!=20{
                                return Err(bad());
                            } Ok::<_,der::Error>(key.value())
                        })?);
                    }
                    BC|KU|SKID|AKID=>return Err(bad()),
                    _ if critical=>return Err(bad()),
                    _=>(), // same noncritical-extension policy as pinned X509 parser
                }
            }
            if !bc||!ku{return Err(bad());}
            Ok(Self{skid:skid.ok_or_else(bad)?,akid})
        })
    }
}
impl<'a> CertType<'a> for Extensions<'a>{
    fn subject_key_id(&self)->Option<&'a [u8]>{Some(self.skid)}
    fn authority_key_id(&self)->Option<&'a [u8]>{self.akid}
    fn validate_issuer_subject(_: &MatterDnAttrs,_:&MatterDnAttrs,issuer:&[u8],subject:&[u8])->der::Result<()>{
        // A distinct signer identity is required by this restricted profile;
        // the exact CA name and public key are checked below.
        if issuer==subject||subject.is_empty(){Err(bad())}else{Ok(())}
    }
}
pub(crate) struct AuthorizedSigner<'a>{pub key:&'a [u8],pub skid:&'a [u8],pub subject:&'a [u8]}
pub(crate) fn authorize<'a,C:Crypto>(crypto:&C,delegate_der:&'a [u8],parent_der:&[u8],
    parent_key:&[u8],parent_skid:&[u8],is_paa:bool,point_vid:u16,now:u64)->Result<AuthorizedSigner<'a>,Error>{
    // Cert parser validates format; signed_cert checks duplicate extensions
    // and both signature OIDs, and exposes the original signed DER bytes.
    let cert=X509Cert::<Extensions>::new(delegate_der)?;
    let signed=signed_cert(delegate_der)?;
    let parent=signed_cert(parent_der)?;
    let key=cert.public_key()?;let skid=cert.subject_key_id()?;
    if signed.issuer!=parent.subject||signed.subject==parent.subject||
        !cert.is_valid_at(now)?||skid==parent_skid||key==parent_key||skid.len()!=20||point_vid==0{
        return Err(invalid());
    }
    // A PAA delegate may omit AKID; never omit cryptographic parent binding.
    match cert.authority_key_id(){
        Ok(id) if id==parent_skid=>(),
        Err(e) if is_paa&&e.code()==ErrorCode::NotFound=>(),
        _=>return Err(invalid()),
    }
    if is_paa{
        match cert.vendor_id(){
            Ok(vid) if vid==point_vid=>(),
            Err(e) if e.code()==ErrorCode::NotFound=>(),
            _=>return Err(invalid()),
        }
        if !matches!(cert.product_id(),Err(e) if e.code()==ErrorCode::NotFound){return Err(invalid());}
    }
    verify_cert_signature(crypto,&signed,parent_key)?;
    Ok(AuthorizedSigner{key,skid,subject:signed.subject})
}
