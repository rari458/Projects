use qe_ipc::abi::{event_flags, EventType, FeedMode, MarketEvent, Side, FIXED_POINT_SCALE};
use qe_ipc::clock::monotonic_raw_ns;
use qe_ipc::shm_producer::ShmProducer;
use std::env;
use std::thread;
use std::time::Duration;

fn pint_to_core(core_id: usize) {
    unsafe {
        let mut set: libc::cpu_set_t = core::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(core_id, &mut set);
        let rc = libc::sched_setaffinity(0, core::mem::size_of::<libc::cpu_set_t>(), &set);
        if rc != 0 {
            panic!("sched_setaffinity(core={core_id}) failed: {}", std::io::Error::last_os_error());
        }
    }
}

fn wait_for_consumer(prod: &ShmProducer, timeout_ms: u64) {
    let start = monotonic_raw_ns();
    let deadline = start + timeout_ms * 1_000_000;
    while !prod.is_consumer_attached() {
        if monotonic_raw_ns() >= deadline {
            panic!("Timed out waiting for C++ consumer to attach");
        }
        thread::sleep(Duration::from_micros(100));
    }
}

fn make_eos(seq_num: u64) -> MarketEvent {
    MarketEvent {
        exchange_ts: 0,
        local_ts: monotonic_raw_ns(),
        seq_num,
        order_id: 0,
        price: 0,
        qty: 0,
        instrument_id: 0,
        exchange_id: 0,
        flags: event_flags::NONE,
        event_type: EventType::EndOfStream as u8,
        side: Side::Unknown as u8,
        _reserved: [0; 6],
    }
}

fn main() {
    let mut mode = String::from("throughput");
    let mut shm_name = String::from("/qe_ipc_bench");
    let mut capacity: u64 = 65_536;
    let mut warmup: u64 = 1_000_000;
    let mut count: u64 = 20_000_000;
    let mut pace_ns: u64 = 2_000;
    let mut core_id: Option<usize> = Some(2);

    let args: Vec<String> = env::args().collect();
    let mut i = 1;
    while i + 1 < args.len() {
        match args[i].as_str() {
            "--mode" => mode = args[i + 1].clone(),
            "--shm" => shm_name = args[i + 1].clone(),
            "--capacity" => capacity = args[i + 1].parse().expect("invalid --capacity"),
            "--warmup" => warmup = args[i + 1].parse().expect("invalid --warmup"),
            "--count" => count = args[i + 1].parse().expect("invalid --count"),
            "--pace-ns" => pace_ns = args[i + 1].parse().expect("invalid --pace-ns"),
            "--core" => core_id = Some(args[i + 1].parse().expect("invalid --core")),
            other => panic!("Unknown flag: {other}"),
        }
        i += 2;
    }

    if let Some(c) = core_id {
        pint_to_core(c);
    }

    let mut prod = ShmProducer::create(&shm_name, capacity, 1, FeedMode::L3Mbo, true, true).expect("ShmProducer::create failed");
    wait_for_consumer(&prod, 10_000);

    match mode.as_str() {
        "abi" => {
            let golden = MarketEvent {
                exchange_ts: 0x1122_3344_5566_7788,
                local_ts: 0x0102_0304_0506_0708,
                seq_num: 0xAABB_CCDD_EEFF_0011,
                order_id: 0x1357_9BDF_2468_ACE0,
                price: -9_123_456_789_012,
                qty: 123_456_789_000,
                instrument_id: 0x00C0_FFEE,
                exchange_id: 0x1234,
                flags: event_flags::END_OF_PACKET | event_flags::SNAPSHOT_END,
                event_type: EventType::Modify as u8,
                side: Side::Ask as u8,
                _reserved: [0; 6],
            };
            prod.push_spin(&golden);
            prod.push_spin(&make_eos(1));
        }
        "throughput" => {
            let total = warmup + count;
            let mut ev = MarketEvent {
                exchange_ts: 1_700_000_000_000_000_000,
                local_ts: 0,
                seq_num: 0,
                order_id: 1,
                price: 90_000 * FIXED_POINT_SCALE,
                qty: FIXED_POINT_SCALE,
                instrument_id: 1,
                exchange_id: 1,
                flags: event_flags::END_OF_PACKET,
                event_type: EventType::Add as u8,
                side: Side::Bid as u8,
                _reserved: [0; 6],
            };
            for seq in 0..total {
                ev.seq_num = seq;
                ev.order_id = seq + 1;
                prod.push_spin(&ev);
            }
            prod.push_spin(&make_eos(total));
        }
        "latency" => {
            let total = warmup + count;
            let mut ev = MarketEvent {
                exchange_ts: 1_700_000_000_000_000_000,
                local_ts: 0,
                seq_num: 0,
                order_id: 1,
                price: 90_000 * FIXED_POINT_SCALE,
                qty: FIXED_POINT_SCALE,
                instrument_id: 1,
                exchange_id: 1,
                flags: event_flags::END_OF_PACKET,
                event_type: EventType::Add as u8,
                side: Side::Bid as u8,
                _reserved: [0; 6],
            };
            let mut next_send = monotonic_raw_ns();
            for seq in 0..total {
                let mut now = monotonic_raw_ns();
                while now < next_send {
                    core::hint::spin_loop();
                    now = monotonic_raw_ns();
                }
                ev.seq_num = seq;
                ev.local_ts = monotonic_raw_ns();
                prod.push_spin(&ev);
                next_send = ev.local_ts + pace_ns;
            }
            prod.push_spin(&make_eos(total));
        }
        other => panic!("Unknown mode: {other}"),
    }

    // Keep SHM mapping alive briefly so consumer drains cleanly even on small runs.
    while prod.is_consumer_attached() {
        thread::sleep(Duration::from_micros(200));
    }
}
