//! Exercise operational DNS-SD on the ESP without publishing the test
//! fabric to the LAN. Only the UDP destination and source port are mapped.
use super::bridge_test::LoopbackSocket;
use crate::matter::Udp;
use alloc::boxed::Box;
use core::cell::Cell;
use core::net::{Ipv4Addr, Ipv6Addr, SocketAddr};
use embassy_time::Timer;
use rs_matter::{
    Matter,
    crypto::Crypto,
    error::{Error, ErrorCode},
    transport::network::{
        Address, MatterRemoteService, NetworkReceive, NetworkSend,
        mdns::builtin::{BuiltinMdns, Host},
    },
    utils::futures::{Either, Either3, select, select3},
};

#[derive(Clone, Copy)]
struct LocalDns<'a> {
    socket: Udp,
    peer: u16,
    queried: &'a Cell<bool>,
    publisher: bool,
}

impl NetworkSend for LocalDns<'_> {
    async fn send_to(&mut self, data: &[u8], addr: Address) -> Result<(), Error> {
        if !matches!(addr, Address::Udp(a) if a.port()==5353) || data.len() < 12 {
            return Err(ErrorCode::InvalidData.into());
        }
        let answer = data[2] & 0x80 != 0;
        if self.publisher {
            // Drop unsolicited announcements. Require a reply containing
            // additional records as in the pinned host DNS-SD contract.
            if !answer || !self.queried.get() || data[10..12] == [0, 0] {
                return Ok(());
            }
        } else if answer {
            return Ok(());
        } else {
            self.queried.set(true);
        }
        self.socket
            .send_to(data, Address::Udp((Ipv6Addr::LOCALHOST, self.peer).into()))
            .await
    }
}
impl NetworkReceive for LocalDns<'_> {
    async fn wait_available(&mut self) -> Result<(), Error> {
        self.socket.wait_available().await
    }
    async fn recv_from(&mut self, buffer: &mut [u8]) -> Result<(usize, Address), Error> {
        let (len, src) = self.socket.recv_from(buffer).await?;
        if src != Address::Udp((Ipv6Addr::LOCALHOST, self.peer).into()) {
            return Err(ErrorCode::InvalidData.into());
        }
        Ok((len, Address::Udp((Ipv6Addr::LOCALHOST, 5353).into())))
    }
}

#[inline(never)]
pub(crate) async fn discover(
    bridge: &Matter<'_>,
    controller: &Matter<'_>,
    crypto: &impl Crypto,
    target: MatterRemoteService,
    expected_port: u16,
) -> Result<SocketAddr, i32> {
    let (server, server_port) = LoopbackSocket::bind()?;
    let (client, client_port) = LoopbackSocket::bind()?;
    let queried = Cell::new(false);
    let tx = LocalDns {
        socket: Udp(server.0),
        peer: client_port,
        queried: &queried,
        publisher: true,
    };
    let rx = LocalDns {
        socket: Udp(client.0),
        peer: server_port,
        queried: &queried,
        publisher: false,
    };
    let server_host = Host {
        hostname: "bridge-probe",
        ip: Ipv4Addr::UNSPECIFIED,
        ipv6: &[Ipv6Addr::LOCALHOST],
    };
    let client_host = Host {
        hostname: "controller-probe",
        ip: Ipv4Addr::UNSPECIFIED,
        ipv6: &[],
    };
    let mut publisher = Box::new(BuiltinMdns::new());
    let mut resolver = Box::new(BuiltinMdns::new());
    let query = select3(
        Box::pin(publisher.run(tx, tx, &server_host, None, Some(1), bridge, crypto)),
        Box::pin(resolver.run(rx, rx, &client_host, None, Some(1), controller, crypto)),
        Box::pin(controller.transport().resolve(target, 2500)),
    );
    let found = match select(query, Timer::after_secs(5)).await {
        Either::First(Either3::Third(Ok(result))) => result,
        Either::First(Either3::Third(Err(_))) => return Err(-65),
        Either::First(_) => return Err(-64),
        Either::Second(()) => return Err(-66),
    };
    let expected = SocketAddr::from((Ipv6Addr::LOCALHOST, expected_port));
    if !queried.get() || found.addrs.len() != 1 || found.addrs[0] != expected {
        return Err(-67);
    }
    Ok(found.addrs[0])
}
