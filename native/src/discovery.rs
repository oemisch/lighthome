//! Resolve an operational Matter service through the local Linux Avahi daemon.
use std::cell::Cell;
use std::io::Read;
use std::net::{IpAddr, SocketAddr, SocketAddrV6};
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant};

use async_io::Timer;

use serde::Deserialize;

#[derive(Deserialize)]
struct ServiceReply {
    data: (
        i32,
        i32,
        String,
        String,
        String,
        String,
        i32,
        IpAddr,
        u16,
        Vec<Vec<u8>>,
        u32,
    ),
}

#[derive(Default)]
pub struct Resolver {
    pending: Cell<usize>,
}

struct Pending<'a>(&'a Cell<usize>);

impl Drop for Pending<'_> {
    fn drop(&mut self) {
        self.0.set(self.0.get() - 1);
    }
}

struct AvahiCall(Child);

impl Drop for AvahiCall {
    fn drop(&mut self) {
        // Dropping a lookup (for example during shutdown) also reaps busctl.
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

impl Resolver {
    pub async fn resolve(
        &self,
        compressed_fabric_id: u64,
        peer_node_id: u64,
    ) -> Result<SocketAddr, &'static str> {
        // Bound memory used by Avahi subprocesses when several devices reconnect.
        while self.pending.get() >= 2 {
            Timer::after(Duration::from_millis(50)).await;
        }
        self.pending.set(self.pending.get() + 1);
        let _pending = Pending(&self.pending);

        let instance = format!("{compressed_fabric_id:016X}-{peer_node_id:016X}");
        // Prefer IPv6 for Thread peers, then allow an IPv4 response.
        let response = match query(&instance, "1").await {
            Ok(response) => response,
            Err(_) => query(&instance, "-1").await?,
        };
        socket_addr(&response, &instance)
    }
}

async fn query(instance: &str, address_protocol: &str) -> Result<ServiceReply, &'static str> {
    let child = Command::new("/usr/bin/busctl")
        .args([
            "--system",
            "--timeout=5s",
            "--json=short",
            "--",
            "call",
            "org.freedesktop.Avahi",
            "/",
            "org.freedesktop.Avahi.Server",
            "ResolveService",
            "iisssiu",
            "-1",
            "-1",
            instance,
            "_matter._tcp",
            "local",
            address_protocol,
            "0",
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|_| "could not query the local Avahi daemon")?;
    let mut call = AvahiCall(child);
    let deadline = Instant::now() + Duration::from_secs(6);
    loop {
        match call.0.try_wait().map_err(|_| "could not wait for Avahi")? {
            Some(status) if status.success() => break,
            Some(_) => return Err("Avahi could not resolve the operational Matter service"),
            None if Instant::now() >= deadline => return Err("Avahi lookup timed out"),
            None => {
                Timer::after(Duration::from_millis(25)).await;
            }
        }
    }
    let mut response = Vec::new();
    call.0
        .stdout
        .take()
        .ok_or("missing Avahi response")?
        .take(16 * 1024)
        .read_to_end(&mut response)
        .map_err(|_| "could not read Avahi service response")?;
    serde_json::from_slice(&response).map_err(|_| "invalid Avahi service response")
}

fn socket_addr(reply: &ServiceReply, instance: &str) -> Result<SocketAddr, &'static str> {
    let (interface, _, name, kind, _, _, _, address, port, _, _) = &reply.data;
    if !name.eq_ignore_ascii_case(instance) || kind != "_matter._tcp" || *port == 0 {
        return Err("Avahi returned an unexpected Matter service");
    }
    if let IpAddr::V6(ipv6) = address {
        if ipv6.is_unicast_link_local() {
            let scope = u32::try_from(*interface)
                .ok()
                .filter(|value| *value != 0)
                .ok_or("Avahi supplied no interface for the link-local address")?;
            return Ok(SocketAddrV6::new(*ipv6, *port, 0, scope).into());
        }
    }
    Ok(SocketAddr::new(*address, *port))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resolves_thread_and_retains_link_local_scope() {
        let reply: ServiceReply = serde_json::from_str(
            r#"{"type":"iissssisqaayu","data":[4,1,"10FF-000A","_matter._tcp","local","fake.local",1,"fe80::a",5540,[],0]}"#,
        )
        .unwrap();
        assert_eq!(
            socket_addr(&reply, "10ff-000a").unwrap(),
            "[fe80::a%4]:5540".parse().unwrap()
        );
        assert!(socket_addr(&reply, "10ff-000b").is_err());
    }
}
