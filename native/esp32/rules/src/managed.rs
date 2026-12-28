//! Single Matter task, independent protocol lanes, one cross-transport rules
//! dispatcher. A reconnect always discards old inputs and requires new reads.
use super::*;
use alloc::{vec,vec::Vec,collections::BTreeSet};
use core::{pin::Pin,task::Poll,future::poll_fn};
use crate::{config::{Config,Lamp,MatterPeer,Peer,Profile,MAX_CONFIG_BYTES},Command,ColorProfile,MAX_LAMPS,MAX_WHEELS};

const FRESH:u64=5000;
const QUEUE:usize=64;
#[repr(C)]
#[derive(Clone,Copy,Default)]
struct ZbReading {stamp:u64,mired:u16,min:u16,max:u16,on:u8,level:u8,valid:u8,busy:u8}
unsafe extern "C"{
    fn lh_config_load(out:*mut u8,cap:usize,revision:*mut u64)->i32;
    fn lh_zigbee_managed_configure(slot:u32,ieee:*const u8,endpoint:u8,profile:u8)->bool;
    fn lh_zigbee_managed_snapshot(slot:u32,out:*mut ZbReading)->bool;
    fn lh_zigbee_managed_send(slot:u32,stamp:u64,cmd:crate::ffi::WireCommand)->bool;
    fn lh_zigbee_managed_stop();
    fn lh_wifi_ready()->bool;
    fn lh_wifi_reconnect();
    fn lh_matter_managed_health(lamps:u16,wheels:u8);
}
struct StopZigbee;
impl Drop for StopZigbee{fn drop(&mut self){unsafe{lh_zigbee_managed_stop()};}}

#[derive(Clone,Copy)]
struct Sample{reading:Reading,stamp:u64}
#[derive(Default)]
struct Lane{sample:Option<Sample>,pending:Option<Command>,busy:bool,generation:u64}
impl Lane{
    fn invalidate(&mut self){if self.sample.is_some()||self.pending.is_some(){self.generation=self.generation.wrapping_add(1);}self.sample=None;self.pending=None;self.busy=false;}
    fn publish(&mut self,reading:Reading,stamp:u64){self.sample=Some(Sample{reading,stamp});self.busy=false;}
    fn ready(&self,now:u64)->bool{!self.busy&&self.pending.is_none()&&self.sample.is_some_and(|s|now>=s.stamp&&now-s.stamp<=FRESH)}
}
#[derive(Clone,Copy)]
struct Input{source:usize,epoch:u64,event:crate::wheel::WheelEvent,stamp:u64}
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
async fn connection<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,peer:MatterPeer,scope:u32,
    connecting:&RefCell<BTreeSet<u64>>)->Option<u32>{
    loop {
        if let Some(id)=existing(matter,crypto,index,peer.node){return Some(id);}
        if connecting.borrow_mut().insert(peer.node){break;}
        Timer::after_millis(50).await;
    }
    let _guard=Connecting{nodes:connecting,node:peer.node};
    let resolved=super::discovery::resolve(matter,index,peer.node).await;
    let candidates=crate::discovery_policy::candidates(resolved,(!peer.ip.is_unspecified()).then(||addr(peer,scope)),scope);
    for address in candidates {
        if !unsafe{lh_wifi_ready()}{break;}
        match select(connect_peer(matter,crypto,index,peer.node,address),Timer::after_secs(8)).await {
            Either::First(Ok(id))=>return Some(id),_=>forget(matter,index,peer.node),
        }
    }
    None
}
async fn lamp_read<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,lamp:&Lamp)->Option<Reading>{
    match select(read_lamp(matter,crypto,session,lamp.endpoint,lamp.profile.wire()),Timer::after_secs(5)).await{
        Either::First(Ok(reading))=>Some(reading),_=>None,
    }
}
fn confirms(cmd:Command,actual:Reading)->bool{
    match cmd {
        Command::Power(on)=>actual.on==on,
        Command::Level(level)=>actual.on&&actual.level==level,
        Command::Temperature(value)=>matches!(actual.profile,ColorProfile::White{mired,..} if mired==value),
        _=>false,
    }
}
async fn matter_lane<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,lamp:&Lamp,peer:MatterPeer,scope:u32,
    lane:&RefCell<Lane>,connecting:&RefCell<BTreeSet<u64>>){
    let mut backoff=Backoff::default();
    loop{
        lane.borrow_mut().invalidate();
        if !unsafe{lh_wifi_ready()}{Timer::after_secs(1).await;continue;}
        let Some(session)=connection(matter,crypto,index,peer,scope,connecting).await else{
            Timer::after_secs(backoff.next()).await;continue;
        };
        let Some(initial)=lamp_read(matter,crypto,session,lamp).await else{
            forget(matter,index,peer.node);Timer::after_secs(backoff.next()).await;continue;
        };
        lane.borrow_mut().publish(initial,now_ms());backoff.reset();
        loop {
            if !unsafe{lh_wifi_ready()}{break;}
            let (pending,stamp)={let mut l=lane.borrow_mut();(l.pending.take(),l.sample.map_or(0,|s|s.stamp))};
            if let Some(command)=pending {
                lane.borrow_mut().busy=true;
                if now_ms().saturating_sub(stamp)>FRESH{break;}
                if !matches!(select(write_white(matter,crypto,session,lamp.endpoint,command),Timer::after_secs(5)).await,Either::First(Ok(()))){break;}
                let Some(actual)=lamp_read(matter,crypto,session,lamp).await else{break;};
                if !confirms(command,actual){break;}
                lane.borrow_mut().publish(actual,now_ms());
            } else if now_ms().saturating_sub(stamp)>=2000 {
                lane.borrow_mut().busy=true;
                let Some(actual)=lamp_read(matter,crypto,session,lamp).await else{break;};
                lane.borrow_mut().publish(actual,now_ms());
            } else {Timer::after_millis(50).await;}
        }
        lane.borrow_mut().invalidate();forget(matter,index,peer.node);
        Timer::after_secs(backoff.next()).await;
    }
}
async fn zigbee_lane(slot:usize,lamp:&Lamp,ieee:[u8;8],lane:&RefCell<Lane>){
    loop{
        if !unsafe{lh_zigbee_managed_configure(slot as u32,ieee.as_ptr(),lamp.endpoint as u8,lamp.profile.wire())}{
            lane.borrow_mut().invalidate();Timer::after_secs(2).await;continue;
        }
        let mut read=ZbReading::default();
        if !unsafe{lh_zigbee_managed_snapshot(slot as u32,&mut read)} || read.valid==0 {
            lane.borrow_mut().invalidate();Timer::after_millis(200).await;continue;
        }
        if read.busy!=0 {lane.borrow_mut().busy=true;Timer::after_millis(100).await;continue;}
        let profile=if lamp.profile==Profile::White{ColorProfile::White{mired:read.mired,min:read.min,max:read.max}}else{ColorProfile::BrightnessOnly};
        let reading=Reading{on:read.on!=0,level:if lamp.profile==Profile::Outlet {if read.on!=0{254}else{0}}else{read.level},profile};
        let command={let mut l=lane.borrow_mut();
            if l.sample.is_some_and(|s|s.stamp!=read.stamp) && l.pending.is_some() {
                // A new physical observation overtook the queued decision.
                l.invalidate();
            }
            l.publish(reading,read.stamp);l.pending.take()
        };
        if let Some(cmd)=command {
            lane.borrow_mut().busy=true;
            if !unsafe{lh_zigbee_managed_send(slot as u32,read.stamp,cmd.into())}{lane.borrow_mut().invalidate();}
        }
        Timer::after_millis(100).await;
    }
}
async fn wheel_lane<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,peer:MatterPeer,scope:u32,
    state:&RefCell<WheelState>,connecting:&RefCell<BTreeSet<u64>>){
    let mut backoff=Backoff::default();
    loop{
        state.borrow_mut().invalidate();
        if !unsafe{lh_wifi_ready()}{Timer::after_secs(1).await;continue;}
        let Some(session)=connection(matter,crypto,index,peer,scope,connecting).await else{
            Timer::after_secs(backoff.next()).await;continue;
        };
        let exchange=Exchange::initiate_for_session(matter.transport(),crypto,session);
        if let Ok(exchange)=exchange {
            if let Either::First(Ok(sub))=select(crate::wheel::subscribe(exchange),Timer::after_secs(10)).await{
                state.borrow_mut().bind(sub);backoff.reset();
                while unsafe{lh_wifi_ready()}&&state.borrow().live(now_ms()){Timer::after_millis(200).await;}
            }
        }
        state.borrow_mut().invalidate();forget(matter,index,peer.node);
        Timer::after_secs(backoff.next()).await;
    }
}
async fn receive<C:Crypto>(matter:&Matter<'_>,_crypto:&C,index:NonZeroU8,config:&Config,
    states:&[RefCell<WheelState>;MAX_WHEELS],queue:&RefCell<VecDeque<Input>>){
    loop{
        let mut batch=Vec::<Input>::with_capacity(32);
        let source=Cell::new(None);
        let overflow=Cell::new(false);
        let result=select(crate::wheel::receive(matter.transport(),index,
            |node,id|{
                let Some(i)=config.wheels.iter().position(|w|w.peer.node==node)else{return false;};
                let mut state=states[i].borrow_mut();
                if !state.matches(id){return false;}
                state.last_seen=now_ms();source.set(Some(i));true
            },|node,event|{
                let Some(i)=config.wheels.iter().position(|w|w.peer.node==node)else{return;};
                let mut state=states[i].borrow_mut();
                if state.last_number.is_some_and(|n|event.number<=n){return;}
                state.last_number=Some(event.number);
                if batch.len()==32{overflow.set(true);}else{
                    batch.push(Input{source:i,epoch:state.epoch,event,stamp:now_ms()});
                }
            }),Timer::after_secs(10)).await;
        if matches!(result,Either::First(Ok(()))) && !overflow.get() && queue.borrow().len()+batch.len()<=QUEUE {
            queue.borrow_mut().extend(batch);
        } else if let Some(i)=source.get(){
            // Partial/overflowed report must not feed a later gesture.
            states[i].borrow_mut().invalidate();queue.borrow_mut().retain(|e|e.source!=i);
        }
        Timer::after_millis(10).await;
    }
}
async fn dispatch_loop(config:&Config,states:&[RefCell<WheelState>;MAX_WHEELS],lanes:&[RefCell<Lane>;MAX_LAMPS],
    queue:&RefCell<VecDeque<Input>>){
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
        let input={queue.borrow().front().copied()};
        if let Some(input)=input {
            let state=states[input.source].borrow();
            let mask=engine.targets(input.source,input.event.endpoint);
            let old_epoch=input.epoch!=state.epoch;
            let stale=now.saturating_sub(input.stamp)>3000 || !state.live(now);
            drop(state);
            let offline=(0..config.lamps.len()).any(|i|mask&(1<<i)!=0 &&
                lanes[i].borrow().sample.is_none_or(|s|now.saturating_sub(s.stamp)>FRESH));
            if old_epoch||mask==0 {
                queue.borrow_mut().pop_front();
            } else if stale||offline {
                queue.borrow_mut().pop_front();
                // Do not resume a partial multi-press burst after a dropped input.
                engine.wheel_disconnected(input.source);
                states[input.source].borrow_mut().invalidate();
                queue.borrow_mut().retain(|e|e.source!=input.source);
            } else if (0..config.lamps.len()).all(|i|mask&(1<<i)==0||lanes[i].borrow().ready(now)){
                let mut commands=[None;MAX_LAMPS];
                let mut q=queue.borrow_mut();
                while let Some(e)=q.front().copied(){
                    if e.source!=input.source||e.epoch!=input.epoch||e.event.endpoint!=input.event.endpoint||
                        now.saturating_sub(e.stamp)>3000{break;}
                    q.pop_front();
                    engine.event_at(crate::WheelEvent{source:e.source,endpoint:e.event.endpoint,kind:e.event.kind,
                        number:e.event.number,count:e.event.count,now_ms:e.stamp},now,|i,c|commands[i]=Some(c));
                    if e.event.endpoint%3==0{break;}
                }
                drop(q);
                for (i,cmd) in commands.into_iter().enumerate(){if let Some(cmd)=cmd{lanes[i].borrow_mut().pending=Some(cmd);}}
            }
        }
        Timer::after_millis(25).await;
    }
}
pub(super) async fn run<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,r:&Request)->Result<i32,i32>{
    let mut bytes=vec![0;MAX_CONFIG_BYTES];let mut revision=0;
    let len=unsafe{lh_config_load(bytes.as_mut_ptr(),bytes.len(),&mut revision)};
    if len<=0 || revision!=r.target_node{return Err(-30);}
    let config=Config::parse(&bytes[..len as usize]).map_err(|_|-30)?;
    if config.wheels.is_empty() || config.lamps.is_empty(){return Err(-30);}
    if config.wheels.iter().any(|w|w.peer.node==r.local_node)||
       config.lamps.iter().any(|l|matches!(l.peer,Peer::Matter(p) if p.node==r.local_node)){return Err(-30);}
    drop(bytes);
    let _stop=StopZigbee;
    let lanes:[RefCell<Lane>;MAX_LAMPS]=core::array::from_fn(|_|RefCell::new(Lane::default()));
    let states:[RefCell<WheelState>;MAX_WHEELS]=core::array::from_fn(|_|RefCell::new(WheelState::default()));
    let queue=RefCell::new(VecDeque::with_capacity(QUEUE));
    let connecting=RefCell::new(BTreeSet::new());
    let mut tasks:Vec<Pin<Box<dyn Future<Output=()>+'_>>>=Vec::new();
    for (i,lamp) in config.lamps.iter().enumerate(){
        if !lamp.enabled{continue;}
        match lamp.peer{
            Peer::Zigbee(ieee)=>tasks.push(Box::pin(zigbee_lane(i,lamp,ieee,&lanes[i]))),
            Peer::Matter(peer)=>tasks.push(Box::pin(matter_lane(matter,crypto,index,lamp,peer,r.scope,&lanes[i],&connecting))),
        }
    }
    for (i,wheel) in config.wheels.iter().enumerate(){
        tasks.push(Box::pin(wheel_lane(matter,crypto,index,wheel.peer,r.scope,&states[i],&connecting)));
    }
    tasks.push(Box::pin(super::discovery::run(matter,crypto)));
    tasks.push(Box::pin(receive(matter,crypto,index,&config,&states,&queue)));
    tasks.push(Box::pin(dispatch_loop(&config,&states,&lanes,&queue)));
    tasks.push(Box::pin(async{
        loop{if !unsafe{lh_wifi_ready()}{unsafe{lh_wifi_reconnect()};}Timer::after_secs(5).await;}
    }));
    unsafe{lh_matter_managed_started(config.lamps.len() as u8,config.wheels.len() as u8)};
    poll_fn(|cx|{for task in &mut tasks{if task.as_mut().poll(cx).is_ready(){return Poll::Ready(Err(-31));}}Poll::Pending}).await
}
unsafe extern "C"{fn lh_matter_managed_started(lamps:u8,wheels:u8);}
