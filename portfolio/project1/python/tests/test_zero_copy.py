import concurrent.futures
import gc
import os
import subprocess
from pathlib import Path
from typing import assert_type
import numpy as np
import pytest
import core_engine

TAPE_PATH = Path("/tmp/parity_l3.bin")

@pytest.mark.skipif(not TAPE_PATH.exists(), reason="Generate /tmp/parity_l3.bin first via qe-replayer")
def test_zero_copy_lifetime_and_cli_parity():
    env = core_engine.HybridEnvironment(
        tape_path=str(TAPE_PATH),
        latency_model="constant",
        latency_ms=0.005,
        mode="l3"
    )
    result = env.run()

    # 1. Bit-exact parity with C++ qe_engine_cli
    assert result.events_processed == 200_000
    assert result.total_fills == 318
    assert result.maker_fills == 2
    assert result.taker_fills == 316
    assert result.position_scaled == -100_000_000
    assert result.cash_scaled == 8_891_882_196_800
    assert result.equity_scaled == -140_826_303_200

    # 2. Zero-copy identity & read-only enforcement
    pnl_a = result.get_pnl_array()
    pnl_b = np.array(result.get_pnl_array(), copy=False)
    ts = result.get_pnl_timestamps()
    fills = result.get_fills_array()

    assert pnl_a.ndim == 1 and pnl_a.size > 0
    assert pnl_a.size == ts.size
    assert fills.size == result.total_fills
    assert np.shares_memory(pnl_a, pnl_b)
    assert pnl_a.__array_interface__["data"][0] == pnl_b.__array_interface__["data"][0]
    assert not pnl_a.flags.writeable
    with pytest.raises(ValueError):
        pnl_a[0] = 0.0

    expected_last = float(pnl_a[-1])
    expected_sum = float(pnl_a.sum())

    # 3. Capsule lifetime safety: dropping BacktestResult must NOT dangle the NumPy view
    del result, pnl_b, ts, fills
    gc.collect()
    assert float(pnl_a[-1]) == expected_last
    assert float(pnl_a.sum()) == expected_sum

@pytest.mark.skipif(not TAPE_PATH.exists(), reason="Generate /tmp/parity_l3.bin first via qe-replayer")
def test_gil_released_parallel_sweep():
    thresholds = [0.15, 0.25, 0.35, 0.45]

    def run_one(thr: float) -> tuple[float, int, float]:
        env = core_engine.HybridEnvironment(
            tape_path=str(TAPE_PATH),
            latency_model="constant",
            latency_ms=0.005,
            entry_threshold=thr,
        )
        res = env.run()
        return (thr, res.total_fills, res.final_equity)

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        rows = list(pool.map(run_one, thresholds))

    assert len(rows) == len(thresholds)
    assert all(fills >= 0 for _, fills, _ in rows)

@pytest.mark.skipif(not TAPE_PATH.exists(), reason="Generate /tmp/parity_l3.bin first via qe-replayer")
def test_shm_replay_to_python_bit_exact_parity():
    shm_name = f"/qe_py_test_{os.getpid()}"
    proc = subprocess.Popen(
        ["./target/release/qe-replayer", "--tape", str(TAPE_PATH), "--shm", shm_name, "--core", "2"]
    )
    try:
        env = core_engine.HybridEnvironment(
            shared_mem_name=shm_name,
            latency_model="constant",
            latency_ms=0.005,
            mode="l3",
        )
        res = env.run()
        pnl = np.array(res.get_pnl_array(), copy=False)
        assert res.events_processed == 200_000
        assert res.total_fills == 318
        assert res.maker_fills == 2
        assert res.taker_fills == 316
        assert res.position_scaled == -100_000_000
        assert res.cash_scaled == 8_891_882_196_800
        assert res.equity_scaled == -140_826_303_200
        assert pnl.size > 0
    finally:
        proc.wait(timeout=10)
        assert proc.returncode == 0
