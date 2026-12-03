use qe_ipc::abi::{event_flags, EventType, FeedMode, MarketEvent, Side, FIXED_POINT_SCALE};
use qe_ipc::clock::monotonic_raw_ns;
use qe_ipc::shm_producer::ShmProducer;
use qe_ipc::tape::{TapeReader, TapeWriter};
use std::env;
use std::thread;
use std::time::Duration;

fn pin_to_core(core_id: usize) {
    unsafe {
        let mut set: libc::cpu_set_t = core::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(core_id, &mut set);
        let rc = libc::sched_setaffinity(0, core::mem::size_of::<libc::cpu_set_t>(), &set);
        if rc != 0 {
            panic!("sched_setaffinity(core={core_id}) failed");
        }
    }
}

fn generate_tape(path: &str, count: u64, is_l3: bool, exchange_id: u16) {
    let mode = if is_l3 {
        FeedMode::L3Mbo
    } else {
        FeedMode::L2Mbp
    };
    let mut writer =
        TapeWriter::create(path, exchange_id, mode).expect("TapeWriter::create failed");

    const TICK: i64 = 1_000_000; // $0.01
    const BASE: i64 = 90_000 * FIXED_POINT_SCALE;

    let mut rng: u64 = 0x1234_5678_9ABC_DEF0 ^ (exchange_id as u64);
    let mut next_rand = || -> u64 {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        rng.wrapping_mul(0x2545_F491_4F6C_DD1D)
    };

    let mut next_oid: u64 = 1;
    let mut live_min_oid: u64 = 1;
    let mut mid_tick: i64 = 32_768;

    for i in 0..count {
        let r = next_rand();
        let mut ev = MarketEvent {
            exchange_ts: 1_700_000_000_000_000_000 + i * 500 + (exchange_id as u64),
            local_ts: 0,
            seq_num: i + 1,
            order_id: 0,
            price: BASE + mid_tick * TICK,
            qty: 0,
            instrument_id: 1,
            exchange_id,
            flags: event_flags::END_OF_PACKET,
            event_type: EventType::Heartbeat as u8,
            side: Side::Unknown as u8,
            _reserved: [0; 6],
        };

        if is_l3 {
            if i < 500 || (r % 10) < 5 {
                let is_bid = (r & 16) != 0;
                let off = ((r >> 8) % 20) as i64 + 1;
                ev.event_type = EventType::Add as u8;
                ev.side = if is_bid {
                    Side::Bid as u8
                } else {
                    Side::Ask as u8
                };
                ev.order_id = next_oid;
                next_oid += 1;
                ev.price = BASE
                    + (if is_bid {
                        mid_tick - off
                    } else {
                        mid_tick + off
                    }) * TICK;
                ev.qty = (((r >> 16) % 5) as i64 + 1) * (FIXED_POINT_SCALE / 10);
            } else if (r % 10) < 8 && live_min_oid < next_oid {
                ev.event_type = EventType::Cancel as u8;
                ev.order_id = live_min_oid;
                live_min_oid += 1;
            } else {
                let is_bid = (r & 32) != 0;
                ev.event_type = EventType::Trade as u8;
                ev.side = if is_bid {
                    Side::Bid as u8
                } else {
                    Side::Ask as u8
                };
                ev.price = BASE + (if is_bid { mid_tick - 1 } else { mid_tick + 1 }) * TICK;
                ev.qty = FIXED_POINT_SCALE / 5;
                mid_tick = (mid_tick + if (r & 64) != 0 { 1 } else { -1 }).clamp(1_000, 64_000);
            }
        } else {
            let is_bid = (r & 16) != 0;
            let off = ((r >> 8) % 15) as i64 + 1;
            ev.event_type = EventType::LevelUpdate as u8;
            ev.side = if is_bid {
                Side::Bid as u8
            } else {
                Side::Ask as u8
            };
            ev.price = BASE
                + (if is_bid {
                    mid_tick - off
                } else {
                    mid_tick + off
                }) * TICK;
            ev.qty = if (r % 7) == 0 {
                0
            } else {
                (((r >> 16) % 8) as i64 + 1) * (FIXED_POINT_SCALE / 10)
            };
            if (r % 11) == 0 {
                mid_tick = (mid_tick + if (r & 64) != 0 { 1 } else { -1 }).clamp(1_000, 64_000);
            }
        }
        writer.write_event(&ev).expect("write_event failed");
    }
    writer.finish().expect("TapeWriter::finish failed");
    println!(
        "[qe-replayer] generated {} ({} events, mode={:?})",
        path, count, mode
    );
}

fn replay_tape(tape_path: &str, shm_name: &str, capacity: u64, core_id: Option<usize>) {
    if let Some(c) = core_id {
        pin_to_core(c);
    }

    let reader = TapeReader::open(tape_path).expect("TapeReader::open failed");
    let hdr = *reader.header();
    let mode = if hdr.feed_mode == FeedMode::L3Mbo as u8 {
        FeedMode::L3Mbo
    } else {
        FeedMode::L2Mbp
    };

    let mut prod = ShmProducer::create(shm_name, capacity, hdr.exchange_id, mode, true, true)
        .expect("ShmProducer::create failed");

    let deadline = monotonic_raw_ns() + 15_000_000_000;
    while !prod.is_consumer_attached() {
        if monotonic_raw_ns() >= deadline {
            eprintln!("[qe-replayer] Timed out waiting for consumer on {shm_name}");
            drop(prod); // Runs RingState::Closing + shm_unlink even under painc="abort"
            std::process::exit(1);
        }
        thread::sleep(Duration::from_micros(100));
    }

    for ev in reader.events() {
        let mut stamped = *ev;
        stamped.local_ts = monotonic_raw_ns();
        prod.push_spin(&stamped);
    }

    let eos = MarketEvent {
        exchange_ts: 0,
        local_ts: monotonic_raw_ns(),
        seq_num: hdr.event_count + 1,
        order_id: 0,
        price: 0,
        qty: 0,
        instrument_id: 0,
        exchange_id: hdr.exchange_id,
        flags: event_flags::NONE,
        event_type: EventType::EndOfStream as u8,
        side: Side::Unknown as u8,
        _reserved: [0; 6],
    };
    prod.push_spin(&eos);

    while prod.is_consumer_attached() {
        thread::sleep(Duration::from_micros(200));
    }
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let mut generate_path: Option<String> = None;
    let mut tape_path: Option<String> = None;
    let mut shm_name = String::from("/qe_replay_0");
    let mut mode = String::from("l3");
    let mut count: u64 = 200_000;
    let mut exchange_id: u16 = 1;
    let mut capacity: u64 = 65_536;
    let mut core_id: Option<usize> = None;

    let mut i = 1;
    while i + 1 < args.len() {
        match args[i].as_str() {
            "--generate" => generate_path = Some(args[i + 1].clone()),
            "--tape" => tape_path = Some(args[i + 1].clone()),
            "--shm" => shm_name = args[i + 1].clone(),
            "--mode" => mode = args[i + 1].clone(),
            "--events" => count = args[i + 1].parse().expect("invalid --events"),
            "--exchange-id" => exchange_id = args[i + 1].parse().expect("invalid --exchange-id"),
            "--capacity" => capacity = args[i + 1].parse().expect("invalid --capacity"),
            "--core" => core_id = Some(args[i + 1].parse().expect("invalid --core")),
            other => panic!("Unknown flag: {other}"),
        }
        i += 2;
    }

    if let Some(out) = generate_path {
        generate_tape(&out, count, mode == "l3", exchange_id);
    } else if let Some(in_tape) = tape_path {
        replay_tape(&in_tape, &shm_name, capacity, core_id);
    } else {
        eprintln!("Usage:\n qe-replayer --generate <out.bin> --events 200000 --mode l3|l2\n qe-replayer --tape <in.bin> --shm /qe_ring_0 [--core 2]");
        std::process::exit(2);
    }
}
