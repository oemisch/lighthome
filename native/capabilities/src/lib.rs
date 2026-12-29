//! Configured power/dimming policy, independent of discovery and live state.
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

#[cfg(test)]
mod tests {
    use super::*;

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
