//! Bounds and mode validation shared by the radio adapter and Matter probe.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Target {
    Xy(u16, u16),
    Temperature(u16),
}

#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct Reading {
    pub x: u16,
    pub y: u16,
    pub mode: u8,
    pub on: bool,
    pub mired: u16,
    pub min: u16,
    pub max: u16,
}
impl Reading {
    pub fn supports_ct(self) -> bool {
        self.min > 0 && self.min <= self.max && self.max <= 65279
    }
    pub fn accepts(self, target: Target, xy: bool) -> bool {
        match target {
            Target::Xy(x, y) => {
                xy && (x != 0 || y != 0)
                    && x <= 65279
                    && y <= 65279
                    && u32::from(x) + u32::from(y) <= 65536
            }
            Target::Temperature(t) => self.supports_ct() && (self.min..=self.max).contains(&t),
        }
    }
    pub fn active(self, xy: bool) -> Option<Target> {
        if (self.min != 0 || self.max != 0) && !self.supports_ct() {
            return None;
        }
        let target = match self.mode {
            1 if self.mired == 0 => Target::Xy(self.x, self.y),
            2 => Target::Temperature(self.mired),
            _ => return None,
        };
        self.accepts(target, xy).then_some(target)
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn mode_and_temperature_capability_are_independent() {
        let mut r = Reading {
            x: 12000,
            y: 25500,
            mode: 1,
            ..Default::default()
        };
        assert_eq!(r.active(true), Some(Target::Xy(12000, 25500)));
        assert_eq!(r.active(false), None);
        assert!(!r.accepts(Target::Temperature(310), true));
        r.min = 211;
        assert_eq!(r.active(true), None);
        r.max = 413;
        assert!(r.accepts(Target::Temperature(211), true));
        assert!(!r.accepts(Target::Temperature(414), true));
        r.mired = 310;
        assert_eq!(r.active(true), None);
        r.mode = 2;
        assert_eq!(r.active(true), Some(Target::Temperature(310)));
        r.mode = 0;
        assert_eq!(r.active(true), None);
    }
    #[test]
    fn reject_impossible_xy_without_overflow() {
        let r = Reading::default();
        for (x, y) in [
            (0, 0),
            (65280, 1),
            (1, 65280),
            (33000, 33000),
            (65535, 65535),
        ] {
            assert!(!r.accepts(Target::Xy(x, y), true));
        }
        assert!(r.accepts(Target::Xy(32768, 32768), true));
    }
}
