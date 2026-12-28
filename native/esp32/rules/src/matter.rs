//! Single-task, outbound-only Matter bench controller. No PASE window,
//! attestation override, household configuration, or persistent secrets.
use alloc::{boxed::Box, collections::VecDeque};
#[path="managed.rs"]
mod managed;
#[path="discovery.rs"]
mod discovery;
use core::num::NonZeroU8;
use core::{cell::{Cell,RefCell}, convert::Infallible, future::Future, net::{Ipv6Addr, SocketAddr, SocketAddrV6}, task::{Context, Poll, Waker}};
use embassy_time::{Duration, Timer};
use embassy_time_driver::Driver;
use embassy_time_queue_utils::Queue;
use rand_core::{TryCryptoRng, TryRng};
use rs_matter::{
    Matter, attest::DeviceAttestation, basic_info::BasicInfoConfig,
    crypto::{CanonAeadKeyRef, CanonPkcPublicKeyRef, CanonPkcSecretKeyRef, Crypto, CryptoSensitive, PublicKey as _, SigningSecretKey as _, default_crypto},
    cert::{CertRef,MAX_CERT_ASN1_LEN},
    dm::clusters::app::{on_off::OnOffClient as _, level_control::{self,LevelControlClient as _}, color_control::{self,ColorControlClient as _}},
    tlv::{Nullable,TLVElement},
    error::{Error, ErrorCode}, pairing::{BasicCommData, Spake2pVerifierPassword},
    sc::case::CaseInitiator,
    transport::{exchange::Exchange, network::{Address, NetworkReceive, NetworkSend, NoNetwork}, session::SessionMode},
    utils::{futures::{Either, select}, init::InitMaybeUninit},
};

unsafe extern "C" {
    fn lh_matter_now() -> u64;
    fn lh_matter_delay();
    fn lh_matter_random(buf: *mut u8, len: usize);
    fn lh_matter_enter();
    fn lh_matter_exit();
    fn lh_matter_watch_ready(max_interval: u16);
    fn lh_matter_route_ready();
    fn lh_matter_route_continue() -> bool;
    fn lh_matter_route_stopping() -> bool;
    fn lh_zigbee_route_begin(mask:u8) -> bool;
    fn lh_zigbee_route_alive(mask:u8) -> bool;
    fn lh_zigbee_route_batch(inputs:*const RouteInput,count:usize) -> bool;
    fn lh_zigbee_route_end();
    fn lh_matter_wheel_event(endpoint: u16, kind: u8, count: u8);
    fn lh_matter_white_report(on: bool, level: u8, mired: u16, min: u16, max: u16);
    fn lh_udp_ready(fd: i32) -> i32;
    fn lh_udp_recv(fd: i32, buf: *mut u8, cap: usize, addr: *mut u8, port: *mut u16, scope: *mut u32) -> i32;
    fn lh_udp_send(fd: i32, buf: *const u8, len: usize, addr: *const u8, port: u16, scope: u32) -> i32;
}

struct EspCritical;
critical_section::set_impl!(EspCritical);
unsafe impl critical_section::Impl for EspCritical {
    unsafe fn acquire() -> critical_section::RawRestoreState { unsafe { lh_matter_enter() } }
    unsafe fn release(_: critical_section::RawRestoreState) { unsafe { lh_matter_exit() } }
}

struct Clock(critical_section::Mutex<RefCell<Queue>>);
impl Driver for Clock {
    fn now(&self) -> u64 { unsafe { lh_matter_now() } }
    fn schedule_wake(&self, at: u64, waker: &Waker) {
        critical_section::with(|cs| self.0.borrow(cs).borrow_mut().schedule_wake(at, waker));
    }
}
embassy_time_driver::time_driver_impl!(static CLOCK: Clock = Clock(critical_section::Mutex::new(RefCell::new(Queue::new()))));
fn block_on<F: Future>(future: F) -> F::Output {
    // All network I/O is nonblocking. Periodic polling also services the
    // timer queue; the FreeRTOS scheduler remains free to run Wi-Fi/Zigbee.
    let mut future = core::pin::pin!(future);
    let mut cx = Context::from_waker(Waker::noop());
    loop {
        critical_section::with(|cs| CLOCK.0.borrow(cs).borrow_mut().next_expiration(CLOCK.now()));
        if let Poll::Ready(value) = future.as_mut().poll(&mut cx) { return value; }
        unsafe { lh_matter_delay() };
    }
}

struct EspRng;
impl TryRng for EspRng {
    type Error = Infallible;
    fn try_next_u32(&mut self) -> Result<u32, Self::Error> {
        let mut b=[0;4]; self.try_fill_bytes(&mut b)?; Ok(u32::from_ne_bytes(b))
    }
    fn try_next_u64(&mut self) -> Result<u64, Self::Error> {
        let mut b=[0;8]; self.try_fill_bytes(&mut b)?; Ok(u64::from_ne_bytes(b))
    }
    fn try_fill_bytes(&mut self, dst: &mut [u8]) -> Result<(), Self::Error> {
        // Only used while Wi-Fi is started (RF entropy available).
        unsafe { lh_matter_random(dst.as_mut_ptr(), dst.len()) }; Ok(())
    }
}
impl TryCryptoRng for EspRng {}

#[derive(Clone, Copy)]
struct Udp(i32);
impl NetworkSend for Udp {
    async fn send_to(&mut self, data: &[u8], addr: Address) -> Result<(), Error> {
        let Address::Udp(SocketAddr::V6(addr)) = addr else { return Err(ErrorCode::NoNetworkInterface.into()); };
        loop {
            let result=unsafe { lh_udp_send(self.0, data.as_ptr(), data.len(), addr.ip().octets().as_ptr(), addr.port(), addr.scope_id()) };
            match result { 1 => return Ok(()), 0 => Timer::after_millis(10).await, _ => return Err(ErrorCode::StdIoError.into()) }
        }
    }
}
impl NetworkReceive for Udp {
    async fn wait_available(&mut self) -> Result<(), Error> {
        loop {
            match unsafe { lh_udp_ready(self.0) } {
                1 => return Ok(()), 0 => Timer::after_millis(10).await, _ => return Err(ErrorCode::StdIoError.into()),
            }
        }
    }
    async fn recv_from(&mut self, buf: &mut [u8]) -> Result<(usize, Address), Error> {
        loop {
            let (mut addr, mut port, mut scope)=([0;16],0,0);
            let n=unsafe { lh_udp_recv(self.0,buf.as_mut_ptr(),buf.len(),addr.as_mut_ptr(),&mut port,&mut scope) };
            if n>0 { return Ok((n as usize, Address::Udp(SocketAddr::V6(SocketAddrV6::new(Ipv6Addr::from(addr),port,0,scope))))); }
            if n<0 { return Err(ErrorCode::StdIoError.into()); }
            Timer::after_millis(10).await;
        }
    }
}

struct ControllerOnly;
impl DeviceAttestation for ControllerOnly {
    fn cert_declaration(&self) -> &[u8] { &[] }
    fn pai(&self) -> &[u8] { &[] }
    fn dac(&self) -> &[u8] { &[] }
    fn dac_pub_key(&self) -> CanonPkcPublicKeyRef<'_> { unreachable!() }
    fn dac_priv_key(&self) -> CanonPkcSecretKeyRef<'_> { unreachable!() }
}
#[repr(C)]
pub struct Request {
    local_node: u64, peer_node: u64, scope: u32,
    endpoint: u16, vendor: u16, port: u16, root_len: u16, noc_len: u16, icac_len: u16,
    action: u8, address: [u8;16], key: [u8;32], ipk: [u8;16],
    root: [u8;400], noc: [u8;400], icac: [u8;400],
    target_node:u64, target_port:u16, target_endpoint:u16,
    target_position:u8, target_profile:u8, target_address:[u8;16],
}

const _: () = {
    assert!(core::mem::size_of::<Request>() == 1336);
    assert!(core::mem::offset_of!(Request, root) == 97);
};

#[unsafe(no_mangle)]
pub extern "C" fn lh_matter_net_test(fd: i32, port: u16) -> i32 {
    let run=async {
        let start=embassy_time::Instant::now();
        Timer::after_millis(25).await;
        if embassy_time::Instant::now()-start<Duration::from_millis(25) { return Err(ErrorCode::InvalidData.into()); }
        let address=Address::Udp(SocketAddr::V6(SocketAddrV6::new(Ipv6Addr::LOCALHOST,port,0,0)));
        let mut udp=Udp(fd);
        let payload=[0x4c,0x48,0x01,0x02];
        udp.send_to(&payload,address).await?;
        udp.wait_available().await?;
        let mut buffer=[0;16];
        let (n,sender)=udp.recv_from(&mut buffer).await?;
        if n!=payload.len() || buffer[..n]!=payload || sender!=address { return Err(ErrorCode::InvalidData.into()); }
        Ok::<(),Error>(())
    };
    match block_on(select(run,Timer::after_secs(2))) {
        Either::First(Ok(()))=>0,_=>1,
    }
}

fn validate_local_identity<C:Crypto>(matter:&Matter<'_>,crypto:&C,r:&Request,root:&[u8],noc:&[u8],icac:&[u8])->Result<(),Error>{
    let leaf=CertRef::new(TLVElement::new(noc));
    let root=CertRef::new(TLVElement::new(root));
    if leaf.get_node_id()?!=r.local_node{return Err(ErrorCode::InvalidData.into());}
    let private=crypto.secret_key(CanonPkcSecretKeyRef::new(&r.key))?;
    let public=private.pub_key()?;
    let mut canonical=CryptoSensitive::<65>::new();
    public.write_canon(&mut canonical)?;
    if canonical.access().as_slice()!=leaf.pubkey()?{return Err(ErrorCode::InvalidData.into());}
    // Use the library's own certificate verifier and last-known UTC policy.
    let now=matter.with_state(|s|s.rtc.utc_time());
    let mut buf=[0;MAX_CERT_ASN1_LEN];
    let verifier=leaf.verify_chain_start(crypto,now);
    if icac.is_empty(){verifier.add_cert(&root,&mut buf)?.finalise(&mut buf)}
    else {
        let intermediate=CertRef::new(TLVElement::new(icac));
        if let Ok(id)=intermediate.get_fabric_id(){if leaf.get_fabric_id()?!=id{
            return Err(ErrorCode::InvalidData.into());
        }}
        verifier.add_cert(&intermediate,&mut buf)?.add_cert(&root,&mut buf)?.finalise(&mut buf)
    }
}
/// Validate the same library fabric import used by the runtime, without
/// opening a network socket or commissioning devices.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_matter_validate_identity_impl(request:*const Request)->bool {
    let Some(r)=(unsafe{request.as_ref()}) else{return false;};
    let (Some(root),Some(noc),Some(icac))=(r.root.get(..r.root_len as usize),r.noc.get(..r.noc_len as usize),r.icac.get(..r.icac_len as usize))else{return false;};
    if root.is_empty()||noc.is_empty()||r.local_node==0||r.local_node>0xffffffefffffffff||r.vendor==0{return false;}
    let secret=CanonPkcSecretKeyRef::new(&r.key);
    let crypto=default_crypto(EspRng,secret);
    let details=BasicInfoConfig::new();
    let mut storage=Box::<Matter>::new_uninit();
    storage.init_with(Matter::init(&details,BasicCommData{
        password:Spake2pVerifierPassword::new(),discriminator:0,
    }.into(),&ControllerOnly,0));
    let storage=unsafe{storage.assume_init()};
    if validate_local_identity(&storage,&crypto,r,root,noc,icac).is_err(){return false;}
    storage.with_state(|state|state.fabrics.add(&crypto,secret,root,noc,icac,Some(CanonAeadKeyRef::new(&r.ipk)),r.vendor,r.local_node)
        .is_ok_and(|f| f.node_id()==r.local_node))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_matter_run(request: *const Request, fd: i32) -> i32 {
    let Some(r) = (unsafe { request.as_ref() }) else { return -1 };
    let (Some(root),Some(noc),Some(icac)) = (r.root.get(..r.root_len as usize),r.noc.get(..r.noc_len as usize),r.icac.get(..r.icac_len as usize)) else { return -1 };
    if root.is_empty() || noc.is_empty() || r.action>9 || r.local_node==r.peer_node { return -1; }
    let secret=CanonPkcSecretKeyRef::new(&r.key);
    let crypto=default_crypto(EspRng,secret);
    let details=BasicInfoConfig::new();
    let mut storage=Box::<Matter>::new_uninit();
    storage.init_with(Matter::init(&details,BasicCommData {
        password: Spake2pVerifierPassword::new(), discriminator: 0,
    }.into(),&ControllerOnly,0));
    let storage=unsafe { storage.assume_init() };
    let matter=&*storage;
    if r.action==9 && validate_local_identity(matter,&crypto,r,root,noc,icac).is_err(){return -2;}
    let index=match matter.with_state(|state| {
        let f=state.fabrics.add(&crypto,secret,root,noc,icac,Some(CanonAeadKeyRef::new(&r.ipk)),r.vendor,r.local_node)?;
        if f.node_id()!=r.local_node { return Err(ErrorCode::InvalidData.into()); }
        Ok::<_,Error>(f.fab_idx())
    }) { Ok(idx)=>idx, Err(_)=>return -2 };
    let ip=Ipv6Addr::from(r.address);
    let addr=SocketAddr::V6(SocketAddrV6::new(ip,r.port,0,if ip.is_unicast_link_local(){r.scope}else{0}));
    let transaction=async {
        if r.action==9 {return managed::run(matter,&crypto,index,r).await;}
        let exchange=Exchange::initiate_plaintext(matter.transport(),&crypto,Address::Udp(addr)).await.map_err(|_|-3)?;
        CaseInitiator::perform(matter,exchange,&crypto,index,r.peer_node,None).await.map_err(|_|-4)?;
        let session=matter.transport().with_sessions(|sessions| sessions.iter()
            .find(|s| matches!(s.get_session_mode(),SessionMode::Case {..}) && s.get_local_fabric_idx()==index.get() && s.get_peer_node_id()==Some(r.peer_node))
            .map(|s|s.id())).ok_or(-5)?;
        if r.action==8 {
            return route_session(matter,&crypto,index,session,r).await;
        }
        if r.action == 3 {
            let exchange=Exchange::initiate_for_session(matter.transport(),&crypto,session).map_err(|_|-6)?;
            let sub=crate::wheel::subscribe(exchange).await.map_err(|_|-12)?;
            unsafe { lh_matter_watch_ready(sub.max_interval) };
            let mut last=None;
            let until=embassy_time::Instant::now()+Duration::from_secs(60);
            loop {
                let mut events=[None;32];
                let mut used=0;
                match select(crate::wheel::receive(matter.transport(),index,
                    |node,id| node==r.peer_node && id==sub.id,
                    |_,event| {
                        if last.is_none_or(|n| event.number>n) {
                            last=Some(event.number);
                            if used<events.len() { events[used]=Some(event); used+=1; }
                        }
                    }),Timer::at(until)).await {
                    Either::First(Ok(())) => {
                        for event in events.into_iter().flatten() {
                            unsafe { lh_matter_wheel_event(event.endpoint,event.kind,event.count) };
                        }
                    },
                    Either::First(Err(_)) => return Err(-13),
                    Either::Second(()) => return Ok(2),
                }
            }
        }
        if r.action >= 4 {
            return white_test(matter,&crypto,session,r.endpoint,r.action).await.map_err(|_|-14);
        }
        if r.action != 0 {
            let exchange=Exchange::initiate_for_session(matter.transport(),&crypto,session).map_err(|_|-6)?;
            let client=exchange.on_off();
            if r.action==2 { client.on(r.endpoint).await } else { client.off(r.endpoint).await }.map_err(|_|-7)?;
        }
        let exchange=Exchange::initiate_for_session(matter.transport(),&crypto,session).map_err(|_|-8)?;
        exchange.on_off().on_off_read(r.endpoint).await.map(i32::from).map_err(|_|-9)
    };
    let result=block_on(async {
        let deadline=async {
            if r.action==9 {
                while !unsafe{lh_matter_route_stopping()} {Timer::after_millis(100).await;}
                4
            } else if r.action==8 {
                // Stop also works during CASE/subscription setup. Keep the
                // lab controller RAM-only and bound a run to one hour.
                let until=embassy_time::Instant::now()+Duration::from_secs(3600);
                while unsafe { lh_matter_route_continue() } && embassy_time::Instant::now()<until {
                    Timer::after_millis(100).await;
                }
                if unsafe { lh_matter_route_stopping() } {4} else {-15}
            } else {
                Timer::after(Duration::from_secs(if r.action==3 {90} else {30})).await;
                -11
            }
        };
        match select(matter.run(&crypto,Udp(fd),Udp(fd),NoNetwork),select(transaction,deadline)).await {
            Either::First(_) => -10,
            Either::Second(Either::First(Ok(on))) => on,
            Either::Second(Either::First(Err(stage))) => stage,
            Either::Second(Either::Second(code)) => code,
        }
    });
    result
}

#[derive(Clone, Copy)]
struct White { on: bool, level: u8, mired: u16, min: u16, max: u16 }
impl White {
    fn profile(self) -> crate::ColorProfile {
        crate::ColorProfile::White { mired:self.mired,min:self.min,max:self.max }
    }
    fn report(self) { unsafe { lh_matter_white_report(self.on,self.level,self.mired,self.min,self.max) } }
}

async fn read_white<C: Crypto>(matter: &Matter<'_>, crypto: &C, session: u32, ep: u16) -> Result<White,Error> {
    let ex=|| Exchange::initiate_for_session(matter.transport(),crypto,session);
    let on=ex()?.on_off().on_off_read(ep).await?;
    let level=ex()?.level_control().current_level_read(ep).await?.into_option().filter(|v|*v<=254).ok_or(ErrorCode::InvalidData)?;
    let min=ex()?.color_control().color_temp_physical_min_mireds_read(ep).await?;
    let max=ex()?.color_control().color_temp_physical_max_mireds_read(ep).await?;
    let mired=ex()?.color_control().color_temperature_mireds_read(ep).await?;
    let mode=ex()?.color_control().color_mode_read(ep).await?;
    if min==0 || max<min || mired<min || mired>max || mode!=color_control::ColorModeEnum::ColorTemperatureMireds {
        return Err(ErrorCode::InvalidData.into());
    }
    Ok(White {on,level,mired,min,max})
}

async fn write_white<C: Crypto>(matter: &Matter<'_>, crypto: &C, session:u32, ep:u16, command:crate::Command) -> Result<(),Error> {
    let ex=Exchange::initiate_for_session(matter.transport(),crypto,session)?;
    match command {
        crate::Command::Power(true) => ex.on_off().on(ep).await,
        crate::Command::Power(false) => ex.on_off().off(ep).await,
        crate::Command::Level(level) => {
            let options=level_control::OptionsBitmap::empty();
            ex.level_control().move_to_level_with_on_off(ep,|r|r.level(level)?.transition_time(Nullable::some(0))?.options_mask(options)?.options_override(options)?.end()).await
        }
        crate::Command::Temperature(mired) => {
            let options=color_control::OptionsBitmap::empty();
            ex.color_control().move_to_color_temperature(ep,|r|r.color_temperature_mireds(mired)?.transition_time(0)?.options_mask(options)?.options_override(options)?.end()).await
        }
        _ => Err(ErrorCode::InvalidAction.into())
    }
}

async fn white_test<C: Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,ep:u16,action:u8)->Result<i32,Error> {
    let before=read_white(matter,crypto,session,ep).await?;
    before.report();
    if action==4 { return Ok(3); }
    // A one-shot synthetic wheel event exercises the identical Rust rules
    // without binding a physical wheel or persisting a target mapping.
    let mut engine=Box::new(crate::Engine::new(30_000));
    if !engine.configure_lamp(0,crate::LampConfig {enabled:true,on_off_only:false}) ||
       !engine.configure_wheel(0,[crate::Position {dim:1,power:1};3]) {
        return Err(ErrorCode::InvalidAction.into());
    }
    let now=|| CLOCK.now()/1000;
    engine.observe(0,before.on,before.level,before.profile(),now());
    let mut command=None;
    let (endpoint,kind)=match action {5=>(1,1),6=>(2,1),7=>(3,6),_=>return Err(ErrorCode::InvalidAction.into())};
    engine.event(crate::WheelEvent {source:0,endpoint,kind,number:1,count:1,now_ms:now()},|_,cmd|command=Some(cmd));
    if let Some(command)=command {
        write_white(matter,crypto,session,ep,command).await?;
        let actual=read_white(matter,crypto,session,ep).await?;
        match command {
            crate::Command::Level(level) if level!=actual.level => return Err(ErrorCode::InvalidData.into()),
            crate::Command::Power(on) if on!=actual.on => return Err(ErrorCode::InvalidData.into()),
            _ => {}
        }
        if let Some(crate::Command::Temperature(mired))=engine.observe(0,actual.on,actual.level,actual.profile(),now()) {
            write_white(matter,crypto,session,ep,crate::Command::Temperature(mired)).await?;
            let confirmed=read_white(matter,crypto,session,ep).await?;
            if confirmed.mired!=mired { return Err(ErrorCode::InvalidData.into()); }
            confirmed.report();
        } else { actual.report(); }
    }
    Ok(3)
}

// A live route uses the actual subscribed Switch event, not the synthetic
// serial wheel path. Only this task owns its Matter engine and event queue.
#[derive(Clone,Copy)]
struct Stamped { event: crate::wheel::WheelEvent, received:u64 }
#[repr(C)]
#[derive(Clone,Copy,Default)]
struct RouteInput { number:u64,received:u64,endpoint:u16,kind:u8,count:u8 }
const _:()=assert!(core::mem::size_of::<RouteInput>()==24);
const ROUTE_QUEUE:usize=32;
const MAX_INPUT_AGE:u64=3000;
const MAX_LAMP_AGE:u64=5000;
fn now_ms()->u64 { CLOCK.now()/1000 }

struct ZigbeeRoute { mask:u8 }
impl ZigbeeRoute {
    fn new(mask:u8)->Result<Self,i32> {
        if mask!=0 && !unsafe { lh_zigbee_route_begin(mask) } { return Err(-21); }
        Ok(Self{mask})
    }
}
impl Drop for ZigbeeRoute {
    fn drop(&mut self) {
        if self.mask!=0 { unsafe { lh_zigbee_route_end() }; }
    }
}

async fn connect_peer<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,node:u64,addr:SocketAddr)->Result<u32,i32> {
    let ex=Exchange::initiate_plaintext(matter.transport(),crypto,Address::Udp(addr)).await.map_err(|_|-3)?;
    CaseInitiator::perform(matter,ex,crypto,index,node,None).await.map_err(|_|-4)?;
    matter.transport().with_sessions(|sessions|sessions.iter()
        .find(|s|matches!(s.get_session_mode(),SessionMode::Case {..}) && s.get_local_fabric_idx()==index.get() && s.get_peer_node_id()==Some(node))
        .map(|s|s.id())).ok_or(-5)
}

#[derive(Clone,Copy)]
struct Reading { on:bool,level:u8,profile:crate::ColorProfile }
async fn read_lamp<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,ep:u16,profile:u8)->Result<Reading,Error> {
    if profile==1 {
        let w=read_white(matter,crypto,session,ep).await?;
        return Ok(Reading {on:w.on,level:w.level,profile:w.profile()});
    }
    let ex=|| Exchange::initiate_for_session(matter.transport(),crypto,session);
    let on=ex()?.on_off().on_off_read(ep).await?;
    let level=if profile==3 {if on {254} else {0}} else {
        ex()?.level_control().current_level_read(ep).await?.into_option()
            .filter(|v|*v<=254).ok_or(ErrorCode::InvalidData)?
    };
    Ok(Reading {on,level,profile:crate::ColorProfile::BrightnessOnly})
}

async fn route_read<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,r:&Request)->Result<Reading,i32> {
    match select(read_lamp(matter,crypto,session,r.target_endpoint,r.target_profile),Timer::after_secs(5)).await {
        Either::First(Ok(reading))=>Ok(reading),_=>Err(-22),
    }
}
async fn route_write<C:Crypto>(matter:&Matter<'_>,crypto:&C,session:u32,r:&Request,cmd:crate::Command)->Result<Reading,i32> {
    match select(write_white(matter,crypto,session,r.target_endpoint,cmd),Timer::after_secs(5)).await {
        Either::First(Ok(()))=>{},_=>return Err(-23),
    }
    let actual=route_read(matter,crypto,session,r).await?;
    let confirmed=match cmd {
        crate::Command::Power(on)=>actual.on==on,
        crate::Command::Level(level)=>actual.on && actual.level==level,
        crate::Command::Temperature(mired)=>matches!(actual.profile,crate::ColorProfile::White{mired:actual,..} if actual==mired),
        _=>false,
    };
    if !confirmed { return Err(-24); }
    Ok(actual)
}

async fn route_session<C:Crypto>(matter:&Matter<'_>,crypto:&C,index:NonZeroU8,wheel_session:u32,r:&Request)->Result<i32,i32> {
    let mask=r.endpoint as u8;
    if r.endpoint>7 || r.target_position>3 || (r.target_position==0 && mask==0) ||
        (r.target_position!=0 && (mask & (1<<(r.target_position-1))!=0 || !(1..=3).contains(&r.target_profile))) {
        return Err(-1);
    }
    let target=if r.target_position!=0 {
        let ip=Ipv6Addr::from(r.target_address);
        let addr=SocketAddr::V6(SocketAddrV6::new(ip,r.target_port,0,if ip.is_unicast_link_local(){r.scope}else{0}));
        let session=match select(connect_peer(matter,crypto,index,r.target_node,addr),Timer::after_secs(15)).await {
            Either::First(Ok(s))=>s,_=>return Err(-20),
        };
        let mut engine=Box::new(crate::Engine::new(MAX_LAMP_AGE));
        let outlet=r.target_profile==3;
        let mut positions=[crate::Position::default();3];
        positions[usize::from(r.target_position-1)]=crate::Position{dim:if outlet{0}else{1},power:1};
        if !engine.configure_lamp(0,crate::LampConfig {enabled:true,on_off_only:outlet}) ||
            !engine.configure_wheel(0,positions) { return Err(-20); }
        let reading=route_read(matter,crypto,session,r).await?;
        let stamp=now_ms();
        engine.observe(0,reading.on,reading.level,reading.profile,stamp);
        Some((session,engine,stamp))
    } else {None};
    let exchange=Exchange::initiate_for_session(matter.transport(),crypto,wheel_session).map_err(|_|-6)?;
    let sub=match select(crate::wheel::subscribe(exchange),Timer::after_secs(15)).await {
        Either::First(Ok(s))=>s,_=>return Err(-12),
    };
    let zigbee=ZigbeeRoute::new(mask)?;
    // No target can receive priming events. All events below are from the
    // authenticated peer and accepted subscription ID.
    let queue=RefCell::new(VecDeque::<Stamped>::with_capacity(ROUTE_QUEUE));
    unsafe { lh_matter_route_ready() };
    let receiver=async {
        let mut last=None;
        let mut last_valid=embassy_time::Instant::now();
        loop {
            let valid=Cell::new(false);
            let mut events=[None;ROUTE_QUEUE];
            let mut used=0;
            let mut overflow=false;
            match select(crate::wheel::receive(matter.transport(),index,
                |node,id|{
                    let accepted=node==r.peer_node && id==sub.id;
                    if accepted {valid.set(true);}
                    accepted
                },
                |_,event|{
                    if last.is_none_or(|n|event.number>n) {
                        last=Some(event.number);
                        if used==events.len() { overflow=true; }
                        else {events[used]=Some(Stamped{event,received:now_ms()});used+=1;}
                    }
                }),Timer::at(last_valid+Duration::from_secs(u64::from(sub.max_interval)+10))).await {
                Either::First(Ok(()))=>{},
                _=>return Err(-13),
            }
            if valid.get() {last_valid=embassy_time::Instant::now();}
            if overflow {return Err(-25);}
            // The receive exchange has been acknowledged. No writes or
            // vendor lock acquisition occur inside the report callback.
            let mut zigbee_inputs=[RouteInput::default();ROUTE_QUEUE];
            let mut zigbee_count=0;
            for stamped in events.into_iter().flatten() {
                if !unsafe {lh_matter_route_continue()} {
                    return if unsafe {lh_matter_route_stopping()} {Ok(4)} else {Err(-15)};
                }
                let e=stamped.event;
                let position=((e.endpoint-1)/3+1) as u8;
                if mask & (1<<(position-1))!=0 {
                    zigbee_inputs[zigbee_count]=RouteInput{number:e.number,received:stamped.received,endpoint:e.endpoint,kind:e.kind,count:e.count};
                    zigbee_count+=1;
                } else if position==r.target_position {
                    if r.target_profile==3 && e.endpoint%3!=0 {continue;}
                    let mut q=queue.borrow_mut();
                    if q.len()==ROUTE_QUEUE {return Err(-25);}
                    q.push_back(stamped);
                }
            }
            if zigbee_count!=0 && !unsafe {lh_zigbee_route_batch(zigbee_inputs.as_ptr(),zigbee_count)} {
                return Err(-21);
            }
        }
    };
    let worker=async {
        let Some((session,mut engine,mut fresh))=target else {
            return core::future::pending::<Result<i32,i32>>().await;
        };
        loop {
            if !unsafe {lh_matter_route_continue()} {
                return if unsafe {lh_matter_route_stopping()} {Ok(4)} else {Err(-15)};
            }
            let now=now_ms();
            if queue.borrow().front().is_some_and(|e|now<e.received || now-e.received>MAX_INPUT_AGE) {
                return Err(-25);
            }
            let mut command=None;
            if now-fresh>=2000 {
                let reading=route_read(matter,crypto,session,r).await?;
                fresh=now_ms();
                command=engine.observe(0,reading.on,reading.level,reading.profile,fresh);
            } else {
                let mut q=queue.borrow_mut();
                let mut endpoint=None;
                while let Some(stamped)=q.front().copied() {
                    let e=stamped.event;
                    if command.is_some() && (endpoint!=Some(e.endpoint) || e.endpoint%3==0) {break;}
                    q.pop_front();
                    if now<stamped.received || now-stamped.received>MAX_INPUT_AGE || now-fresh>MAX_LAMP_AGE {
                        return Err(-25);
                    }
                    endpoint=Some(e.endpoint);
                    engine.event_at(crate::WheelEvent {source:0,endpoint:e.endpoint,kind:e.kind,number:e.number,
                        count:e.count,now_ms:stamped.received},now,|_,cmd|command=Some(cmd));
                }
            }
            if let Some(cmd)=command {
                if !unsafe {lh_matter_route_continue()} {
                    return if unsafe {lh_matter_route_stopping()} {Ok(4)} else {Err(-15)};
                }
                let actual=route_write(matter,crypto,session,r,cmd).await?;
                fresh=now_ms();
                if let Some(color)=engine.observe(0,actual.on,actual.level,actual.profile,fresh) {
                    if !unsafe {lh_matter_route_continue()} {
                        return if unsafe {lh_matter_route_stopping()} {Ok(4)} else {Err(-15)};
                    }
                    let confirmed=route_write(matter,crypto,session,r,color).await?;
                    fresh=now_ms();
                    engine.observe(0,confirmed.on,confirmed.level,confirmed.profile,fresh);
                }
            } else {
                Timer::after_millis(25).await;
            }
        }
    };
    let health=async {
        loop {
            Timer::after_millis(200).await;
            if zigbee.mask!=0 && !unsafe{lh_zigbee_route_alive(zigbee.mask)} {return Err(-21);}
        }
    };
    match select(receiver,select(worker,health)).await {
        Either::First(result)=>result,
        Either::Second(Either::First(result))=>result,
        Either::Second(Either::Second(result))=>result,
    }
}
