//! Revision-scoped, RAM-only intent. Admin never touches the Matter task's
//! node or store. The owner drops every request when the route stops.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum Phase {
    Inactive = 0,
    Starting = 1,
    Ready = 2,
    Queued = 3,
    Preparing = 4,
    Open = 5,
    Joining = 6,
    Active = 7,
    Closing = 8,
    Failed = 9,
}
use Phase::*;

#[derive(Clone, Copy)]
struct Control {
    revision: u64,
    phase: Phase,
    until: u64,
}
impl Control {
    const OFF: Self = Self {
        revision: 0,
        phase: Inactive,
        until: 0,
    };
    fn request(&mut self, revision: u64, op: u8, now: u64) -> Option<Phase> {
        if revision == 0 || (self.revision != revision && self.phase != Inactive) {
            return None;
        }
        match (op, self.phase) {
            (14, _) => {}
            (15, Ready) => {
                self.until = now.checked_add(15_000)?;
                self.phase = Queued;
            }
            (16, Queued | Preparing | Open) => self.phase = Closing,
            _ => return None,
        }
        Some(self.phase)
    }
    fn claim(&mut self, now: u64) -> bool {
        match self.phase {
            Queued if now < self.until => {
                self.phase = Preparing;
                true
            }
            Queued | Closing => {
                self.phase = Ready;
                false
            }
            _ => false,
        }
    }
    fn can_open(&self, now: u64) -> bool {
        self.phase == Preparing && now < self.until
    }
    fn observed(&mut self, open: bool, armed: bool, fabric: bool) -> bool {
        // AddNOC alone is provisional. Do not interrupt an active fail-safe
        // or a later multi-admin window opened by an existing commissioner.
        if self.phase == Closing && open && !armed && !fabric {
            return true;
        }
        self.phase = if armed || (fabric && open) {
            Joining
        } else if fabric {
            Active
        } else if open {
            Open
        } else {
            Starting
        };
        false
    }
}

#[cfg(feature = "matter-firmware")]
mod board {
    use super::*;
    use core::cell::Cell;
    use critical_section::Mutex;
    use embassy_time::{Instant, Timer};
    static STATE: Mutex<Cell<Control>> = Mutex::new(Cell::new(Control::OFF));
    fn access<R>(f: impl FnOnce(&mut Control) -> R) -> R {
        critical_section::with(|cs| {
            let cell = STATE.borrow(cs);
            let mut s = cell.get();
            let result = f(&mut s);
            cell.set(s);
            result
        })
    }
    fn now() -> u64 {
        Instant::now().as_millis()
    }
    #[unsafe(no_mangle)]
    pub extern "C" fn lh_bridge_control(revision: u64, op: u8) -> i32 {
        let at = now();
        access(|s| s.request(revision, op, at)).map_or(-1, |p| p as i32)
    }
    pub(crate) struct Owner(());
    impl Owner {
        pub fn begin(revision: u64) -> Option<Self> {
            access(|s| {
                if revision == 0 || s.revision != 0 {
                    return None;
                }
                *s = Control {
                    revision,
                    phase: Starting,
                    until: 0,
                };
                Some(Self(()))
            })
        }
    }
    impl Drop for Owner {
        fn drop(&mut self) {
            access(|s| *s = Control::OFF);
        }
    }
    pub(crate) fn set(phase: Phase) {
        access(|s| s.phase = phase);
    }
    pub(crate) async fn wait() {
        set(Ready);
        loop {
            Timer::after_millis(100).await;
            let at = now();
            if access(|s| s.claim(at)) {
                return;
            }
        }
    }
    pub(crate) fn can_open() -> bool {
        let at = now();
        access(|s| s.can_open(at))
    }
    pub(crate) fn observe(open: bool, armed: bool, fabric: bool) -> bool {
        access(|s| s.observed(open, armed, fabric))
    }
}
#[cfg(feature = "matter-firmware")]
pub(crate) use board::*;

#[cfg(test)]
mod tests {
    use super::*;
    fn ready() -> Control {
        Control {
            revision: 7,
            phase: Ready,
            until: 0,
        }
    }
    #[test]
    fn only_a_fresh_revision_bound_intent_can_open() {
        let mut s = ready();
        let mut off = Control::OFF;
        assert_eq!(off.request(7, 14, 0), Some(Inactive));
        assert_eq!(off.request(7, 15, 0), None);
        for rev in [0, 6, 8] {
            assert_eq!(s.request(rev, 15, 1), None);
        }
        assert_eq!(s.request(7, 15, 10), Some(Queued));
        assert_eq!(s.request(7, 15, 11), None);
        assert!(s.claim(12));
        assert!(!s.claim(13));
        assert!(s.can_open(15_009));
        assert!(!s.can_open(15_010));
        assert!(!s.observed(true, false, false));
        assert_eq!(s.phase, Open);
        assert_eq!(s.request(7, 15, 14), None);
        assert!(!s.observed(true, true, true));
        assert_eq!(s.phase, Joining);
        assert!(!s.observed(false, false, true));
        assert_eq!(s.phase, Active);
        assert_eq!(s.request(7, 15, 15), None);
        assert_eq!(s.request(7, 16, 15), None);
    }
    #[test]
    fn cancel_does_not_close_a_commissioners_window_or_abort_add_noc() {
        for phase in [Queued, Preparing, Open] {
            let mut s = Control { phase, ..ready() };
            assert_eq!(s.request(7, 16, 0), Some(Closing));
            assert!(!s.can_open(1));
            assert!(s.observed(true, false, false));
            assert!(!s.observed(true, true, true));
            assert_eq!(s.phase, Joining);
            assert_eq!(s.request(7, 16, 2), None);
            assert!(!s.observed(true, false, true));
            assert_eq!(s.phase, Joining);
            assert!(!s.observed(false, false, true));
            assert_eq!(s.phase, Active);
        }
    }
    #[test]
    fn delayed_commands_expire_and_a_new_boot_has_no_grant() {
        let mut s = ready();
        assert_eq!(s.request(7, 15, 0), Some(Queued));
        assert!(!s.claim(15_000));
        assert_eq!(s.phase, Ready);
        assert_eq!(s.request(7, 15, 16_000), Some(Queued));
        assert_eq!(s.request(7, 16, 16_001), Some(Closing));
        assert!(!s.claim(16_002));
        assert!(!Control::OFF.can_open(1));
        for phase in [Starting, Failed, Inactive, Active, Joining, Closing] {
            assert_eq!(Control { phase, ..ready() }.request(7, 15, 0), None);
        }
    }
}
