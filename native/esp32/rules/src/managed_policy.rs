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
