//! Resolve an operational Matter service through the local Linux Avahi daemon.
use std::net::{IpAddr, SocketAddr, SocketAddrV6};
use std::process::Command;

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

pub fn resolve(compressed_fabric_id: u64, peer_node_id: u64) -> Result<SocketAddr, &'static str> {
    let instance = format!("{compressed_fabric_id:016X}-{peer_node_id:016X}");
    // Prefer IPv6 for Thread peers. Avahi's unspecified protocol (-1) permits
    // an IPv4-only peer to resolve on a second attempt.
    let response = query(&instance, "1").or_else(|_| query(&instance, "-1"))?;
    socket_addr(&response, &instance)
}

fn query(instance: &str, address_protocol: &str) -> Result<ServiceReply, &'static str> {
    let output = Command::new("/usr/bin/busctl")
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
        .output()
        .map_err(|_| "could not query the local Avahi daemon")?;
    if !output.status.success() {
        return Err("Avahi could not resolve the operational Matter service");
    }
    serde_json::from_slice(&output.stdout).map_err(|_| "invalid Avahi service response")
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
