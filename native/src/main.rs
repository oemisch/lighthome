#[cfg(feature = "service")]
mod discovery;
#[cfg(feature = "service")]
mod gateway_service;
#[cfg(feature = "service")]
mod health;
mod matter;
#[cfg(feature = "service")]
mod matter_service;
#[cfg(feature = "service")]
mod service;
#[cfg(feature = "service")]
mod wheel;
use embassy_time_queue_utils as _;

use std::fs::{File, OpenOptions};
use std::io::{self, IsTerminal, Read, Write};
use std::net::SocketAddr;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::process::ExitCode;
use zeroize::Zeroizing;

const MAX_EXPORT: u64 = 65_536;

fn read_export(source: impl Read) -> Result<Zeroizing<Vec<u8>>, &'static str> {
    let mut json = Zeroizing::new(Vec::new());
    source
        .take(MAX_EXPORT + 1)
        .read_to_end(&mut json)
        .map_err(|_| "could not read fabric export")?;
    if json.len() as u64 > MAX_EXPORT {
        return Err("fabric export exceeds size limit");
    }
    Ok(json)
}

fn read_pipe() -> Result<Zeroizing<Vec<u8>>, &'static str> {
    let stdin = io::stdin();
    if stdin.is_terminal() {
        return Err("Pass the fabric export via standard input");
    }
    read_export(stdin.lock())
}

fn open_state(path: &Path) -> Result<File, &'static str> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(path)
        .map_err(|_| "could not open native fabric state")?;
    let metadata = file
        .metadata()
        .map_err(|_| "could not inspect native fabric state")?;
    // SAFETY: geteuid has no arguments or preconditions.
    let uid = unsafe { libc::geteuid() };
    if !metadata.is_file() || metadata.mode() & 0o077 != 0 || metadata.uid() != uid {
        return Err("native fabric state must be a private regular file owned by the current user");
    }
    Ok(file)
}

fn import(path: &Path) -> Result<(), &'static str> {
    let json = read_pipe()?;
    matter::run(matter::FabricExport::parse(&json)?, None)?;
    let parent = path
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or(Path::new("."));
    let mut temp = tempfile::NamedTempFile::new_in(parent)
        .map_err(|_| "could not create private native fabric state")?;
    temp.write_all(&json)
        .and_then(|_| temp.as_file().sync_all())
        .map_err(|_| "could not write native fabric state")?;
    temp.persist_noclobber(path)
        .map_err(|_| "could not install native fabric state (path may exist)")?;
    println!("Native fabric state imported");
    Ok(())
}

fn run() -> Result<(), &'static str> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    match args.as_slice() {
        #[cfg(feature = "service")]
        [op, fabric, config, gateway, revision, health] if op == "serve" => {
            service::run(
                Path::new(fabric),
                Path::new(config),
                Path::new(gateway),
                revision,
                service::Mode::Continuous(Path::new(health)),
            )?;
        }
        #[cfg(feature = "service")]
        [op, fabric, config, gateway, revision, seconds, mode] if op == "service-trial" => {
            let seconds = seconds
                .parse::<u64>()
                .map_err(|_| "invalid trial duration")?;
            if !(1..=3600).contains(&seconds) || !matches!(mode.as_str(), "observe" | "active") {
                return Err("trial requires 1–3600 seconds and observe or active");
            }
            service::run(
                Path::new(fabric),
                Path::new(config),
                Path::new(gateway),
                revision,
                service::Mode::Trial {
                    duration: std::time::Duration::from_secs(seconds),
                    dry_run: mode == "observe",
                },
            )?;
        }
        [op] if op == "validate-fabric" => {
            matter::run(matter::FabricExport::parse(&read_pipe()?)?, None)?;
            println!("Fabric import validated");
        }
        [op, path] if op == "import-fabric" => import(Path::new(path))?,
        [op, path, role, address, endpoint, rest @ ..]
            if op == "read-power" || op == "set-power" =>
        {
            let action = match (op.as_str(), rest) {
                ("read-power", []) => matter::PowerAction::Read,
                ("set-power", [value]) if value == "on" => matter::PowerAction::Set(true),
                ("set-power", [value]) if value == "off" => matter::PowerAction::Set(false),
                _ => return Err("Expected read-power or set-power with on/off"),
            };
            let address: SocketAddr = address.parse().map_err(|_| "invalid socket address")?;
            let endpoint = endpoint.parse().map_err(|_| "invalid endpoint number")?;
            let state = read_export(open_state(Path::new(path))?)?;
            let fabric = matter::FabricExport::parse(&state)?;
            drop(state);
            let request = matter::PowerRequest {
                role,
                address,
                endpoint,
                action,
            };
            let on = matter::run(fabric, Some(request))?.ok_or("missing Matter OnOff state")?;
            println!("{{\"on\":{on}}}");
        }
        _ => {
            return Err(
                "Usage: lighthome-native validate-fabric | import-fabric STATE | read-power STATE ROLE IP:PORT ENDPOINT | set-power STATE ROLE IP:PORT ENDPOINT on/off",
            );
        }
    }
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("{error}");
            ExitCode::FAILURE
        }
    }
}
