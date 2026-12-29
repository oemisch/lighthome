//! Bridge changes observed outside Matter into subscribed, versioned attributes.
use crate::bridge_onoff::BridgeOnOff;
use alloc::vec;
use embassy_time::Timer;
use rs_matter::{dm::AttrChangeNotifier, error::Error};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Observation {
    Busy,
    Offline,
    Fresh([u16; 8]),
}
pub(crate) trait Observe {
    fn observe(&self) -> Observation;
}

pub(crate) async fn publish<B: Observe>(
    model: &impl AttrChangeNotifier,
    endpoints: &[(u16, bool, bool)],
    powers: &[BridgeOnOff<B>],
) -> Result<(), Error> {
    use Observation::*;
    let mut previous = vec![Busy; endpoints.len()];
    loop {
        for ((&(id, level, color), power), last) in endpoints.iter().zip(powers).zip(&mut previous)
        {
            let next = power.backend.observe();
            if next == Busy || next == *last {
                continue;
            }
            match (*last, next) {
                (Fresh(old), Fresh(value)) => {
                    if old[0] != value[0] {
                        model.notify_cluster_changed(id, crate::bridge_onoff::ON_OFF_CLUSTER.id);
                    }
                    if level && old[1] != value[1] {
                        model.notify_cluster_changed(id, crate::bridge_level::LEVEL_CLUSTER.id);
                    }
                    if color && old[2..] != value[2..] {
                        model.notify_cluster_changed(id, crate::bridge_color::COLOR_CLUSTER.id);
                    }
                }
                (Busy, _) => (),
                _ => model.notify_endpoint_changed(id),
            }
            *last = next;
        }
        Timer::after_millis(250).await;
    }
}
