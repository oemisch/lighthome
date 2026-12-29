//! Target capabilities and power decisions, independent of transport and storage.
#![no_std]

/// The two actions understood by wheel target configuration.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Action {
    Power,
    Dim,
}

/// A configured target's capabilities, not a claim about a discovered device.
/// Color capabilities are intentionally outside this first extraction.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Capability {
    PowerOnly,
    Dimmable,
}

impl Capability {
    /// Both Linux's `on_off_only` and ESP's outlet profile project to this flag.
    pub const fn from_on_off_only(on_off_only: bool) -> Self {
        if on_off_only {
            Self::PowerOnly
        } else {
            Self::Dimmable
        }
    }

    /// Whether a configured assignment is valid, even for an inactive target.
    pub const fn supports(self, action: Action) -> bool {
        matches!(action, Action::Power) || matches!(self, Self::Dimmable)
    }

    /// Whether an assigned target is eligible for dispatch, before checking
    /// observed state, readiness, transport availability and freshness.
    pub const fn eligible(self, action: Action, enabled: bool) -> bool {
        enabled && self.supports(action)
    }
}

/// Decide a group toggle from eligible members only. Adapters supply one
/// observation per member, using None for unavailable or invalid state.
/// Single targets use their own gesture path. Never short-circuit on an
/// "on" observation because a later member may be unavailable.
pub fn group_power(states: impl IntoIterator<Item = Option<bool>>) -> Option<bool> {
    let mut members = 0usize;
    let mut any_on = false;
    for state in states {
        any_on |= state?;
        members += 1;
    }
    (members >= 2).then_some(!any_on)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_complete_groups_toggle() {
        assert_eq!(group_power([]), None);
        assert_eq!(group_power([Some(false)]), None);
        assert_eq!(group_power([Some(true), None]), None);
        assert_eq!(group_power([Some(true), Some(false), None]), None);
        assert_eq!(group_power([Some(false); 64]), Some(true));
        assert_eq!(
            group_power([Some(false), Some(false), Some(true)]),
            Some(false)
        );
    }

    #[test]
    fn complete_capability_and_enablement_matrix() {
        for (on_off_only, action, supported) in [
            (false, Action::Power, true),
            (false, Action::Dim, true),
            (true, Action::Power, true),
            (true, Action::Dim, false),
        ] {
            let capability = Capability::from_on_off_only(on_off_only);
            assert_eq!(capability.supports(action), supported);
            assert_eq!(capability.eligible(action, true), supported);
            assert!(!capability.eligible(action, false));
            assert_eq!(
                capability,
                if on_off_only {
                    Capability::PowerOnly
                } else {
                    Capability::Dimmable
                }
            );
        }
    }
}
