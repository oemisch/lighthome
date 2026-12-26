use badlicht::{ColorProfile, Command, Controller};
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
