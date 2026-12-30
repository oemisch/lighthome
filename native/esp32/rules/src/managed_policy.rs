//! Action 9 can come from the RAM lab CLI or from a protected boot record.
//! Only the explicit automatic boot plan sets its observation flag.
#[derive(Clone, Copy)]
pub(crate) struct Policy {
    pub read_only: bool,
    automatic: bool,
    pub poll_ms: u64,
    pub single_matter_recovery: bool,
}

// The ESP executor polls every task once per FreeRTOS tick. Keep the idle
// cadence but make new input visible on the next poll. Always yield once,
// even if a blocked group stays queued, so its lamps can make progress.
pub(crate) async fn idle_until(mut due: impl FnMut() -> bool) {
    let mut yielded = false;
    core::future::poll_fn(|_| {
        if core::mem::replace(&mut yielded, true) && due() {
            core::task::Poll::Ready(())
        } else {
            core::task::Poll::Pending
        }
    }).await
}

// Per-subscription high-water mark, independent of response retransmissions.
pub(crate) fn accept_number(last: &mut Option<u64>, number: u64) -> bool {
    if last.is_some_and(|n| number <= n) {
        return false;
    }
    *last = Some(number);
    true
}

// Transfer complete dim reports exactly once. Buttons, trials and reports
// without enough queue space retain the normal post-response path.
pub(crate) fn release_scroll<T>(
    batch: &mut alloc::vec::Vec<T>,
    queue: &mut alloc::collections::VecDeque<T>,
    capacity: usize,
    mut endpoint: impl FnMut(&T) -> Option<u16>,
) -> bool {
    if batch.is_empty() || batch.len() > capacity.saturating_sub(queue.len()) ||
        !batch.iter().all(|e| matches!(endpoint(e), Some(1 | 2 | 4 | 5 | 7 | 8))) {
        return false;
    }
    queue.extend(batch.drain(..));
    true
}

// After a confirmed level read the engine can queue a color update. A
// further turn can replace that unsent intermediate color. The final level
// read still computes its own color. Never overtake power or another level.
pub(crate) fn wheel_slot_available(pending: Option<crate::Command>, endpoint: u16) -> bool {
    use crate::Command::*;
    pending.is_none() ||
        (matches!(endpoint, 1 | 2 | 4 | 5 | 7 | 8) &&
         matches!(pending, Some(Temperature(_) | Rgb(_))))
}

impl Policy {
    pub fn resume_bridge(self, passive:bool, direct_zigbee:bool)->bool {
        self.automatic && !self.read_only && !passive && direct_zigbee
    }

    pub fn permits_passive(&self, config: &crate::config::Config, local:u64, node:u64) -> bool {
        !self.read_only && self.single_matter_recovery && config.passive_valid(local,node)
    }

    pub fn new(action: u8, target_profile: u8, wheels: usize, single_matter: bool) -> Self {
        let automatic = action == 9 && target_profile == 1;
        Self {
            automatic,
            read_only: !(automatic || (action == 9 && wheels > 0)),
            // Like the Pi, count from the last complete read, independently
            // of transport deadlines and the maximum age for decisions.
            poll_ms: if automatic { 250 } else { 2000 },
            single_matter_recovery: action == 14 || (automatic && wheels == 0 && single_matter),
        }
    }
}

// A Busy report supplies a minimum in milliseconds. Use a short floor
// for zero and retain the conservative fallback for missing/malformed data.
// The lane's exponential retry backoff still applies after this minimum.
pub(crate) fn busy_delay_ms(node:u64, minimum:Option<u16>)->u64 {
    u64::from(minimum.unwrap_or(u16::MAX)).max(1000) + 1 + node % 500
}

// Yield for another level after the transport has acknowledged the previous
// one. Use the same freshness budget throughout the burst. A power command
// always needs the final observation before it can enter the lane.
pub(crate) fn burst_window(age:u64,fresh:u64,scroll:bool,trial:bool)->u64 {
    if scroll && !trial && age.saturating_add(1250)<fresh {350} else {0}
}

pub(crate) fn same_gesture(first:u16,next:u16)->bool {
    (1..=9).contains(&first) && (1..=9).contains(&next) &&
    (first==next || (first%3!=0 && next%3!=0 && (first-1)/3==(next-1)/3))
}

/// One pass over queued wheel reports. Reserve each unfinished target
/// in FIFO order, not the entire group. Completed targets never re-enter
/// this report, even after the corresponding transport reconnects.
#[derive(Default)]
pub(crate) struct Fanout {
    blocked: u16,
    owners: [u8; crate::MAX_LAMPS],
    waiting: usize,
}

impl Fanout {
    pub fn select(&mut self, event: crate::WheelEvent, remaining: &mut u16,
                  configured: u16, fresh: u16, ready: u16, age: u64) -> u16 {
        if !(1..=9).contains(&event.endpoint) || event.source >= crate::MAX_WHEELS {
            *remaining = 0;
            return 0;
        }
        let group = configured.count_ones() > 1;
        if age > 3000 || (group && age >= 500 && *remaining & configured != configured) {
            *remaining = 0;
        }
        *remaining &= configured & fresh;
        let power = event.endpoint % 3 == 0;
        let mut available = *remaining & ready & !self.blocked;
        // A single transport slot can coalesce a turn and its reversal.
        // Never overwrite another wheel, a button, or a different position.
        let owner = 1 + (event.source as u8) * 9 + (event.endpoint as u8 - 1);
        for (i, &prior) in self.owners.iter().enumerate() {
            if prior != 0 && (power || (prior-1)/9 != (owner-1)/9 ||
                !same_gesture(u16::from((prior-1)%9)+1, event.endpoint)) {
                available &= !(1 << i);
            }
        }
        // A button makes one common decision. Allow a normal in-flight
        // read to complete, but never wait out a failed transport's timeout.
        let send = if power && available != *remaining && age < 350 {
            0
        } else {
            available
        };
        if send != 0 {
            for (i, prior) in self.owners.iter_mut().enumerate() {
                if send & (1 << i) != 0 { *prior = owner; }
            }
            *remaining &= !send;
            if power { *remaining = 0; }
        }
        // Do not deliver old steps after an ACK stall. A fresh input
        // starts its own budget. Preserve order on every waiting lane.
        if group && age >= 500 { *remaining = 0; }
        if *remaining != 0 {
            self.waiting += 1;
            // Keep room for a full incoming Matter report (32 events).
            if self.waiting > 32 { *remaining = 0; }
        }
        self.blocked |= *remaining;
        send
    }
}

// A battery wheel behind a Thread border router may answer the first
// CASE request only after its prefix becomes routable. Avoid queuing the
// handshake on the default route while router advertisements are arriving.
// Bound this delay because a ULA may instead belong to the local WLAN.
pub(crate) fn route_wait_ms(wheel:bool,first_octet:u8,hint:i32)->u64 {
    match (wheel,first_octet&0xfe,hint) {
        // Include the extra router solicitation at 14 s and its response.
        (true,0xfc,..=0)=>25000,
        (_,_,..=-1)=>2500,
        _=>0,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{config::Config, matter_rgb_policy::Active, Command};

    #[test]
    fn slow_status_reply_does_not_hold_or_repeat_scroll_steps() {
        use alloc::{collections::VecDeque, vec};
        use core::{future::Future, task::{Context, Waker}};
        use core::cell::RefCell;
        let queue = RefCell::new(VecDeque::from([8]));
        let mut batch = vec![1, 1, 2];
        let mut cx = Context::from_waker(Waker::noop());
        let mut report = core::pin::pin!(async {
            assert!(release_scroll(&mut batch, &mut queue.borrow_mut(), 4, |e| Some(*e)));
            core::future::pending::<()>().await;
        });
        assert!(report.as_mut().poll(&mut cx).is_pending());
        assert_eq!(*queue.borrow(), [8, 1, 1, 2]);
        queue.borrow_mut().clear();
        assert!(report.as_mut().poll(&mut cx).is_pending());
        assert!(queue.borrow().is_empty());
    }

    #[test]
    fn retransmission_and_reversal_preserve_both_group_targets() {
        use alloc::{collections::VecDeque, vec};
        let config = Config::parse(br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"level"},{"id":"shelf","peer":{"type":"matter","node":"43"},"endpoint":1,"profile":"level"}],"wheels":[{"id":"dial","node":"20","positions":[{"dim":["desk","shelf"]},{},{}]}]}"#).unwrap();
        let mut engine=config.engine(5000);
        for slot in 0..2 {engine.observe(slot,true,100,crate::ColorProfile::BrightnessOnly,10);}
        let mut last=None;
        let mut queue=VecDeque::new();
        // Two steps up, then two down. Duplicate and older reports must
        // never increase the count, even if a status response timed out.
        for (number,endpoint,kind,count) in [(1,1,1,0),(2,1,5,2),(2,1,5,2),
            (3,1,6,2),(4,2,1,0),(1,1,1,0),(5,2,6,2)] {
            if !accept_number(&mut last,number) {continue;}
            let mut batch=vec![crate::WheelEvent{source:0,endpoint,kind,number,count,now_ms:10+number}];
            assert!(release_scroll(&mut batch,&mut queue,64,|e|Some(e.endpoint)));
        }
        assert_eq!(queue.len(),5);
        let mut levels=[vec![],vec![]];
        for e in queue {
            engine.event_at(e,700,|i,c|levels[i].push(c));
        }
        for lane in levels {
            assert_eq!(lane,[113,126,113,100].map(Command::Level));
        }
    }

    #[test]
    fn early_transfer_is_atomic_and_only_for_live_dim_inputs() {
        use alloc::{collections::VecDeque, vec};
        let mut queue = VecDeque::from([8]);
        for mut batch in [vec![], vec![1,3], vec![6], vec![9], vec![0], vec![10], vec![1,2,4,5]] {
            let before = batch.clone();
            assert!(!release_scroll(&mut batch, &mut queue, 4, |e| Some(*e)));
            assert_eq!(batch, before);
            assert_eq!(queue, [8]);
        }
        let mut batch = vec![1,2,4];
        assert!(!release_scroll(&mut batch, &mut queue, 4, |_| None));
        assert!(release_scroll(&mut batch, &mut queue, 4, |e| Some(*e)));
        assert!(!release_scroll(&mut batch, &mut queue, 4, |e| Some(*e)));
        assert_eq!(queue, [8,1,2,4]);
    }

    #[test]
    fn bridge_never_joins_an_observer_lab_or_gateway_only_session() {
        for action in [9,11,12,13,14] {
            for profile in [0,1,2,3] {
                for wheels in [0,2] {
                    let p=Policy::new(action,profile,wheels,false);
                    assert!(!p.resume_bridge(true,true));
                    assert!(!p.resume_bridge(false,false));
                    assert_eq!(p.resume_bridge(false,true),action==9 && profile==1);
                }
            }
        }
    }

    #[test]
    fn only_unrouted_ula_wheels_get_a_longer_startup_budget(){
        for first in [0xfc,0xfd] {
            assert_eq!(route_wait_ms(true,first,0),25000);
            assert_eq!(route_wait_ms(true,first,-1),25000);
            assert_eq!(route_wait_ms(true,first,1),0);
            assert_eq!(route_wait_ms(false,first,0),0);
            assert_eq!(route_wait_ms(false,first,-1),2500);
        }
        for first in [0xfe,0x20]{assert_eq!(route_wait_ms(true,first,0),0);}
    }

    #[test]
    fn burst_has_age_and_position_guards(){
        assert_eq!(burst_window(10,5000,true,false),350);
        for (age,scroll,trial) in [(4000,true,false),(0,false,false),(0,true,true),(u64::MAX,true,false)] {
            assert_eq!(burst_window(age,5000,scroll,trial),0);
        }
        for a in 1..=9 {
            for b in 1..=9 {
                assert_eq!(same_gesture(a,b),a==b || matches!((a,b),(1,2)|(2,1)|(4,5)|(5,4)|(7,8)|(8,7)));
            }
        }
        assert!(!same_gesture(0,0));
    }

    #[test]
    fn busy_wait_covers_all_wire_intervals_and_is_bounded(){
        for n in [0,1,499,500,u64::MAX] {
            for minimum in 0..=u16::MAX {
                let ms=busy_delay_ms(n,Some(minimum));
                assert!(ms>u64::from(minimum));
                assert!(ms<=u64::from(minimum).max(1000)+500);
            }
            assert_eq!(busy_delay_ms(n,None),busy_delay_ms(n,Some(u16::MAX)));
        }
        assert_ne!(busy_delay_ms(1,Some(5000)),busy_delay_ms(2,Some(5000)));
    }

    #[test]
    fn late_border_route_precedes_first_wheel_attempt(){
        // Simulate the controller polling while a second prefix arrives.
        let first=(0..=30000).step_by(50).find(|&elapsed| {
            let hint=if elapsed>=13500 {1} else {0};
            elapsed>=route_wait_ms(true,0xfd,hint)
        });
        assert_eq!(first,Some(13500));
    }

    #[test]
    fn urgent_input_wakes_next_executor_poll_without_spinning() {
        use core::{cell::Cell, future::Future, task::{Context, Waker}};
        let mut cx = Context::from_waker(Waker::noop());
        let queued = Cell::new(false);
        let mut wait = core::pin::pin!(idle_until(|| queued.get()));
        assert!(wait.as_mut().poll(&mut cx).is_pending());
        assert!(wait.as_mut().poll(&mut cx).is_pending());
        queued.set(true);
        assert!(wait.as_mut().poll(&mut cx).is_ready());
        let mut blocked = core::pin::pin!(idle_until(|| true));
        assert!(blocked.as_mut().poll(&mut cx).is_pending());
        assert!(blocked.as_mut().poll(&mut cx).is_ready());
    }

    #[test]
    fn only_scroll_can_supersede_unsent_color_and_final_read_retunes() {
        for endpoint in 1..=9 {
            assert!(wheel_slot_available(None,endpoint));
            for cmd in [Command::Power(true),Command::Level(42)] {
                assert!(!wheel_slot_available(Some(cmd),endpoint));
            }
            for cmd in [Command::Temperature(300),Command::Rgb([255,90,30])] {
                assert_eq!(wheel_slot_available(Some(cmd),endpoint),endpoint%3!=0);
            }
        }
        let config = Config::parse(br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[{"id":"dial","node":"20","positions":[{"dim":["desk"]},{},{}]}]}"#).unwrap();
        let mut engine=config.engine(5000);
        let ct=Active::Temperature(250).profile(250,450);
        assert_eq!(engine.observe(0,true,120,ct,0),None);
        let mut pending=engine.observe(0,true,100,ct,200);
        assert!(pending.is_some() && wheel_slot_available(pending,1));
        let first = crate::WheelEvent{source:0,endpoint:1,kind:1,number:1,count:0,now_ms:201};
        engine.event(first,|_,cmd| pending=Some(cmd));
        assert_eq!(pending,Some(Command::Level(113)));
        let mut final_color=engine.observe(0,true,113,ct,400);
        assert!(matches!(final_color,Some(Command::Rgb(_) | Command::Temperature(_))));
        let expected=final_color;
        // A trailing cumulative report with no new steps retains this color.
        engine.event(crate::WheelEvent{kind:6,count:1,number:2,now_ms:401,..first},|_,cmd| final_color=Some(cmd));
        assert_eq!(final_color,expected);
    }

    #[test]
    fn only_explicit_automation_or_existing_wheel_routing_can_write() {
        for action in 11..=14 {
            for flag in [0, 1, 2, 255] {
                for wheels in [0, 1] {
                    let policy = Policy::new(action, flag, wheels, true);
                    assert!(policy.read_only);
                    assert_eq!(policy.poll_ms, 2000);
                }
            }
        }
        for flag in [0, 2, 255] {
            assert!(Policy::new(9, flag, 0, true).read_only);
        }
        let auto = Policy::new(9, 1, 0, true);
        assert!(!auto.read_only && auto.single_matter_recovery);
        assert_eq!(auto.poll_ms, 250);
        assert!(!Policy::new(9, 1, 0, false).single_matter_recovery);
        for flag in [0, 1] {
            let routed = Policy::new(9, flag, 1, true);
            assert!(!routed.read_only && !routed.single_matter_recovery);
        }
    }

    #[test]
    fn passive_boot_preflight_rejects_lamp_and_mapped_wheel() {
        let single = br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[]}"#;
        let mapped = br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[{"id":"dial","node":"20","positions":[{"dim":["desk"]},{},{}]}]}"#;
        assert!(Config::parse(mapped).is_ok());
        let check=|data:&[u8],node|unsafe{crate::config::lh_config_passive_valid(data.as_ptr(),data.len(),10,node)};
        assert!(check(single,20));
        for node in [0,10,42,u64::MAX]{assert!(!check(single,node));}
        assert!(!check(mapped,20) && !check(mapped,30));
    }

    #[test]
    fn passive_listener_requires_a_distinct_node_and_no_mapped_wheel() {
        let mut config=Config::parse(br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[]}"#).unwrap();
        let active=Policy::new(9,1,0,true);
        assert!(active.permits_passive(&config,10,20));
        for node in [0,10,42,u64::MAX]{assert!(!active.permits_passive(&config,10,node));}
        assert!(!Policy::new(9,0,0,true).permits_passive(&config,10,20));
        assert!(!Policy::new(9,1,1,true).permits_passive(&config,10,20));
        config.lamps[0].enabled=false;
        assert!(!active.permits_passive(&config,10,20));
    }

    #[test]
    fn no_wheel_uses_pi_color_curve_and_reestablishes_a_baseline() {
        let config = Config::parse(br#"{"lamps":[{"id":"desk","peer":{"type":"matter","node":"42"},"endpoint":1,"profile":"rgb"}],"wheels":[],"colorProfile":{"gamma":2.0,"rgbSplit":0.5,"warmKelvin":2600,"brightKelvin":4200}}"#).unwrap();
        let mut engine = config.engine(5000);
        let ct = Active::Temperature(300).profile(250,450);
        let xy = Active::Xy(31000,22000).profile(250,450);
        let hs = Active::HueSaturation(60,140).profile(250,450);
        // Initial state, then a color-only change. Neither warrants a write.
        assert_eq!(engine.observe(0,true,180,ct,0), None);
        assert_eq!(engine.observe(0,true,180,xy,250), None);
        // A slow complete read is still usable even after several poll periods.
        assert_eq!(engine.observe(0,true,128,xy,3250), Some(Command::Temperature(385)));
        assert_eq!(engine.observe(0,true,128,Active::Temperature(385).profile(250,450),3500), None);
        assert!(matches!(engine.observe(0,true,127,ct,3750), Some(Command::Rgb(_))));
        assert_eq!(engine.observe(0,true,127,hs,4000), None);
        assert_eq!(engine.observe(0,true,254,hs,4250), Some(Command::Temperature(250)));
        engine.disconnect(0);
        assert_eq!(engine.observe(0,true,32,ct,4500), None);
        assert_eq!(engine.observe(0,true,254,ct,9501), None);
        assert_eq!(engine.observe(0,false,128,ct,9751), None);
        // Turning on counts as a change on the Pi, too.
        assert_eq!(engine.observe(0,true,128,ct,10001), Some(Command::Temperature(385)));
    }
}

#[cfg(test)]
mod fanout_tests {
    use super::*;
    use crate::{ColorProfile, Command, Engine, LampConfig, Position, WheelEvent};

    fn event(source:usize, endpoint:u16, number:u64) -> WheelEvent {
        WheelEvent { source, endpoint, number, now_ms:100 + number, kind:6, count:1 }
    }

    fn fixture() -> Engine {
        let mut engine=Engine::new(5000);
        for i in 0..4 {
            assert!(engine.configure_lamp(i,LampConfig{enabled:true,on_off_only:false}));
            engine.observe(i,true,100,ColorProfile::BrightnessOnly,10);
        }
        for source in 0..2 {
            let targets = if source==0 {7} else {8};
            assert!(engine.configure_wheel(source,[Position{dim:targets,power:targets};3]));
        }
        engine
    }

    #[test]
    fn offline_first_middle_last_keep_both_wheels_and_rejoin_without_replay() {
        use alloc::{collections::VecDeque,vec};
        for missing in 0..3 {
            let mut engine=fixture();
            engine.disconnect(missing);
            let fresh=15 & !(1<<missing);
            let mut last=[None;2];
            let mut queue=VecDeque::new();
            for number in 1..=12 {
                for source in 0..2 {
                    let ep=if number%2==1 {1} else {2};
                    let e=event(source,ep,number);
                    assert!(accept_number(&mut last[source],number));
                    assert!(!accept_number(&mut last[source],number));
                    assert!(release_scroll(&mut vec![e],&mut queue,64,|e|Some(e.endpoint)));
                }
                while let Some(e)=queue.pop_front() {
                    let mask=engine.targets(e.source,e.endpoint);
                    let mut left=u16::MAX;
                    let send=Fanout::default().select(e,&mut left,mask,fresh,fresh,0);
                    assert_eq!(left,0);
                    let mut delivered=0;
                    engine.event_for(e,e.now_ms,send,|i,c|{
                        assert_eq!(c,Command::Level(if e.endpoint==1 {113} else {100}));
                        delivered|=1<<i;
                    });
                    assert_eq!(delivered,if e.source==0 {7 & fresh} else {8});
                }
            }
            engine.observe(missing,true,50,ColorProfile::BrightnessOnly,114);
            let mut levels=[None;4];
            engine.event(event(0,1,15),|i,c|levels[i]=Some(c));
            for i in 0..3 {
                assert_eq!(levels[i],Some(Command::Level(if i==missing {63} else {113})));
            }
            assert_eq!(levels[3],None);
        }
    }

    #[test]
    fn pending_write_cannot_delay_other_lamps_or_replay_after_rejoin() {
        use core::{cell::Cell, future::{Future, poll_fn}, task::{Context, Poll, Waker}};
        let mut engine = fixture();
        let mut cx = Context::from_waker(Waker::noop());
        let now = &Cell::new(101);
        // All targets initially look fresh. The first write stays in flight
        // across multiple executor ticks until the simulated transport timeout.
        let mut stalled = None;
        let mut dispatch = |engine: &mut Engine, e: WheelEvent, left: &mut u16, online: bool| {
            let mut received = [None; 4];
            let mask = engine.targets(e.source, e.endpoint);
            let ready = if stalled.is_some() { mask & !1 } else { mask };
            let send = Fanout::default().select(e, left, mask, mask, ready, now.get() - e.now_ms);
            engine.event_for(e, now.get(), send, |slot, cmd| {
                if slot == 0 && !online {
                    let mut write = poll_fn(move |_| {
                        if now.get() < 1101 { Poll::Pending } else { Poll::Ready(Err::<(), _>(cmd)) }
                    });
                    assert!(core::pin::Pin::new(&mut write).poll(&mut cx).is_pending());
                    assert!(stalled.replace(write).is_none());
                } else {
                    assert!(received[slot].replace(cmd).is_none());
                }
            });
            let result = stalled.as_mut().map(|w| core::pin::Pin::new(w).poll(&mut cx));
            if matches!(result, Some(Poll::Ready(_))) { stalled = None; }
            (received, result)
        };
        let mut first = u16::MAX;
        let up = Some(Command::Level(113));
        let down = Some(Command::Level(100));
        let pending = Some(Poll::Pending);
        assert_eq!(dispatch(&mut engine, event(0, 1, 1), &mut first, false),
                   ([None, up, up, None], pending));
        assert_eq!(first, 0);
        let reverse = event(0, 2, 2);
        let mut left = u16::MAX;
        now.set(102);
        assert_eq!(dispatch(&mut engine, reverse, &mut left, false),
                   ([None, down, down, None], pending));
        assert_eq!(left, 1);
        now.set(602);
        assert_eq!(dispatch(&mut engine, reverse, &mut left, false), ([None; 4], pending));
        assert_eq!(left, 0);
        now.set(1101);
        assert_eq!(dispatch(&mut engine, reverse, &mut left, false),
                   ([None; 4], Some(Poll::Ready(Err(Command::Level(113))))));
        engine.disconnect(0);
        now.set(1102);
        engine.observe(0, true, 50, ColorProfile::BrightnessOnly, now.get());
        assert_eq!(dispatch(&mut engine, reverse, &mut left, true), ([None; 4], None));
        let next = WheelEvent { now_ms: now.get(), ..event(0, 1, 3) };
        let mut fresh = u16::MAX;
        assert_eq!(dispatch(&mut engine, next, &mut fresh, true),
                   ([Some(Command::Level(63)), up, up, None], None));
    }

    #[test]
    fn slow_ack_only_defers_its_own_steps_and_never_replays_completed_targets() {
        for slow in [1,2,4] {
            let mut engine=fixture();
            let mut waiting=[u16::MAX;4];
            let mut levels=[None;4];
            for (index,left) in waiting.iter_mut().enumerate() {
                let mut e=event(0,1,index as u64+1);
                e.kind=[1,5,5,6][index];
                e.count=[0,2,3,3][index];
                let send=Fanout::default().select(e,left,7,15,15 ^ slow,0);
                assert_eq!((send,*left),(7 ^ slow,slow));
                engine.event_for(e,e.now_ms,send,|i,c|levels[i]=Some(c));
            }
            let mut pass=Fanout::default();
            for (index,left) in waiting.iter_mut().enumerate() {
                let mut e=event(0,1,index as u64+1);
                e.kind=[1,5,5,6][index];
                e.count=[0,2,3,3][index];
                let send=pass.select(e,left,7,15,15,150);
                assert_eq!((send,*left),(slow,0));
                engine.event_for(e,260,send,|i,c|levels[i]=Some(c));
            }
            assert_eq!(levels,[Some(Command::Level(138)),Some(Command::Level(138)),Some(Command::Level(138)),None]);
        }
    }

    #[test]
    fn group_power_ignores_stale_on_and_does_not_wait_for_a_failed_write() {
        let mut engine=fixture();
        for i in [0,2] {engine.observe(i,false,80,ColorProfile::BrightnessOnly,100);}
        let mut left=u16::MAX;
        let e=event(0,3,1);
        assert_eq!(Fanout::default().select(e,&mut left,7,7,5,349),0);
        let send=Fanout::default().select(e,&mut left,7,7,5,350);
        assert_eq!((send,left),(5,0));
        let mut commands=[None;4];
        engine.event_for(e,451,send,|i,c|commands[i]=Some(c));
        assert_eq!(commands,[Some(Command::Power(true)),None,Some(Command::Power(true)),None]);
        engine.event(e,|_,_|panic!("duplicate"));
        engine.event(event(0,3,5010),|_,_|panic!("all stale"));
    }

    #[test]
    fn blocked_lane_reserves_order_but_not_other_wheel_or_entire_queue() {
        let mut pass=Fanout::default();
        let mut left=u16::MAX;
        let e=event(0,1,1);
        assert_eq!(pass.select(e,&mut left,7,15,13,0),5);
        let mut behind = u16::MAX;
        assert_eq!(pass.select(e,&mut behind,2,15,15,0),0);
        let mut independent = u16::MAX;
        assert_eq!(pass.select(event(1,1,1),&mut independent,8,15,15,0),8);
        let mut overlapping = u16::MAX;
        assert_eq!(pass.select(event(1,1,2),&mut overlapping,5,15,15,0),0);
        assert_eq!(Fanout::default().select(e,&mut left,7,15,15,501),0);
        assert_eq!(left,0);
        let mut pass=Fanout::default();
        let mut queued=0;
        for n in 1..=64 {
            let mut left=u16::MAX;
            assert_eq!(pass.select(event(0,1,n),&mut left,7,15,0,10),0);
            queued+=usize::from(left!=0);
        }
        assert_eq!(queued,32);
        let mut other=u16::MAX;
        assert_eq!(pass.select(event(1,1,1),&mut other,8,15,8,10),8);
        assert_eq!(other,0);
    }
}
