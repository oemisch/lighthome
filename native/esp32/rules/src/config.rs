//! Strict, credential-free topology. The flash format is the original JSON
//! plus a separate monotonically increasing revision in the NVS record.
use alloc::{string::{String, ToString}, vec::Vec};
use core::net::Ipv6Addr;
use serde::{Deserialize,Serialize};
use serde_json::{json, value::{RawValue, to_raw_value}};
use crate::{ColorCurve, Engine, LampConfig, Position, MAX_LAMPS, MAX_WHEELS};

pub mod bridge_projection;
mod zigbee_binding;

pub const MAX_CONFIG_BYTES: usize = 8192;
pub const MAX_MATTER_PEERS: usize = MAX_LAMPS + MAX_WHEELS; // 24 configured peers, 32 SDK sessions
#[cfg(feature="matter-firmware")]
const _:()=assert!(rs_matter::transport::session::MAX_SESSIONS>=MAX_MATTER_PEERS+4);
#[derive(Clone, Copy, Debug, PartialEq, Eq, Deserialize)]
#[serde(rename_all="lowercase")]
pub enum Profile { White, Level, Outlet, Rgb }
impl Profile { pub fn wire(self)->u8 { match self {Self::White=>1,Self::Level=>2,Self::Outlet=>3,Self::Rgb=>4} } }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MatterPeer { pub node:u64, pub ip:Ipv6Addr, pub port:u16 }
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Peer { Zigbee([u8;8]), Matter(MatterPeer), Tradfri(u32) }

#[derive(Clone, Debug)]
pub struct Lamp { pub motion:Option<crate::motion::Source>, pub id:String, pub peer:Peer, pub endpoint:u16, pub profile:Profile, pub enabled:bool, pub apple_home:bool, pub bridge_endpoint:Option<u16> }
#[derive(Clone)]
pub struct Wheel { pub id:String, pub peer:MatterPeer, pub positions:[Position;3] }
pub struct Config { pub lamps:Vec<Lamp>, pub wheels:Vec<Wheel>, pub curve:ColorCurve }

#[derive(Deserialize)]
#[serde(deny_unknown_fields,rename_all="camelCase")]
struct RawConfig { lamps:Vec<RawLamp>, wheels:Vec<RawWheel>, #[serde(default)] color_profile:RawCurve }
#[derive(Deserialize)]
#[serde(deny_unknown_fields,rename_all="camelCase")]
struct RawMotion { ieee:String, endpoint:u8, timeout_seconds:u16 }
#[derive(Deserialize)]
#[serde(deny_unknown_fields,rename_all="camelCase")]
struct RawLamp {
    #[serde(default)] motion_group_zero:Option<RawMotion>,
    id:String, peer:RawPeer, endpoint:u16, profile:Profile,
    #[serde(default="yes")] enabled:bool,
    #[serde(default)] apple_home:bool,
    #[serde(default)] bridge_endpoint:Option<u16>,
}
fn yes()->bool {true}
#[derive(Deserialize)]
#[serde(tag="type",rename_all="lowercase",deny_unknown_fields)]
enum RawPeer {
    Zigbee { ieee:String },
    Tradfri { id:u32 },
    Matter { node:String, #[serde(default)] address:Option<String>, #[serde(default="default_port")] port:u16 },
}
fn default_port()->u16 {5540}
#[derive(Deserialize)]
#[serde(deny_unknown_fields,rename_all="camelCase")]
struct RawWheel { id:String, node:String,#[serde(default)]address:Option<String>,#[serde(default="default_port")]port:u16,positions:[RawPosition;3] }
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RawPosition { #[serde(default)] dim:Vec<String>,#[serde(default)] power:Vec<String> }

// Keep existing JSON entries, groups, and color values verbatim when appending one lamp.
#[derive(Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
struct RegistrationTopology<'a> {
    #[serde(borrow)]
    lamps: Vec<&'a RawValue>,
    #[serde(borrow)]
    wheels: &'a RawValue,
    #[serde(borrow, skip_serializing_if = "Option::is_none")]
    color_profile: Option<&'a RawValue>,
}

fn append_matter_lamp(
    current: &[u8], node: u64, endpoint: u16, profile: u8, id: &str,
) -> Option<Vec<u8>> {
    let profile = match profile {
        1 => "white",
        2 => "level",
        3 => "outlet",
        4 => "rgb",
        _ => return None,
    };
    if !valid_id(id) || node == 0 || node > 0xffffffefffffffff || endpoint == 0 || endpoint == u16::MAX {
        return None;
    }
    let current = if current.is_empty() { br#"{"lamps":[],"wheels":[]}"# } else { current };
    let config = Config::parse(current).ok()?;
    if config.lamps.len() >= MAX_LAMPS {
        return None;
    }

    let mut peer = json!({"type": "matter", "node": node.to_string()});
    if let Some(existing) = config.lamps.iter().find_map(|lamp| match lamp.peer {
        Peer::Matter(peer) if peer.node == node => Some(peer),
        _ => None,
    }) {
        if !existing.ip.is_unspecified() {
            peer["address"] = json!(existing.ip.to_string());
        }
        if existing.port != default_port() {
            peer["port"] = json!(existing.port);
        }
    }
    let lamp = to_raw_value(&json!({"id": id, "peer": peer, "endpoint": endpoint, "profile": profile})).ok()?;
    let mut document = serde_json::from_slice::<RegistrationTopology>(current).ok()?;
    document.lamps.push(&lamp);
    let candidate = serde_json::to_vec(&document).ok()?;
    Config::parse(&candidate).ok()?;
    Some(candidate)
}

fn zigbee_entry(address:&str,endpoint:u8,profile:u8,id:&str)->Option<serde_json::Value>{
    let profile=match profile{1=>"white",2=>"level",3=>"outlet",4=>"rgb",_=>return None};
    Some(json!({"id":id,"peer":{"type":"zigbee","ieee":address},
        "endpoint":endpoint,"profile":profile}))
}

// Append one measured Zigbee endpoint. Keep the existing document fragments
// verbatim and reserve disabled devices' bridge identities too.
fn append_zigbee_lamp(current:&[u8], address:&str, endpoint:u8, profile:u8, id:&str)->Option<Vec<u8>> {
    let current=if current.is_empty(){br#"{"lamps":[],"wheels":[]}"#}else{current};
    let config=Config::parse(current).ok()?;
    if config.lamps.len()>=MAX_LAMPS || !valid_id(id) || !(1..=240).contains(&endpoint) {return None;}
    let peer=Peer::Zigbee(ieee(address).ok()?);
    if config.lamps.iter().any(|l|l.peer==peer && l.endpoint==u16::from(endpoint)){return None;}
    let lamp=to_raw_value(&zigbee_entry(address,endpoint,profile,id)?).ok()?;
    let mut document=serde_json::from_slice::<RegistrationTopology>(current).ok()?;
    document.lamps.push(&lamp);
    let next=serde_json::to_vec(&document).ok()?;
    Config::parse(&next).ok()?.bridge_endpoints().ok()?;
    Some(next)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_append_zigbee(
    old:*const u8,old_len:usize,address:*const u8,endpoint:u8,profile:u8,
    id:*const u8,id_len:usize,out:*mut u8,cap:usize,
)->usize{
    if old.is_null() || old_len>MAX_CONFIG_BYTES || address.is_null() || id.is_null() ||
       !(1..=40).contains(&id_len) || out.is_null(){return 0;}
    let old=unsafe{core::slice::from_raw_parts(old,old_len)};
    let Ok(address)=core::str::from_utf8(unsafe{core::slice::from_raw_parts(address,16)}) else{return 0;};
    let Ok(id)=core::str::from_utf8(unsafe{core::slice::from_raw_parts(id,id_len)}) else{return 0;};
    let Some(next)=append_zigbee_lamp(old,address,endpoint,profile,id) else{return 0;};
    if next.len()>cap{return 0;}
    unsafe{core::ptr::copy_nonoverlapping(next.as_ptr(),out,next.len())};
    next.len()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_append_matter_lamp(
    old: *const u8, old_len: usize, node: u64, endpoint: u16, profile: u8,
    id: *const u8, id_len: usize, out: *mut u8, cap: usize,
) -> usize {
    if old_len > MAX_CONFIG_BYTES || (old_len > 0 && old.is_null()) ||
        id.is_null() || id_len == 0 || id_len > 40 || out.is_null()
    {
        return 0;
    }
    let old = if old_len == 0 { &[] } else { unsafe { core::slice::from_raw_parts(old, old_len) } };
    let Ok(id) = core::str::from_utf8(unsafe { core::slice::from_raw_parts(id, id_len) }) else {
        return 0;
    };
    let Some(candidate) = append_matter_lamp(old, node, endpoint, profile, id) else {
        return 0;
    };
    if candidate.len() > cap {
        return 0;
    }
    unsafe { core::ptr::copy_nonoverlapping(candidate.as_ptr(), out, candidate.len()) };
    candidate.len()
}

#[derive(Deserialize,Serialize)]
#[serde(default,deny_unknown_fields,rename_all="camelCase")]
struct RawCurve { warm_kelvin:Option<u16>,bright_kelvin:u16,gamma:f64,rgb_split:f64,rgb:[[u8;3];3] }
impl Default for RawCurve {
    fn default()->Self {Self {warm_kelvin:None,bright_kelvin:3000,gamma:1.2,rgb_split:0.4,
        rgb:[[255,104,18],[255,152,57],[255,180,119]]}}
}

fn valid_id(id:&str)->bool {
    !id.is_empty() && id.len()<=40 && id.as_bytes()[0].is_ascii_lowercase() &&
    id.bytes().all(|c|c.is_ascii_lowercase()||c.is_ascii_digit()||c==b'-')
}
fn matter(node:&str,ip:Option<&str>,port:u16)->Result<MatterPeer,&'static str>{
    if node.is_empty() || !node.bytes().all(|b|b.is_ascii_digit()) {return Err("invalid Matter node");}
    let node:u64=node.parse().map_err(|_|"invalid Matter node")?;
    let ip:Ipv6Addr=match ip {Some(ip)=>{let p:Ipv6Addr=ip.parse().map_err(|_|"invalid IPv6 address")?;if p.is_unspecified(){return Err("invalid IPv6 address");}p},None=>Ipv6Addr::UNSPECIFIED};
    if node==0 || node>0xffffffefffffffff || port==0 ||
        ip.is_multicast() || ip.is_loopback() || ip.to_ipv4_mapped().is_some() {return Err("invalid Matter peer");}
    Ok(MatterPeer{node,ip,port})
}
fn ieee(s:&str)->Result<[u8;8],&'static str>{
    if s.len()!=16 || !s.is_ascii(){return Err("invalid IEEE address");}
    let mut result=[0;8];
    // Human-readable IEEE is MSB-first; ESP Zigbee SDK uses LSB-first bytes.
    for i in 0..8 {result[7-i]=u8::from_str_radix(&s[i*2..i*2+2],16).map_err(|_|"invalid IEEE address")?;}
    if result==[0;8] || result==[255;8] {return Err("invalid IEEE address");}
    Ok(result)
}
impl Config {
    // Saving a new observer always requires the original single-lamp topology.
    pub(crate) fn passive_valid(&self,local:u64,node:u64)->bool {
        self.wheels.is_empty() && (1..=0xffffffefffffffff).contains(&node)
            && node!=local && self.runnable(local)
            && matches!(self.lamps.as_slice(), [Lamp { enabled:true, peer:Peer::Matter(p), .. }] if p.node!=node)
    }

    pub(crate) fn observer_valid(&self,local:u64,peer:u64)->bool {
        self.lamps.len()==1 && self.observer_layout_valid(local,peer)
    }

    // The stored identity must never be used for a second Matter endpoint.
    // The caller separately verifies the original bytes and revision delta.
    pub(crate) fn observer_layout_valid(&self,local:u64,peer:u64)->bool {
        let Some((lamp,extra))=self.lamps.split_first() else{return false;};
        self.wheels.is_empty() && local<=0xffffffefffffffff && self.runnable(local) &&
            lamp.enabled && lamp.profile==Profile::Rgb && matches!(lamp.peer,Peer::Matter(p) if p.node==peer) &&
            extra.iter().all(|l|l.enabled && matches!(l.peer,Peer::Zigbee(_))) &&
            self.bridge_endpoints().is_ok()
    }

    pub(crate) fn runnable(&self,local:u64)->bool {
        local!=0 && self.lamps.iter().any(|l|l.enabled) &&
        !self.wheels.iter().any(|w|w.peer.node==local) &&
        !self.lamps.iter().any(|l|matches!(l.peer,Peer::Matter(p) if p.node==local))
    }

    pub fn parse(bytes:&[u8])->Result<Self,&'static str>{
        if bytes.is_empty() || bytes.len()>MAX_CONFIG_BYTES {return Err("configuration size");}
        let raw:RawConfig=serde_json::from_slice(bytes).map_err(|_|"invalid topology JSON")?;
        if raw.lamps.len()>MAX_LAMPS || raw.wheels.len()>MAX_WHEELS {return Err("too many lamp or wheel slots");}
        let c=raw.color_profile;
        if c.warm_kelvin==Some(0) {return Err("invalid colorProfile");}
        let curve=ColorCurve::new(c.warm_kelvin.unwrap_or(0),c.bright_kelvin,c.gamma,c.rgb_split,c.rgb)
            .ok_or("invalid colorProfile")?;
        let mut lamps:Vec<Lamp>=Vec::new();
        let mut peers:Vec<MatterPeer>=Vec::new();
        let mut add_peer=|peer:MatterPeer|->Result<(),&'static str>{
            if let Some(other)=peers.iter().find(|p|p.node==peer.node) {
                if *other!=peer {return Err("conflicting Matter addresses for one node");}
            } else {
                if peers.len()>=MAX_MATTER_PEERS {return Err("Matter session capacity");}
                peers.push(peer);
            }
            Ok(())
        };
        for raw in raw.lamps {
            if !valid_id(&raw.id) || lamps.iter().any(|l|l.id==raw.id) {return Err("invalid or duplicate lamp id");}
            let peer=match raw.peer {
                RawPeer::Zigbee{ieee:address}=>Peer::Zigbee(ieee(&address)?),
                // One gateway resource per accessory. The fixed endpoint keeps
                // the shared duplicate check keyed solely by gateway ID.
                RawPeer::Tradfri{id}=>{
                    if id==0 || raw.endpoint!=1 {return Err("invalid TRADFRI gateway resource");}
                    Peer::Tradfri(id)
                }
                RawPeer::Matter{node,address,port}=>{let p=matter(&node,address.as_deref(),port)?;add_peer(p)?;Peer::Matter(p)}
            };
            if raw.endpoint==0 || raw.endpoint==65535 || (matches!(peer,Peer::Zigbee(_)) && raw.endpoint>240) ||
                lamps.iter().any(|l|l.peer==peer && l.endpoint==raw.endpoint) {return Err("invalid or duplicate lamp endpoint");}
            if raw.apple_home && !matches!(peer,Peer::Zigbee(_)) {
                return Err("appleHome requires a direct Zigbee lamp");
            }
            let motion=if let Some(source)=raw.motion_group_zero {
                if !matches!(peer,Peer::Zigbee(_)) || raw.profile==Profile::Outlet ||
                    !(1..=240).contains(&source.endpoint) || !(30..=3600).contains(&source.timeout_seconds) ||
                    lamps.iter().any(|l|l.motion.is_some()) {return Err("invalid motion receiver");}
                Some(crate::motion::Source{ieee:ieee(&source.ieee)?,endpoint:source.endpoint,seconds:source.timeout_seconds})
            }else{None};
            lamps.push(Lamp{motion,id:raw.id,peer,endpoint:raw.endpoint,profile:raw.profile,
                enabled:raw.enabled,apple_home:raw.apple_home,bridge_endpoint:raw.bridge_endpoint});
        }
        if let Some(source)=lamps.iter().find_map(|l|l.motion) {
            if lamps.iter().any(|l|l.peer==Peer::Zigbee(source.ieee)){return Err("motion source is a lamp");}
        }
        bridge_projection::validate_explicit_mappings(&lamps)?;
        let mut wheels:Vec<Wheel>=Vec::new();
        for raw in raw.wheels {
            if !valid_id(&raw.id) || lamps.iter().any(|l|l.id==raw.id) ||
                wheels.iter().any(|w|w.id==raw.id) {return Err("invalid or duplicate wheel id");}
            let peer=matter(&raw.node,raw.address.as_deref(),raw.port)?;
            if wheels.iter().any(|w|w.peer.node==peer.node) ||
               lamps.iter().any(|l|matches!(l.peer,Peer::Matter(p) if p.node==peer.node)) {return Err("duplicate wheel or lamp node");}
            add_peer(peer)?;
            let mask=|ids:Vec<String>,dim:bool|->Result<u16,&'static str>{
                let mut result=0;
                for id in ids {
                    let i=lamps.iter().position(|l|l.id==id).ok_or("unknown lamp target")?;
                    if dim && lamps[i].profile==Profile::Outlet {return Err("outlet cannot dim");}
                    if result & (1<<i)!=0 {return Err("duplicate target");}
                    result|=1<<i;
                }
                Ok(result)
            };
            let mut positions=[Position::default();3];
            for (i,p) in raw.positions.into_iter().enumerate(){positions[i]=Position{dim:mask(p.dim,true)?,power:mask(p.power,false)?};}
            wheels.push(Wheel{id:raw.id,peer,positions});
        }
        Ok(Self{lamps,wheels,curve})
    }
    pub fn engine(&self,max_age:u64)->Engine {
        let mut engine=Engine::new(max_age);
        engine.set_curve(self.curve);
        for (i,lamp) in self.lamps.iter().enumerate() {
            assert!(engine.configure_lamp(i,LampConfig{enabled:lamp.enabled,on_off_only:lamp.profile==Profile::Outlet}));
        }
        for (i,wheel) in self.wheels.iter().enumerate(){assert!(engine.configure_wheel(i,wheel.positions));}
        engine
    }
}
/// SHA-256 binds a reviewed plan to its exact public JSON or sealed record bytes. This is
/// not a signature, nor a substitute for revision and topology validation.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_plan_digest(bytes:*const u8,len:usize,out:*mut u8)->bool {
    use sha2::{Digest,Sha256};
    if bytes.is_null() || out.is_null() || len==0 || len>MAX_CONFIG_BYTES {return false;}
    let hash=Sha256::digest(unsafe{core::slice::from_raw_parts(bytes,len)});
    unsafe{core::ptr::copy_nonoverlapping(hash.as_ptr(),out,32);}
    true
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_validate(bytes:*const u8,len:usize)->bool{
    if bytes.is_null() || len>MAX_CONFIG_BYTES {return false;}
    Config::parse(unsafe{core::slice::from_raw_parts(bytes,len)}).is_ok()
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_summary(bytes:*const u8,len:usize,lamps:*mut u8,wheels:*mut u8)->bool {
    if bytes.is_null()||lamps.is_null()||wheels.is_null()||len>MAX_CONFIG_BYTES{return false;}
    let Ok(config)=Config::parse(unsafe{core::slice::from_raw_parts(bytes,len)}) else{return false;};
    unsafe{*lamps=config.lamps.len() as u8;*wheels=config.wheels.len() as u8;};
    true
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_color_changed(old:*const u8,old_len:usize,new:*const u8,new_len:usize)->bool{
    if new.is_null()||new_len>MAX_CONFIG_BYTES{return true;}
    let Ok(new)=Config::parse(unsafe{core::slice::from_raw_parts(new,new_len)})else{return true;};
    let old_curve=if old.is_null()||old_len==0||old_len>MAX_CONFIG_BYTES{ColorCurve::default()}
        else{Config::parse(unsafe{core::slice::from_raw_parts(old,old_len)}).map(|c|c.curve).unwrap_or_default()};
    old_curve!=new.curve
}
/// Effective factory/custom values for plan inspection (null warmKelvin means
/// each lamp's warmest supported temperature).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_effective_color(bytes:*const u8,len:usize,out:*mut u8,cap:usize)->usize{
    if bytes.is_null()||out.is_null()||len>MAX_CONFIG_BYTES{return 0;}
    let data=unsafe{core::slice::from_raw_parts(bytes,len)};
    if Config::parse(data).is_err(){return 0;}
    let Ok(raw)=serde_json::from_slice::<RawConfig>(data)else{return 0;};
    let Ok(json)=serde_json::to_vec(&raw.color_profile)else{return 0;};
    if json.len()>cap{return 0;}
    unsafe{core::ptr::copy_nonoverlapping(json.as_ptr(),out,json.len());}
    json.len()
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_boot_valid(data:*const u8,len:usize,local:u64,zigbee:*mut bool)->bool {
    if data.is_null() || zigbee.is_null() || len>MAX_CONFIG_BYTES || local==0 {return false;}
    let Ok(config)=Config::parse(unsafe{core::slice::from_raw_parts(data,len)}) else{return false;};
    if !config.runnable(local){return false;}
    unsafe{*zigbee=config.lamps.iter().any(|l|l.enabled && matches!(l.peer,Peer::Zigbee(_)));}true
}
/// # Safety
/// A non-null data pointer must reference len readable bytes for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_passive_valid(data:*const u8,len:usize,local:u64,node:u64)->bool {
    if data.is_null() || len==0 || len>MAX_CONFIG_BYTES {return false;}
    Config::parse(unsafe{core::slice::from_raw_parts(data,len)})
        .is_ok_and(|config|config.passive_valid(local,node))
}

/// # Safety
/// A non-null data pointer must reference len readable bytes for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_observer_valid(data:*const u8,len:usize,local:u64,peer:u64)->bool {
    if data.is_null() || len==0 || len>MAX_CONFIG_BYTES {return false;}
    Config::parse(unsafe{core::slice::from_raw_parts(data,len)})
        .is_ok_and(|config|config.observer_valid(local,peer))
}
/// Validate the exact output format of successive Zigbee registrations.
/// RawValue preserves the original lamp and color profile, including numbers.
/// # Safety
/// Non-null data and digest pointers must reference len and 32 readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_observer_extension(
    data:*const u8,len:usize,local:u64,peer:u64,added:u64,digest:*const u8,
)->bool {
    use sha2::{Digest,Sha256};
    if data.is_null() || digest.is_null() || len==0 || len>MAX_CONFIG_BYTES ||
        added==0 || added>=MAX_LAMPS as u64 {return false;}
    let bytes=unsafe{core::slice::from_raw_parts(data,len)};
    let Ok(config)=Config::parse(bytes) else{return false;};
    if config.lamps.len()!=1+added as usize || !config.observer_layout_valid(local,peer){return false;}
    let Ok(mut doc)=serde_json::from_slice::<RegistrationTopology>(bytes) else{return false;};
    if !serde_json::to_vec(&doc).is_ok_and(|canonical|canonical==bytes){return false;}
    // The outer serializer leaves each raw lamp untouched. Check added entries
    // against the appender too, so no additional settings can slip through.
    for (raw,lamp) in doc.lamps.iter().zip(&config.lamps).skip(1) {
        let Ok(RawLamp{peer:RawPeer::Zigbee{ieee},..})=serde_json::from_str(raw.get()) else{return false;};
        let Some(entry)=zigbee_entry(&ieee,lamp.endpoint as u8,lamp.profile.wire(),&lamp.id) else{return false;};
        if !serde_json::to_string(&entry).is_ok_and(|expected|expected==raw.get()){return false;}
    }
    doc.lamps.truncate(1);
    let Ok(original)=serde_json::to_vec(&doc) else{return false;};
    let expected=unsafe{core::slice::from_raw_parts(digest,32)};
    Sha256::digest(&original)[..]==*expected
}
/// A board-owned topology may reference only authenticated, confirmed peers.
/// Imported lab fabrics retain their existing separate validation path.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_config_owned_peers_valid(data:*const u8,len:usize,local:u64,
    ledger:*const crate::peer_journal::Ledger)->bool{
    if data.is_null()||len>MAX_CONFIG_BYTES{return false;}
    let Some(ledger)=(unsafe{ledger.as_ref()})else{return false;};
    let Ok(config)=Config::parse(unsafe{core::slice::from_raw_parts(data,len)})else{return false;};
    let confirmed=|node|ledger.lookup(local,node).is_some_and(|entry|entry.state==crate::peer_journal::CONFIRMED);
    config.wheels.iter().all(|w|confirmed(w.peer.node))&&config.lamps.iter().all(|lamp|match lamp.peer{
        Peer::Zigbee(_)|Peer::Tradfri(_)=>true,Peer::Matter(peer)=>confirmed(peer.node),
    })
}
#[cfg(test)]
mod tests{
    use super::*;
    const SAMPLE:&[u8]=include_bytes!("../../examples/topology.example.json");
    #[test]
    fn apple_home_requires_a_boolean_and_direct_zigbee_opt_in() {
        let mut doc=json!({"lamps":[{"id":"lamp","peer":{"type":"zigbee","ieee":"1122334455667788"},
            "endpoint":1,"profile":"white"}],"wheels":[]});
        let parse=|value:&serde_json::Value| Config::parse(&serde_json::to_vec(value).unwrap());
        assert!(!parse(&doc).unwrap().lamps[0].apple_home);
        for bad in [json!(null),json!("true"),json!(1)] {
            doc["lamps"][0]["appleHome"]=bad;
            assert!(parse(&doc).is_err());
        }
        doc["lamps"][0]["appleHome"]=json!(true);
        assert!(parse(&doc).unwrap().lamps[0].apple_home);
        for peer in [json!({"type":"tradfri","id":43}),json!({"type":"matter","node":"52"})] {
            doc["lamps"][0]["peer"]=peer;
            doc["lamps"][0]["appleHome"]=json!(true);
            assert_eq!(parse(&doc).err(),Some("appleHome requires a direct Zigbee lamp"));
            doc["lamps"][0]["appleHome"]=json!(false);
            assert!(!parse(&doc).unwrap().lamps[0].apple_home);
        }
    }

    #[test]
    fn registrations_preserve_apple_home_and_never_grant_it_implicitly() {
        let raw=br#"{"lamps":[{"id":"lamp","peer":{"type":"zigbee","ieee":"1122334455667788"},"endpoint":1,"profile":"white","appleHome":true}],"wheels":[]}"#;
        let next=append_zigbee_lamp(raw,"1122334455667790",1,3,"plug").unwrap();
        let final_doc=append_matter_lamp(&next,52,1,1,"other").unwrap();
        let config=Config::parse(&final_doc).unwrap();
        assert_eq!(config.lamps.iter().map(|l|l.apple_home).collect::<Vec<_>>(),[true,false,false]);
        let encoded:serde_json::Value=serde_json::from_slice(&final_doc).unwrap();
        assert_eq!(encoded["lamps"][0]["appleHome"],json!(true));
    }

    #[test]
    fn gateway_ids_are_distinct_from_matter_and_direct_zigbee() {
        let doc=json!({
            "lamps":[
                {"id":"desk","peer":{"type":"tradfri","id":42},"endpoint":1,"profile":"rgb"},
                {"id":"plug","peer":{"type":"tradfri","id":43},"endpoint":1,"profile":"outlet"},
                {"id":"other","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"white"}
            ],
            "wheels":[{"id":"dial","node":"50","positions":[
                {"dim":["desk","other"],"power":["desk","other","plug"]},{},{}
            ]}]
        });
        let bytes=serde_json::to_vec(&doc).unwrap();
        let parsed=Config::parse(&bytes).unwrap();
        assert_eq!(parsed.lamps[0].peer,Peer::Tradfri(42));
        assert_eq!(parsed.wheels[0].positions[0].dim,5);
        assert_eq!(parsed.wheels[0].positions[0].power,7);
        assert!(parsed.bridge_endpoints().unwrap().is_empty());
        let mut zigbee=true;
        assert!(unsafe{lh_config_boot_valid(bytes.as_ptr(),bytes.len(),10,&mut zigbee)});
        assert!(!zigbee);
        for id in [json!(0),json!(-1),json!(4294967296u64),json!("42"),json!(43)] {
            let mut bad=doc.clone();
            bad["lamps"][0]["peer"]["id"]=id;
            assert!(Config::parse(&serde_json::to_vec(&bad).unwrap()).is_err());
        }
        for (field,value) in [("endpoint",json!(2)),("bridgeEndpoint",json!(18)),
            ("peer",json!({"type":"tradfri","id":42,"node":"42"}))] {
            let mut bad=doc.clone();
            bad["lamps"][0][field]=value;
            assert!(Config::parse(&serde_json::to_vec(&bad).unwrap()).is_err());
        }
    }
    #[test]
    fn observer_is_exclusive_to_the_selected_rgb_peer() {
        let lamp=br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[]}"#;
        let check=|bytes:&[u8],local,peer|unsafe{lh_config_observer_valid(bytes.as_ptr(),bytes.len(),local,peer)};
        assert!(check(lamp,1,42));
        for (local,peer) in [(0,42),(42,42),(u64::MAX,42),(1,0),(1,43)] {
            assert!(!check(lamp,local,peer));
        }
        assert!(!check(b"{}",1,42));
        assert!(!unsafe{lh_config_observer_valid(core::ptr::null(),0,1,42)});
        let original:serde_json::Value=serde_json::from_slice(lamp).unwrap();
        for (key,value) in [("enabled",json!(false)),("profile",json!("white")),
                ("peer",json!({"type":"zigbee","ieee":"0102030405060708"}))] {
            let mut other=original.clone();
            other["lamps"][0][key]=value;
            let raw=serde_json::to_vec(&other).unwrap();
            assert!(Config::parse(&raw).is_ok());
            assert!(!check(&raw,1,42));
        }
        let mut extra=original.clone();
        extra["lamps"].as_array_mut().unwrap().push(json!({
            "id":"other","peer":{"type":"matter","node":"42"},"endpoint":2,"profile":"rgb","enabled":false
        }));
        let mut wheel=original;
        wheel["wheels"]=json!([{"id":"dial","node":"89","positions":[{},{},{}]}]);
        for candidate in [extra,wheel] {
            let raw=serde_json::to_vec(&candidate).unwrap();
            assert!(Config::parse(&raw).unwrap().runnable(1));
            assert!(!check(&raw,1,42));
        }
    }
    #[test]
    fn observer_extensions_preserve_exact_original_and_revision_delta(){
        let original=br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42","address":"fd00::1"},"endpoint":1,"profile":"rgb"}],"wheels":[],"colorProfile":{"gamma":1.7000000000000001}}"#;
        let mut digest=[0u8;32];
        assert!(unsafe{lh_plan_digest(original.as_ptr(),original.len(),digest.as_mut_ptr())});
        let first=append_zigbee_lamp(original,"000000000000096b",1,1,"desk-side").unwrap();
        let second=append_zigbee_lamp(&first,"0102030405060708",2,3,"plug").unwrap();
        let check=|bytes:&[u8],added|unsafe{
            lh_config_observer_extension(bytes.as_ptr(),bytes.len(),1,42,added,digest.as_ptr())
        };
        assert!(Config::parse(original).unwrap().observer_layout_valid(1,42));
        assert!(check(&first,1) && check(&second,2));
        assert!(!Config::parse(&first).unwrap().observer_valid(1,42));
        for delta in [0,1,3,u64::MAX] {assert!(!check(&second,delta));}
        assert!(!check(original,0) && !check(b"{",1));
        assert!(!unsafe{lh_config_observer_extension(first.as_ptr(),first.len(),1,42,1,core::ptr::null())});
        let mut wrong=digest;
        wrong[31]^=1;
        assert!(!unsafe{lh_config_observer_extension(first.as_ptr(),first.len(),1,42,1,wrong.as_ptr())});
        let text=core::str::from_utf8(&second).unwrap();
        for (old,new) in [
            ("fd00::1","fd00::2"),
            ("1.7000000000000001","1.7"),
            (r#""id":"desk""#,r#""id":"lamp""#),
            (r#""endpoint":1"#,r#""endpoint":4"#),
            (r#""id":"plug""#,r#""enabled":false,"id":"plug""#),
            (r#""id":"plug""#,r#""enabled":true,"id":"plug""#),
            (r#""wheels":[]"#,r#""wheels":[{"id":"dial","node":"89","positions":[{},{},{}]}]"#),
            (r#""lamps":["#,r#""lamps": ["#),
        ] {
            let changed=text.replacen(old,new,1);
            assert_ne!(changed,text);
            assert!(!check(changed.as_bytes(),2));
        }
        let extra=append_matter_lamp(&first,43,1,4,"another").unwrap();
        assert!(!Config::parse(&extra).unwrap().observer_layout_valid(1,42));
        assert!(!check(&extra,2));
        let collision=text.replace("0102030405060708","0000000000002080")
            .replace(r#""endpoint":2"#,r#""endpoint":1"#);
        assert!(!Config::parse(collision.as_bytes()).unwrap().observer_layout_valid(1,42));
        assert!(!check(collision.as_bytes(),2));
    }
    #[test]
    fn observation_requires_an_enabled_remote_lamp() {
        let lamp=br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[]}"#;
        let mut zb=true;
        assert!(unsafe{lh_config_boot_valid(lamp.as_ptr(),lamp.len(),1,&mut zb)});
        assert!(!zb);
        let mut c=Config::parse(lamp).unwrap();
        assert!(!c.runnable(42));
        assert!(!c.runnable(0));
        c.lamps[0].enabled=false;
        assert!(!c.runnable(1));
        c.lamps.clear();
        assert!(!c.runnable(1));
    }
    #[test]
    fn registration_preserves_existing_topology() {
        let source = br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42","address":"fd00::10","port":5580},"endpoint":1,"profile":"white","enabled":false}],"wheels":[{"id":"wheel","node":"89","positions":[{"dim":["desk"]},{},{}]}],"colorProfile":{ "gamma": 1.7000000000000001 }}"#;
        let registered = append_matter_lamp(source, 42, 2, 2, "desk-secondary").unwrap();
        let text = core::str::from_utf8(&registered).unwrap();
        assert!(text.contains(r#""colorProfile":{ "gamma": 1.7000000000000001 }"#));
        assert!(text.contains(r#""positions":[{"dim":["desk"]},{},{}]"#));
        let config = Config::parse(&registered).unwrap();
        assert_eq!(config.lamps.len(), 2);
        assert!(!config.lamps[0].enabled);
        assert_eq!(config.lamps[0].peer, config.lamps[1].peer);
        assert_eq!(config.lamps[1].endpoint, 2);
        assert_eq!(config.lamps[1].profile, Profile::Level);
        assert_eq!(config.wheels[0].positions[0].dim, 1);
        assert!(append_matter_lamp(source, 42, 1, 2, "duplicate-endpoint").is_none());
        assert!(append_matter_lamp(source, 89, 1, 1, "wheel-conflict").is_none());
        assert!(append_matter_lamp(source, 43, 1, 1, "desk").is_none());
    }

    #[test]
    fn registration_can_create_a_first_lamp() {
        let first = append_matter_lamp(&[], 3, 1, 3, "office-outlet").unwrap();
        let config = Config::parse(&first).unwrap();
        assert_eq!(config.lamps[0].profile, Profile::Outlet);
        assert!(config.wheels.is_empty());
        assert!(append_matter_lamp(&[], 3, 0, 3, "office-outlet").is_none());
        let rgb = append_matter_lamp(&first, 4, 1, 4, "office-light").unwrap();
        let config = Config::parse(&rgb).unwrap();
        assert_eq!(config.lamps[1].profile, Profile::Rgb);
        assert!(matches!(config.lamps[1].peer, Peer::Matter(_)));
        assert!(append_matter_lamp(&[], 3, 1, 5, "office-outlet").is_none());
        assert!(append_matter_lamp(&[], 3, 1, 3, "Bad Id").is_none());
    }
    #[test]
    fn zigbee_append_preserves_bindings_and_rejects_collisions(){
        let old=br#"{"lamps":[{"id":"desk","peer":{"type":"zigbee","ieee":"000000000000096b"},"endpoint":1,"profile":"white","enabled":false}],"wheels":[{"id":"wheel","node":"89","positions":[{"dim":["desk"]},{},{}]}],"colorProfile":{ "gamma": 1.7000000000000001 }}"#;
        assert!(append_zigbee_lamp(old,"0000000000002080",1,3,"other").is_none());
        assert!(append_zigbee_lamp(old,"000000000000096b",1,1,"other").is_none());
        let next=append_zigbee_lamp(old,"0102030405060708",2,4,"other").unwrap();
        assert!(core::str::from_utf8(&next).unwrap().contains("1.7000000000000001"));
        let c=Config::parse(&next).unwrap();
        assert_eq!(c.wheels[0].positions[0].dim,1);
        assert!(!c.lamps[0].enabled);
        assert_eq!(c.lamps[1].profile,Profile::Rgb);
        assert_eq!(c.lamps[1].peer,Peer::Zigbee([8,7,6,5,4,3,2,1]));
        assert!(append_zigbee_lamp(&[], "0102030405060708",1,1,"first").is_some());
    }
    #[test]fn example_valid(){let c=Config::parse(SAMPLE).unwrap();assert_eq!(c.lamps.len(),3);assert_eq!(c.wheels.len(),2);assert_eq!(c.wheels[0].positions[0].power,7);assert_eq!(c.lamps[0].peer,Peer::Zigbee([8,7,6,5,4,3,2,1]));}
    #[test]fn effective_color_defaults_and_reset(){
        let text=core::str::from_utf8(SAMPLE).unwrap();
        let custom=text.replacen("\"lamps\"","\"colorProfile\":{\"gamma\":2.0},\"lamps\"",1);
        let mut out=[0u8;512];
        let n=unsafe{lh_config_effective_color(SAMPLE.as_ptr(),SAMPLE.len(),out.as_mut_ptr(),out.len())};
        assert!(core::str::from_utf8(&out[..n]).unwrap().contains("\"gamma\":1.2"));
        assert!(unsafe{lh_config_color_changed(SAMPLE.as_ptr(),SAMPLE.len(),custom.as_ptr(),custom.len())});
        assert!(unsafe{lh_config_color_changed(custom.as_ptr(),custom.len(),SAMPLE.as_ptr(),SAMPLE.len())});
    }
    #[test]fn discovery_only_and_boot_gate(){
        let text=core::str::from_utf8(SAMPLE).unwrap();
        let no_hint=text.replace(", \"address\": \"fd00::10\"","").replace(", \"address\": \"fd00::20\"","").replace(", \"address\": \"fd00::21\"","");
        let c=Config::parse(no_hint.as_bytes()).unwrap();
        assert!(c.wheels.iter().all(|w|w.peer.ip.is_unspecified()));
        assert!(matches!(c.lamps[1].peer,Peer::Matter(p) if p.ip.is_unspecified()));
        let mut zigbee=false;
        assert!(unsafe{lh_config_boot_valid(no_hint.as_ptr(),no_hint.len(),1,&mut zigbee)});
        assert!(zigbee);
        assert!(!unsafe{lh_config_boot_valid(no_hint.as_ptr(),no_hint.len(),201,&mut zigbee)});
        assert!(Config::parse(text.replace("fd00::10","::").as_bytes()).is_err());
    }
    #[test]fn owned_topology_requires_completed_peer_membership(){
        use crate::peer_journal::{Ledger,lh_peer_ledger_reserve,lh_peer_ledger_transition,COMPLETION_PENDING,CONFIRMED};
        // Ledger is an all-zero initial persistent representation, validated
        // by the public FFI just as it is on a freshly created fabric.
        let mut ledger:Ledger=unsafe{core::mem::zeroed()};
        let topology=core::str::from_utf8(SAMPLE).unwrap().replace("\"101\"","\"1\"").replace("\"201\"","\"2\"").replace("\"202\"","\"3\"");
        let check=|ledger:&Ledger|unsafe{lh_config_owned_peers_valid(topology.as_ptr(),topology.len(),20,ledger)};
        assert!(!check(&ledger));
        for i in 1..=3{assert_eq!(unsafe{lh_peer_ledger_reserve(&mut ledger,20,1,1)},i);}
        assert!(!check(&ledger));
        for i in 1..=3{assert!(unsafe{lh_peer_ledger_transition(&mut ledger,20,i,COMPLETION_PENDING)});}
        assert!(!check(&ledger));
        for i in 1..=3{assert!(unsafe{lh_peer_ledger_transition(&mut ledger,20,i,CONFIRMED)});}
        assert!(check(&ledger));
    }
    #[test]fn full_matter_topology_fits_configured_session_budget(){
        let lamps=(0..MAX_LAMPS).map(|i|serde_json::json!({"id":alloc::format!("lamp-{i}"),
            "peer":{"type":"matter","node":alloc::format!("{}",i+1)},"endpoint":1,"profile":"level"})).collect::<Vec<_>>();
        let wheels=(0..MAX_WHEELS).map(|i|serde_json::json!({"id":alloc::format!("wheel-{i}"),
            "node":alloc::format!("{}",MAX_LAMPS+i+1),"positions":[{},{},{}]})).collect::<Vec<_>>();
        let json=serde_json::to_vec(&serde_json::json!({"lamps":lamps,"wheels":wheels})).unwrap();
        let config=Config::parse(&json).unwrap();assert_eq!(config.lamps.len()+config.wheels.len(),MAX_MATTER_PEERS);
    }
    #[test]fn rejects_invalid_topology(){
        let text=core::str::from_utf8(SAMPLE).unwrap();
        for bad in [
            text.replace("0102030405060708","0000000000000000"),
            text.replace("\"outlet\"","\"white\"").replace("\"switch-outlet\"","\"reading-lamp\""),
            text.replace("\"reading-lamp\", \"accent-lamp\"","\"unknown\""),
            text.replace("fd00::10","ff02::1"),
            text.replace("\"node\": \"101\"","\"node\": \"0\""),
            text.replace("\"dim\": [\"reading-lamp\", \"accent-lamp\"]","\"dim\": [\"switch-outlet\"]"),
            text.replacen("\"lamps\"","\"password\": \"synthetic\", \"lamps\"",1),
        ] {assert!(Config::parse(bad.as_bytes()).is_err(),"{bad}");}
    }
}
