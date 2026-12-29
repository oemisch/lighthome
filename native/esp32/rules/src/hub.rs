//! Async device lanes share a DTLS worker. The Matter executor never waits
//! synchronously for a gateway socket, handshake or readback.
use super::*;
use crate::{
    gateway_coap::Exchange as HubExchange,
    gateway_codec::{Device, decode_device, encode_command},
    hub_policy::{confirmed, observation},
};
unsafe extern "C" {
    fn lh_hub_start() -> bool;
    fn lh_hub_stop();
    fn lh_hub_submit(slot: u32, data: *const u8, len: usize, write: bool) -> u32;
    fn lh_hub_poll(slot: u32, ticket: u32, out: *mut u8, len: usize) -> i32;
}
pub(super) struct Hub {
    mid: Cell<u16>,
}
impl Drop for Hub {
    fn drop(&mut self) {
        unsafe { lh_hub_stop() }
    }
}
impl Hub {
    pub(super) fn start() -> Self {
        let mut bytes = [0; 2];
        unsafe {
            lh_matter_random(bytes.as_mut_ptr(), 2);
            lh_hub_start();
        }
        Self {
            mid: Cell::new(u16::from_be_bytes(bytes)),
        }
    }
    async fn exchange(&self, slot: u32, id: u32, payload: Option<Vec<u8>>) -> Result<Vec<u8>, ()> {
        if !unsafe { lh_wifi_ready() } {
            return Err(());
        }
        let mut token = [0; 8];
        unsafe { lh_matter_random(token.as_mut_ptr(), 8) };
        let mid = self.mid.get();
        self.mid.set(mid.wrapping_add(1));
        let write = payload.is_some();
        let ex = HubExchange::new(mid, token, write);
        let wire = ex.request(id, payload)?;
        let ticket = unsafe { lh_hub_submit(slot, wire.as_ptr(), wire.len(), write) };
        if ticket == 0 {
            return Err(());
        }
        let mut buf = vec![0; 4096];
        loop {
            Timer::after_millis(10).await;
            let n = unsafe { lh_hub_poll(slot, ticket, buf.as_mut_ptr(), buf.len()) };
            if n == 0 {
                continue;
            }
            if n < 0 || n as usize > buf.len() {
                return Err(());
            }
            return ex.reply(&buf[..n as usize])?.ok_or(());
        }
    }
    async fn read(&self, slot: u32, id: u32, profile: Profile) -> Result<(Device, Reading), ()> {
        let body = self.exchange(slot, id, None).await?;
        let d = decode_device(&body, id).map_err(|_| ())?.ok_or(())?;
        let (on, level, profile) = observation(profile, d).ok_or(())?;
        Ok((d, Reading { on, level, profile }))
    }
    pub(super) async fn run(
        &self,
        slot: u32,
        id: u32,
        profile: Profile,
        lane: &RefCell<Lane>,
        read_only: bool,
    ) {
        Timer::after_millis(50 * u64::from(slot)).await;
        let mut backoff = Backoff::default();
        loop {
            lane.borrow_mut().invalidate();
            let Ok((mut state, reading)) = self.read(slot, id, profile).await else {
                Timer::after_secs(backoff.next().min(8)).await;
                continue;
            };
            backoff.reset();
            lane.borrow_mut().publish(reading, now_ms());
            loop {
                if lane.borrow().pending.is_none() { lane_idle(lane, 20).await; }
                let (pending, age) = {
                    let mut l = lane.borrow_mut();
                    let age = l
                        .sample
                        .map_or(u64::MAX, |s| now_ms().saturating_sub(s.stamp));
                    let pending = l.pending.take();
                    if pending.is_none() && age < 2000 {
                        continue;
                    }
                    l.busy = true;
                    (pending, age)
                };
                if age > FRESH || !unsafe { lh_wifi_ready() } {
                    break;
                }
                let start = now_ms();
                let scroll=lane.borrow_mut().scroll.take();
                if let Some(cmd) = pending {
                    if read_only {
                        break;
                    }
                    let Ok(payload) = encode_command(state, cmd) else {
                        break;
                    };
                    metric(true,0,scroll);
                    let ok = self.exchange(slot, id, Some(payload)).await.is_ok();
                    unsafe {
                        lh_radio_matter(
                            19,
                            if ok {
                                slot as i32 + 1
                            } else {
                                -(slot as i32 + 1)
                            },
                            now_ms().saturating_sub(start) as i32,
                        )
                    };
                    metric(true,if ok {1}else{3},scroll);
                    if !ok {
                        break;
                    }
                    if next_level(lane,scroll,false).await {continue;}
                }
                let mut actual = None;
                for attempt in 0..3 {
                    if attempt > 0 {
                        Timer::after_millis(100).await;
                    }
                    let Ok(sample) = self.read(slot, id, profile).await else {
                        break;
                    };
                    if pending.is_none_or(|cmd| confirmed(sample.0, cmd)) {
                        actual = Some(sample);
                        break;
                    }
                }
                metric(true,if actual.is_some(){2}else{3},scroll);
                if pending.is_some() {
                    unsafe {
                        lh_radio_matter(
                            20,
                            if actual.is_some() {
                                slot as i32 + 1
                            } else {
                                -(slot as i32 + 1)
                            },
                            now_ms().saturating_sub(start) as i32,
                        )
                    };
                }
                let Some((observed, reading)) = actual else {
                    break;
                };
                state = observed;
                lane.borrow_mut().publish(reading, now_ms());
            }
            lane.borrow_mut().invalidate();
            Timer::after_millis(300).await;
        }
    }
}
