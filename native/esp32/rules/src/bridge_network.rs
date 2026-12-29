//! Own both sockets for exactly one Wi-Fi association and address set.
use crate::bridge_start::valid_network;
use core::net::Ipv6Addr;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct Station {
    addresses: [Ipv6Addr; 3],
    count: usize,
    pub scope: u32,
    generation: u32,
}

impl Station {
    pub fn addresses(&self) -> &[Ipv6Addr] {
        &self.addresses[..self.count]
    }
}

pub(crate) trait Platform {
    fn station(&self) -> Option<Station>;
    fn bind(&self, port: u16) -> i32;
    fn join(&self, scope: u32) -> i32;
    fn close(&self, fd: i32);
}

pub(crate) struct Sockets<P: Platform> {
    platform: P,
    pub station: Station,
    pub service: i32,
    pub dns: i32,
}

impl<P: Platform> Sockets<P> {
    pub fn open(platform: P, name: &str, port: u16) -> Result<Self, i32> {
        let station = platform.station().ok_or(-88)?;
        if port == 5353 || !valid_network(name, station.addresses(), station.scope, port) {
            return Err(-80);
        }
        let service = platform.bind(port);
        if service < 0 {
            return Err(-89);
        }
        let mut sockets = Self {
            platform,
            station,
            service,
            dns: -1,
        };
        sockets.dns = sockets.platform.join(station.scope);
        if sockets.dns < 0 || sockets.dns == service {
            return Err(-90);
        }
        if !sockets.current() {
            return Err(-88);
        }
        Ok(sockets)
    }

    pub fn current(&self) -> bool {
        self.platform.station() == Some(self.station)
    }
}

impl<P: Platform> Drop for Sockets<P> {
    fn drop(&mut self) {
        if self.dns >= 0 && self.dns != self.service {
            self.platform.close(self.dns);
        }
        self.platform.close(self.service);
    }
}

#[cfg(feature = "matter-firmware")]
pub(crate) struct Esp;

#[cfg(feature = "matter-firmware")]
unsafe extern "C" {
    fn lh_bridge_snapshot(
        addresses: *mut u8,
        capacity: usize,
        scope: *mut u32,
        generation: *mut u32,
    ) -> usize;
    fn lh_bridge_udp_open(port: u16) -> i32;
    fn lh_bridge_mdns_open(scope: u32) -> i32;
    fn lh_bridge_udp_close(fd: i32);
}

#[cfg(feature = "matter-firmware")]
impl Platform for Esp {
    fn station(&self) -> Option<Station> {
        let mut bytes = [[0u8; 16]; 3];
        let (mut scope, mut generation) = (0, 0);
        let count = unsafe {
            lh_bridge_snapshot(
                bytes.as_mut_ptr().cast(),
                bytes.len(),
                &mut scope,
                &mut generation,
            )
        };
        if count == 0 || count > bytes.len() {
            return None;
        }
        Some(Station {
            addresses: bytes.map(Ipv6Addr::from),
            count,
            scope,
            generation,
        })
    }
    fn bind(&self, port: u16) -> i32 {
        unsafe { lh_bridge_udp_open(port) }
    }
    fn join(&self, scope: u32) -> i32 {
        unsafe { lh_bridge_mdns_open(scope) }
    }
    fn close(&self, fd: i32) {
        unsafe { lh_bridge_udp_close(fd) }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::cell::{Cell, RefCell};
    use std::vec::Vec;
    struct Mock {
        link: Cell<Option<Station>>,
        dns: i32,
        closed: RefCell<Vec<i32>>,
        reconnect: bool,
    }
    impl Platform for &Mock {
        fn station(&self) -> Option<Station> {
            self.link.get()
        }
        fn bind(&self, port: u16) -> i32 {
            assert_eq!(port, 5540);
            0
        }
        fn join(&self, scope: u32) -> i32 {
            assert_eq!(scope, 2);
            if self.reconnect {
                self.link.set(Some(Station {
                    generation: 2,
                    ..station()
                }));
            }
            self.dns
        }
        fn close(&self, fd: i32) {
            self.closed.borrow_mut().push(fd);
        }
    }
    fn station() -> Station {
        Station {
            addresses: [
                "fe80::1".parse().unwrap(),
                Ipv6Addr::UNSPECIFIED,
                Ipv6Addr::UNSPECIFIED,
            ],
            count: 1,
            scope: 2,
            generation: 1,
        }
    }
    fn mock() -> Mock {
        Mock {
            link: Cell::new(Some(station())),
            dns: 4,
            closed: RefCell::default(),
            reconnect: false,
        }
    }
    #[test]
    fn release_partial_bind_and_reject_stale_join() {
        for dns in [-1, 0] {
            let m = Mock { dns, ..mock() };
            assert!(matches!(Sockets::open(&m, "bridge", 5540), Err(-90)));
            assert_eq!(*m.closed.borrow(), [0]);
        }
        let m = Mock {
            reconnect: true,
            ..mock()
        };
        assert!(matches!(Sockets::open(&m, "bridge", 5540), Err(-88)));
        assert_eq!(*m.closed.borrow(), [4, 0]);
    }
    #[test]
    fn cancel_on_new_prefix_link_loss_or_same_address_reconnect() {
        let m = mock();
        assert!(Sockets::open(&m, "bridge", 5353).is_err());
        let sockets = Sockets::open(&m, "bridge", 5540).unwrap();
        assert!(sockets.current());
        let mut new = station();
        new.addresses[1] = "2001:db8::2".parse().unwrap();
        new.count = 2;
        for link in [
            Some(new),
            None,
            Some(Station {
                generation: 2,
                ..station()
            }),
            Some(Station {
                scope: 3,
                ..station()
            }),
        ] {
            m.link.set(link);
            assert!(!sockets.current());
        }
        drop(sockets);
        assert_eq!(*m.closed.borrow(), [4, 0]);
    }
}
