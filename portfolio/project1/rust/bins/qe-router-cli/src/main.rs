use qe_router::symbol_map::SymbolMap;
use qe_router::ws_worker::{run_exchange_worker, ExchangeWorkerConfig, VenueKind};
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;
use std::thread;

fn main() {
    let symbols = Arc::new(SymbolMap::new(&[("BTCUSDT", 1), ("BTC-USD", 1)]));
    let shutdown = Arc::new(AtomicBool::new(false));

    let binance_cfg = ExchangeWorkerConfig {
        venue: VenueKind::BinanceL2,
        exchange_id: 1,
        ws_url: String::from("wss://stream.binance.com:9443/ws/btcusdt@depth@100ms"),
        subscribe_json: None,
        shm_name: String::from("/qe_ring_binance"),
        ring_capacity: 65_536,
        pin_core: Some(2),
        record_tape_path: std::env::var("QE_RECORD_BINANCE").ok().map(PathBuf::from),
    };

    let coinbase_cfg = ExchangeWorkerConfig {
        venue: VenueKind::CoinbaseL3,
        exchange_id: 2,
        ws_url: String::from("wss://ws-feed.exchange.coinbase.com"),
        subscribe_json: Some(String::from(
            r#"{"type":"subscribe","product_ids":["BTC-USD"],"channels":["full"]}"#,
        )),
        shm_name: String::from("/qe_ring_coinbase"),
        ring_capacity: 65_536,
        pin_core: Some(6),
        record_tape_path: std::env::var("QE_RECORD_COINBASE").ok().map(PathBuf::from),
    };

    println!("[qe-router-cli] Launching Binance L2 (/qe_ring_binance, core=2) & Coinbase L3 (/qe_ring_coinbase, core=6)");
    
    let s1 = Arc::clone(&symbols);
    let sh1 = Arc::clone(&shutdown);
    let h1 = thread::spawn(move || run_exchange_worker(binance_cfg, s1, sh1));

    let s2 = Arc::clone(&symbols);
    let sh2 = Arc::clone(&shutdown);
    let h2 = thread::spawn(move || run_exchange_worker(coinbase_cfg, s2, sh2));

    let _ = h1.join();
    let _ = h2.join();
}
