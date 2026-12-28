//! Run rs-matter's operational mDNS resolver without advertising a nonexistent
//! inbound Matter server. DNS results are only candidates; CASE authenticates
//! the expected fabric and node before any application command is possible.
use super::*;
use rs_matter::{
    fabric::Fabrics, icd::IcdAdvertisement,
    transport::{Transport,TransportHost,session::Sessions,network::{
        MatterLocalService,MatterRemoteService,mdns::builtin::{BuiltinMdns,Host},
    }},
};
use core::net::Ipv4Addr;

unsafe extern "C" {
    fn lh_mdns_open(scope:u32)->i32;
    fn lh_mdns_close(fd:i32);
    fn lh_wifi_scope()->u32;
    fn lh_wifi_ready()->bool;
}
struct Socket(i32);
impl Drop for Socket {fn drop(&mut self){unsafe{lh_mdns_close(self.0)}}}
// Only a querier: do not advertise the ephemeral controller UDP socket as an
// operational device, open a commissioning window or override attestation.
struct QueryHost<'a,'b>(&'a Matter<'b>);
impl TransportHost for QueryHost<'_,'_> {
    fn transport(&self)->&Transport{self.0.transport()}
    fn with_fabrics(&self,f:&mut dyn FnMut(&mut Sessions,&Fabrics)){TransportHost::with_fabrics(self.0,f)}
    fn mdns_services(&self,_:&mut dyn FnMut(MatterLocalService)->Result<(),Error>)->Result<(),Error>{Ok(())}
    fn dev_det(&self)->&BasicInfoConfig<'_>{TransportHost::dev_det(self.0)}
    fn port(&self)->u16{0}
    fn icd_advertisement(&self)->Option<IcdAdvertisement>{None}
}
pub(super) async fn run<C:Crypto>(matter:&Matter<'_>,crypto:&C) {
    let host=QueryHost(matter);
    loop {
        if !unsafe{lh_wifi_ready()}{Timer::after_secs(1).await;continue;}
        let scope=unsafe{lh_wifi_scope()};
        let fd=unsafe{lh_mdns_open(scope)};
        if fd<0{Timer::after_secs(5).await;continue;}
        let socket=Socket(fd);
        let mut resolver=Box::new(BuiltinMdns::new());
        let details=Host{hostname:"lighthome-controller",ip:Ipv4Addr::UNSPECIFIED,ipv6:&[]};
        let disconnected=async{while unsafe{lh_wifi_ready()}&&unsafe{lh_wifi_scope()}==scope {Timer::after_millis(250).await;}};
        let _=select(resolver.run(Udp(socket.0),Udp(socket.0),&details,None,Some(scope),&host,crypto),disconnected).await;
        drop(socket);
        Timer::after_secs(1).await;
    }
}
pub(super) async fn resolve(matter:&Matter<'_>,index:NonZeroU8,node:u64)->alloc::vec::Vec<SocketAddr>{
    let Ok(fabric)=matter.with_state(|s|s.fabrics.fabric(index).map(|f|f.compressed_fabric_id()))else{return alloc::vec::Vec::new();};
    match select(matter.transport().resolve(MatterRemoteService::Operational{compressed_fabric_id:fabric,node_id:node},2500),
        Timer::after_secs(6)).await {
        Either::First(Ok(result))=>result.addrs.iter().copied().collect(),
        _=>alloc::vec::Vec::new(),
    }
}
