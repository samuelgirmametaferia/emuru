//! The network interface the stack talks to, whichever driver found one.
//!
//! Drivers move Ethernet frames and nothing else. Receive is polled from
//! ordinary execution; `rx_pending` is the one question the timer may ask, and
//! it takes no lock.

use super::{e1000, virtio_net};
use core::sync::atomic::{AtomicU8, Ordering};

const NONE: u8 = 0;
const VIRTIO: u8 = 1;
const E1000: u8 = 2;

static ACTIVE: AtomicU8 = AtomicU8::new(NONE);

/// Brings up the first supported adapter. `false`: this machine has none.
///
/// # Safety
/// PCI, the allocator and the IOMMU probe must have run.
pub unsafe fn probe() -> bool {
    match virtio_net::probe() {
        Ok(true) => {
            ACTIVE.store(VIRTIO, Ordering::Release);
            return true;
        }
        Ok(false) => {}
        Err(error) => crate::serial_log!("net: virtio-net probe failed ({:?})", error),
    }
    match e1000::probe() {
        Ok(true) => {
            ACTIVE.store(E1000, Ordering::Release);
            true
        }
        Ok(false) => false,
        Err(error) => {
            crate::serial_log!("net: e1000 probe failed ({:?})", error);
            false
        }
    }
}

pub fn transmit(frame: &[u8]) -> Result<(), ()> {
    match ACTIVE.load(Ordering::Acquire) {
        VIRTIO => virtio_net::transmit(frame).map_err(|_| ()),
        E1000 => e1000::transmit(frame).map_err(|_| ()),
        _ => Err(()),
    }
}

/// Hands every received frame to the stack.
pub fn poll_receive() {
    match ACTIVE.load(Ordering::Acquire) {
        VIRTIO => virtio_net::poll_receive(),
        E1000 => e1000::poll_receive(),
        _ => {}
    }
}

#[inline]
pub fn rx_pending() -> bool {
    match ACTIVE.load(Ordering::Acquire) {
        VIRTIO => virtio_net::rx_pending(),
        E1000 => e1000::rx_pending(),
        _ => false,
    }
}
