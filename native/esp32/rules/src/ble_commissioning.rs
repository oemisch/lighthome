//! ESP NimBLE GATT adapter for the pinned Matter BTP initiator.
//! No setup codes or network credentials cross the C driver boundary.
#![allow(dead_code)]

use alloc::boxed::Box;
use core::{cell::Cell, future::pending};
use embassy_time::{Duration, Timer, with_timeout};
use rs_matter::{
    error::{Error, ErrorCode},
    transport::network::{
        Address, BtAddr,
        btp::{AdvData, Btp, C1_MAX_LEN, C2_MAX_LEN},
        mdns::CommissionableFilter,
    },
    utils::init::InitMaybeUninit,
};

use crate::onboarding::{Onboarding, SetupTransport};

unsafe extern "C" {
    fn lh_matter_ble_start(discriminator: u16, short: bool, vid: u16, pid: u16) -> i32;
    fn lh_matter_ble_poll(address: *mut u8, mtu: *mut u16) -> i32;
    fn lh_matter_ble_can_send() -> i32;
    fn lh_matter_ble_send(data: *const u8, len: usize) -> i32;
    fn lh_matter_ble_receive(data: *mut u8, cap: usize) -> i32;
    fn lh_matter_ble_stop();
}

/// Filter the Matter service-data payload through the library's parser.
/// Called within the NimBLE task. This function has no shared mutable state.
#[unsafe(no_mangle)]
unsafe extern "C" fn lh_matter_ble_matches(
    payload: *const u8,
    len: usize,
    discriminator: u16,
    short: bool,
    vid: u16,
    pid: u16,
) -> bool {
    if payload.is_null() || len != 8 || discriminator > if short { 15 } else { 4095 } {
        return false;
    }
    let bytes = unsafe { core::slice::from_raw_parts(payload, len) };
    let filter = CommissionableFilter {
        discriminator: (!short).then_some(discriminator),
        short_discriminator: short.then_some(discriminator as u8),
        vendor_id: (vid != 0).then_some(vid),
        product_id: (pid != 0).then_some(pid),
        commissioning_mode_only: true,
        ..Default::default()
    };
    AdvData::parse_service_data(bytes).is_some_and(|adv| adv.matches(&filter))
}

struct GattLease(Cell<bool>);
impl GattLease {
    fn close(&self) {
        if self.0.replace(false) {
            unsafe { lh_matter_ble_stop() };
        }
    }
}

impl Drop for GattLease {
    fn drop(&mut self) { self.close(); }
}

pub(crate) struct BleCommissioningLink {
    lease: GattLease,
    btp: Box<Btp>,
    peer: BtAddr,
    mtu: u16,
    network_joined: Cell<bool>,
}

impl BleCommissioningLink {
    /// Acquire the exclusive GATT connection only for an explicitly selected
    /// BLE setup attempt. A failed or cancelled connect releases the driver.
    pub(crate) async fn connect(code: &Onboarding) -> Result<Self, Error> {
        if code.transport() != SetupTransport::Bluetooth {
            return Err(ErrorCode::InvalidData.into());
        }
        let filter = code.filter();
        let (discriminator, short) = match (filter.discriminator, filter.short_discriminator) {
            (Some(full), None) => (full, false),
            (None, Some(short)) => (u16::from(short), true),
            _ => return Err(ErrorCode::InvalidData.into()),
        };
        let started = unsafe {
            lh_matter_ble_start(
                discriminator,
                short,
                filter.vendor_id.unwrap_or(0),
                filter.product_id.unwrap_or(0),
            )
        };
        if started != 0 {
            return Err(ErrorCode::Failure.into());
        }
        let lease = GattLease(Cell::new(true));
        let (peer, mtu) = with_timeout(Duration::from_secs(30), async {
            loop {
                let mut address = [0; 6];
                let mut mtu = 0;
                match unsafe { lh_matter_ble_poll(address.as_mut_ptr(), &mut mtu) } {
                    1 if mtu >= 23 => return Ok::<_, Error>((BtAddr(address), mtu.min(247))),
                    0 => Timer::after_millis(10).await,
                    _ => return Err(ErrorCode::Failure.into()),
                }
            }
        }).await.map_err(|_| ErrorCode::RxTimeout)??;

        // BTP holds packet buffers. Initialize on the heap to keep the ESP
        // controller task stack available for the commissioning transaction.
        let mut storage = Box::<Btp>::new_uninit();
        storage.init_with(Btp::init());
        let btp = unsafe { storage.assume_init() };
        btp.set_initiator(true);
        Ok(Self { lease, btp, peer, mtu, network_joined: Cell::new(false) })
    }

    pub(crate) fn network(&self) -> &Btp { &self.btp }
    pub(crate) fn address(&self) -> Address { Address::Btp(self.peer) }

    /// The accessory accepted ConnectNetwork. Keep servicing BTP while it
    /// remains connected so final acknowledgements or fail-safe cleanup can
    /// still go through. A later disconnect cannot invalidate IP CASE.
    pub(crate) fn mark_network_joined(&self) { self.network_joined.set(true); }

    /// Drive C1 writes and C2 indications alongside the Matter transport.
    /// The caller cancels the pump when onboarding finishes.
    pub(crate) async fn pump(&self) -> Result<(), Error> {
        let result = self.pump_link().await;
        if self.network_joined.get() {
            self.lease.close();
            self.btp.reset();
            return pending().await;
        }
        result
    }

    async fn pump_link(&self) -> Result<(), Error> {
        let mut inbound = [0; C2_MAX_LEN];
        let mut outbound = [0; C1_MAX_LEN];
        let frame_limit = usize::from(self.mtu - 3);
        loop {
            let count = unsafe { lh_matter_ble_receive(inbound.as_mut_ptr(), frame_limit) };
            match usize::try_from(count) {
                Ok(0) => (),
                Ok(len) if len <= frame_limit => {
                    self.btp.process_incoming(Some(self.mtu), self.peer, &inbound[..len])?;
                }
                _ => return Err(ErrorCode::Failure.into()),
            }
            match unsafe { lh_matter_ble_can_send() } {
                1 => {
                    let len = self.btp.process_outgoing(Some(self.mtu), &mut outbound)?;
                    if len > frame_limit || (len != 0 &&
                        unsafe { lh_matter_ble_send(outbound.as_ptr(), len) } != 0)
                    {
                        return Err(ErrorCode::Failure.into());
                    }
                }
                0 => (),
                _ => return Err(ErrorCode::Failure.into()),
            }
            if self.btp.timeout() {
                return Err(ErrorCode::RxTimeout.into());
            }
            Timer::after_millis(5).await;
        }
    }
}
