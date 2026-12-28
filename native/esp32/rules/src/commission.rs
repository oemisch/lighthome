//! Secure commissioner transactions using public rs-matter APIs.
//! Experimental exclusive-console transactions with independent production
//! trust lookup. Never calls the test-attestation helper.
#![allow(dead_code)]
use core::num::NonZeroU8;
use rs_matter::{
    Matter,
    crypto::{CanonPkcSecretKeyRef,Crypto,CryptoSensitive,Rng},
    cert::{MAX_CERT_TLV_LEN,MAX_CERT_TLV_AND_ASN1_LEN,r#gen::VALID_FOREVER},
    dm::{ROOT_ENDPOINT_ID,clusters::decl::{
        basic_information::BasicInformationClient,
        general_commissioning::{GeneralCommissioningClient,CommissioningErrorEnum},
        operational_credentials::{OperationalCredentialsClient,CertificateChainTypeEnum,
            NodeOperationalCertStatusEnum},
    }},
    error::{Error,ErrorCode},
    onboard::noc::NocGenerator,
    sc::ExchangeInitiator,
    tlv::OctetStr,
    transport::{TransportPreference,exchange::Exchange,network::Address,session::SessionMode},
};
use crate::attestation::{VerifiedDevice,verify_device};
use crate::dcl_trust::{Lookup,prepare};
use crate::peer_journal::{Entry,COMPLETION_PENDING};
use crate::fresh_network::{FreshNetwork, provision_attested_network};
use crate::onboarding::{Onboarding, SetupTransport};

/// Implementations must atomically persist transitions before returning.
/// Reserved IDs may never be reused, even after an interrupted transaction.
/// An uncertain completion is reconciled via authenticated CASE, not a new
/// pairing/fabric creation. No secret (especially no setup code) in journal.
pub(crate) trait PeerJournal {
    fn reserve(&mut self, local_node:u64, root:&[u8], vid:u16, pid:u16) -> Result<u64,Error>;
    fn lookup(&self,local_node:u64,root:&[u8],node:u64) -> Result<Entry,Error>;
    fn completion_pending(&mut self,node:u64) -> Result<(),Error>;
    fn confirmed(&mut self,node:u64) -> Result<(),Error>;
}

unsafe extern "C" {
    fn lh_matter_pair_stage(stage:u8);
    fn lh_vault_peer_reserve(local:u64,root:*const u8,len:usize,vid:u16,pid:u16)->u64;
    fn lh_vault_peer_lookup(local:u64,root:*const u8,len:usize,node:u64,out:*mut Entry)->bool;
    fn lh_vault_peer_transition(local:u64,root:*const u8,len:usize,node:u64,next:u8)->bool;
}
/// Numeric-only diagnostic; no setup material, certificate bytes, URLs or
/// protocol errors (which may contain payloads) are written to the console.
pub(crate) fn stage(value:u8){unsafe{lh_matter_pair_stage(value)}}
/// The exact active root and local node are re-checked by C against the
/// encrypted owned record on every mutation. No imported-fabric issuance.
pub(crate) struct VaultJournal<'a>{pub root:&'a [u8],pub local:u64}
impl PeerJournal for VaultJournal<'_>{
    fn reserve(&mut self,local_node:u64,root:&[u8],vid:u16,pid:u16)->Result<u64,Error>{
        if local_node!=self.local||root!=self.root{return Err(ErrorCode::InvalidData.into());}
        let node=unsafe{lh_vault_peer_reserve(self.local,self.root.as_ptr(),self.root.len(),vid,pid)};
        if node==0{Err(ErrorCode::Failure.into())}else{Ok(node)}
    }
    fn lookup(&self,local_node:u64,root:&[u8],node:u64)->Result<Entry,Error>{
        if local_node!=self.local||root!=self.root{return Err(ErrorCode::InvalidData.into());}
        let mut entry=Entry::default();
        if unsafe{lh_vault_peer_lookup(self.local,self.root.as_ptr(),self.root.len(),node,&mut entry)}{Ok(entry)}
        else{Err(ErrorCode::NotFound.into())}
    }
    fn completion_pending(&mut self,node:u64)->Result<(),Error>{
        if unsafe{lh_vault_peer_transition(self.local,self.root.as_ptr(),self.root.len(),node,crate::peer_journal::COMPLETION_PENDING)}{Ok(())}
        else{Err(ErrorCode::Failure.into())}
    }
    fn confirmed(&mut self,node:u64)->Result<(),Error>{
        if unsafe{lh_vault_peer_transition(self.local,self.root.as_ptr(),self.root.len(),node,crate::peer_journal::CONFIRMED)}{Ok(())}
        else{Err(ErrorCode::Failure.into())}
    }
}

const FAILSAFE_SECONDS:u16=180;
const MAX_DER:usize=600;
type CertBuf=([u8;MAX_DER],usize);

fn challenge(matter:&Matter<'_>,session:u32)->Result<CryptoSensitive<16>,Error>{
    matter.transport().with_sessions(|sessions|{
        let sess=sessions.iter().find(|s|s.id()==session && !s.is_expired() &&
            matches!(s.get_session_mode(),SessionMode::Pase{..})).ok_or(ErrorCode::NoSession)?;
        let mut value=CryptoSensitive::<16>::new();
        value.access_mut().copy_from_slice(sess.get_att_challenge().ok_or(ErrorCode::InvalidState)?.access());
        Ok(value)
    })
}
async fn arm<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,seconds:u16)->Result<(),Error>{
    let ex=Exchange::initiate_for_session(matter.transport(),crypto,session)?;
    let handle=ex.general_commissioning().arm_fail_safe(ROOT_ENDPOINT_ID,|req|
        req.expiry_length_seconds(seconds)?.breadcrumb(0)?.end()).await?;
    let status=handle.response()?.error_code()?;
    handle.complete().await?;
    if status==CommissioningErrorEnum::OK{Ok(())}else{Err(ErrorCode::Failure.into())}
}
async fn certificate<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,kind:CertificateChainTypeEnum)->Result<CertBuf,Error>{
    let ex=Exchange::initiate_for_session(matter.transport(),crypto,session)?;
    let handle=ex.operational_credentials().certificate_chain_request(ROOT_ENDPOINT_ID,|req|
        req.certificate_type(kind)?.end()).await?;
    let mut result=([0;MAX_DER],0);
    {
        let response=handle.response()?;
        let der=response.certificate()?.0;
        result.0.get_mut(..der.len()).ok_or(ErrorCode::BufferTooSmall)?.copy_from_slice(der);
        result.1=der.len();
    }
    handle.complete().await?;
    Ok(result)
}
async fn attest<C:Crypto,T:Lookup>(matter:&Matter<'_>,crypto:&C,trust:&T,session:u32)
    ->Result<(VerifiedDevice,u16,u16),Error>{
    stage(6);
    let vid=Exchange::initiate_for_session(matter.transport(),crypto,session)?
        .basic_information().vendor_id_read(ROOT_ENDPOINT_ID).await?;
    let pid=Exchange::initiate_for_session(matter.transport(),crypto,session)?
        .basic_information().product_id_read(ROOT_ENDPOINT_ID).await?;
    let (dac,dac_len)=certificate(matter,crypto,session,CertificateChainTypeEnum::DACCertificate).await?;
    let (pai,pai_len)=certificate(matter,crypto,session,CertificateChainTypeEnum::PAICertificate).await?;
    stage(7);
    let evidence=prepare(trust,&dac[..dac_len],&pai[..pai_len]).await?;
    let mut nonce=[0;32];crypto.rand()?.fill_bytes(&mut nonce);
    let bind=challenge(matter,session)?;
    let ex=Exchange::initiate_for_session(matter.transport(),crypto,session)?;
    stage(8);
    let handle=ex.operational_credentials().attestation_request(ROOT_ENDPOINT_ID,|req|
        req.attestation_nonce(OctetStr::new(&nonce))?.end()).await?;
    let result={
        let response=handle.response()?;
        verify_device(crypto,&evidence,&dac[..dac_len],&pai[..pai_len],vid,pid,
            response.attestation_elements()?.0,response.attestation_signature()?.0,&nonce,bind.access())
    };
    handle.complete().await?;
    Ok((result?,vid,pid))
}
async fn issue_noc<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,verified:&VerifiedDevice,
    node:u64,generator:&mut NocGenerator<'_>)->Result<([u8;MAX_CERT_TLV_LEN],usize),Error>{
    let mut nonce=[0;32];crypto.rand()?.fill_bytes(&mut nonce);
    let bind=challenge(matter,session)?;
    let ex=Exchange::initiate_for_session(matter.transport(),crypto,session)?;
    let handle=ex.operational_credentials().csr_request(ROOT_ENDPOINT_ID,|req|
        req.csr_nonce(OctetStr::new(&nonce))?.is_for_update_noc(None)?.end()).await?;
    let result={
        let response=handle.response()?;
        let csr=verified.verify_csr(crypto,response.nocsr_elements()?.0,response.attestation_signature()?.0,
            &nonce,bind.access())?;
        let noc=generator.generate(crypto,csr,node,&[],VALID_FOREVER)?;
        let mut result=([0;MAX_CERT_TLV_LEN],noc.len());
        result.0.get_mut(..noc.len()).ok_or(ErrorCode::BufferTooSmall)?.copy_from_slice(noc);
        result
    };
    handle.complete().await?;
    Ok(result)
}
async fn send_noc<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,noc:&[u8],
    root:&[u8],icac:&[u8],ipk:&[u8;16],local_node:u64,vendor:u16)->Result<(),Error>{
    Exchange::initiate_for_session(matter.transport(),crypto,session)?
        .operational_credentials().add_trusted_root_certificate(ROOT_ENDPOINT_ID,|req|
            req.root_ca_certificate(OctetStr::new(root))?.end()).await?;
    let handle=Exchange::initiate_for_session(matter.transport(),crypto,session)?
        .operational_credentials().add_noc(ROOT_ENDPOINT_ID,|req|
            req.noc_value(OctetStr::new(noc))?.icac_value(Some(OctetStr::new(icac)))?
                .ipk_value(OctetStr::new(ipk))?.case_admin_subject(local_node)?
                .admin_vendor_id(vendor)?.end()).await?;
    let (status,index)={
        let response=handle.response()?;
        (response.status_code()?,response.fabric_index()?)
    };
    handle.complete().await?;
    if status==NodeOperationalCertStatusEnum::OK && index.and_then(NonZeroU8::new).is_some(){
        Ok(())
    }else{Err(ErrorCode::Failure.into())}
}

/// Pair an already IP-reachable Matter device in an explicitly opened
/// commissioning window. Caller owns the only controller runtime and must
/// bound the operation (remote fail-safe expires independently on timeout).
pub(crate) async fn on_network<C:Crypto,T:Lookup,J:PeerJournal>(
    matter:&Matter<'_>,crypto:&C,trust:&T,journal:&mut J,index:NonZeroU8,
    issuer:CanonPkcSecretKeyRef<'_>,address:Address,code:&Onboarding)->Result<u64,Error>{
    commission(matter, crypto, trust, journal, index, issuer, address, code, None, || {}).await
}

/// The same fail-safe, authentication and journal path serves both bearers.
/// For BLE, there is exactly one explicitly selected network to provision.
async fn commission<C: Crypto, T: Lookup, J: PeerJournal>(
    matter: &Matter<'_>, crypto: &C, trust: &T, journal: &mut J, index: NonZeroU8,
    issuer: CanonPkcSecretKeyRef<'_>, address: Address, code: &Onboarding,
    network: Option<&FreshNetwork<'_>>, network_ready: impl FnOnce(),
) -> Result<u64, Error> {
    match (code.transport(), address, network) {
        (SetupTransport::OnNetwork, Address::Udp(_), None) |
        (SetupTransport::Bluetooth, Address::Btp(_), Some(_)) => (),
        _ => return Err(ErrorCode::InvalidData.into()),
    }
    // Read issuer material from the actual active fabric, not a caller's
    // unrelated root/IPK. Private signing key must match that intermediate.
    let mut root=[0;MAX_CERT_TLV_LEN];let mut icac=[0;MAX_CERT_TLV_LEN];
    let mut ipk=CryptoSensitive::<16>::new();
    let (root_len,icac_len,local_node,vendor)=matter.with_state(|state|{
        let fabric=state.fabrics.fabric(index)?;
        let r=fabric.root_ca();let i=fabric.icac();
        if i.is_empty(){return Err(ErrorCode::InvalidData.into());}
        root.get_mut(..r.len()).ok_or(ErrorCode::BufferTooSmall)?.copy_from_slice(r);
        icac.get_mut(..i.len()).ok_or(ErrorCode::BufferTooSmall)?.copy_from_slice(i);
        ipk.access_mut().copy_from_slice(fabric.ipk().epoch_key().access());
        Ok::<_,Error>((r.len(),i.len(),fabric.node_id(),fabric.vendor_id()))
    })?;
    crate::fabric::verify_issuer(crypto,issuer,&icac[..icac_len])?;
    stage(5);
    let session=Exchange::establish_pase(matter,crypto,address,code.passcode()).await?;
    let mut completion_may_have_run=false;
    let result=async{
        arm(matter,crypto,session,FAILSAFE_SECONDS).await?;
        let (verified,vid,pid)=attest(matter,crypto,trust,session).await?;
        if !code.matches_device(vid,pid){return Err(ErrorCode::InvalidData.into());}
        // Never issue a NOC for an ID that isn't durably reserved first.
        stage(9);
        let node=journal.reserve(local_node,&root[..root_len],vid,pid)?;
        if node==0||node>0xffffffefffffffff||node==local_node{return Err(ErrorCode::InvalidData.into());}
        let mut scratch=[0;MAX_CERT_TLV_AND_ASN1_LEN];
        let mut generator=NocGenerator::create(issuer,&root[..root_len],&icac[..icac_len],&mut scratch)?;
        stage(10);
        let (noc,len)=issue_noc(matter,crypto,session,&verified,node,&mut generator).await?;
        stage(11);
        send_noc(matter,crypto,session,&noc[..len],&root[..root_len],&icac[..icac_len],ipk.access(),local_node,vendor).await?;
        if let Some(network) = network {
            stage(12);
            provision_attested_network(matter, crypto, session, &verified, network).await?;
            network_ready();
        }
        // Operational discovery and CASE validate the peer fabric/node ID.
        stage(13);
        let ex=Exchange::initiate_with_transport(matter,crypto,index,node,TransportPreference::Mrp).await?;
        // Persist before the request can reach the device. Lost reply or
        // power loss must never cause us to assume a rollback or reuse ID.
        stage(14);
        journal.completion_pending(node)?;
        completion_may_have_run=true;
        let handle=ex.general_commissioning().commissioning_complete(ROOT_ENDPOINT_ID).await?;
        let code=handle.response()?.error_code()?;
        handle.complete().await?;
        if code!=CommissioningErrorEnum::OK{return Err(ErrorCode::Failure.into());}
        journal.confirmed(node)?;
        stage(15);
        Ok(node)
    }.await;
    if result.is_err()&&!completion_may_have_run{
        let _=arm(matter,crypto,session,0).await;
    }
    matter.with_state(|state|state.sessions.expire_where(|s|s.id()==session&&
        matches!(s.get_session_mode(),SessionMode::Pase{..})&&!s.is_expired()));
    result
}

#[cfg(feature = "matter-ble")]
struct BlePaseCleanup<'m, 'a> {
    matter: &'m Matter<'a>,
    address: Address,
}

#[cfg(feature = "matter-ble")]
impl Drop for BlePaseCleanup<'_, '_> {
    fn drop(&mut self) {
        self.matter.with_state(|state| state.sessions.expire_where(|session| {
            session.get_peer_addr() == self.address &&
                matches!(session.get_session_mode(), SessionMode::Pase { .. }) &&
                !session.is_expired()
        }));
    }
}

/// Start a fresh accessory over GATT/BTP, then switch to operational IP.
/// The caller supplies the only Matter runtime, a production trust provider
/// and an owned fabric with a durable journal. No Bluetooth command is exposed
/// until the board has that production trust provider and recovery wiring.
#[cfg(feature = "matter-ble")]
pub(crate) async fn fresh_over_ble<C, T, J, S, R, M>(
    matter: &Matter<'_>, crypto: &C, trust: &T, journal: &mut J, index: NonZeroU8,
    issuer: CanonPkcSecretKeyRef<'_>, code: &Onboarding, network: &FreshNetwork<'_>,
    ip_send: S, ip_receive: R, ip_multicast: M,
) -> Result<u64, Error>
where
    C: Crypto,
    T: Lookup,
    J: PeerJournal,
    S: rs_matter::transport::network::NetworkSend,
    R: rs_matter::transport::network::NetworkReceive,
    M: rs_matter::transport::network::NetworkMulticast,
{
    use embassy_time::{Duration, with_timeout};
    use rs_matter::{
        transport::network::ChainedNetwork,
        utils::futures::{Either, select},
    };

    stage(4);
    let link = crate::ble_commissioning::BleCommissioningLink::connect(code).await?;
    let _cleanup = BlePaseCleanup { matter, address: link.address() };
    let send = ChainedNetwork::new(|address: &Address| address.is_btp(), link.network(), ip_send);
    let receive = ChainedNetwork::new(|address: &Address| address.is_btp(), link.network(), ip_receive);
    let runtime = matter.run(crypto, send, receive, ip_multicast);
    let transaction = commission(
        matter, crypto, trust, journal, index, issuer, link.address(), code, Some(network),
        || link.mark_network_joined(),
    );
    // Timeout cancellation is also covered by the accessory's independent
    // fail-safe and the journal's durable completion-pending transition.
    let pairing = with_timeout(Duration::from_secs(150), transaction);
    match select(runtime, select(link.pump(), pairing)).await {
        Either::First(result) | Either::Second(Either::First(result)) => {
            result?;
            Err(ErrorCode::Failure.into())
        }
        Either::Second(Either::Second(result)) => result.map_err(|_| ErrorCode::RxTimeout)?,
    }
}

/// Recover a single uncertain completion using the original owned fabric.
/// The caller must exclusively own the controller and bound this operation.
/// No PASE, new ID, commissioning window, or NOC issuance is involved.
/// A reserved-but-not-pending peer is never activated: no completion request
/// could have been sent for it. Any ambiguous error leaves the entry pending.
pub(crate) async fn reconcile_pending<C:Crypto,J:PeerJournal>(
    matter:&Matter<'_>,crypto:&C,journal:&mut J,index:NonZeroU8,node:u64)->Result<(),Error>{
    stage(16);
    let mut root=[0;MAX_CERT_TLV_LEN];
    let (len,local)=matter.with_state(|state|{
        let fabric=state.fabrics.fabric(index)?;
        let cert=fabric.root_ca();
        root.get_mut(..cert.len()).ok_or(ErrorCode::BufferTooSmall)?.copy_from_slice(cert);
        Ok::<_,Error>((cert.len(),fabric.node_id()))
    })?;
    let entry=journal.lookup(local,&root[..len],node)?;
    if entry.node!=node||entry.state!=COMPLETION_PENDING{return Err(ErrorCode::InvalidState.into());}
    // Never trust a cached CASE session from before a remote fail-safe rollback.
    matter.with_state(|state|state.sessions.remove_case_for_peer(index,node));
    let ex=Exchange::initiate_with_transport(matter,crypto,index,node,TransportPreference::Mrp).await?;
    let response=ex.general_commissioning().commissioning_complete(ROOT_ENDPOINT_ID).await?;
    let code=response.response()?.error_code()?;
    response.complete().await?;
    // A previous successful completion can have lost its response. NoFailSafe
    // is not sufficient on its own: a second fresh CASE must still establish
    // the same operational identity. Other statuses remain unresolved.
    if !matches!(code,CommissioningErrorEnum::OK|CommissioningErrorEnum::NoFailSafe){
        return Err(ErrorCode::Failure.into());
    }
    matter.with_state(|state|state.sessions.remove_case_for_peer(index,node));
    let vid=Exchange::initiate_with_transport(matter,crypto,index,node,TransportPreference::Mrp).await?
        .basic_information().vendor_id_read(ROOT_ENDPOINT_ID).await?;
    let pid=Exchange::initiate_with_transport(matter,crypto,index,node,TransportPreference::Mrp).await?
        .basic_information().product_id_read(ROOT_ENDPOINT_ID).await?;
    if vid!=entry.vid||pid!=entry.pid{return Err(ErrorCode::InvalidData.into());}
    journal.confirmed(node)
}
