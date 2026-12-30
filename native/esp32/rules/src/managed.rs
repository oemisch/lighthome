//! Single Matter task, independent protocol lanes, one cross-transport rules
//! dispatcher. A reconnect always discards old inputs and requires new reads.
use super::*;
#[path="hub.rs"]
mod hub;
use crate::managed_policy::{Policy,idle_until,wheel_slot_available};
use crate::wheel_trial::Permit;

fn trial_active(revision:u64,permit:Permit,stamp:u64)->bool {
    permit.current(unsafe{lh_wheel_trial(revision,permit.node,permit.position)},stamp,now_ms())
}
use alloc::{vec,vec::Vec,collections::BTreeSet};
use core::{pin::Pin,task::Poll,future::poll_fn};
use crate::{config::{Config,Lamp,MatterPeer,Peer,Profile,MAX_CONFIG_BYTES},Command,ColorProfile,MAX_LAMPS,MAX_WHEELS};

const FRESH:u64=5000;
const QUEUE:usize=64;
#[repr(C)]
#[derive(Clone,Copy,Default)]
struct ZbReading {stamp:u64,mired:u16,min:u16,max:u16,on:u8,level:u8,valid:u8,busy:u8}
unsafe extern "C"{
    fn lh_wheel_trial(revision:u64,node:u64,position:u8)->u32;
    fn lh_level_probe(revision:u64,level:u8)->u8;
    fn lh_scroll_metric(hub:bool,phase:u32,ms:u32);
    fn lh_radio_matter(kind:i32,result:i32,elapsed_ms:i32);
    fn lh_lab_observer_bound(data:*const u8,len:usize,revision:u64,local:u64,peer:u64)->bool;
    fn lh_config_load(out:*mut u8,cap:usize,revision:*mut u64)->i32;
    fn lh_zigbee_managed_configure(slot:u32,ieee:*const u8,endpoint:u8,profile:u8)->bool;
    fn lh_zigbee_managed_snapshot(slot:u32,out:*mut ZbReading)->bool;
    fn lh_zigbee_managed_send(slot:u32,stamp:u64,cmd:crate::ffi::WireCommand)->bool;
    fn lh_zigbee_managed_stop();
    fn lh_wifi_ready()->bool;
    fn lh_thread_route_hint(address:*const u8)->i32;
    fn lh_wifi_scope()->u32;
    fn lh_wifi_reconnect();
    fn lh_wifi_missing_route();
    fn lh_passive_wheel_steps(endpoint:u16,steps:u8);
    fn lh_passive_wheel_status(live:bool,events:u32);
    fn lh_matter_managed_health(lamps:u16,wheels:u8);
}
// Timings start at reception of the oldest event in the coalesced burst.
fn metric(hub:bool,phase:u32,stamp:Option<u64>){
    if let Some(t)=stamp {
        unsafe{lh_scroll_metric(hub,phase,now_ms().saturating_sub(t).min(u32::MAX as u64) as u32)};
    }
}
struct ClearProbe;
impl Drop for ClearProbe {fn drop(&mut self){unsafe{lh_level_probe(0,0);}}}
struct StopZigbee;
impl Drop for StopZigbee{fn drop(&mut self){unsafe{lh_zigbee_managed_stop()};}}

#[derive(Clone,Copy)]
struct Sample{reading:Reading,stamp:u64}
#[derive(Default)]
struct Lane{next_level:bool,scroll:Option<u64>,sample:Option<Sample>,pending:Option<Command>,trial:Option<(Permit,u64)>,busy:bool,generation:u64}
impl Lane{
    fn invalidate(&mut self){if self.sample.is_some()||self.pending.is_some(){self.generation=self.generation.wrapping_add(1);}self.next_level=false;self.scroll=None;self.sample=None;self.pending=None;self.trial=None;self.busy=false;}
    fn publish(&mut self,reading:Reading,stamp:u64){self.sample=Some(Sample{reading,stamp});self.busy=false;}
    fn ready(&self,now:u64)->bool{!self.busy&&self.pending.is_none()&&self.sample.is_some_and(|s|now>=s.stamp&&now-s.stamp<=FRESH)}
    fn wheel_ready(&self,now:u64,endpoint:u16)->bool{
        (!self.busy || (self.next_level && endpoint%3!=0)) && wheel_slot_available(self.pending,endpoint) &&
            self.sample.is_some_and(|s|now>=s.stamp&&now-s.stamp<=FRESH)
    }
}
// Allow only absolute dim targets after acknowledgement. If no further step
// arrives the caller must read the lamp, confirm its value and retune color.
// Neither an acknowledgement nor an intermediate target advances sample time.
async fn next_level(lane:&RefCell<Lane>,scroll:Option<u64>,trial:bool)->bool {
    let age=lane.borrow().sample.map_or(u64::MAX,|s|now_ms().saturating_sub(s.stamp));
    let wait=crate::managed_policy::burst_window(age,FRESH,scroll.is_some(),trial);
    if wait==0{return false;}
    lane.borrow_mut().next_level=true;
    lane_idle(lane,wait).await;
    let mut l=lane.borrow_mut();
    l.next_level=false;
    matches!(l.pending,Some(Command::Level(_))) && l.trial.is_none()
}
async fn lane_idle(lane:&RefCell<Lane>,millis:u64) {
    let deadline=now_ms().saturating_add(millis);
    idle_until(|| lane.borrow().pending.is_some() || now_ms()>=deadline).await;
}
#[derive(Clone,Copy)]
struct Input{source:usize,epoch:u64,permit:Option<Permit>,event:crate::wheel::WheelEvent,stamp:u64}
#[derive(Default)]
struct WheelState{sub:Option<crate::wheel::WheelSubscription>,last_seen:u64,last_number:Option<u64>,epoch:u64}
impl WheelState{
    fn invalidate(&mut self){if self.sub.take().is_some(){self.epoch=self.epoch.wrapping_add(1);}self.last_number=None;}
    fn bind(&mut self,sub:crate::wheel::WheelSubscription){
        self.epoch=self.epoch.wrapping_add(1);self.sub=Some(sub);self.last_number=None;self.last_seen=now_ms();
    }
    fn matches(&self,id:u32)->bool{self.sub.is_some_and(|s|s.id==id)}
    fn live(&self,now:u64)->bool{self.sub.is_some_and(|s|now.saturating_sub(self.last_seen)<(u64::from(s.max_interval)+10)*1000)}
}
#[derive(Default)]
struct Backoff{failures:u8}
impl Backoff {
    fn next(&mut self)->u64{let delay=(1u64<<self.failures.min(5)).min(30);self.failures=self.failures.saturating_add(1);delay}
    fn reset(&mut self){self.failures=0;}
}
fn addr(peer:MatterPeer,scope:u32)->SocketAddr{
    SocketAddr::V6(SocketAddrV6::new(peer.ip,peer.port,0,if peer.ip.is_unicast_link_local(){scope}else{0}))
}
fn existing<C:Crypto>(matter:&Matter<'_>,_crypto:&C,index:NonZeroU8,node:u64)->Option<u32>{
    matter.transport().with_sessions(|s|s.iter().find(|s|matches!(s.get_session_mode(),SessionMode::Case{..})
        &&!s.is_expired()&&s.get_local_fabric_idx()==index.get()&&s.get_peer_node_id()==Some(node)).map(|s|s.id()))
}
fn forget(matter:&Matter<'_>,index:NonZeroU8,node:u64){
    matter.transport().with_sessions(|s|{s.remove_case_for_peer(index,node);});
}
struct Connecting<'a>{nodes:&'a RefCell<BTreeSet<u64>>,node:u64}
impl Drop for Connecting<'_>{fn drop(&mut self){self.nodes.borrow_mut().remove(&self.node);}}
async fn connection<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,peer:MatterPeer,
    connecting:&RefCell<BTreeSet<u64>>,wheel:bool)->Option<u32>{
    loop {
        if let Some(id)=existing(matter,crypto,index,peer.node){return Some(id);}
        if connecting.borrow_mut().insert(peer.node){break;}
        Timer::after_millis(50).await;
    }
    let _guard=Connecting{nodes:connecting,node:peer.node};
    let discovery_start=now_ms();
    let resolved=super::discovery::resolve(matter,index,peer.node).await;
    // A station restart may have replaced the lwIP interface while the
    // managed task stayed alive. Re-scope both discovered and saved peers.
    let scope=unsafe { lh_wifi_scope() };
    let mut candidates=crate::discovery_policy::candidates(resolved,(!peer.ip.is_unspecified()).then(||addr(peer,scope)),scope);
    unsafe { lh_radio_matter(if wheel {12}else{6},candidates.len() as i32,now_ms().saturating_sub(discovery_start) as i32) };
    crate::discovery_policy::prefer_routed(&mut candidates,|ip|unsafe{lh_thread_route_hint(ip.as_ptr())>0});
    // A wheel may be discovered before its border route arrives.
    if let Some(SocketAddr::V6(first))=candidates.first() {
        let mut ip=first.ip().octets();
        let began=now_ms();
        let mut hint=unsafe { lh_thread_route_hint(ip.as_ptr()) };
        let wait=crate::managed_policy::route_wait_ms(wheel,ip[0],hint);
        if wait>0 {unsafe{lh_wifi_missing_route()};}
        while crate::managed_policy::route_wait_ms(wheel,ip[0],hint)>0 && now_ms().saturating_sub(began)<wait {
            if !unsafe { lh_wifi_ready() } {return None;}
            Timer::after_millis(50).await;
            // The first usable prefix may belong to a secondary address.
            crate::discovery_policy::prefer_routed(&mut candidates,|ip|unsafe{lh_thread_route_hint(ip.as_ptr())>0});
            if let Some(SocketAddr::V6(best))=candidates.first(){ip=best.ip().octets();}
            hint=unsafe { lh_thread_route_hint(ip.as_ptr()) };
        }
        unsafe { lh_radio_matter(7,hint,now_ms().saturating_sub(began) as i32) };
    }
    for (attempt,address) in candidates.into_iter().enumerate() {
        if !unsafe{lh_wifi_ready()}{break;}
        let start=now_ms();
        unsafe { lh_radio_matter(if wheel {13}else{0},attempt as i32,0) };
        // Sleepy wheels may take more than eight seconds for CASE when
        // Thread routes first arrive. Keep lamp deadlines independent.
        let deadline=if wheel {15}else{8};
        let mut minimum=None;
        let outcome=select(connect_peer(matter,crypto,index,peer.node,address,&mut minimum),Timer::after_secs(deadline)).await;
        let result=match &outcome {Either::First(Ok(_))=>0,Either::First(Err(e))=>*e,Either::Second(_)=>-11};
        unsafe { lh_radio_matter(if wheel {14}else{1},result,now_ms().saturating_sub(start) as i32) };
        if result == -11 {
            if let SocketAddr::V6(v6)=address {
                let ip=v6.ip().octets();
                if ip[0]&0xfe==0xfc && unsafe{lh_thread_route_hint(ip.as_ptr())}<=0 {
                    unsafe{lh_wifi_missing_route()};
                }
            }
        }
        if result == -15 {
            // Do not immediately try the same busy device via another address.
            // Yield only this peer. Other routes, including its lamps, continue.
            forget(matter,index,peer.node);
            let wait=crate::managed_policy::busy_delay_ms(peer.node,minimum);
            unsafe{lh_radio_matter(22,minimum.map_or(-1,i32::from),wait as i32)};
            Timer::after_millis(wait).await;
            return None;
        }
        match outcome {
            Either::First(Ok(id))=>return Some(id),_=>forget(matter,index,peer.node),
        }
    }
    None
}
#[derive(Clone, Copy)]
enum MatterSample {
    Basic(Reading),
    Rgb(matter_rgb::Sample),
}

impl MatterSample {
    fn reading(self) -> Reading {
        match self {
            Self::Basic(reading) => reading,
            Self::Rgb(sample) => sample.reading,
        }
    }

    fn confirms(self, command: Command) -> bool {
        let actual = match self {
            Self::Basic(reading) => reading,
            Self::Rgb(sample) => return sample.confirms(command),
        };
        match command {
            Command::Power(on) => actual.on == on,
            Command::Level(level) => actual.on && actual.level == level,
            Command::Temperature(value) => matches!(actual.profile, ColorProfile::White { mired, .. } if mired == value),
            Command::Rgb(_) => false,
        }
    }

    async fn write<C: Crypto>(self, matter: &Matter<'_>, crypto: &C, session: u32, ep: u16, command: Command) -> Result<(), Error> {
        match self {
            Self::Rgb(sample) => sample.write(matter, crypto, session, ep, command).await,
            Self::Basic(_) => write_white(matter, crypto, session, ep, command).await,
        }
    }
}

async fn lamp_read<C: Crypto>(matter: &Matter<'_>, crypto: &C, session: u32, lamp: &Lamp,
    previous: Option<MatterSample>) -> Option<MatterSample> {
    let read = async {
        if lamp.profile == Profile::Rgb {
            let prior = match previous {
                Some(MatterSample::Rgb(sample)) => Some(sample),
                _ => None,
            };
            matter_rgb::refresh(matter, crypto, session, lamp.endpoint, prior).await.map(MatterSample::Rgb)
        } else {
            read_lamp(matter, crypto, session, lamp.endpoint, lamp.profile.wire()).await.map(MatterSample::Basic)
        }
    };
    let start=now_ms();
    let outcome=select(read, Timer::after_secs(5)).await;
    let result=match &outcome {Either::First(Ok(_))=>0,Either::First(Err(_))=>-1,Either::Second(_)=>-11};
    if previous.is_none() || result!=0 {
        unsafe { lh_radio_matter(2,result,now_ms().saturating_sub(start) as i32) };
    }
    match outcome {
        Either::First(Ok(sample)) => Some(sample),
        _ => None,
    }
}
async fn matter_lane<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,lamp:&Lamp,peer:MatterPeer,
    lane:&RefCell<Lane>,connecting:&RefCell<BTreeSet<u64>>,policy:Policy,revision:u64){
    let mut backoff=Backoff::default();
    loop{
        lane.borrow_mut().invalidate();
        if !unsafe{lh_wifi_ready()}{Timer::after_secs(1).await;continue;}
        let Some(session)=connection(matter,crypto,index,peer,connecting,false).await else{
            Timer::after_secs(backoff.next()).await;continue;
        };
        let Some(mut current)=lamp_read(matter,crypto,session,lamp,None).await else{
            forget(matter,index,peer.node);Timer::after_secs(backoff.next()).await;continue;
        };
        if policy.read_only {
            if let MatterSample::Rgb(sample) = current { sample.report(); }
        }
        lane.borrow_mut().publish(current.reading(),now_ms());backoff.reset();
        let probe_enabled=!policy.read_only && policy.single_matter_recovery && matches!(current,MatterSample::Rgb(_));
        let _clear_probe=probe_enabled.then_some(ClearProbe);
        let mut reported=None;
        loop {
            if !unsafe{lh_wifi_ready()}{break;}
            if !policy.read_only && policy.single_matter_recovery {
                if let MatterSample::Rgb(sample)=current {
                    let (mode,a,b)=sample.values();
                    let level=if sample.reading.on {i32::from(sample.reading.level)} else {-1};
                    let state=(level,mode,a,b);
                    if reported!=Some(state){
                        unsafe{
                            lh_radio_matter(9,level,i32::from(mode));
                            lh_radio_matter(10,i32::from(a),i32::from(b));
                        }
                        reported=Some(state);
                    }
                }
            }
            let (pending,trial,stamp)={let mut l=lane.borrow_mut();(l.pending.take(),l.trial.take(),l.sample.map_or(0,|s|s.stamp))};
            if policy.read_only && pending.is_some() { break; }
            if let Some(command)=pending {
                if let Some((permit,received))=trial {
                    if !trial_active(revision,permit,received){break;}
                }
                lane.borrow_mut().busy=true;
                if now_ms().saturating_sub(stamp)>FRESH{break;}
                let start=now_ms();
                let color=match command {Command::Temperature(_)=>1,Command::Rgb(_)=>2,_=>0};
                let scroll=lane.borrow_mut().scroll.take();
                metric(false,0,scroll);
                let accepted=matches!(select(current.write(matter,crypto,session,lamp.endpoint,command),Timer::after_secs(5)).await,Either::First(Ok(())));
                if accepted {
                    metric(false,1,scroll);
                    if next_level(lane,scroll,trial.is_some()).await {continue;}
                }
                if let Some((_,received))=trial {
                    let kind=if matches!(command,Command::Level(_)){1}else{2};
                    unsafe{lh_radio_matter(17,if accepted{kind}else{-kind},now_ms().saturating_sub(received) as i32)};
                }
                // Treat the diagnostic level change as external input. Never
                // inject the requested value into the engine or reset its
                // baseline if the lamp still reports its old level.
                if trial.is_none() && probe_enabled && matches!(command,Command::Level(_)) {
                    unsafe {lh_radio_matter(11,if accepted{1}else{-1},now_ms().saturating_sub(start) as i32)};
                    Timer::after_millis(250).await;
                    let Some(actual)=lamp_read(matter,crypto,session,lamp,Some(current)).await else{break;};
                    current=actual;
                    lane.borrow_mut().publish(current.reading(),now_ms());
                    continue;
                }
                let mut actual=None;
                if accepted {
                    for attempt in 0..3 {
                        if attempt>0 {Timer::after_millis(200).await;}
                        let Some(observed)=lamp_read(matter,crypto,session,lamp,Some(current)).await else{break;};
                        if observed.confirms(command) {actual=Some(observed);break;}
                        // Re-read delayed color attributes without repeating
                        // the write or holding up a wheel lane.
                        if trial.is_some() || matches!(command,Command::Power(_)|Command::Level(_)){continue;}
                        if color==0 || !observed.reading().on ||
                           observed.reading().level!=current.reading().level {break;}
                    }
                }
                if let Some((_,received))=trial {
                    unsafe{lh_radio_matter(18,if actual.is_some(){1}else{-1},now_ms().saturating_sub(received) as i32)};
                }
                if color!=0 {
                    unsafe{lh_radio_matter(8,if actual.is_some(){color}else{-color},now_ms().saturating_sub(start) as i32)};
                }
                metric(false,if actual.is_some(){2}else{3},scroll);
                let Some(actual)=actual else{break;};
                current = actual;
                lane.borrow_mut().publish(current.reading(),now_ms());
            } else if now_ms().saturating_sub(stamp)>=policy.poll_ms {
                lane.borrow_mut().busy=true;
                // A single missed poll should not force CASE renegotiation.
                // Retry only an idle read on the same live session. Never replay a write.
                let mut refresh=lamp_read(matter,crypto,session,lamp,Some(current)).await;
                if refresh.is_none() && unsafe{lh_wifi_ready()} &&
                    existing(matter,crypto,index,peer.node)==Some(session) {
                    Timer::after_millis(100).await;
                    refresh=lamp_read(matter,crypto,session,lamp,Some(current)).await;
                }
                let Some(actual)=refresh else{break;};
                let before=current.reading();
                current = actual;
                let after=current.reading();
                let mut lane=lane.borrow_mut();
                lane.publish(after,now_ms());
                if probe_enabled {
                    let stable=before.on && after.on && before.level==after.level && lane.pending.is_none();
                    let target=unsafe{lh_level_probe(revision,if stable {after.level}else{0})};
                    if target!=0 {lane.pending=Some(Command::Level(target));}
                }
            } else {lane_idle(lane,50).await;}
        }
        lane.borrow_mut().invalidate();forget(matter,index,peer.node);
        Timer::after_secs(backoff.next()).await;
    }
}
async fn zigbee_lane(slot:usize,lamp:&Lamp,ieee:[u8;8],lane:&RefCell<Lane>,read_only:bool){
    loop{
        if !unsafe{lh_zigbee_managed_configure(slot as u32,ieee.as_ptr(),lamp.endpoint as u8,lamp.profile.wire())}{
            lane.borrow_mut().invalidate();Timer::after_secs(2).await;continue;
        }
        let mut read=ZbReading::default();
        if !unsafe{lh_zigbee_managed_snapshot(slot as u32,&mut read)} || read.valid==0 {
            lane.borrow_mut().invalidate();Timer::after_millis(200).await;continue;
        }
        if read.busy!=0 {lane.borrow_mut().busy=true;Timer::after_millis(100).await;continue;}
        let profile=match lamp.profile {
            Profile::White=>ColorProfile::White{mired:read.mired,min:read.min,max:read.max},
            Profile::Rgb=>crate::ffi::sunset_profile(read.mired,read.min,read.max),
            Profile::Level|Profile::Outlet=>ColorProfile::BrightnessOnly,
        };
        let reading=Reading{on:read.on!=0,level:if lamp.profile==Profile::Outlet {if read.on!=0{254}else{0}}else{read.level},profile};
        let command={let mut l=lane.borrow_mut();
            if l.sample.is_some_and(|s|s.stamp!=read.stamp) && l.pending.is_some() {
                // A new physical observation overtook the queued decision.
                l.invalidate();
            }
            l.publish(reading,read.stamp);l.pending.take()
        };
        if let Some(cmd)=command {
            if read_only {lane.borrow_mut().invalidate();continue;}
            lane.borrow_mut().busy=true;
            if !unsafe{lh_zigbee_managed_send(slot as u32,read.stamp,cmd.into())}{lane.borrow_mut().invalidate();}
        }
        lane_idle(lane,100).await;
    }
}
async fn wheel_lane<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,peer:MatterPeer,
    state:&RefCell<WheelState>,connecting:&RefCell<BTreeSet<u64>>){
    let mut backoff=Backoff::default();
    loop{
        state.borrow_mut().invalidate();
        if !unsafe{lh_wifi_ready()}{Timer::after_secs(1).await;continue;}
        let Some(session)=connection(matter,crypto,index,peer,connecting,true).await else{
            Timer::after_secs(backoff.next()).await;continue;
        };
        let start=now_ms();
        let subscription=match Exchange::initiate_for_session(matter.transport(),crypto,session) {
            Ok(exchange)=>match select(crate::wheel::subscribe(exchange),Timer::after_secs(10)).await{
                Either::First(Ok(sub))=>Ok(sub),
                Either::First(Err(_))=>Err(-1),
                Either::Second(_)=>Err(-11),
            },
            Err(_)=>Err(-3),
        };
        unsafe{lh_radio_matter(15,subscription.as_ref().err().copied().unwrap_or(0),now_ms().saturating_sub(start) as i32)};
        if let Ok(sub)=subscription {
                state.borrow_mut().bind(sub);backoff.reset();
                // A short AP reassociation does not end a Matter subscription.
                // Keep its CASE session, but discard events while offline.
                while state.borrow().live(now_ms()) &&
                    existing(matter,crypto,index,peer.node)==Some(session) {
                    if !unsafe{lh_wifi_ready()} {
                        let epoch=state.borrow().epoch;
                        state.borrow_mut().epoch=epoch.wrapping_add(1);
                        let began=now_ms();
                        while !unsafe{lh_wifi_ready()} && now_ms().saturating_sub(began)<5000 {
                            Timer::after_millis(100).await;
                        }
                        if !unsafe{lh_wifi_ready()}{break;}
                    }
                    Timer::after_millis(200).await;
                }
        }
        state.borrow_mut().invalidate();forget(matter,index,peer.node);
        Timer::after_secs(backoff.next()).await;
    }
}
enum Destination<'a>{
    Rules(&'a Config,&'a RefCell<VecDeque<Input>>),
    Observer(u64,u64,&'a RefCell<VecDeque<Input>>),
}
impl Destination<'_>{
    fn source(&self,node:u64)->Option<usize>{
        match self {
            Self::Rules(config,_)=>config.wheels.iter().position(|w|w.peer.node==node),
            Self::Observer(expected,_,_)=>(*expected==node).then_some(0),
        }
    }
}
struct ClearPassive;
impl Drop for ClearPassive {
    fn drop(&mut self){unsafe{lh_passive_wheel_status(false,0)}}
}
async fn receive(matter:&Matter<'_>,index:NonZeroU8,destination:Destination<'_>,
    states:&[RefCell<WheelState>;MAX_WHEELS]){
    let mut progress=badlicht::WheelProgress::default();
    let mut progress_epoch=None;
    loop{
        let batch=RefCell::new(Vec::<Input>::with_capacity(32));
        let released=Cell::new(false);
        let source=Cell::new(None);
        let overflow=Cell::new(false);
        let result=select(crate::wheel::receive_completed(matter.transport(),index,
            |node,id|{
                let Some(i)=destination.source(node)else{return false;};
                let mut state=states[i].borrow_mut();
                if !state.matches(id){return false;}
                state.last_seen=now_ms();source.set(Some(i));true
            },|node,event|{
                let Some(i)=destination.source(node)else{return;};
                let mut state=states[i].borrow_mut();
                if !crate::managed_policy::accept_number(&mut state.last_number,event.number){return;}
                if !unsafe{lh_wifi_ready()}{return;}
                let mut batch=batch.borrow_mut();
                if batch.len()==32{overflow.set(true);}else{
                    let permit=match &destination{
                        Destination::Rules(..)=>None,
                        Destination::Observer(_,rev,_)=>Permit::for_event(node,event.endpoint,
                            |position|unsafe{lh_wheel_trial(*rev,node,position)}),
                    };
                    batch.push(Input{source:i,epoch:state.epoch,event,stamp:now_ms(),permit});
                }
            },||{
                let Destination::Rules(_,queue)=&destination else{return;};
                if overflow.get() || !unsafe{lh_wifi_ready()}{return;}
                let mut batch=batch.borrow_mut();
                let now=now_ms();
                if crate::managed_policy::release_scroll(&mut batch,&mut queue.borrow_mut(),QUEUE,|input|{
                    let state=states[input.source].borrow();
                    (state.live(now) && state.epoch==input.epoch && input.permit.is_none() &&
                        now.saturating_sub(input.stamp)<=3000).then_some(input.event.endpoint)
                }) {released.set(true);}
            }),Timer::after_secs(10)).await;
        // A lost response cannot undo a delivered turn. Keep the sequence
        // watermark so a retransmission cannot dim the lamp twice. The
        // subscription task still detects session loss and expired reports.
        if released.get(){
            Timer::after_millis(10).await;
            continue;
        }
        let mut batch=batch.into_inner();
        let complete=matches!(result,Either::First(Ok(()))) && !overflow.get();
        let accepted=match &destination{
            Destination::Rules(_,queue) if complete && queue.borrow().len()+batch.len()<=QUEUE=>{
                queue.borrow_mut().extend(batch);true
            }
            Destination::Observer(_,rev,queue) if complete=>{
                let state=states[0].borrow();
                if state.live(now_ms()) && batch.iter().all(|e|e.epoch==state.epoch){
                    // Keep the passive decoder completely separate from the
                    // command queue. Never continue a burst across subscriptions.
                    if progress_epoch!=Some(state.epoch) {
                        progress=badlicht::WheelProgress::default();
                        progress_epoch=Some(state.epoch);
                    }
                    for input in &batch {
                        let e=input.event;
                        let steps=progress.steps(0,e.endpoint,e.kind,input.stamp,e.count);
                        if steps!=0 {unsafe{lh_passive_wheel_steps(e.endpoint,steps)}}
                    }
                    unsafe{lh_passive_wheel_status(true,batch.len() as u32)};
                    // Ordinary observation never queues input. A separate USB
                    // lease must match at receipt, completion, dispatch and send.
                    batch.retain(|e|e.permit.is_some_and(|p|trial_active(*rev,p,e.stamp)));
                    if queue.borrow().len()+batch.len()>QUEUE {false}
                    else {queue.borrow_mut().extend(batch);true}
                } else {
                    false
                }
            }
            _=>false,
        };
        if !accepted && let Some(i)=source.get(){
            states[i].borrow_mut().invalidate();
            let queue=match &destination{Destination::Rules(_,q)|Destination::Observer(_,_,q)=>q};
            queue.borrow_mut().retain(|e|e.source!=i);
        }
        Timer::after_millis(10).await;
    }
}
async fn dispatch_loop(config:&Config,states:&[RefCell<WheelState>;MAX_WHEELS],lanes:&[RefCell<Lane>;MAX_LAMPS],
    queue:&RefCell<VecDeque<Input>>,revision:u64){
    let mut last_trial=None;
    let mut engine=config.engine(FRESH);
    let mut seen=[None;MAX_LAMPS];let mut generations=[0;MAX_LAMPS];let mut epochs=[0;MAX_WHEELS];
    loop{
        let now=now_ms();
        for (i,wheel) in config.wheels.iter().enumerate(){
            let epoch=states[i].borrow().epoch;
            if epochs[i]!=epoch{epochs[i]=epoch;engine.configure_wheel(i,wheel.positions);}
        }
        for i in 0..config.lamps.len(){
            let mut lane=lanes[i].borrow_mut();
            if generations[i]!=lane.generation{generations[i]=lane.generation;engine.disconnect(i);seen[i]=None;}
            if let Some(s)=lane.sample{
                if now.saturating_sub(s.stamp)>FRESH {engine.disconnect(i);seen[i]=None;}
                else if !lane.busy && seen[i]!=Some(s.stamp) {
                    seen[i]=Some(s.stamp);
                    if let Some(cmd)=engine.observe(i,s.reading.on,s.reading.level,s.reading.profile,s.stamp){
                        if lane.pending.is_none(){lane.pending=Some(cmd);}
                    }
                }
            }else if seen[i].take().is_some(){engine.disconnect(i);}
        }
        let lamp_mask=(0..config.lamps.len()).fold(0u16,|mask,i|if seen[i].is_some(){mask|(1<<i)}else{mask});
        let wheel_mask=(0..config.wheels.len()).fold(0u8,|mask,i|if states[i].borrow().live(now){mask|(1<<i)}else{mask});
        unsafe{lh_matter_managed_health(lamp_mask,wheel_mask)};
        let input={
            let mut q=queue.borrow_mut();
            let next=crate::hub_policy::next_input(q.iter().map(|e|{
                let mask=engine.targets(e.source,e.event.endpoint);
                let ready=e.permit.is_some() || now.saturating_sub(e.stamp)>3000 ||
                    (0..config.lamps.len()).all(|i|mask&(1<<i)==0 || {
                        let lane=lanes[i].borrow();
                        lane.sample.is_none_or(|s|now.saturating_sub(s.stamp)>FRESH) || lane.wheel_ready(now,e.event.endpoint)
                    });
                (mask,ready)
            }));
            if let Some(i)=next.filter(|&i|i!=0) {
                if let Some(event)=q.remove(i){q.push_front(event);}
            }
            q.front().copied()
        };
        if let Some(input)=input {
            let state=states[input.source].borrow();
            if let Some(permit)=input.permit {
                if !trial_active(revision,permit,input.stamp) || input.epoch!=state.epoch {
                    queue.borrow_mut().pop_front();
                    continue;
                }
                if last_trial!=Some((permit,input.epoch)) {
                    engine.configure_wheel(0,permit.positions());
                    last_trial=Some((permit,input.epoch));
                }
            }
            let mask=engine.targets(input.source,input.event.endpoint);
            let old_epoch=input.epoch!=state.epoch;
            let stale=now.saturating_sub(input.stamp)>3000 || !state.live(now);
            drop(state);
            #[cfg(feature = "homekit")]
            if !old_epoch && !stale {
                crate::homekit::prioritize_wheel(mask,now);
            }
            let offline=(0..config.lamps.len()).any(|i|mask&(1<<i)!=0 &&
                lanes[i].borrow().sample.is_none_or(|s|now.saturating_sub(s.stamp)>FRESH));
            if old_epoch||mask==0 {
                queue.borrow_mut().pop_front();
            } else if stale||offline {
                queue.borrow_mut().pop_front();
                // A missing lamp does not invalidate a healthy subscription.
                // Discard the affected burst without dropping independent targets.
                engine.wheel_disconnected(input.source);
                queue.borrow_mut().retain(|e|e.source!=input.source ||
                    engine.targets(e.source,e.event.endpoint)&mask==0);
            } else if (0..config.lamps.len()).all(|i|mask&(1<<i)==0||lanes[i].borrow().wheel_ready(now,input.event.endpoint)){
                let mut commands=[None;MAX_LAMPS];
                let mut q=queue.borrow_mut();
                while let Some(e)=q.front().copied(){
                    if e.permit!=input.permit||e.source!=input.source||e.epoch!=input.epoch||!crate::managed_policy::same_gesture(input.event.endpoint,e.event.endpoint)||
                        now.saturating_sub(e.stamp)>3000{break;}
                    q.pop_front();
                    engine.event_at(crate::WheelEvent{source:e.source,endpoint:e.event.endpoint,kind:e.event.kind,
                        number:e.event.number,count:e.event.count,now_ms:e.stamp},now,|i,c|commands[i]=Some(c));
                    if e.event.endpoint%3==0{break;}
                }
                drop(q);
                for (i,cmd) in commands.into_iter().enumerate(){if let Some(cmd)=cmd{
                    let mut lane=lanes[i].borrow_mut();
                    lane.pending=Some(cmd);
                    lane.scroll=matches!(cmd,Command::Level(_)).then_some(input.stamp);
                    lane.trial=input.permit.map(|permit|(permit,input.stamp));
                }}
            }
        }
        let deadline=now_ms().saturating_add(25);
        idle_until(|| !queue.borrow().is_empty() || now_ms()>=deadline).await;
    }
}
pub(super) async fn run<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,r:&Request)->Result<i32,i32>{
    let monitor = matches!(r.action,11..=13);
    let config = if monitor {
        Config {
            lamps: vec![Lamp {
                id: "monitor".into(), endpoint: r.endpoint, enabled: true,
                peer: Peer::Matter(MatterPeer {
                    node: r.peer_node, ip: Ipv6Addr::from(r.address), port: r.port,
                }),
                profile: Profile::Rgb, bridge_endpoint: None, apple_home: false,
            }],
            wheels: Vec::new(), curve: crate::ColorCurve::default(),
        }
    } else {
        let mut bytes=vec![0;MAX_CONFIG_BYTES];let mut revision=0;
        let len=unsafe{lh_config_load(bytes.as_mut_ptr(),bytes.len(),&mut revision)};
        if len<=0 || revision!=r.target_node{return Err(-30);}
        let config=Config::parse(&bytes[..len as usize]).map_err(|_|-30)?;
        // Recheck the stored topology on every transport restart before
        // opening any lane, independently of the boot-time C preflight.
        let accepted=match r.action {
            9=>config.runnable(r.local_node),
            14=>revision!=0 && config.observer_layout_valid(r.local_node,r.peer_node) &&
                unsafe {lh_lab_observer_bound(bytes.as_ptr(),len as usize,revision,r.local_node,r.peer_node)},
            _=>false,
        };
        if !accepted{return Err(-30);}
        config
    };
    // A cold boot has no previous station prefixes. Allow the initial router
    // advertisements to arrive before using the saved ULA. A LAN-only lamp
    // still gets a normal discovery attempt when this bounded wait expires.
    let single_matter=matches!(config.lamps.as_slice(),[Lamp{peer:Peer::Matter(_),..}]);
    let policy=Policy::new(r.action,r.target_profile,config.wheels.len(),single_matter);
    if policy.single_matter_recovery && now_ms()<45000 {
        if let Peer::Matter(peer)=config.lamps[0].peer {
            let ip=peer.ip.octets();
            if ip[0]&0xfe==0xfc {
                let began=now_ms();
                while unsafe {lh_thread_route_hint(ip.as_ptr())}==0 &&
                      now_ms().saturating_sub(began)<8000 {
                    if !unsafe {lh_wifi_ready()} {return Err(-10);}
                    Timer::after_millis(100).await;
                }
                let hint=unsafe{lh_thread_route_hint(ip.as_ptr())};
                if hint<=0 {unsafe{lh_wifi_missing_route()};}
                unsafe {lh_radio_matter(7,hint,now_ms().saturating_sub(began) as i32)};
            }
        }
    }
    let passive=r.action==9 && r.target_position==3;
    if passive && !policy.permits_passive(&config,r.local_node,r.peer_node){return Err(-30);}
    let _reset=passive.then(||ClearPassive);
    let read_only=policy.read_only;
    let _stop=(r.action==9 || (r.action==14 && config.lamps.len()>1)).then(||StopZigbee);
    let lanes:[RefCell<Lane>;MAX_LAMPS]=core::array::from_fn(|_|RefCell::new(Lane::default()));
    let states:[RefCell<WheelState>;MAX_WHEELS]=core::array::from_fn(|_|RefCell::new(WheelState::default()));
    let queue=RefCell::new(VecDeque::with_capacity(QUEUE));
    let connecting=RefCell::new(BTreeSet::new());
    let probe=match r.action {12=>1,13=>2,14=>r.target_position,_=>0};
    let hub=config.lamps.iter().any(|l|l.enabled && matches!(l.peer,Peer::Tradfri(_))).then(hub::Hub::start);
    let mut tasks:Vec<Pin<Box<dyn Future<Output=()>+'_>>>=Vec::new();
    for (i,lamp) in config.lamps.iter().enumerate(){
        if !lamp.enabled{continue;}
        match lamp.peer{
            Peer::Tradfri(id)=>tasks.push(Box::pin(hub.as_ref().ok_or(-30)?.run(i as u32,id,lamp.profile,&lanes[i],read_only))),
            Peer::Zigbee(ieee)=>tasks.push(Box::pin(zigbee_lane(i,lamp,ieee,&lanes[i],read_only))),
            Peer::Matter(peer)=>tasks.push(Box::pin(matter_lane(matter,crypto,index,lamp,peer,&lanes[i],&connecting,policy,r.target_node))),
        }
    }
    for (i,wheel) in config.wheels.iter().enumerate(){
        tasks.push(Box::pin(wheel_lane(matter,crypto,index,wheel.peer,&states[i],&connecting)));
    }
    if passive {
        let peer=MatterPeer{node:r.peer_node,ip:Ipv6Addr::UNSPECIFIED,port:5540};
        tasks.push(Box::pin(wheel_lane(matter,crypto,index,peer,&states[0],&connecting)));
        tasks.push(Box::pin(receive(matter,index,Destination::Observer(peer.node,r.target_node,&queue),&states)));
        tasks.push(Box::pin(async {
            loop {
                unsafe{lh_passive_wheel_status(states[0].borrow().live(now_ms()),0)};
                Timer::after_millis(250).await;
            }
        }));
    }
    tasks.push(Box::pin(super::discovery::run(matter,crypto)));
    // Only resume a provisioned accessory on the automatic managed route.
    // A missing or unreadable bridge must never terminate wheel processing.
    if policy.resume_bridge(passive,config.lamps.iter().any(|l|l.enabled && matches!(l.peer,Peer::Zigbee(_)))) {
        tasks.push(Box::pin(async {
            use crate::bridge_control::{Owner,Phase,set};
            if let Some(_owner)=Owner::begin(r.target_node) {
                match Box::pin(crate::bridge_identity::resume(r.target_node)).await {
                    Err(code)=>{set(Phase::Failed);unsafe {lh_radio_matter(5,code,0)};}
                    Ok(())=>set(Phase::Inactive),
                }
                core::future::pending::<()>().await;
            }
            core::future::pending::<()>().await;
        }));
    }
    if matches!(probe,1|2) {
        tasks.push(Box::pin(async {
            while !lanes[0].borrow().ready(now_ms()) {Timer::after_millis(100).await;}
            let mut last=lanes[0].borrow().sample.unwrap().stamp;
            let mut count=0;
            let start=now_ms();
            unsafe {lh_radio_matter(3,i32::from(probe==2),0)};
            let bridge=crate::bridge_test::alongside_controller((probe==2).then_some(r.target_node),r.action==14);
            let mut bridge=core::pin::pin!(bridge);
            let result=poll_fn(|cx|{
                if let Some(sample)=lanes[0].borrow().sample {
                    if sample.stamp!=last {
                        let gap=sample.stamp.saturating_sub(last);
                        last=sample.stamp;
                        count+=1;
                        unsafe {lh_radio_matter(4,count,gap as i32)};
                    }
                }
                bridge.as_mut().poll(cx)
            }).await;
            unsafe {lh_radio_matter(5,result,now_ms().saturating_sub(start) as i32)};
            core::future::pending::<()>().await;
        }));
    }
    if read_only {
        // No rules dispatcher or wheel receiver can enqueue a write here.
        tasks.push(Box::pin(async {
            loop {
                let now=now_ms();
                let mut fresh=0u16;
                for (i,lamp) in config.lamps.iter().enumerate() {
                    if lamp.enabled && lanes[i].borrow().ready(now) {fresh |= 1<<i;}
                }
                unsafe { lh_matter_managed_health(fresh,0) };
                Timer::after_millis(100).await;
            }
        }));
    } else {
        if !config.wheels.is_empty() {
            tasks.push(Box::pin(receive(matter,index,Destination::Rules(&config,&queue),&states)));
        }
        tasks.push(Box::pin(dispatch_loop(&config,&states,&lanes,&queue,r.target_node)));
    }
    tasks.push(Box::pin(async{
        loop{if !unsafe{lh_wifi_ready()}{unsafe{lh_wifi_reconnect()};}Timer::after_secs(5).await;}
    }));
    unsafe{lh_matter_managed_started(config.lamps.len() as u8,config.wheels.len() as u8)};
    // Never recycle a multi-peer automation transport on one silent lamp.
    // The isolated lab reader and single-lamp auto mode have no wheel input.
    let mut last_sample=now_ms();
    poll_fn(|cx|{
        for task in &mut tasks{
            if task.as_mut().poll(cx).is_ready(){return Poll::Ready(Err(-31));}
        }
        if policy.single_matter_recovery {
            if let Some(sample)=lanes[0].borrow().sample {last_sample=sample.stamp;}
            if now_ms().saturating_sub(last_sample)>=20000 {
                return Poll::Ready(Err(-10));
            }
        }
        Poll::Pending
    }).await
}
unsafe extern "C"{fn lh_matter_managed_started(lamps:u8,wheels:u8);}
