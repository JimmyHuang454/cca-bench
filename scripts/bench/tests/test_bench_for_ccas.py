#!/usr/bin/env python3
"""Unit and ns-3 parity tests ensuring `bench-for-ccas` strictly obeys the 6-column Lines CSV specification."""

from __future__ import annotations

import csv
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
NS3_ROOT = ROOT / "ns3" / "ns-3"
OVERLAY_CCAS_DIR = ROOT / "ns3" / "ns3-overlay" / "scratch" / "bench-for-ccas"
BENCH_DATASETS_DIR = ROOT / "datasets" / "bench-for-ccas"
FULL_DUPLEX_DIR = BENCH_DATASETS_DIR / "full-duplex"
HTTP2_WORKLOAD = ROOT / "datasets" / "workloads" / "http2_mux_rr.csv"

BINARY_CANDIDATES = [
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-optimized",
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-default",
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-debug",
]

if str(OVERLAY_CCAS_DIR) not in sys.path:
    sys.path.insert(0, str(OVERLAY_CCAS_DIR))
import run_bench  # noqa: E402


def _find_binary() -> Path | None:
    for cand in BINARY_CANDIDATES:
        if cand.is_file():
            return cand
    return None


class BenchForCcasParityTests(unittest.TestCase):
    """Verify CSV parsing rules, 4-state gate physics, carry-forward, multi-hop, phase shift, and workloads."""

    @classmethod
    def setUpClass(cls) -> None:
        bin_path = _find_binary()
        if bin_path is None:
            raise unittest.SkipTest("Run `make build-ccas` before executing bench-for-ccas tests.")
        cls.binary = bin_path

    def _run(
        self,
        *,
        trace_csv: Path | None = None,
        hop_csvs: list[Path] | None = None,
        cca: str = "cubic",
        workload: str = "bulk",
        duration_s: float = 5.0,
        warmup_s: float = 1.0,
        loop: bool = True,
        duplex: bool = False,
        pacing: bool = True,
        preserve_order: bool = True,
        phase_frac: float = 0.0,
        seed: int = 42,
        run_idx: int = 1,
        extra_args: list[str] | None = None,
        out_csv: Path | None = None,
    ) -> dict:
        cmd: list[str] = [str(self.binary)]
        if hop_csvs is not None:
            cmd.append(f"--hopTraces={','.join(str(p) for p in hop_csvs)}")
        elif trace_csv is not None:
            cmd.append(f"--traceLines={trace_csv}")
        else:
            raise ValueError("Specify trace_csv or hop_csvs")

        cmd.extend(
            [
                f"--cca={cca}",
                f"--workload={workload}",
                f"--durationS={duration_s}",
                f"--warmupS={warmup_s}",
                f"--loop={'true' if loop else 'false'}",
                f"--duplex={'true' if duplex else 'false'}",
                f"--pacing={'true' if pacing else 'false'}",
                f"--preserveOrder={'true' if preserve_order else 'false'}",
                f"--phaseFrac={phase_frac:.6f}",
                f"--seed={seed}",
                f"--run={run_idx}",
            ]
        )
        if out_csv is not None:
            cmd.append(f"--outCsv={out_csv}")
        if extra_args:
            cmd.extend(extra_args)

        proc = subprocess.run(cmd, cwd=NS3_ROOT, capture_output=True, text=True)
        if proc.returncode != 0:
            self.fail(
                f"bench-for-ccas exited {proc.returncode}:\nCMD: {' '.join(cmd)}\n"
                f"STDERR:\n{proc.stderr}\nSTDOUT:\n{proc.stdout}"
            )
        return run_bench.parse_bench_stdout(proc.stdout)

    def _run_expect_fail(self, trace_csv: Path, msg: str) -> None:
        cmd = [
            str(self.binary),
            f"--traceLines={trace_csv}",
            "--cca=cubic",
            "--workload=bulk",
            "--durationS=1.0",
            "--warmupS=0.0",
        ]
        proc = subprocess.run(cmd, cwd=NS3_ROOT, capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0, f"Expected failure for invalid CSV ({msg}), got rc=0")

    def test_01_static_capacity_base_rtt_and_norm_power(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            csv_path = Path(tmp) / "static.csv"
            csv_path.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,4,15,200,48 Mbps up / 15 ms\n"
                "0,D,10,25,200,120 Mbps down / 25 ms\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res = self._run(trace_csv=csv_path, cca="cubic", duration_s=5.0, warmup_s=1.0)
            self.assertAlmostEqual(res["cap_mbps"], 48.0, places=2)
            self.assertAlmostEqual(res["base_rtt_ms"], 40.0, places=2)
            self.assertGreaterEqual(res["goodput_mbps"], 42.0)
            self.assertLessEqual(res["goodput_mbps"], 48.0)
            self.assertGreaterEqual(res["tcp_rtt_p50_ms"], 40.0)
            self.assertGreater(res["norm_power_p95"], 0.0)
            self.assertLessEqual(res["norm_power_p95"], res["norm_power_mean"] + 1e-4)
            self.assertLessEqual(res["norm_power_mean"], res["util"] + 1e-4)
            self.assertLessEqual(res["util"], 1.0)
            expected_p95 = res["util"] * res["base_rtt_ms"] / (res["base_rtt_ms"] + res["qdelay_p95_ms"])
            self.assertAlmostEqual(res["norm_power_p95"], expected_p95, delta=0.005)

    def test_02_full_duplex_u_d_and_b_semantics(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            asym = Path(tmp) / "asym_duplex.csv"
            asym.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,6,10,200,72 Mbps up\n"
                "0,D,2,30,200,24 Mbps down\n"
                "8000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_asym = self._run(trace_csv=asym, cca="bbr", duration_s=8.0, warmup_s=2.0, duplex=True)
            self.assertAlmostEqual(res_asym["cap_mbps"], 72.0, places=2)
            # Forward goodput must exceed the 24 Mbps reverse bottleneck, proving U/D independence
            self.assertGreater(res_asym["goodput_mbps"], 25.0)
            self.assertLessEqual(res_asym["goodput_mbps"], 72.0)
            self.assertIsNotNone(res_asym["rev_goodput_mbps"])
            self.assertGreater(res_asym["rev_goodput_mbps"], 18.0)
            self.assertLessEqual(res_asym["rev_goodput_mbps"], 24.0)

            sym = Path(tmp) / "sym_b.csv"
            sym.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,B,3,12,200,36 Mbps symmetric via dir=B\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_sym = self._run(trace_csv=sym, cca="bbr", duration_s=5.0, warmup_s=1.0, duplex=True)
            self.assertAlmostEqual(res_sym["cap_mbps"], 36.0, places=2)
            self.assertAlmostEqual(res_sym["base_rtt_ms"], 24.0, places=2)
            self.assertGreater(res_sym["goodput_mbps"], 20.0)
            self.assertLessEqual(res_sym["goodput_mbps"], 36.0)
            self.assertGreater(res_sym["rev_goodput_mbps"], 20.0)
            self.assertLessEqual(res_sym["rev_goodput_mbps"], 36.0)

    def test_03_policer_zero_queue_and_shaper_queue_bound(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            policer = Path(tmp) / "policer.csv"
            policer.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,3,10,0,36 Mbps bufferless policer\n"
                "0,D,10,10,200,downlink\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_p = self._run(trace_csv=policer, cca="bbr", duration_s=5.0, warmup_s=1.0)
            self.assertEqual(res_p["qdelay_p50_ms"], 0.0)
            self.assertEqual(res_p["qdelay_p95_ms"], 0.0)
            self.assertEqual(res_p["qdelay_p99_ms"], 0.0)
            self.assertGreater(res_p["drop_policer"], 0)
            self.assertEqual(res_p["drop_tail"], 0)
            self.assertEqual(res_p["drop_flush"], 0)
            self.assertGreater(res_p["goodput_mbps"], 20.0)
            self.assertLessEqual(res_p["goodput_mbps"], 36.0)

            shaper = Path(tmp) / "shaper.csv"
            shaper.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,2,10,50,24 Mbps shaper with 50 pkt (25 ms max) queue\n"
                "0,D,10,10,200,downlink\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_s = self._run(trace_csv=shaper, cca="cubic", duration_s=6.0, warmup_s=1.0)
            self.assertGreater(res_s["qdelay_p95_ms"], 10.0)
            self.assertLessEqual(res_s["qdelay_p99_ms"], 26.5)
            self.assertGreater(res_s["drop_tail"], 0)
            self.assertEqual(res_s["drop_policer"], 0)

    def test_04_hold_vs_flush_outage_physics(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            hold = Path(tmp) / "hold.csv"
            hold.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,4,10,400,48 Mbps / 400 pkt queue\n"
                "0,D,10,10,400,downlink\n"
                "2000,U,0,,,100 ms Hold\n"
                "2100,U,4,10,,resume and drain\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_hold = self._run(trace_csv=hold, cca="cubic", duration_s=5.0, warmup_s=0.5)
            self.assertEqual(res_hold["drop_flush"], 0)
            self.assertGreaterEqual(res_hold["qdelay_p99_ms"], 85.0)

            flush = Path(tmp) / "flush.csv"
            flush.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,4,10,400,48 Mbps / 400 pkt queue\n"
                "0,D,10,10,400,downlink\n"
                "2000,U,0,-1,0,100 ms Flush (queue=0)\n"
                "2100,U,4,10,400,resume\n"
                "5000,B,0,,,end\n",
                encoding="utf-8",
            )
            res_flush = self._run(trace_csv=flush, cca="cubic", duration_s=5.0, warmup_s=0.5)
            self.assertGreater(res_flush["drop_flush"], 0)

    def test_05_dynamic_queue_shrink_and_empty_field_carry_forward(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            shrink = Path(tmp) / "shrink.csv"
            ts_csv = Path(tmp) / "ts.csv"
            shrink.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,4,10,400,48 Mbps / 10 ms / 400 pkts\n"
                "0,D,10,10,400,downlink\n"
                "3000,U,,,40,queue-only shrink keeping speed=4 and delay=10\n"
                "6000,B,0,,,end\n",
                encoding="utf-8",
            )
            res = self._run(
                trace_csv=shrink,
                cca="cubic",
                duration_s=6.0,
                warmup_s=3.5,
                out_csv=ts_csv,
            )
            self.assertAlmostEqual(res["cap_mbps"], 48.0, places=2)
            self.assertAlmostEqual(res["base_rtt_ms"], 20.0, places=2)
            self.assertLessEqual(res["qdelay_p99_ms"], 11.5)

            with ts_csv.open("r", encoding="utf-8") as f:
                rows = list(csv.DictReader(f))
            pre_max = max(int(r["q_occ_pkts"]) for r in rows if float(r["time_s"]) < 3.0)
            post_max = max(int(r["q_occ_pkts"]) for r in rows if float(r["time_s"]) >= 3.2)
            self.assertGreater(pre_max, 40)
            self.assertLessEqual(post_max, 40)

    def test_06_same_ms_multibatch_and_oneshot_phys_loss(self) -> None:
        lines = [
            "time_ms,dir,speed,delay_ms,queue_capability,comment",
            "0,U,4,10,200,48 Mbps / 10 ms / 200 pkts",
            "0,D,10,10,200,downlink",
        ]
        # Avoid t=100,1100,3100 SYNs; use empty delay at t+1 to verify -1 does NOT carry forward
        for t in range(113, 5000, 20):
            lines.append(f"{t},U,2,10,,first 2 pkts at 10ms")
            lines.append(f"{t},U,1,25,,3rd pkt jitter 25ms")
            lines.append(f"{t},U,1,-1,,4th pkt physical drop")
            lines.append(f"{t + 1},U,4,,,carry forward delay=25ms NOT -1")
        lines.append("5000,B,0,,,end")

        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "multibatch_phys.csv"
            p.write_text("\n".join(lines) + "\n", encoding="utf-8")
            res = self._run(trace_csv=p, cca="bbr", duration_s=5.0, warmup_s=1.0)
            self.assertGreater(res["drop_phys"], 0)
            self.assertGreater(res["goodput_mbps"], 20.0)
            # Subsequent ticks carry forward delay=25ms (+10ms down = 35ms base RTT)
            self.assertGreater(res["base_rtt_ms"], 33.0)
            self.assertLessEqual(res["base_rtt_ms"], 35.5)

    def test_07_multihop_cascade_aggregation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            hop1 = Path(tmp) / "hop1.csv"
            hop2 = Path(tmp) / "hop2.csv"
            hop1.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,12,5,0,hop1 144 Mbps bufferless policer / 5 ms\n"
                "0,D,20,5,200,downlink\n"
                "8000,B,0,,,end\n",
                encoding="utf-8",
            )
            hop2.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,3,15,60,hop2 36 Mbps shaper / 15 ms / 60 pkts (20 ms max)\n"
                "0,D,20,15,200,downlink\n"
                "8000,B,0,,,end\n",
                encoding="utf-8",
            )
            res = self._run(hop_csvs=[hop1, hop2], cca="bbr", duration_s=8.0, warmup_s=1.0)
            self.assertEqual(res["hops"], 2)
            self.assertAlmostEqual(res["cap_mbps"], 36.0, places=2)
            self.assertAlmostEqual(res["base_rtt_ms"], 40.0, places=2)
            self.assertEqual(len(res["per_hop"]), 2)
            self.assertEqual(res["per_hop"][0]["q95_ms"], 0.0)
            self.assertEqual(res["per_hop"][0]["tail_drops"], 0)
            self.assertGreater(res["per_hop"][1]["q95_ms"], 5.0)
            self.assertLessEqual(res["per_hop"][1]["q95_ms"], 21.5)

    def test_08_loop_phase_shift_and_no_loop_stop(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            step = Path(tmp) / "step.csv"
            step.write_text(
                "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
                "0,U,2,10,200,0..1s: 24 Mbps / 10 ms\n"
                "0,D,10,10,200,downlink 10 ms\n"
                "1000,U,6,30,200,1..2s: 72 Mbps / 30 ms\n"
                "2000,B,0,,,end\n",
                encoding="utf-8",
            )
            r0 = self._run(trace_csv=step, cca="bbr", duration_s=3.0, warmup_s=0.0, loop=True, phase_frac=0.0)
            self.assertAlmostEqual(r0["cap_mbps"], 40.0, delta=0.05)
            self.assertAlmostEqual(r0["base_rtt_ms"], 26.67, delta=0.05)

            r5 = self._run(trace_csv=step, cca="bbr", duration_s=3.0, warmup_s=0.0, loop=True, phase_frac=0.5)
            self.assertAlmostEqual(r5["cap_mbps"], 56.0, delta=0.05)
            self.assertAlmostEqual(r5["base_rtt_ms"], 33.33, delta=0.05)
            self.assertGreater(r5["goodput_mbps"], r0["goodput_mbps"])

            rn = self._run(trace_csv=step, cca="cubic", duration_s=4.0, warmup_s=2.5, loop=False)
            self.assertEqual(rn["cap_mbps"], 0.0)
            self.assertEqual(rn["goodput_mbps"], 0.0)

    def test_09_invalid_csv_rejection(self) -> None:
        bad_cases = {
            "unit_time": "time_ms,dir,speed,delay_ms,queue_capability,comment\n0ms,U,4,10,200,bad\n1000,B,0,,,end\n",
            "unit_speed": "time_ms,dir,speed,delay_ms,queue_capability,comment\n0,U,48mbps,10,200,bad\n1000,B,0,,,end\n",
            "unit_queue": "time_ms,dir,speed,delay_ms,queue_capability,comment\n0,U,4,10,200kb,bad\n1000,B,0,,,end\n",
            "bad_dir": "time_ms,dir,speed,delay_ms,queue_capability,comment\n0,X,4,10,200,bad\n1000,B,0,,,end\n",
            "non_monotonic": "time_ms,dir,speed,delay_ms,queue_capability,comment\n500,U,4,10,200,later\n100,U,4,10,200,earlier\n1000,B,0,,,end\n",
            "neg_delay": "time_ms,dir,speed,delay_ms,queue_capability,comment\n0,U,4,-5,200,bad\n1000,B,0,,,end\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, content in bad_cases.items():
                p = Path(tmp) / f"{name}.csv"
                p.write_text(content, encoding="utf-8")
                self._run_expect_fail(p, name)

    def test_10_all_scenario_csvs_schema_and_workloads_smoke(self) -> None:
        scenario_groups = ("scenario-wireless", "scenario-wired", "scenario-multihop")
        scenario_csvs: list[Path] = []
        for grp in scenario_groups:
            scenario_csvs.extend(sorted((FULL_DUPLEX_DIR / grp).rglob("*.csv")))
        self.assertGreaterEqual(len(scenario_csvs), 30)
        for p in scenario_csvs:
            with p.open("r", encoding="utf-8") as f:
                rows = list(csv.reader(f))
            self.assertGreaterEqual(len(rows), 3, p.name)
            self.assertEqual(rows[0][:5], ["time_ms", "dir", "speed", "delay_ms", "queue_capability"], p.name)
            prev_ms = -1
            for r in rows[1:]:
                self.assertGreaterEqual(len(r), 5, f"{p.name}: {r}")
                ms = int(r[0])
                self.assertGreaterEqual(ms, prev_ms, f"{p.name} non-monotonic {ms} < {prev_ms}")
                prev_ms = ms
                self.assertIn(r[1].upper(), {"U", "D", "B"}, p.name)
            self.assertGreater(prev_ms, 0, p.name)
            if p.parent.name == "scenario-wireless":
                self.assertGreaterEqual(prev_ms, 120000, f"{p.name} duration {prev_ms}ms < 120000ms")

        hd = FULL_DUPLEX_DIR / "scenario-wired" / "home_duplex.csv"
        r_bulk = self._run(trace_csv=hd, workload="bulk", duration_s=6.0, warmup_s=1.0)
        self.assertGreater(r_bulk["norm_power_mean"], 0.0)

        r_v3 = self._run(trace_csv=hd, workload="bulk", cca="copa-auto-v3", duration_s=6.0, warmup_s=1.0)
        self.assertGreater(r_v3["goodput_mbps"], 10.0)
        self.assertGreater(r_v3["norm_power_mean"], 0.0)

        for nc_cca in ("copa-nc", "copa-auto-v3-nc"):
            r_nc = self._run(trace_csv=hd, workload="bulk", cca=nc_cca, duration_s=6.0, warmup_s=1.0)
            self.assertGreater(r_nc["goodput_mbps"], 10.0, nc_cca)
            self.assertGreater(r_nc["norm_power_mean"], 0.0, nc_cca)

        r_rct = self._run(
            trace_csv=hd,
            workload="rct",
            duration_s=6.0,
            warmup_s=1.0,
            extra_args=["--reqSizeKB=64", "--reqIntervalMs=40"],
        )
        self.assertGreater(r_rct["rct_n"], 0)
        self.assertGreaterEqual(r_rct["rct_slowdown_gmean"], 1.0)

        r_fct = self._run(trace_csv=hd, workload="fct", duration_s=8.0, warmup_s=1.0)
        self.assertGreater(r_fct["fct_n"], 0)
        self.assertIsNotNone(r_fct["fct_small_n"])

        r_http2 = self._run(
            trace_csv=hd,
            workload="http2",
            duration_s=10.0,
            warmup_s=1.0,
            extra_args=[f"--workloadFile={HTTP2_WORKLOAD}"],
        )
        self.assertGreater(r_http2["rct_n"], 0)
        self.assertGreaterEqual(r_http2["rct_slowdown_gmean"], 1.0)

        mh_dir = FULL_DUPLEX_DIR / "scenario-multihop" / "edge_policer_to_core_router"
        r_mh = self._run(
            hop_csvs=[mh_dir / "hop1_policer.csv", mh_dir / "hop2_router.csv"],
            workload="bulk",
            duration_s=5.0,
            warmup_s=1.0,
        )
        self.assertEqual(r_mh["hops"], 2)
        self.assertGreater(r_mh["goodput_mbps"], 10.0)

    def test_11_markdown_report_best_bold_and_percentages(self) -> None:
        import json

        payload = {
            "generated_at": "2026-11-28T10:30:00+00:00",
            "ns3_root": str(NS3_ROOT),
            "config": {
                "ccas": ["cubic", "bbr", "copa"],
                "workloads": ["bulk", "http2"],
                "sim_params": {
                    "duration_s": 25.0,
                    "http2_duration_s": 38.0,
                    "warmup_s": 2.0,
                    "repeats": 2,
                },
                "datasets": [
                    {"name": "5g_sub6_2mb", "description": "5G Sub-6G (2 MB queue)"},
                    {"name": "zero_qd_case", "description": "Zero qdelay policer case"},
                ],
            },
            "results": [
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "bulk", "cca": "cubic",
                    "goodput_mbps": 146.13, "util": 0.9658, "norm_power_mean": 0.2506, "norm_power_p95": 0.0947,
                    "qdelay_p50_ms": 44.39, "qdelay_p95_ms": 221.41, "retrans_pct": 0.05,
                    "rto_count": 0, "drop_tail": 135, "drop_policer": 0, "drop_phys": 0, "drop_flush": 0,
                },
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "bulk", "cca": "bbr",
                    "goodput_mbps": 141.68, "util": 0.9365, "norm_power_mean": 0.3763, "norm_power_p95": 0.1134,
                    "qdelay_p50_ms": 20.66, "qdelay_p95_ms": 174.27, "retrans_pct": 0.0,
                    "rto_count": 0, "drop_tail": 0, "drop_policer": 0, "drop_phys": 0, "drop_flush": 0,
                },
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "bulk", "cca": "copa",
                    "goodput_mbps": 132.62, "util": 0.8760, "norm_power_mean": 0.7420, "norm_power_p95": 0.5849,
                    "qdelay_p50_ms": 0.74, "qdelay_p95_ms": 12.32, "retrans_pct": 0.0,
                    "rto_count": 0, "drop_tail": 0, "drop_policer": 0, "drop_phys": 0, "drop_flush": 0,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "bulk", "cca": "cubic",
                    "goodput_mbps": 37.08, "util": 0.7766, "norm_power_mean": 0.6786, "norm_power_p95": 0.4390,
                    "qdelay_p50_ms": 0.0, "qdelay_p95_ms": 13.85, "retrans_pct": 0.29,
                    "rto_count": 0, "drop_tail": 0, "drop_policer": 172, "drop_phys": 0, "drop_flush": 98,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "bulk", "cca": "bbr",
                    "goodput_mbps": 44.37, "util": 0.9295, "norm_power_mean": 0.7424, "norm_power_p95": 0.4616,
                    "qdelay_p50_ms": 0.0, "qdelay_p95_ms": 18.25, "retrans_pct": 5.13,
                    "rto_count": 0, "drop_tail": 0, "drop_policer": 4471, "drop_phys": 0, "drop_flush": 118,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "bulk", "cca": "copa",
                    "goodput_mbps": 37.46, "util": 0.7853, "norm_power_mean": 0.7692, "norm_power_p95": 0.7450,
                    "qdelay_p50_ms": 0.0, "qdelay_p95_ms": 0.0, "retrans_pct": 24.92,
                    "rto_count": 0, "drop_tail": 0, "drop_policer": 25096, "drop_phys": 0, "drop_flush": 5,
                },
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "http2", "cca": "cubic",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 196.44, "retrans_pct": 0.0,
                    "rct_n": 1229, "rct_slowdown_mean": 6.53, "rct_slowdown_p50": 4.77, "rct_slowdown_p95": 18.39, "rct_slowdown_gmean": 4.83,
                },
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "http2", "cca": "bbr",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 246.06, "retrans_pct": 0.0,
                    "rct_n": 1229, "rct_slowdown_mean": 6.36, "rct_slowdown_p50": 4.48, "rct_slowdown_p95": 18.39, "rct_slowdown_gmean": 4.59,
                },
                {
                    "dataset": "5g_sub6_2mb", "hops": 1, "workload": "http2", "cca": "copa",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 124.91, "retrans_pct": 0.0,
                    "rct_n": 1229, "rct_slowdown_mean": 8.27, "rct_slowdown_p50": 4.96, "rct_slowdown_p95": 34.87, "rct_slowdown_gmean": 5.30,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "http2", "cca": "cubic",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 1.80, "retrans_pct": 0.70,
                    "rct_n": 1229, "rct_slowdown_mean": 18.24, "rct_slowdown_p50": 16.75, "rct_slowdown_p95": 41.67, "rct_slowdown_gmean": 13.72,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "http2", "cca": "bbr",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 20.91, "retrans_pct": 4.12,
                    "rct_n": 1229, "rct_slowdown_mean": 18.23, "rct_slowdown_p50": 16.38, "rct_slowdown_p95": 41.83, "rct_slowdown_gmean": 13.91,
                },
                {
                    "dataset": "zero_qd_case", "hops": 1, "workload": "http2", "cca": "copa",
                    "goodput_mbps": 4.28, "qdelay_p95_ms": 7.91, "retrans_pct": 25.41,
                    "rct_n": 1229, "rct_slowdown_mean": 19.33, "rct_slowdown_p50": 18.67, "rct_slowdown_p95": 39.47, "rct_slowdown_gmean": 15.08,
                },
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp)
            (out_dir / "summary.json").write_text(json.dumps(payload), encoding="utf-8")
            subprocess.run(
                [sys.executable, str(OVERLAY_CCAS_DIR / "run_bench.py"), "--report-only", str(out_dir)],
                check=True,
                capture_output=True,
                text=True,
            )
            md_path = out_dir / "summary.md"
            self.assertTrue(md_path.is_file())
            md = md_path.read_text(encoding="utf-8")
            self.assertIn("总排名（所有 Workload 得分累加，满分 4 分）", md)
            self.assertIn("分 Workload 专项总结排名", md)
            self.assertIn("Workload: `bulk` 专项排名", md)
            self.assertIn("Workload: `http2` 专项排名", md)
            self.assertIn("**0.742** (best · 1.00分)", md)
            self.assertIn("0.376 (-49.3% · 0.51分)", md)
            self.assertIn("**12.32 ms** (best)", md)
            self.assertIn("174.27 ms (+1314.5%)", md)
            self.assertIn("**0.00 ms** (best)", md)
            self.assertIn("18.25 ms (+18.25 ms)", md)
            self.assertIn("**4.59×** (best · 1.00分)", md)
            self.assertIn("5.30× (+15.5% · 0.87分)", md)
            # Copa earns 2.00/2.00 on bulk + 4.59/5.30 + 13.72/15.08 = 1.78 on http2 -> 3.78/4
            self.assertIn("**3.78分** (best)", md)
            self.assertNotIn("nan", md.lower())
            self.assertNotRegex(md.lower(), r"\b(nan|inf)\b")

    def test_12_list_datasets_and_group_discovery(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(OVERLAY_CCAS_DIR / "run_bench.py"), "--list-datasets"],
            check=True,
            capture_output=True,
            text=True,
        )
        self.assertNotIn("  examples ", proc.stdout)
        for ds_name in (
            "scenario-wireless",
            "scenario-wired",
            "scenario-multihop",
            "cellular-traces-2018",
            "cellular-traces-nyc",
            "leocc",
            "lumos",
            "mahimahi",
            "opennetlab-fcc-wired",
            "opennetlab-mmwave-5g",
            "opennetlab-norway-3g",
            "pantheon",
            "synthetic",
            "wifi-hd",
            "cellular-hd",
            "mixed-multihop",
            "full-duplex",
            "wireless-hd",
        ):
            self.assertIn(ds_name, proc.stdout)

        parser = run_bench.build_arg_parser()

        # Default SELECTED_DATASETS -> matches configured run_bench.SELECTED_DATASETS
        groups_default = run_bench.resolve_dataset_groups(parser.parse_args([]))
        self.assertGreaterEqual(len(groups_default), 1)
        expected_default = [
            g["name"]
            for tok in run_bench.SELECTED_DATASETS
            for g in run_bench._resolve_selector_token(tok)
        ]
        self.assertEqual([g["name"] for g in groups_default], expected_default)

        # Full-duplex directory & shortcut -> 13 groups, 219 scenarios
        groups_fd_dir = run_bench.resolve_dataset_groups(
            parser.parse_args(["--dataset-dir", "datasets/bench-for-ccas/full-duplex"])
        )
        self.assertEqual(len(groups_fd_dir), 13)
        self.assertEqual(sum(len(g["datasets"]) for g in groups_fd_dir), 219)
        groups_fd_sel = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "full-duplex"])
        )
        self.assertEqual(len(groups_fd_sel), 13)
        self.assertEqual(sum(len(g["datasets"]) for g in groups_fd_sel), 219)

        # Wireless half-duplex category -> 3 groups (wifi-hd, cellular-hd, mixed-multihop), 6 scenarios
        groups_whd = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "wireless-hd"])
        )
        self.assertEqual([g["name"] for g in groups_whd], ["cellular-hd", "mixed-multihop", "wifi-hd"])
        self.assertEqual(sum(len(g["datasets"]) for g in groups_whd), 6)

        # Parent directory -> 16 dataset groups (13 full-duplex + 3 wireless-hd), 225 total scenarios
        groups_parent = run_bench.resolve_dataset_groups(
            parser.parse_args(["--dataset-dir", "datasets/bench-for-ccas"])
        )
        self.assertEqual(len(groups_parent), 16)
        self.assertEqual(sum(len(g["datasets"]) for g in groups_parent), 225)

        # Leaf directory -> 1 dataset group ("mahimahi", 4 traces)
        groups_leaf = run_bench.resolve_dataset_groups(
            parser.parse_args(["--dataset-dir", "datasets/bench-for-ccas/full-duplex/mahimahi"])
        )
        self.assertEqual([g["name"] for g in groups_leaf], ["mahimahi"])
        self.assertEqual(len(groups_leaf[0]["datasets"]), 4)

        # Manifest multi-hop group -> 3 cascades, each with 2 hops
        groups_mh = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "scenario-multihop"])
        )
        self.assertEqual([g["name"] for g in groups_mh], ["scenario-multihop"])
        self.assertEqual(len(groups_mh[0]["datasets"]), 3)
        for item in groups_mh[0]["datasets"]:
            self.assertIn("hops", item)
            self.assertEqual(len(item["hops"]), 2)
            for hp in item["hops"]:
                self.assertTrue(Path(hp).is_file(), hp)

        # Comma-separated --datasets selector across categories
        groups_sel = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "mahimahi,leocc,wifi-hd"])
        )
        self.assertEqual([g["name"] for g in groups_sel], ["mahimahi", "leocc", "wifi-hd"])

        # --datasets all -> 16 groups
        groups_all = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "all"])
        )
        self.assertEqual(len(groups_all), 16)

        # --dataset files from two different directories -> 2 separate groups
        groups_files = run_bench.resolve_dataset_groups(
            parser.parse_args([
                "--dataset", "datasets/bench-for-ccas/full-duplex/leocc/leo-bw.csv",
                "--dataset", "datasets/bench-for-ccas/full-duplex/synthetic/synth-48mbps.csv",
            ])
        )
        self.assertEqual([g["name"] for g in groups_files], ["leocc", "synthetic"])

    def test_13_parent_dir_runs_and_outputs_per_dataset(self) -> None:
        import json

        csv_body = (
            "time_ms,dir,speed,delay_ms,queue_capability,comment\n"
            "0,B,4,10,200,48Mbps symmetric\n"
            "3000,B,0,,,end\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ds_root = root / "traces_root"
            (ds_root / "ds_a").mkdir(parents=True)
            (ds_root / "ds_b").mkdir(parents=True)
            (ds_root / "ds_a" / "link1.csv").write_text(csv_body, encoding="utf-8")
            (ds_root / "ds_b" / "link2.csv").write_text(csv_body, encoding="utf-8")
            out_root = root / "out"

            subprocess.run(
                [
                    sys.executable,
                    str(OVERLAY_CCAS_DIR / "run_bench.py"),
                    "--dataset-dir",
                    str(ds_root),
                    "--ccas",
                    "cubic",
                    "--workloads",
                    "bulk",
                    "--repeats",
                    "1",
                    "--duration",
                    "2",
                    "--warmup",
                    "0.5",
                    "--out-dir",
                    str(out_root),
                ],
                check=True,
                capture_output=True,
                text=True,
            )

            for gname, trace_name in (("ds_a", "link1"), ("ds_b", "link2")):
                gdir = out_root / gname
                self.assertTrue((gdir / "summary.csv").is_file(), gname)
                self.assertTrue((gdir / "summary_runs.csv").is_file(), gname)
                self.assertTrue((gdir / "summary.json").is_file(), gname)
                self.assertTrue((gdir / "summary.md").is_file(), gname)
                self.assertTrue((gdir / "timeseries" / f"{trace_name}_bulk_cubic.csv").is_file(), gname)

                payload = json.loads((gdir / "summary.json").read_text(encoding="utf-8"))
                self.assertEqual(payload["config"]["dataset_group"], gname)
                md = (gdir / "summary.md").read_text(encoding="utf-8")
                self.assertIn(f"**数据集分组**: `{gname}`", md)
                (gdir / "summary.md").unlink()

            # Verify --report-only on parent out_root re-renders both dataset groups
            subprocess.run(
                [
                    sys.executable,
                    str(OVERLAY_CCAS_DIR / "run_bench.py"),
                    "--report-only",
                    str(out_root),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertTrue((out_root / "ds_a" / "summary.md").is_file())
            self.assertTrue((out_root / "ds_b" / "summary.md").is_file())


if __name__ == "__main__":
    unittest.main()
