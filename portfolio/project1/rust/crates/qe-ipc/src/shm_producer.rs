use crate::abi::{FeedMode, MarketEvent, RingState, ShmRingHeader, ABI_VERSION, SHM_HEADER_SIZE, SHM_MAGIC};
use crate::clock::monotonic_raw_ns;
use core::mem::size_of;
use core::ptr::{self, NonNull};
use core::sync::atomic::Ordering;
use std::ffi::CString;
use std::io;

pub struct ShmProducer {
    name: CString,
    base: NonNull<u8>,
    total_size: usize,
    header: NonNull<ShmRingHeader>,
    slots: NonNull<MarketEvent>,
    capacity: u64,
    mask: u64,
    local_write_idx: u64,
    cached_read_idx: u64,
    unlink_on_drop: bool,
}

// Exclusive producer ownership: safe to move across threads, never Sync.
unsafe impl Send for ShmProducer {}

impl ShmProducer {
    pub fn create(
        shm_name: &str,
        capacity: u64,
        exchange_id: u16,
        feed_mode: FeedMode,
        is_replay: bool,
        unlink_on_drop: bool,
    ) -> io::Result<Self> {
        if !capacity.is_power_of_two() || capacity < 2 {
            return Err(io::Error::new(io::ErrorKind::InvalidInput, "capacity must be power-of-two >= 2"));
        }

        let name = CString::new(shm_name)
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "interior NUL in shm_name"))?;

        let total_size = SHM_HEADER_SIZE
            .checked_add((capacity as usize).checked_mul(size_of::<MarketEvent>()).ok_or(io::ErrorKind::InvalidInput)?)
            .ok_or(io::ErrorKind::InvalidInput)?;

        unsafe {
            // Clear stale SHM inode from any prior crashed run.
            libc::shm_unlink(name.as_ptr());

            let fd = libc::shm_open(name.as_ptr(), libc::O_CREAT | libc::O_EXCL | libc::O_RDWR, 0o600);
            if fd < 0 {
                return Err(io::Error::last_os_error());
            }

            if libc::ftruncate(fd, total_size as libc::off_t) != 0 {
                let err = io::Error::last_os_error();
                libc::close(fd);
                libc::shm_unlink(name.as_ptr());
                return Err(err);
            }

            let raw = libc::mmap(
                ptr::null_mut(),
                total_size,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED | libc::MAP_POPULATE,
                fd,
                0,
            );
            libc::close(fd);

            if raw == libc::MAP_FAILED {
                let err = io::Error::last_os_error();
                libc::shm_unlink(name.as_ptr());
                return Err(err);
            }

            // Prefault and deterministically zero all header/slot pages before publishing Ready.
            ptr::write_bytes(raw as *mut u8, 0, total_size);
            let _ = libc::mlock(raw, total_size); // Best-effort within RLIMIT_MEMLOCK.

            let base = NonNull::new_unchecked(raw as *mut u8);
            let header = NonNull::new_unchecked(raw as *mut ShmRingHeader);
            let slots = NonNull::new_unchecked((raw as *mut u8).add(SHM_HEADER_SIZE) as *mut MarketEvent);

            // Exclusive write prior to RingState::Ready release.
            let hdr_ptr = header.as_ptr();
            (*hdr_ptr).magic = SHM_MAGIC;
            (*hdr_ptr).abi_version = ABI_VERSION;
            (*hdr_ptr).element_size = size_of::<MarketEvent>() as u32;
            (*hdr_ptr).capacity = capacity;
            (*hdr_ptr).mask = capacity - 1;
            (*hdr_ptr).exchange_id = exchange_id;
            (*hdr_ptr).feed_mode = feed_mode as u8;
            (*hdr_ptr).is_replay = is_replay as u8;
            (*hdr_ptr).producer_pid = libc::getpid() as u32;
            (*hdr_ptr).last_heartbeat_ns.store(monotonic_raw_ns(), Ordering::Relaxed);
            (*hdr_ptr).state.store(RingState::Ready as u32, Ordering::Release);

            Ok(Self {
                name,
                base,
                total_size,
                header,
                slots,
                capacity,
                mask: capacity - 1,
                local_write_idx: 0,
                cached_read_idx: 0,
                unlink_on_drop,
            })
        }
    }

    #[inline(always)]
    fn header_ref(&self) -> &ShmRingHeader {
        unsafe { self.header.as_ref() }
    }

    #[inline(always)]
    pub fn try_push(&mut self, event: &MarketEvent) -> bool {
        let w = self.local_write_idx;
        if w.wrapping_sub(self.cached_read_idx) >= self.capacity {
            self.cached_read_idx = self.header_ref().read_idx.load(Ordering::Acquire);
            if w.wrapping_sub(self.cached_read_idx) >= self.capacity {
                return false;
            }
        }

        let slot_idx = (w & self.mask) as usize;
        unsafe {
            ptr::write(self.slots.as_ptr().add(slot_idx), *event);
        }

        let next_w = w.wrapping_add(1);
        self.local_write_idx = next_w;
        self.header_ref().write_idx.store(next_w, Ordering::Release);
        true
    }

    #[inline(always)]
    pub fn push_spin(&mut self, event: &MarketEvent) {
        while !self.try_push(event) {
            core::hint::spin_loop();
        }
    }

    #[inline(always)]
    pub fn record_drop(&self) {
        self.header_ref().dropped_events.fetch_add(1, Ordering::Relaxed);
    }

    #[inline(always)]
    pub fn update_heartbeat(&self, now_ns: u64) {
        self.header_ref().last_heartbeat_ns.store(now_ns, Ordering::Release);
    }

    #[inline(always)]
    pub fn is_consumer_attached(&self) -> bool {
        self.header_ref().consumer_attached.load(Ordering::Acquire) != 0
    }
}

impl Drop for ShmProducer {
    fn drop(&mut self) {
        self.header_ref().state.store(RingState::Closing as u32, Ordering::Release);
        unsafe {
            libc::munmap(self.base.as_ptr() as *mut libc::c_void, self.total_size);
            if self.unlink_on_drop {
                libc::shm_unlink(self.name.as_ptr());
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::abi::{event_flags, EventType, Side};

    #[test]
    fn producer_fills_ring_and_rejects_overflow() {
        let name = format!("/qe_rust_test_{}", unsafe { libc::getpid() });
        let mut prod = ShmProducer::create(&name, 4, 1, FeedMode::L3Mbo, true, true).unwrap();
        assert!(!prod.is_consumer_attached());

        let ev = MarketEvent {
            exchange_ts: 1,
            local_ts: 2,
            seq_num: 0,
            order_id: 10,
            price: 100,
            qty: 5,
            instrument_id: 1,
            exchange_id: 1,
            flags: event_flags::END_OF_PACKET,
            event_type: EventType::Add as u8,
            side: Side::Bid as u8,
            _reserved: [0; 6],
        };

        for _ in 0..4 {
            assert!(prod.try_push(&ev));
        }
        assert!(!prod.try_push(&ev)); // Ring full: non-blocking push must fail cleanly.
    }
}
