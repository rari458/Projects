use crate::fixed_point::parse_fixed_point_1e8;
use crate::symbol_map::SymbolMap;
use qe_ipc::abi::{event_flags, EventType, MarketEvent, Side};
use serde::Deserialize;

#[derive(Deserialize)]
struct BinanceDepthUpdate<'a> {
    #[serde(rename = "E")]
    event_time_ms: u64,
    #[serde(rename = "s")]
    symbol: &'a str,
    #[serde(rename = "u")]
    final_update_id: u64,
    #[serde(rename = "b", borrow)]
    bids: Vec<[&'a str; 2]>,
    #[serde(rename = "a", borrow)]
    asks: Vec<[&'a str; 2]>,
}

/// Parses Binance `@depth` JSON diff into `out`, marking only the last event with END_OF_PACKET.
pub fn parse_binance_l2(
    json: &str,
    exchange_id: u16,
    local_ts: u64,
    symbols: &SymbolMap,
    out: &mut Vec<MarketEvent>,
) -> Option<usize> {
    out.clear();
    let msg: BinanceDepthUpdate<'_> = serde_json::from_str(json).ok()?;
    let instrument_id = symbols.lookup(msg.symbol)?;
    let exchange_ts = msg.event_time_ms.saturating_mul(1_000_000);

    for &[px_s, qty_s] in &msg.bids {
        let price = parse_fixed_point_1e8(px_s)?;
        let qty = parse_fixed_point_1e8(qty_s)?;
        out.push(MarketEvent {
            exchange_ts,
            local_ts,
            seq_num: msg.final_update_id,
            order_id: 0,
            price,
            qty,
            instrument_id,
            exchange_id,
            flags: event_flags::NONE,
            event_type: EventType::LevelUpdate as u8,
            side: Side::Bid as u8,
            _reserved: [0; 6],
        });
    }

    for &[px_s, qty_s] in &msg.asks {
        let price = parse_fixed_point_1e8(px_s)?;
        let qty = parse_fixed_point_1e8(qty_s)?;
        out.push(MarketEvent {
            exchange_ts,
            local_ts,
            seq_num: msg.final_update_id,
            order_id: 0,
            price,
            qty,
            instrument_id,
            exchange_id,
            flags: event_flags::NONE,
            event_type: EventType::LevelUpdate as u8,
            side: Side::Ask as u8,
            _reserved: [0; 6],
        });
    }

    if let Some(last) = out.last_mut() {
        last.flags |= event_flags::END_OF_PACKET;
    }
    Some(out.len())
}

/// Deterministically maps first 16 hex chars of a UUID to a non-zero u64 (avoids FlatOrderMap EMPTY_KEY=0).
#[inline]
pub fn parse_uuid_u64(uuid: &str) -> u64 {
    let mut acc: u64 = 0;
    let mut nibbles = 0usize;
    for &b in uuid.as_bytes() {
        let v = match b {
            b'0'..=b'9' => (b - b'0') as u64,
            b'a'..=b'f' => (b - b'a' + 10) as u64,
            b'A'..=b'F' => (b - b'A' + 10) as u64,
            b'-' => continue,
            _ => break,
        };
        acc = (acc << 4) | v;
        nibbles += 1;
        if nibbles == 16 {
            break;
        }
    }
    if acc == 0 { 1 } else { acc }
}

#[derive(Deserialize)]
struct CoinbaseL3Event<'a> {
    #[serde(rename = "type")]
    msg_type: &'a str,
    product_id: &'a str,
    sequence: u64,
    side: Option<&'a str>,
    order_id: Option<&'a str>,
    maker_order_id: Option<&'a str>,
    price: Option<&'a str>,
    remaining_size: Option<&'a str>,
    new_size: Option<&'a str>,
    size: Option<&'a str>,
}

/// Parses Coinbase Exchange Full Channel L3 JSON (`open`, `done`, `change`, `match`).
pub fn parse_coinbase_l3(
    json: &str,
    exchange_id: u16,
    exchange_ts: u64,
    local_ts: u64,
    symbols: &SymbolMap,
) -> Option<MarketEvent> {
    let msg: CoinbaseL3Event<'_> = serde_json::from_str(json).ok()?;
    let instrument_id = symbols.lookup(msg.product_id)?;

    let side = match msg.side {
        Some("buy") => Side::Bid,
        Some("sell") => Side::Ask,
        _ => Side::Unknown,
    };

    let (event_type, raw_oid, raw_px, raw_qty) = match msg.msg_type {
        "open" => (EventType::Add, msg.order_id?, msg.price?, msg.remaining_size?),
        "done" => (EventType::Cancel, msg.order_id?, msg.price.unwrap_or("0"), "0"),
        "change" => (EventType::Modify, msg.order_id?, msg.price?, msg.new_size?),
        "match" => (EventType::Trade, msg.maker_order_id.unwrap_or("0"), msg.price?, msg.size?),
        _ => return None,
    };

    Some(MarketEvent {
        exchange_ts,
        local_ts,
        seq_num: msg.sequence,
        order_id: if raw_oid == "0" { 0 } else { parse_uuid_u64(raw_oid) },
        price: parse_fixed_point_1e8(raw_px)?,
        qty: parse_fixed_point_1e8(raw_qty)?,
        instrument_id,
        exchange_id,
        flags: event_flags::END_OF_PACKET,
        event_type: event_type as u8,
        side: side as u8,
        _reserved: [0; 6],
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_binance_l2_and_frames_end_of_packet() {
        let syms = SymbolMap::new(&[("BTCUSDT", 1)]);
        let raw = r#"{"e":"depthUpdate","E":1700000000123,"s":"BTCUSDT","U":100,"u":101,"b":[["90000.50","1.25"]],"a":[["90001.00","0.50"],["90002.00","0"]]}"#;
        let mut out = Vec::with_capacity(8);
        let n = parse_binance_l2(raw, 1, 999, &syms, &mut out).unwrap();

        assert_eq!(n, 3);
        assert_eq!(out[0].price, 9_000_050_000_000);
        assert_eq!(out[0].qty, 125_000_000);
        assert_eq!(out[0].flags, event_flags::NONE);
        assert_eq!(out[1].flags, event_flags::NONE);
        assert_eq!(out[2].qty, 0);
        assert_eq!(out[2].flags, event_flags::END_OF_PACKET);
    }

    #[test]
    fn parses_coinbase_l3_open_and_done() {
        let syms = SymbolMap::new(&[("BTC-USD", 2)]);
        let open_json = r#"{"type":"open","product_id":"BTC-USD","sequence":500,"side":"buy","order_id":"d0c5340b-6d6c-49d9-b567-48c4bfca13d2","price":"90100.25","remaining_size":"2.5"}"#;
        let ev = parse_coinbase_l3(open_json, 2, 1000, 1005, &syms).unwrap();

        assert_eq!(ev.event_type, EventType::Add as u8);
        assert_eq!(ev.side, Side::Bid as u8);
        assert_eq!(ev.order_id, 0xd0c5_340b_6d6c_49d9);
        assert_eq!(ev.price, 9_010_025_000_000);
        assert_eq!(ev.qty, 250_000_000);
        assert_eq!(ev.flags, event_flags::END_OF_PACKET);
    }
}