//! Treat DNS-SD output as hints; the CASE peer node/fabric check is authoritative.
use alloc::vec::Vec;
use core::net::{SocketAddr,SocketAddrV6};

pub fn candidates(resolved:impl IntoIterator<Item=SocketAddr>,fallback:Option<SocketAddr>,scope:u32)->Vec<SocketAddr>{
    let mut result=Vec::new();
    for candidate in resolved.into_iter().chain(fallback){
        let SocketAddr::V6(v6)=candidate else{continue;};
        let ip=v6.ip();
        if v6.port()==0||ip.is_unspecified()||ip.is_multicast()||ip.is_loopback()||ip.to_ipv4_mapped().is_some(){continue;}
        let zone=if ip.is_unicast_link_local(){if scope==0{continue;}scope}else{0};
        let candidate=SocketAddr::V6(SocketAddrV6::new(*ip,v6.port(),0,zone));
        if !result.contains(&candidate){result.push(candidate);}
        if result.len()==5{break;} // four library candidates + optional fallback
    }
    result
}
/// Promote one currently routed DNS-SD candidate. Preserve all fallback
/// addresses and their relative order. No hint can bypass CASE.
pub fn prefer_routed(peers:&mut [SocketAddr], mut routed:impl FnMut(&[u8;16])->bool) {
    if let Some(i)=peers.iter().position(|peer| match peer {
        SocketAddr::V6(v6)=>routed(&v6.ip().octets()),
        _=>false,
    }) { peers[..=i].rotate_right(1); }
}

/// Collect distinct matching commissionable instance IDs without trusting
/// DNS-SD as identity. Never automatically pick one of multiple devices.
#[derive(Default)]
pub(crate) struct UniqueCommissionable {
    first:Option<u64>,
    ambiguous:bool,
}
impl UniqueCommissionable {
    pub(crate) fn observe(&mut self,id:u64){
        match self.first {
            None=>self.first=Some(id),
            Some(first) if first!=id=>self.ambiguous=true,
            _=>{},
        }
    }
    // Never retry ambiguity as an empty result: one device could disappear
    // on a later pass, making a previously ambiguous match look unique.
    pub(crate) fn retry_empty(&self, completed:u8)->bool{
        completed==1 && self.first.is_none()
    }
    pub(crate) fn sole(&self)->Option<u64>{
        if self.ambiguous {None}else{self.first}
    }
}
#[cfg(test)]
mod tests{
    use super::*;
    #[test]fn commissionable_discovery_rejects_ambiguous_instances(){
        let mut found=UniqueCommissionable::default();
        assert_eq!(found.sole(),None);
        assert!(found.retry_empty(1));
        assert!(!found.retry_empty(2));
        found.observe(12);found.observe(12);
        assert!(!found.retry_empty(1));
        assert_eq!(found.sole(),Some(12));
        found.observe(13);found.observe(12);
        assert!(!found.retry_empty(1));
        assert_eq!(found.sole(),None);
    }
    #[test]fn prefer_current_route_without_losing_fallbacks(){
        let a="[fd00::10]:5540".parse().unwrap();
        let b="[fe80::a%3]:5540".parse().unwrap();
        let c="[fd01::b]:5540".parse().unwrap();
        let mut peers=[a,b,c];
        prefer_routed(&mut peers, |_|false);
        assert_eq!(peers,[a,b,c]);
        prefer_routed(&mut peers, |ip|ip[1]==1);
        assert_eq!(peers,[c,a,b]);
        prefer_routed(&mut peers, |_|true);
        assert_eq!(peers,[c,a,b]);
    }
    #[test]fn changed_addresses_and_scopes_are_ranked_before_fallback(){
        let old="[fd00::10]:5540".parse().unwrap();
        let new="[fd00::20]:5541".parse().unwrap();
        let local="[fe80::a]:5540".parse().unwrap();
        let invalid=["[::]:5540","[ff02::fb]:5353","[::1]:5540","192.0.2.1:5540","[::ffff:192.0.2.1]:5540"];
        let resolved=invalid.into_iter().map(|s|s.parse().unwrap()).chain([new,local,new]);
        let result=candidates(resolved,Some(old),3);
        assert_eq!(result,alloc::vec![new,"[fe80::a%3]:5540".parse().unwrap(),old]);
        assert_eq!(candidates([local],None,0).len(),0);
    }
}
#[cfg(all(test,feature="discovery-tests"))]
mod library_tests{
    use rs_matter::transport::network::{MatterRemoteService,mdns::builtin::parse_into_answer};
    use alloc::vec::Vec;
    use core::net::{IpAddr,Ipv6Addr};
    fn name(out:&mut Vec<u8>,n:&str){for label in n.split('.') {out.push(label.len() as u8);out.extend_from_slice(label.as_bytes());}out.push(0);}
    fn record(out:&mut Vec<u8>,owner:&str,typ:u16,data:&[u8]){
        name(out,owner);out.extend_from_slice(&typ.to_be_bytes());out.extend_from_slice(&1u16.to_be_bytes());
        out.extend_from_slice(&120u32.to_be_bytes());out.extend_from_slice(&(data.len() as u16).to_be_bytes());out.extend_from_slice(data);
    }
    fn packet(address:Ipv6Addr,port:u16)->Vec<u8>{
        let mut p=alloc::vec![0,0,0x84,0,0,0,0,1,0,0,0,2];
        let mut srv=alloc::vec![0,0,0,0];srv.extend_from_slice(&port.to_be_bytes());name(&mut srv,"test-node.local");
        record(&mut p,"00000000000000AB-0000000000000010._matter._tcp.local",33,&srv);
        record(&mut p,"unrelated.local",28,&"fd00::999".parse::<Ipv6Addr>().unwrap().octets());
        record(&mut p,"test-node.local",28,&address.octets());
        p
    }
    #[test]fn operational_packet_correlates_fabric_node_host_and_scope(){
        let intended=MatterRemoteService::Operational{compressed_fabric_id:0xab,node_id:0x10};
        let other=MatterRemoteService::Operational{compressed_fabric_id:0xac,node_id:0x10};
        let wrong_node=MatterRemoteService::Operational{compressed_fabric_id:0xab,node_id:0x11};
        for (ip,port) in [("fd00::10",5540),("fe80::20",5541)] {
            let ip:Ipv6Addr=ip.parse().unwrap();let packet=packet(ip,port);
            let answer=parse_into_answer(&packet,Some(3)).unwrap().unwrap();
            assert!(intended.matches_instance(&answer.instance_name));
            assert!(!other.matches_instance(&answer.instance_name));
            assert!(!wrong_node.matches_instance(&answer.instance_name));
            assert_eq!(answer.port,Some(port));assert_eq!(answer.scope_id,3);
            assert_eq!(answer.addrs.collect::<Vec<_>>(),alloc::vec![IpAddr::V6(ip)]);
        }
        assert!(parse_into_answer(&[0,0],Some(3)).is_err());
    }
}
