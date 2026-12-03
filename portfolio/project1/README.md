# Hybrid C++ 20 / Rust Ultra-Low Latency Event-Driven Trading Simulation Engine

An institutional-grade hybrid *Rust + C++20 + Python (`pybind 11`)*** market-microstructure simulaion engine designed for deterministic L3 (Market-By-Order) and L2 (Market-By-Price) order book
reconstruction, queue-position fill modeling, and zero-copy quantitative research.

---

## System Architecture

> **Diagram exceeds terminal width (511 > 208 cols)**
> Displayed as code block. Widen terminal to view inline.

```mermaid
flowchart LR
    subgraph Rust["Rust Async Ingestion & Replay Layer"]
        WS["qe-router-cli (Tokio current_thread / exchange)"]
        RP["qe-replayer (Deterministic Tape Generator & SHM Replayer)"]
        FSM["ResyncFSM" + Fixed-Point 1e8 Parser"]
        WS --> FSM
    end

    subgraph IPC["Lock-Free POSIX IPC & Storage (64B Cache-Line ABI)"]
        SHM["Per-Exchange SPSC SHM Ring (4 KiB hdr, 128B atomic stride)"]
        TAPE["mmap Binary Tape (QE_TAPE1, 64B MarketEvent)"]
    end

    subgraph CPP["C++20 Zero-Allocation Core Engine"]
        MERGE["StreamMerger (DeterministicReplay / LiveGreedy)"]
        BOOK["Hybrid LOB: MboBook (L3) / MbpBook (L2) + 3-level BitsetIndex"]
        MATCH["MatchingEngine + LatencyScheduler (Min-Heap) + ObiMarketMaker"]
        RISK["RiskLedger (128-bit Fixed-Point Accounting + Pre-Allocated Curves)"]
        MERGE --> BOOK --> MATCH --> RISK
    end

    subgraph PY["Python 3.14 Research Layer (pybind11)"]
        BIND["core_engine.so (GIL-Released + py::capsule Zero-Copy NumPy)"]
        SWEEP["Parallel Latency & Parameter Sweep + Matplotlib Analytics"]
        BIND --> SWEEP
    end

    FSM --> SHM
    RP --> SHM
    RP --> TAPE
    SHM --> MERGE
    TAPE --> MERGE
    RISK --> BIND
```

### Core Engineering Invariants

- **Strict 64-Byte Cross-Language Binary ABI:** `MarketEvent` is `alignas(64)` / `#[repr(C, align(64))]` with `int64_t` fixed-point prices and quantities scaled by $10^8$ (zero floating-point drift,
zero strings, compile-time layout assertions in both Rust and C++).
- **Lock-Free POSIX SHM SPSC Ring Buffer:** Single-writer/single-reader `mmap` ring with 128-byte isolation strides between metadata, and consumer cahce lines to eliminate adjacent-line
prefetcher false sharing, acquire/release memory ordering, and cached shadow indices.
- **Zero-Allocation Hot Path:** All LOB nodes (`OrderPool` with 32-bit intrusive indices), open-addressing order map (`FlatOrderMap` with SplitMix64 + Knuth backward-shift deletion-zero tombstones),
`BitsetIndex` (65,536 ticks in 8.1 KiB), min-heap `LatencyScheduler`, and `RiskLedger` curves are pre-allocated prior to simulation. Verified via both a runtime global `operator new` guard and Valgrind DHAT.
- **$O(1)$ Hybrid L3/L2 Order Book:** `MboBook` (L3 FIFO queue-position tracking via monotonic `order_seq_`) and `MbpBook` (L2 flat grid) share a 3-level 64-bit hierarchical bitset (`tzcnt`/`lzcnt`) and
128-bit Barrett multiplicative-inverse tick mapper, unified via a C++20 `OrderBookView` concept (`if constexpr` zero-overhead dispatch).
- **Live / Replay Bit-Exact Parity:** `MmapTapeStream` and `ShmConsumer` satisfy the same C++20 `EventStream` concept, guaranteeing identical fill, position, cash, and equity outcomes across direct
`mmap` backtests, Rust-over-SHM replays, and Python `pybind11` runs.
- **Lifetime-Safe Zero-Copy Python Bindings:** `BacktestResult` exposes `get_pnl_array()`, `get_pnl_timestamps()`, and structuredd `get_fills_array()` backed by `py::capsule`-owned
`std:shared_ptr<RiskLedger>` views marked read-only (`setflags(write=False)`), with GIL release (`py::gil_scoped_release`) for multi-threaded `ThreadPoolExecutor` sweeps.

---

## Verified Benchmarks & Profiling Results

> **Test Environment:** AMD Ryzen 7 250 (Zen 4, 8C/16T, unified 16 MiB L3 CCX), Linux 6.18.58 (WSL2 / Hyper-V), Clang 21.1.8, GCC 15.2.0, Rust 1.93.1, Python 3.14.4 + `pybind11` 3.1.0 + NumPy 2.3.5.
Distinct physical cores pinned (`cpu2` producer → `cpu4` consumer, avoiding SMT sibling pairs).

### 1. Cross-Language IPC Benchmark (`qe-ipc-bench`, 64B `MarketEvent`)

| Mode / Compiler | Throughput | Bandwidth | Latency | Verification |
| :--- | :---: | :---: | :---: | :--- |
| Saturated (20M events) — **GCC 15 (`release-gcc`)** | **`589.08 M msg/s`** | `37.70 GB/s` | `1.7 ns/msg` | XOR checksum match |
| Saturated (20M events) — **Clang 21 (`release-bench`)** | **`427.14 M msg/s`** | `27.34 GB/s` | `2.3 ns/msg` | XOR checksum match |
| Paced (500k events, 500ns / 2000ns) — **Clang & GCC** | — | — | **`p50 = 59–69 ns`** (`< 1 μs` target) | `skew = 0`, ABI parity PASS |

*Tail latency note:* Under WSL2 virtualization, `p90 ≈ 2.0 μs` and `p99 ≈ 5.6–6.2 μs` remain invariant across 500 ns and 2000 ns pacing, isolating Hyper-V vCPU scheduling / AMD-V `pausefilter` jitter
from the ~60 ns bare-ring IPC floor.

### 2. Full L3 Matching Engine Throughput (`qe_valgrind_harness`, 2,000,000 events)

| Compiler Preset | Elapsed | Throughput | Fills (Maker / Taker) | Hot-Path Allocs |
| :--- | :---: | :---: | :---: | :---: |
| **Clang 21 (`release-bench`, `-flto=thin`)** | `0.1540 s` | **`12.99 M msg/s`** (`~77 ns/ev`) | `1,146 (3 / 1,143)` | **`0`** |
| **GCC 15 (`release-gcc`, `-flto=auto`)** | `0.1826 s` | **`10.95 M msg/s`** (`~91 ns/ev`) | `1,146 (3 / 1,143)` | **`0`** |

### 3. Zero Dynamic Allocation Proof (Valgrind 3.26.0, 200,000 L3 events)

- **Memcheck:** `0 errors`, `0 leaks`, `11 allocs, 11 frees`, runtime `AllocGuard`: `hot_allocs=0`.
- **DHAT:** `Total: 48,192,048 bytes in 11 blocks` == `At t-gmax: 48,192,048 bytes in 11 blocks`, `At t-end: 0 bytes` — proves **zero transient or hot-path heap allocations** during simulation.

### 4. 3-Way Bit-Exact Parity & Latency Sensitivity Sweep (200,000 L3 events)

- **Parity (`oe_latency = 5 μs`):** C++ `mmap` CLI (`7.91 M msg/s`), Rust `qe-replayer` → SHM → C++ CLI (`9.43 M msg/s`), and Python `pybind11` (`9.38 M msg/s`) all yield exact integer parity:
`fills=318 (M=2, T=316)`, `pos_scaled=-100,000,000`, `cash_scaled=8,891,882,196,800`, `equity_scaled=-140,826,303,200`.
- **Parallel Python Latency Sweep (5 concurrent threads, GIL released):**

| Latency (ms) | Fills (Maker / Taker) | Mark-to-Market Equity ($) | Max Drawdown ($) | Per-Thread Rate |
| :---: | :---: | :---: | :---: | :---: |
| `0.000` | `318 (2 / 316)` | `-1,408.28` | `1,408.62` | `9.58 M msg/s` |
| `0.005` | `318 (2 / 316)` | `-1,408.26` | `1,408.60` | `9.38 M msg/s` |
| `0.100` | `417 (2 / 415)` | `-1,850.04` | `1,850.67` | `9.81 M msg/s` |
| `1.000` | `810 (16 / 794)` | `-3,536.34` | `3,538.04` | `9.45 M msg/s` |
| `2.500` | `806 (1 / 805)` | `-3,587.24` | `3,588.54` | `9.38 M msg/s` |

*(Increasing order-entry latency causes signal-time passive BBO quotes to arrive stale, cross the moved book as takers, and incur 5 bps taker fees plus adverse selection.)*

---

## Build, Test & Reproduce

### Full Build & Sanitizer Test Suite
```bash
# Release build (Rust workspace + C++20 Clang 21)
make PRESET=release-bench all

# Run Rust tests (6), C++ ASan+UBSan tests (18), and C++ TSan tests (18)
make test
```

### IPC & Valgrind Zero-Alloc Benchmarks
```bash
# Cross-language SHM IPC benchmark (Rust cpu2 -> C++ cpu4)
./scripts/run_ipc_bench.sh release-bench

# Valgrind Memcheck + DHAT zero-allocation verification
./scripts/run_valgrind_dhat.sh
```

### Live / Replay Bit-Exact Parity
```bash
./target/release/qe-replayer --generate /tmp/parity_l3.bin --events 200000 --mode l3

# Path A: Direct C++ mmap replay
./build/release-bench/qe_engine_cli --source mmap --mode l3 --tape /tmp/parity_l3.bin --core 4

# Path B: Rust SHM producer -> C++ SHM consumer
./target/release/qe-replayer --tape /tmp/parity_l3.bin --shm /qe_parity_0 --core 2 &
./build/release-bench/qe_engine_cli --source shm --mode l3 --shm /qe_parity_0 --core 4
wait
```

### Python Research Interface (`pybind11`)
```bash
python3 -m venv venv && source venv/bin/activate
pip install numpy matplotlib pytest pybind11

cmake --preset release-bench \
  -DQE_BUILD_PYTHON=ON \
  -DPython_EXECUTABLE="$(which python)" \
  -Dpybind11_DIR="$(python -m pybind11 --cmakedir)"
cmake --build --preset release-bench --target core_engine

PYTHONPATH=build/release-bench:python pytest -v python/tests/test_zero_copy.py
PYTHONPATH=build/release-bench:python python python/qe_research/sweep_and_plot.py /tmp/parity_l3.bin docs/assets/latency_sweep_pnl.png
```

```python
import core_engine
import numpy as np

env = core_engine.HybridEnvironment(
    shared_mem_name="/qe_parity_0",   # or tape_path="/tmp/parity_l3.bin"
    latency_model="constant",
    latency_ms=2.5,
)
result = env.run()
pnl_curve = np.array(result.get_pnl_array(), copy=False)
print(f"Total Equity: {pnl_curve[-1]:.2f}")
```
