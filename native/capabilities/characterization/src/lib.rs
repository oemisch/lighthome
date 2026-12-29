//! Host-only test harness; not included in either production controller.
#[cfg(test)]
mod tests {
    use lighthome_capabilities::{Action, Capability};
    use lighthome_embedded::{
        Engine, LampConfig, Position,
        config::{Config, Profile},
    };
    use serde_json::{Value, json};

    fn topology(lamps: Vec<Value>, dim: Vec<&str>, power: Vec<&str>) -> Value {
        json!({"lamps": lamps, "wheels": [{"id":"wheel", "node":"90",
            "positions":[{"dim":dim,"power":power},{},{}]}]})
    }

    fn lamp(id: &str, profile: &str, node: &str, enabled: Option<bool>) -> Value {
        let mut v = json!({"id":id,"peer":{"type":"matter","node":node},
                           "endpoint":1,"profile":profile});
        if let Some(enabled) = enabled {
            v["enabled"] = json!(enabled);
        }
        v
    }

    fn parse(value: Value) -> Result<Config, &'static str> {
        Config::parse(&serde_json::to_vec(&value).unwrap())
    }

    #[test]
    fn group_power_matches_embedded_dispatch_with_disabled_and_missing_members() {
        use lighthome_embedded::{ColorProfile, Command, WheelEvent};
        let config = parse(topology(
            vec![
                lamp("white", "white", "42", Some(true)),
                lamp("disabled", "rgb", "43", Some(false)),
                lamp("outlet", "outlet", "44", Some(true)),
            ],
            vec![],
            vec!["white", "disabled", "outlet"],
        ))
        .unwrap();
        for left in [None, Some(false), Some(true)] {
            for right in [None, Some(false), Some(true)] {
                let mut engine = config.engine(1000);
                for (slot, state) in [(0, left), (2, right)] {
                    if let Some(on) = state {
                        engine.observe(slot, on, 120, ColorProfile::BrightnessOnly, 10);
                    }
                }
                let mut actual = Vec::new();
                engine.event(
                    WheelEvent {
                        source: 0,
                        endpoint: 3,
                        kind: 6,
                        number: 1,
                        count: 1,
                        now_ms: 11,
                    },
                    |slot, command| actual.push((slot, command)),
                );
                let expected = match lighthome_capabilities::group_power([left, right]) {
                    Some(on) => vec![(0, Command::Power(on)), (2, Command::Power(on))],
                    None => vec![],
                };
                assert_eq!(actual, expected, "left={left:?} right={right:?}");
            }
        }
    }

    #[test]
    fn esp_parser_and_engine_match_matrix() {
        for profile in ["outlet", "level", "white", "rgb"] {
            for enabled in [None, Some(false), Some(true)] {
                for action in [Action::Dim, Action::Power] {
                    let (dim, power) = match action {
                        Action::Dim => (vec!["fixture"], vec![]),
                        Action::Power => (vec![], vec!["fixture"]),
                    };
                    let capability = Capability::from_on_off_only(profile == "outlet");
                    let parsed = parse(topology(
                        vec![lamp("fixture", profile, "42", enabled)],
                        dim,
                        power,
                    ));
                    assert_eq!(
                        parsed.is_ok(),
                        capability.supports(action),
                        "{profile} {enabled:?} {action:?}"
                    );
                    if let Ok(config) = parsed {
                        assert_eq!(config.lamps[0].enabled, enabled.unwrap_or(true));
                        assert_eq!(
                            config.lamps[0].profile == Profile::Outlet,
                            profile == "outlet"
                        );
                        let engine = config.engine(1000);
                        let endpoint = if action == Action::Power { 3 } else { 1 };
                        assert_eq!(
                            engine.targets(0, endpoint) != 0,
                            capability.eligible(action, enabled.unwrap_or(true))
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn esp_mixed_groups_exclude_disabled_at_runtime_not_validation() {
        let config = parse(topology(
            vec![
                lamp("white", "white", "42", Some(true)),
                lamp("outlet", "outlet", "43", Some(true)),
                lamp("disabled", "rgb", "44", Some(false)),
            ],
            vec!["white", "disabled"],
            vec!["white", "outlet", "disabled"],
        ))
        .unwrap();
        assert_eq!(config.wheels[0].positions[0].dim, 0b101);
        assert_eq!(config.wheels[0].positions[0].power, 0b111);
        let engine = config.engine(1000);
        assert_eq!(engine.targets(0, 1), 0b001);
        assert_eq!(engine.targets(0, 3), 0b011);
    }

    #[test]
    fn esp_dim_dispatch_skips_disabled_slots_in_both_directions() {
        use lighthome_embedded::{ColorProfile, Command, WheelEvent};
        for active in [0, 1] {
            let config = parse(topology(
                vec![
                    lamp("first", "level", "42", Some(active == 0)),
                    lamp("second", "level", "43", Some(active == 1)),
                ],
                vec!["first", "second"],
                vec![],
            ))
            .unwrap();
            for endpoint in [1, 2] {
                let mut engine = config.engine(1000);
                for slot in 0..2 {
                    engine.observe(slot, true, 100, ColorProfile::BrightnessOnly, 10);
                }
                assert_eq!(engine.targets(0, endpoint), 1 << active);
                let mut actual = Vec::new();
                engine.event(
                    WheelEvent {
                        source: 0,
                        endpoint,
                        kind: 1,
                        number: 1,
                        count: 1,
                        now_ms: 11,
                    },
                    |slot, command| actual.push((slot, command)),
                );
                assert!(
                    matches!(actual.as_slice(), [(slot, Command::Level(_))] if *slot == active)
                );
            }
        }
    }

    #[test]
    fn esp_engine_rejects_disabled_outlet_as_dim_target_and_unknown_slot() {
        let mut engine = Engine::new(1000);
        assert!(engine.configure_lamp(
            0,
            LampConfig {
                enabled: false,
                on_off_only: true
            }
        ));
        assert!(!engine.configure_wheel(0, [Position { dim: 1, power: 0 }; 3]));
        assert!(!engine.configure_wheel(0, [Position { dim: 0, power: 2 }; 3]));
        assert!(engine.configure_wheel(0, [Position { dim: 0, power: 1 }; 3]));
        assert_eq!(engine.targets(0, 3), 0);
    }
}
