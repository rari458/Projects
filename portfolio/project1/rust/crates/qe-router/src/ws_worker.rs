use crate::parsers::{parse_binance_l2, parse_coinbase_l3};
use crate::resync::ResyncFsm;
use crate::symbol_map::SymbolMap;
use futures_util::{SinkExt, StreamExt};
use qe_ipc::abi::{FeedMode, MarketEvent};
use qe_ipc::clock::monotonic_raw_ns;
use qe_ipc::shm_producer::ShmProducer;
use qe_ipc::tape::TapeWriter;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio_tungstenite::{connect_async, tungstenite::Message};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VenueKind {
    BinanceL2,
    CoinbaseL3,
}

#[derive(Debug, Clone)]
pub struct ExchangeWorkerConfig {
    pub venue: VenueKind,
    pub exchange_id: u16,
    pub ws_url: String,
    pub subscribe_json: Option<String>,
    pub shm_name: String,
    pub ring_capacity: u64,
    pub pin_core: Option<usize>,
    pub record_tape_path: Option<PathBuf>,
}

fn pin_current_thread(core_id: usize) {
    unsafe {
        let mut set: libc::cpu_set_t = core::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(core_id, &mut set);
        let _ = libc::sched_setaffinity(0, core::mem::size_of::<libc::cpu_set_t>(), &set);
    }
}

fn wall_clock_ns() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_nanos() as u64)
}

/// Runs one exchange on a dedicated OS thread with a single-threaded Tokio runtime (strict SPSC).
pub fn run_exchange_worker(
    cfg: ExchangeWorkerConfig,
    symbols: Arc<SymbolMap>,
    shutdown: Arc<AtomicBool>,
) {
    if let Some(core) = cfg.pin_core {
        pin_current_thread(core);
    }

    let feed_mode = match cfg.venue {
        VenueKind::BinanceL2 => FeedMode::L2Mbp,
        VenueKind::CoinbaseL3 => FeedMode::L3Mbo,
    };

    let mut producer = ShmProducer::create(
        &cfg.shm_name,
        cfg.ring_capacity,
        cfg.exchange_id,
        feed_mode,
        false,
        true,
    )
    .expect("ShmProducer::create failed");

    let mut recorder = cfg.record_tape_path.as_ref().map(|p| {
        TapeWriter::create(p, cfg.exchange_id, feed_mode).expect("TapeWriter::create failed")
    });

    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .expect("Tokio current_thread runtime failed");

    rt.block_on(async move {
        let mut fsm = ResyncFsm::new(cfg.exchange_id, 1, 4096);
        let mut batch: Vec<MarketEvent> = Vec::with_capacity(256);
        let mut backoff_ms: u64 = 100;

        while !shutdown.load(Ordering::Acquire) {
            match connect_async(&cfg.ws_url).await {
                Ok((mut ws, _)) => {
                    backoff_ms = 100;
                    if let Some(sub) = &cfg.subscribe_json {
                        if ws.send(Message::Text(sub.clone())).await.is_err() {
                            continue;
                        }
                    }

                    let mut hb_tick = tokio::time::interval(Duration::from_millis(50));
                    while !shutdown.load(Ordering::Acquire) {
                        tokio::select! {
                            _ = hb_tick.tick() => {
                                producer.update_heartbeat(monotonic_raw_ns());
                            }
                            msg = ws.next() => {
                                match msg {
                                    Some(Ok(Message::Text(text))) => {
                                        let local_ts = monotonic_raw_ns();
                                        batch.clear();
                                        match cfg.venue {
                                            VenueKind::BinanceL2 => {
                                                let _ = parse_binance_l2(&text, cfg.exchange_id, local_ts, &symbols, &mut batch);
                                            }
                                            VenueKind::CoinbaseL3 => {
                                                if let Some(ev) = parse_coinbase_l3(&text, cfg.exchange_id, wall_clock_ns(), local_ts, &symbols) {
                                                    batch.push(ev);
                                                }
                                            }
                                        }

                                        if !batch.is_empty() {
                                            let needs_resync = fsm.on_live_batch(&batch, |ev| {
                                                if let Some(ref mut w) = recorder {
                                                    let _ = w.write_event(ev);
                                                }
                                                let ok = producer.try_push(ev);
                                                if !ok {
                                                    producer.record_drop();
                                                }
                                                ok
                                            });
                                            if needs_resync {
                                                // In offline/no-REST fallback, force book clear so
                                                // C++ stays safe.
                                                fsm.apply_snapshot(batch.last().map_or(0, |e| e.seq_num), &[], |ev| {
                                                    let _ = producer.try_push(ev);
                                                });
                                            }
                                        }
                                    }
                                    Some(Ok(Message::Ping(payload))) => {
                                        let _ = ws.send(Message::Pong(payload)).await;
                                    }
                                    Some(Ok(Message::Close(_))) | None => break,
                                    Some(Err(_)) => break,
                                    _ => {}
                                }
                            }
                        }
                    }
                }
                Err(err) => {
                    eprintln!("[qe-router exch={}] WS connect failed: {err}; retry in {backoff_ms}ms", cfg.exchange_id);
                }
            }

            if !shutdown.load(Ordering::Acquire) {
                tokio::time::sleep(Duration::from_millis(backoff_ms)).await;
                backoff_ms = (backoff_ms * 2).min(5_000);
            }
        }

        if let Some(ref mut w) = recorder {
            let _ = w.finish();
        }
    });
}
