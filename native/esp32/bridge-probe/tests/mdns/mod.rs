//! Exercise rs-matter DNS-SD packets without joining multicast or opening LAN sockets.
use rs_matter::{
    Matter,
    crypto::Crypto,
    error::{Error, ErrorCode},
    transport::network::{
        Address, MatterRemoteService, NetworkReceive, NetworkSend,
        mdns::builtin::{BuiltinMdns, Host},
    },
    utils::futures::{Either3, select3},
};
use std::{
    cell::{Cell, RefCell},
    collections::VecDeque,
    future::poll_fn,
    net::{Ipv4Addr, Ipv6Addr, SocketAddr},
    task::{Poll, Waker},
};

/// A unidirectional datagram queue shared by two futures on the same executor.
#[derive(Default)]
struct Pipe {
    packets: RefCell<VecDeque<Vec<u8>>>,
    reader: RefCell<Option<Waker>>,
    queried: Cell<bool>,
}

impl NetworkSend for &Pipe {
    async fn send_to(&mut self, data: &[u8], addr: Address) -> Result<(), Error> {
        assert!(matches!(addr, Address::Udp(a) if a.port() == 5353));
        assert!(data.len() >= 12);
        if data[2] & 0x80 == 0 {
            self.queried.set(true);
        } else if data[10..12] == [0, 0] {
            // In rs-matter 0.5.1 startup announcements put all records in
            // Answer. Keep only direct SRV/TXT replies with additional AAAA,
            // so an unsolicited announcement cannot bypass the query.
            return Ok(());
        }
        self.packets.borrow_mut().push_back(data.to_vec());
        if let Some(reader) = self.reader.take() {
            reader.wake();
        }
        Ok(())
    }
}

impl NetworkReceive for &Pipe {
    async fn wait_available(&mut self) -> Result<(), Error> {
        poll_fn(|cx| {
            if self.packets.borrow().is_empty() {
                self.reader.replace(Some(cx.waker().clone()));
                Poll::Pending
            } else {
                Poll::Ready(Ok(()))
            }
        })
        .await
    }

    async fn recv_from(&mut self, buffer: &mut [u8]) -> Result<(usize, Address), Error> {
        self.wait_available().await?;
        let data = self.packets.borrow_mut().pop_front().unwrap();
        buffer[..data.len()].copy_from_slice(&data);
        Ok((data.len(), Address::Udp((Ipv6Addr::LOCALHOST, 5353).into())))
    }
}

pub async fn resolve(
    bridge: &Matter<'_>,
    controller: &Matter<'_>,
    crypto: &impl Crypto,
    advertised: Ipv6Addr,
    target: MatterRemoteService,
) -> Result<Vec<SocketAddr>, Error> {
    let requests = Pipe::default();
    let answers = Pipe::default();
    let server = Host {
        hostname: "bridge-probe",
        ip: Ipv4Addr::UNSPECIFIED,
        ipv6: &[advertised],
    };
    let client = Host {
        hostname: "controller-probe",
        ip: Ipv4Addr::UNSPECIFIED,
        ipv6: &[],
    };
    let mut publisher = BuiltinMdns::new();
    let mut resolver = BuiltinMdns::new();
    match select3(
        publisher.run(&answers, &requests, &server, None, Some(1), bridge, crypto),
        resolver.run(
            &requests,
            &answers,
            &client,
            None,
            Some(1),
            controller,
            crypto,
        ),
        controller.transport().resolve(target, 1000),
    )
    .await
    {
        Either3::Third(result) => {
            assert!(requests.queried.get(), "missing DNS-SD query");
            match result {
                Ok(found) => Ok(found.addrs.iter().copied().collect()),
                Err(err) if err.code() == ErrorCode::NotFound => Ok(Vec::new()),
                Err(err) => Err(err),
            }
        }
        Either3::First(r) | Either3::Second(r) => r.and(Err(ErrorCode::Failure.into())),
    }
}
