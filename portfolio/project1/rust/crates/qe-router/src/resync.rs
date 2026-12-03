use qe_ipc::abi::{event_flags, EventType, MarketEvent, Side};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FsmState {
    Synced,
    BufferingForSnapshot,
}

pub struct ResyncFsm {
    exchange_id: u16,
    instrument_id: u32,
    state: FsmState,
    last_seq: u64,
    buffer: Vec<MarketEvent>,
    max_buffer: usize,
    resync_triggers: u64,
}

impl ResyncFsm {
    pub fn new(exchange_id: u16, instrument_id: u32, max_buffer: usize) -> Self {
        Self {
            exchange_id,
            instrument_id,
            state: FsmState::Synced,
            last_seq: 0,
            buffer: Vec::with_capacity(max_buffer),
            max_buffer,
            resync_triggers: 0,
        }
    }

    pub fn state(&self) -> FsmState {
        self.state
    }

    pub fn resync_triggers(&self) -> u64 {
        self.resync_triggers
    }

    pub fn trigger_resync(&mut self) {
        if self.state != FsmState::BufferingForSnapshot {
            self.state = FsmState::BufferingForSnapshot;
            self.buffer.clear();
            self.resync_triggers += 1;
        }
    }

    /// Processes a live delta batch through a non-blocking sink (`try_push`).
    /// Returns true if a snapshot fetch is currently required.
    pub fn on_live_batch<F>(&mut self, batch: &[MarketEvent], mut try_push: F) -> bool
    where
        F: FnMut(&MarketEvent) -> bool,
    {
        if batch.is_empty() {
            return self.state == FsmState::BufferingForSnapshot;
        }

        if self.state == FsmState::BufferingForSnapshot {
            for ev in batch {
                if self.buffer.len() < self.max_buffer {
                    self.buffer.push(*ev);
                }
            }
            return true;
        }

        let batch_seq = batch[0].seq_num;
        if self.last_seq != 0 && batch_seq != self.last_seq && batch_seq != self.last_seq + 1 {
            self.trigger_resync();
            for ev in batch {
                if self.buffer.len() < self.max_buffer {
                    self.buffer.push(*ev);
                }
            }
            return true;
        }

        for ev in batch {
            if !try_push(ev) {
                // SHM ring full: never stall Tokio; drop and resync cleanly via snapshot.
                self.trigger_resync();
                return true;
            }
            self.last_seq = ev.seq_num;
        }
        false
    }

    /// Applies a fresh REST/WS snapshot and drains buffered deltas with seq > snapshot_seq.
    pub fn apply_snapshot<F>(&mut self, snapshot_seq: u64, snapshot_events: &[MarketEvent], mut push_blocking: F)
    where
        F: FnMut(&MarketEvent),
    {
        let clear = MarketEvent {
            exchange_ts: snapshot_events.first().map_or(0, |e| e.exchange_ts),
            local_ts: snapshot_events.first().map_or(0, |e| e.local_ts),
            seq_num: snapshot_seq,
            order_id: 0,
            price: 0,
            qty: 0,
            instrument_id: self.instrument_id,
            exchange_id: self.exchange_id,
            flags: event_flags::SNAPSHOT_START | event_flags::OVERFLOW_RECOVERY,
            event_type: EventType::BookClear as u8,
            side: Side::Unknown as u8,
            _reserved: [0; 6],
        };
        push_blocking(&clear);

        for (idx, ev) in snapshot_events.iter().enumerate() {
            let mut patched = *ev;
            patched.seq_num = snapshot_seq;
            if idx + 1 == snapshot_events.len() {
                patched.flags |= event_flags::SNAPSHOT_END | event_flags::END_OF_PACKET;
            }
            push_blocking(&patched);
        }
        if snapshot_events.is_empty() {
            let mut done = clear;
            done.event_type = EventType::Heartbeat as u8;
            done.flags = event_flags::SNAPSHOT_END | event_flags::END_OF_PACKET;
            push_blocking(&done);
        }

        let mut cur_seq = snapshot_seq;
        for ev in &self.buffer {
            if ev.seq_num > cur_seq {
                push_blocking(ev);
                cur_seq = ev.seq_num;
            }
        }
        self.buffer.clear();
        self.last_seq = cur_seq;
        self.state = FsmState::Synced;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn dummy_ev(seq: u64) -> MarketEvent {
        MarketEvent {
            exchange_ts: seq * 100,
            local_ts: seq * 100,
            seq_num: seq,
            order_id: 0,
            price: 100,
            qty: 10,
            instrument_id: 1,
            exchange_id: 1,
            flags: event_flags::END_OF_PACKET,
            event_type: EventType::LevelUpdate as u8,
            side: Side::Bid as u8,
            _reserved: [0; 6],
        }
    }

    #[test]
    fn gap_and_overflow_heal_cleanly_via_snapshot_and_delta_replay() {
        let mut fsm = ResyncFsm::new(1, 1, 64);
        let mut emitted = Vec::new();

        // Contiguous events 1, 2 succeed.
        assert!(!fsm.on_live_batch(&[dummy_ev(1)], |e| { emitted.push(*e); true }));
        assert!(!fsm.on_live_batch(&[dummy_ev(2)], |e| { emitted.push(*e); true }));
        assert_eq!(fsm.state(), FsmState::Synced);

        // Sequence gap (2 -> 10) triggers resync & buffers seq 10, 11.
        assert!(fsm.on_live_batch(&[dummy_ev(10)], |_| true));
        assert!(fsm.on_live_batch(&[dummy_ev(11)], |_| true));
        assert_eq!(fsm.state(), FsmState::BufferingForSnapshot);
        assert_eq!(fsm.resync_triggers(), 1);

        // Snapshot at seq=10 emits BookClear + snapshot(SNAPSHOT_END), discards stale seq 10, replays seq 11.
        let snap = [dummy_ev(10)];
        fsm.apply_snapshot(10, &snap, |e| emitted.push(*e));

        assert_eq!(fsm.state(), FsmState::Synced);
        assert_eq!(emitted.len(), 5); // 1, 2, BookClear, snap(10), buffered(11)
        assert_eq!(emitted[2].event_type, EventType::BookClear as u8);
        assert_ne!(emitted[3].flags & event_flags::SNAPSHOT_END, 0);
        assert_eq!(emitted[4].seq_num, 11);
    }
}