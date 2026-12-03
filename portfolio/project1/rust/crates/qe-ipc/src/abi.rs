use core::mem::{align_of, offset_of, size_of};
use core::sync::atomic::{AtomicU32, AtomicU64};

pub const SHM_MAGIC: u64 = 0x5145_5F52_494E_4731; // "QE_RING1"
pub const ABI_VERSION: u32 = 1;
pub const SHM_HEADER_SIZE: usize = 4096;
pub const FIXED_POINT_SCALE: i64 = 100_000_000;

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventType {
    Heartbeat = 0,
    Add = 1,
    Modify = 2,
    Cancel = 3,
    Trade = 4,
    LevelUpdate = 5,
    BookClear = 6,
    EndOfStream = 7,
}

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Side {
    Bid = 0,
    Ask = 1,
    Unknown = 2,
}

#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FeedMode {
    L2Mbp = 0,
    L3Mbo = 1,
}

#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RingState {
    Uninit = 0,
    Ready = 1,
    Closing = 2,
    Error = 3,
}

pub mod event_flags {
    pub const NONE: u16 = 0x0000;
    pub const END_OF_PACKET: u16 = 0x0001;
    pub const SNAPSHOT_START: u16 = 0x0002;
    pub const SNAPSHOT_END: u16 = 0x0004;
    pub const OVERFLOW_RECOVERY: u16 = 0x0008;
}

#[repr(C, align(64))]
#[derive(Debug, Clone, Copy)]
pub struct MarketEvent {
    pub exchange_ts: u64,
    pub local_ts: u64,
    pub seq_num: u64,
    pub order_id: u64,
    pub price: i64,
    pub qty: i64,
    pub instrument_id: u32,
    pub exchange_id: u16,
    pub flags: u16,
    pub event_type: u8,
    pub side: u8,
    pub _reserved: [u8; 6],
}

#[repr(C, align(4096))]
pub struct ShmRingHeader {
    // Block 0 (0x000..0x07F): Immutable metadata & startup state
    pub magic: u64,
    pub abi_version: u32,
    pub element_size: u32,
    pub capacity: u64,
    pub mask: u64,
    pub exchange_id: u16,
    pub feed_mode: u8,
    pub is_replay: u8,
    pub producer_pid: u32,
    pub state: AtomicU32,
    pub _pad_meta: [u8; 84],

    // Block 1 (0x080..0x0FF): Producer-owned hot cache line
    pub write_idx: AtomicU64,
    pub last_heartbeat_ns: AtomicU64,
    pub dropped_events: AtomicU64,
    pub _pad_producer: [u8; 104],

    // Block 2 (0x100..0x17F): Consumer-owned hot cache line
    pub read_idx: AtomicU64,
    pub consumer_attached: AtomicU32,
    pub consumer_pid: u32,
    pub _pad_consumer: [u8; 112],

    // Block 3 (0x180..0xFFF): Reserved to page boundary
    pub _reserved: [u8; 3712],
}

const _: () = {
    assert!(size_of::<MarketEvent>() == 64);
    assert!(align_of::<MarketEvent>() == 64);
    assert!(offset_of!(MarketEvent, exchange_ts) == 0);
    assert!(offset_of!(MarketEvent, local_ts) == 8);
    assert!(offset_of!(MarketEvent, seq_num) == 16);
    assert!(offset_of!(MarketEvent, order_id) == 24);
    assert!(offset_of!(MarketEvent, price) == 32);
    assert!(offset_of!(MarketEvent, qty) == 40);
    assert!(offset_of!(MarketEvent, instrument_id) == 48);
    assert!(offset_of!(MarketEvent, exchange_id) == 52);
    assert!(offset_of!(MarketEvent, flags) == 54);
    assert!(offset_of!(MarketEvent, event_type) == 56);
    assert!(offset_of!(MarketEvent, side) == 57);

    assert!(size_of::<ShmRingHeader>() == SHM_HEADER_SIZE);
    assert!(align_of::<ShmRingHeader>() == SHM_HEADER_SIZE);
    assert!(offset_of!(ShmRingHeader, state) == 40);
    assert!(offset_of!(ShmRingHeader, write_idx) == 128);
    assert!(offset_of!(ShmRingHeader, read_idx) == 256);
};
