use badlicht::{ColorCurve, ColorProfile, Command, Controller};
use std::io::{self, BufRead, Write};

fn parse_on(value: &str) -> Result<bool, ()> {
    match value {
        "1" => Ok(true),
        "0" => Ok(false),
        _ => Err(()),
    }
}

fn parse_color(values: &[&str]) -> Result<Option<[u8; 3]>, ()> {
    match values {
        ["-"] => Ok(None),
        [r, g, b] => Ok(Some([
            r.parse().map_err(|_| ())?,
            g.parse().map_err(|_| ())?,
            b.parse().map_err(|_| ())?,
        ])),
        _ => Err(()),
    }
}

fn handle(line: &str, controller: &mut Controller) -> Result<Option<Command>, ()> {
    let words: Vec<_> = line.split_whitespace().collect();
    match words.as_slice() {
        ["profile", warm, bright, gamma, split, low_r, low_g, low_b, mid_r, mid_g, mid_b, high_r, high_g, high_b] => {
            let low = parse_color(&[low_r, low_g, low_b])?.ok_or(())?;
            let mid = parse_color(&[mid_r, mid_g, mid_b])?.ok_or(())?;
            let high = parse_color(&[high_r, high_g, high_b])?.ok_or(())?;
            let curve = ColorCurve::new(
                warm.parse().map_err(|_| ())?,
                bright.parse().map_err(|_| ())?,
                gamma.parse().map_err(|_| ())?,
                split.parse().map_err(|_| ())?,
                [low, mid, high],
            ).ok_or(())?;
            controller.set_color_curve(curve);
            Ok(None)
        }
        ["lamp", on, level, mired] => {
            Ok(controller.observe(
                parse_on(on)?,
                level.parse().map_err(|_| ())?,
                mired.parse().map_err(|_| ())?,
            ))
        }
        ["lamp", on, level, mired, mode, min, max, color @ ..] => {
            let mired = mired.parse().map_err(|_| ())?;
            let min = min.parse().map_err(|_| ())?;
            let max = max.parse().map_err(|_| ())?;
            let profile = match *mode {
                "level" => ColorProfile::BrightnessOnly,
                "ct" => ColorProfile::White { mired, min, max },
                "rgb" => ColorProfile::Sunset {
                    white: (min != 0 && max != 0).then_some((mired, min, max)),
                    rgb: parse_color(color)?,
                },
                _ => return Err(()),
            };
            Ok(controller.observe_with_profile(
                parse_on(on)?,
                level.parse().map_err(|_| ())?,
                profile,
            ))
        }
        ["wheel", ep, kind, event, time, count] => Ok(controller.event(
            ep.parse().map_err(|_| ())?,
            kind.parse().map_err(|_| ())?,
            event.parse().map_err(|_| ())?,
            time.parse().map_err(|_| ())?,
            count.parse().map_err(|_| ())?,
        )),
        ["wheel", source, ep, kind, event, time, count] => Ok(controller.event_from(
            source.parse().map_err(|_| ())?,
            ep.parse().map_err(|_| ())?,
            kind.parse().map_err(|_| ())?,
            event.parse().map_err(|_| ())?,
            time.parse().map_err(|_| ())?,
            count.parse().map_err(|_| ())?,
        )),
        ["disconnect"] => {
            controller.disconnect();
            Ok(None)
        }
        ["wheel-disconnect"] => {
            controller.reset_wheel();
            Ok(None)
        }
        ["wheel-disconnect", source] => {
            controller.reset_wheel_source(source.parse().map_err(|_| ())?);
            Ok(None)
        }
        ["group-toggle", first, second, rest @ ..] => {
            let mut any_on = parse_on(first)? | parse_on(second)?;
            for entry in rest {
                any_on |= parse_on(entry)?;
            }
            Ok(Some(Command::Power(!any_on)))
        }
        ["request-power", on] => Ok(controller.request_power(parse_on(on)?)),
        ["ping"] => Ok(None),
        _ => Err(()),
    }
}

fn main() -> io::Result<()> {
    let mut controller = Controller::default();
    let mut output = io::stdout().lock();
    for line in io::stdin().lock().lines() {
        match handle(&line?, &mut controller) {
            Ok(Some(Command::Power(on))) => writeln!(output, "power {}", u8::from(on))?,
            Ok(Some(Command::Level(value))) => writeln!(output, "level {value}")?,
            Ok(Some(Command::Temperature(value))) => writeln!(output, "temperature {value}")?,
            Ok(Some(Command::Rgb([r, g, b]))) => writeln!(output, "rgb {r} {g} {b}")?,
            Ok(None) => writeln!(output, "ok")?,
            Err(()) => writeln!(output, "error")?,
        }
        output.flush()?;
    }
    Ok(())
}


#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn profile_command_changes_only_future_lamp_observations() {
        let mut controller = Controller::default();
        assert_eq!(handle("lamp 1 50 400", &mut controller), Ok(None));
        let profile = "profile 2400 4100 0.8 0.7 12 23 34 45 56 67 78 89 90";
        assert_eq!(handle(profile, &mut controller), Ok(None));
        assert_eq!(handle("lamp 1 50 399", &mut controller), Ok(None));
        assert_eq!(handle("lamp 1 254 400", &mut controller), Ok(Some(Command::Temperature(244))));
        assert_eq!(handle("lamp 1 2 0 rgb 0 0 -", &mut controller), Ok(Some(Command::Rgb([12, 23, 34]))));
    }

    #[test]
    fn invalid_profile_command_leaves_the_previous_curve_in_place() {
        let mut controller = Controller::default();
        let colors = "10 20 30 40 50 60 70 80 90";
        let profile = |head| format!("profile {head} {colors}");
        assert_eq!(handle(&profile("2000 4000 3 0.8"), &mut controller), Ok(None));
        for head in [
            "999 4000 1.2 0.4", "3000 1000 1.2 0.4", "0 6501 1.2 0.4",
            "2200 3000 NaN 0.4", "2200 3000 0.09 0.4", "2200 3000 5.01 0.4",
            "2200 3000 1.2 inf", "2200 3000 1.2 0.049", "2200 3000 1.2 0.951",
        ] {
            assert_eq!(handle(&profile(head), &mut controller), Err(()), "{head}");
        }
        assert_eq!(handle("profile 2200 3000 1.2 0.4 256 20 30 40 50 60 70 80 90", &mut controller), Err(()));
        assert_eq!(handle("profile 2200 3000 1.2 0.4 10 20 30 40 50 60 70 80", &mut controller), Err(()));
        assert_eq!(handle("profile 2200 3000 1.2 0.4 10 20 30 0 0 0 70 80 90", &mut controller), Err(()));
        assert_eq!(handle("lamp 0 35 400", &mut controller), Ok(None));
        assert_eq!(handle("lamp 1 254 400", &mut controller), Ok(Some(Command::Temperature(250))));
    }
}
