//! An opt-in local rule for a sender observed using the reserved group zero.
//! The transport authenticates the frame and resolves the sender through
//! the selected parent. Only fresh observations can authorize a write.

#[derive(Clone, Copy, Debug)]
pub struct Source {
    pub ieee: [u8; 8],
    pub endpoint: u8,
    pub seconds: u16,
}

#[derive(Default)]
pub(crate) struct Timer {
    until: Option<u64>,
    pending: Option<u64>,
}

impl Timer {
    pub fn motion(&mut self, now: u64, seconds: u16) {
        let until = now.saturating_add(u64::from(seconds) * 1000);
        if self.until.is_some() {
            self.until = Some(until);
        } else {
            self.pending = Some(now);
        }
    }

    pub fn decide(&mut self, now: u64, seconds: u16, on: bool) -> Option<bool> {
        if let Some(deadline) = self.until {
            if !on {
                // A manual off cancels the lease.
                self.until = None;
            } else if now >= deadline {
                self.until = None;
                return Some(false);
            }
        }
        if let Some(stamp) = self.pending.take() {
            if !on && now.saturating_sub(stamp) <= 3000 {
                self.until = Some(stamp.saturating_add(u64::from(seconds) * 1000));
                return Some(true);
            }
        }
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn motion_extends_without_a_second_write() {
        let mut timer = Timer::default();
        timer.motion(0, 180);
        assert_eq!(timer.decide(10, 180, false), Some(true));
        timer.motion(120000, 180);
        assert_eq!(timer.decide(120010, 180, true), None);
        assert_eq!(timer.decide(180000, 180, true), None);
        assert_eq!(timer.decide(299999, 180, true), None);
        assert_eq!(timer.decide(300000, 180, true), Some(false));
        assert_eq!(timer.decide(300010, 180, true), None);
    }
    #[test]
    fn respect_manual_light_and_drop_delayed_inputs() {
        let mut timer = Timer::default();
        timer.motion(0, 45);
        assert_eq!(timer.decide(10, 45, true), None);
        assert_eq!(timer.decide(45000, 45, true), None);
        timer.motion(50000, 45);
        assert_eq!(timer.decide(54000, 45, false), None);
        timer.motion(55000, 45);
        assert_eq!(timer.decide(55001, 45, false), Some(true));
        assert_eq!(timer.decide(60000, 45, false), None);
        assert_eq!(timer.decide(100000, 45, true), None);
    }
}

#[cfg(test)]
mod config_tests {
    use crate::config::Config;

    #[test]
    fn receiver_is_bound_to_a_single_direct_light_with_a_distinct_sender() {
        let lamp = r#"{"id":"test","peer":{"type":"zigbee","ieee":"0000000000000001"},"endpoint":1,"profile":"white","motionGroupZero":{"ieee":"0000000000000002","endpoint":1,"timeoutSeconds":180}}"#;
        let config = |entries: &str| Config::parse(format!(r#"{{"lamps":[{entries}],"wheels":[]}}"#).as_bytes());
        let sensor=config(lamp).unwrap().lamps[0].motion.unwrap();
        assert_eq!((sensor.ieee[0],sensor.endpoint,sensor.seconds),(2,1,180));
        for change in [
            lamp.replace("0000000000000002","0000000000000001"),
            lamp.replace("white","outlet"),
            lamp.replace("180","0"),
            lamp.replace("180","3601"),
            lamp.replace("endpoint\":1","endpoint\":241"),
            lamp.replace("zigbee","matter").replace("\"ieee\":\"0000000000000001\"","\"node\":\"1\""),
            format!("{lamp},{}",lamp.replace("test","other").replace("0000000000000001","0000000000000003")),
        ] { assert!(config(&change).is_err()); }
    }
}
