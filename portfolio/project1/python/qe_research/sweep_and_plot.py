import concurrent.futures
import sys
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import core_engine

def run_latency_point(tape_path: str, latency_ms: float) -> dict:
    env = core_engine.HybridEnvironment(
        tape_path=tape_path,
        latency_model="zero" if latency_ms == 0.0 else "constant",
        latency_ms=latency_ms,
        mode="l3",
    )
    res = env.run()
    pnl = np.array(res.get_pnl_array(), copy=False)
    ts = np.array(res.get_pnl_timestamps(), copy=False)
    running_peak = np.maximum.accumulate(pnl) if pnl.size else np.array([0.0])
    max_dd = float(np.max(running_peak - pnl)) if pnl.size else 0.0
    return {
        "latency_ms": latency_ms,
        "pnl": pnl,
        "ts_s": (ts - ts[0]) / 1e9 if ts.size else np.array([]),
        "fills": res.total_fills,
        "maker": res.maker_fills,
        "taker": res.taker_fills,
        "final_equity": res.final_equity,
        "max_dd": max_dd,
        "mops": res.throughput_mops,
    }

def main() -> None:
    tape = sys.argv[1] if len(sys.argv) > 1 else "/tmp/parity_l3.bin"
    out_png = sys.argv[2] if len(sys.argv) > 2 else "latency_sweep_pnl.png"
    latencies_ms = [0.0, 0.005, 0.1, 1.0, 2.5]

    with concurrent.futures.ThreadPoolExecutor(max_workers=len(latencies_ms)) as pool:
        results = list(pool.map(lambda l: run_latency_point(tape, l), latencies_ms))

    print(f"{'Latency(ms)':>11} | {'Fills(M/T)':>13} | {'Equity($)':>12} | {'MaxDD($)':>10} | {'Rate(M/s)':>9}")
    print("-" * 68)
    fig, ax = plt.subplots(figsize=(10, 5))
    for r in results:
        print(
            f"{r['latency_ms']:11.3f} | "
            f"{r['fills']:5d} ({r['maker']:2d}/{r['taker']:3d}) | "
            f"{r['final_equity']:12.2f} | "
            f"{r['max_dd']:10.2f} | "
            f"{r['mops']:9.2f}"
        )
        ax.plot(r["ts_s"], r["pnl"], label=f"{r['latency_ms']:.3f} ms ({r['fills']} fills)")

    ax.set_title("OBI Market Maker - Latency Sensitivity Sweep (Zero-Copy NumPy)")
    ax.set_xlabel("Simulated Exchange Time (s)")
    ax.set_ylabel("Mark-to-Market Equity ($)")
    ax.grid(True, alpha=0.3)
    ax.legend()
    fig.tight_layout()
    fig.savefig(out_png, dpi=150)
    print(f"Saved plot to {out_png}")

if __name__ == "__main__":
    main()
