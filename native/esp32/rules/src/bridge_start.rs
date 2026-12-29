//! An operator may open the initial window only on a fresh accessory.
//! Normal boot is always closed, including after factory data loss.
use core::net::Ipv6Addr;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Start {
    Resume,
    FirstWindow,
}

impl Start {
    // A reconnect must never extend an operator's commissioning window.
    pub fn retry(self, result: &Result<(), i32>, has_fabric: bool) -> bool {
        (self == Self::Resume || has_fabric) && matches!(result, Err(-90..=-87 | -85))
    }

    pub fn window(self, has_fabric: bool, records_present: bool) -> Result<Option<u16>, ()> {
        match (self, has_fabric, records_present) {
            (Self::Resume, true, true) => Ok(None),
            (Self::FirstWindow, false, false) => Ok(Some(180)),
            _ => Err(()),
        }
    }
}

pub(crate) fn valid_network(name: &str, addresses: &[Ipv6Addr], scope: u32, port: u16) -> bool {
    scope != 0
        && port != 0
        && (1..=63).contains(&name.len())
        && !name.starts_with('-')
        && !name.ends_with('-')
        && name.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'-')
        && addresses.iter().any(Ipv6Addr::is_unicast_link_local)
        && addresses.iter().all(|ip| {
            !ip.is_loopback()
                && !ip.is_unspecified()
                && !ip.is_multicast()
                && ip.to_ipv4_mapped().is_none()
        })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_closed_boot_retries_network_and_observation_errors() {
        for code in -91..=-80 {
            assert!(!Start::FirstWindow.retry(&Err(code), false));
            assert_eq!(
                Start::Resume.retry(&Err(code), false),
                [-85, -87, -88, -89, -90].contains(&code)
            );
        }
        assert!(!Start::Resume.retry(&Ok(()), true));
        assert!(Start::FirstWindow.retry(&Err(-88), true));
        assert!(!Start::FirstWindow.retry(&Err(-81), true));
    }
    #[test]
    fn credentials_and_boot_intent_must_match() {
        for has in [false, true] {
            for saved in [false, true] {
                assert_eq!(
                    Start::Resume.window(has, saved),
                    if has && saved { Ok(None) } else { Err(()) }
                );
                assert_eq!(
                    Start::FirstWindow.window(has, saved),
                    if !has && !saved {
                        Ok(Some(180))
                    } else {
                        Err(())
                    }
                );
            }
        }
    }
    #[test]
    fn do_not_publish_on_an_invalid_interface() {
        let local = "fe80::12".parse().unwrap();
        let other = "2001:db8::1".parse().unwrap();
        assert!(valid_network("bridge-1", &[local, other], 2, 5540));
        for name in ["", "a.b", "-test", "test-", "a b"] {
            assert!(!valid_network(name, &[local], 2, 5540));
        }
        for addr in [
            Ipv6Addr::LOCALHOST,
            Ipv6Addr::UNSPECIFIED,
            "ff02::1".parse().unwrap(),
            "::ffff:192.0.2.1".parse().unwrap(),
        ] {
            assert!(!valid_network("bridge", &[local, addr], 2, 5540));
        }
        assert!(!valid_network("bridge", &[other], 2, 5540));
        assert!(!valid_network("bridge", &[local], 0, 5540));
        assert!(!valid_network("bridge", &[local], 2, 0));
    }
}
