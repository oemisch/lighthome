//! A temporary route for an already subscribed single-lamp observer.
//! A trial never participates in saved configuration or peer registration.
use crate::Position;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct Permit {
    pub node: u64,
    pub position: u8,
    pub generation: u32,
}

impl Permit {
    pub fn for_event(node: u64, endpoint: u16, current: impl FnOnce(u8) -> u32) -> Option<Self> {
        if !(1..=9).contains(&endpoint) || node == 0 {
            return None;
        }
        let position = ((endpoint - 1) / 3 + 1) as u8;
        let generation = current(position);
        (generation != 0).then_some(Self {
            node,
            position,
            generation,
        })
    }

    pub fn positions(self) -> [Position; 3] {
        let mut positions = [Position::default(); 3];
        positions[usize::from(self.position - 1)] = Position { dim: 1, power: 1 };
        positions
    }

    pub fn current(self, token: u32, stamp: u64, now: u64) -> bool {
        token == self.generation && now >= stamp && now - stamp <= 3000
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{ColorProfile, Command, Engine, LampConfig, WheelEvent};

    #[test]
    fn trial_is_bound_to_the_armed_position_and_generation() {
        for endpoint in 0..=10 {
            let permit = Permit::for_event(42, endpoint, |p| if p == 3 { 7 } else { 0 });
            assert_eq!(permit.is_some(), (7..=9).contains(&endpoint));
        }
        assert!(Permit::for_event(42, 7, |_| 0).is_none());
        let permit = Permit::for_event(42, 7, |_| 7).unwrap();
        assert!(permit.current(7, 100, 3100));
        assert!(!permit.current(7, 100, 3101));
        assert!(!permit.current(7, 100, 99));
        assert!(!permit.current(0, 100, 101));
        assert!(!permit.current(8, 100, 101));
    }

    #[test]
    fn trial_uses_normal_engine_and_only_one_position_on_one_lamp() {
        let mut engine = Engine::new(5000);
        for i in 0..2 {
            assert!(engine.configure_lamp(
                i,
                LampConfig {
                    enabled: true,
                    on_off_only: false
                }
            ));
            engine.observe(i, true, 100, ColorProfile::BrightnessOnly, 0);
        }
        let permit = Permit::for_event(42, 7, |_| 1).unwrap();
        assert!(engine.configure_wheel(0, permit.positions()));
        for ep in 1..=9 {
            let mut result = None;
            engine.event(
                WheelEvent {
                    source: 0,
                    endpoint: ep,
                    kind: 6,
                    count: 1,
                    number: ep as u64,
                    now_ms: 100,
                },
                |slot, cmd| {
                    assert_eq!(slot, 0);
                    result = Some(cmd)
                },
            );
            assert_eq!(
                result,
                match ep {
                    7 => Some(Command::Level(113)),
                    8 => Some(Command::Level(100)),
                    9 => Some(Command::Power(false)),
                    _ => None,
                }
            );
        }
    }
}
