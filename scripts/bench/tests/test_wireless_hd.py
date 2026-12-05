#!/usr/bin/env python3
"""Integration tests for half-duplex wireless (*.hd.csv) ns-3 simulation & calibration."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parents[3]
NS3_ROOT = REPO_ROOT / "ns3" / "ns-3"
BENCH_OVERLAY_DIR = REPO_ROOT / "ns3" / "ns3-overlay" / "scratch" / "bench-for-ccas"
HD_SAMPLES_DIR = REPO_ROOT / "datasets" / "wireless" / "hd_samples"
CALIBRATE_SCRIPT = REPO_ROOT / "scripts" / "bench" / "calibrate_wireless.py"

if str(BENCH_OVERLAY_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_OVERLAY_DIR))

import run_bench  # noqa: E402


HD_HEADER = (
    "time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,"
    "bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,"
    "event,comment\n"
)


def _find_binary() -> Path:
    for cand in run_bench.BINARY_CANDIDATES:
        p = Path(cand)
        if p.is_file() and os.access(p, os.X_OK):
            return p
    raise unittest.SkipTest("ns3-dev-bench-for-ccas binary not built")


def _run_bench(
    binary: Path,
    hop_traces: str,
    engine: str = "fast",
    cca: str = "bbr",
    duration_s: float = 6.0,
    warmup_s: float = 1.0,
    duplex: bool = False,
) -> dict[str, Any]:
    cmd = [
        str(binary),
        f"--hopTraces={hop_traces}",
        f"--wirelessEngine={engine}",
        f"--cca={cca}",
        "--workload=bulk",
        f"--durationS={duration_s}",
        f"--warmupS={warmup_s}",
        "--loop=1",
        f"--duplex={'true' if duplex else 'false'}",
        "--seed=1",
        "--run=1",
    ]
    res = subprocess.run(
        cmd,
        cwd=str(NS3_ROOT),
        capture_output=True,
        text=True,
        timeout=180,
    )
    if res.returncode != 0:
        raise AssertionError(
            f"Command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    parsed = run_bench.parse_bench_stdout(res.stdout)
    if not parsed:
        raise AssertionError(f"Could not parse bench stdout:\n{res.stdout}")
    return parsed


def _write_hd_csv(path: Path, rows: list[str]) -> Path:
    path.write_text(HD_HEADER + "\n".join(rows) + "\n", encoding="utf-8")
    return path


class TestWirelessHalfDuplex(unittest.TestCase):
    """End-to-end verification of *.hd.csv fast/phy engines, multi-user contention & calibration."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.binary = _find_binary()

    def test_01_hd_csv_parsing_and_carry_forward(self) -> None:
        sample = HD_SAMPLES_DIR / "home_wifi_living_to_bedroom.hd.csv"
        res = _run_bench(
            self.binary,
            str(sample),
            engine="fast",
            cca="cubic",
            duration_s=8.0,
            warmup_s=1.0,
        )
        self.assertGreater(res["goodput_mbps"], 0.0)
        self.assertGreater(res["cap_mbps"], 0.0)
        self.assertGreater(res["base_rtt_ms"], 0.0)
        self.assertGreater(res["norm_power_mean"], 0.0)

    def test_02_wifi_fast_half_duplex_airtime_conservation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="hd_t02_") as tmp:
            trace = _write_hd_csv(
                Path(tmp) / "static_wifi6.hd.csv",
                [
                    "0,WIFI6,HomeLab,aa:bb:cc:00:00:01,5180,80,-55,28,0.12,0,ELASTIC,FQ,0.0,120,90,,eta_hd=0.78",
                    "3000,,,,,,,,,,,,,,,",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            single = _run_bench(
                self.binary,
                str(trace),
                engine="fast",
                cca="bbr",
                duration_s=6.0,
                warmup_s=1.0,
                duplex=False,
            )
            duplex = _run_bench(
                self.binary,
                str(trace),
                engine="fast",
                cca="bbr",
                duration_s=6.0,
                warmup_s=1.0,
                duplex=True,
            )
            fwd_single = single["goodput_mbps"]
            fwd_duplex = duplex["goodput_mbps"]
            rev_duplex = duplex["rev_goodput_mbps"]
            self.assertGreater(fwd_single, 10.0)
            self.assertGreater(rev_duplex, 1.0)
            self.assertLess(fwd_duplex, fwd_single * 0.88)
            self.assertLess(fwd_duplex + rev_duplex, fwd_single * 1.15)

    def test_03_wifi_fast_hold_vs_flush_and_elastic_bg(self) -> None:
        with tempfile.TemporaryDirectory(prefix="hd_t03_") as tmp:
            tdir = Path(tmp)
            flush_trace = _write_hd_csv(
                tdir / "roam_flush.hd.csv",
                [
                    "0,WIFI5,Office,aa:bb:cc:00:00:11,5180,80,-58,26,0.15,0,ELASTIC,FIFO,0.0,160,120,,",
                    "2500,WIFI5,Office,aa:bb:cc:00:00:22,5240,80,-60,24,0.15,0,ELASTIC,FIFO,0.0,160,120,HARD_HO_FLUSH,flush on ess change",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            hold_trace = _write_hd_csv(
                tdir / "roam_hold.hd.csv",
                [
                    "0,WIFI5,Office,aa:bb:cc:00:00:11,5180,20,-58,26,0.15,0,ELASTIC,FIFO,0.0,400,400,,",
                    "1600,WIFI5,Office,aa:bb:cc:00:00:22,5240,20,-60,24,0.15,0,ELASTIC,FIFO,0.0,400,400,ROAM_HOLD_120MS,hold 120ms during ft roam 1",
                    "2600,WIFI5,Office,aa:bb:cc:00:00:33,5180,20,-60,24,0.15,0,ELASTIC,FIFO,0.0,400,400,ROAM_HOLD_120MS,hold 120ms during ft roam 2",
                    "4000,,,,,,,,,,,,,,,",
                ],
            )
            flush_res = _run_bench(
                self.binary,
                str(flush_trace),
                engine="fast",
                cca="cubic",
                duration_s=6.0,
                warmup_s=1.0,
            )
            hold_res = _run_bench(
                self.binary,
                str(hold_trace),
                engine="fast",
                cca="cubic",
                duration_s=4.0,
                warmup_s=1.0,
            )
            self.assertGreater(flush_res["drop_flush"], 0)
            self.assertEqual(hold_res["drop_flush"], 0)
            self.assertGreaterEqual(hold_res["qdelay_p99_ms"], 35.0)

            bg0_trace = _write_hd_csv(
                tdir / "bg0.hd.csv",
                [
                    "0,WIFI6,Cafe,aa:bb:cc:00:00:31,5180,80,-56,26,0.10,0,ELASTIC,FQ,0.0,120,90,,",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            bg3_trace = _write_hd_csv(
                tdir / "bg3.hd.csv",
                [
                    "0,WIFI6,Cafe,aa:bb:cc:00:00:31,5180,80,-56,26,0.10,3,ELASTIC,FQ,0.0,120,90,,",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            bg0_res = _run_bench(
                self.binary,
                str(bg0_trace),
                engine="fast",
                cca="cubic",
                duration_s=6.0,
                warmup_s=1.0,
            )
            bg3_res = _run_bench(
                self.binary,
                str(bg3_trace),
                engine="fast",
                cca="cubic",
                duration_s=6.0,
                warmup_s=1.0,
            )
            self.assertLess(bg3_res["goodput_mbps"], bg0_res["goodput_mbps"])

    def test_04_wifi_phy_80211ax_single_and_twohop_cascade(self) -> None:
        hd_sample = HD_SAMPLES_DIR / "home_wifi_living_to_bedroom.hd.csv"
        fd_sample = HD_SAMPLES_DIR / "home_100m_fiber.fd.csv"

        single_bbr = _run_bench(
            self.binary,
            str(hd_sample),
            engine="phy",
            cca="bbr",
            duration_s=8.0,
            warmup_s=1.5,
        )
        self.assertGreater(single_bbr["goodput_mbps"], 1.0)
        self.assertEqual(len(single_bbr["per_hop"]), 0)

        twohop_arg = f"{hd_sample},{fd_sample}"
        for cca in ("cubic", "bbr"):
            res = _run_bench(
                self.binary,
                twohop_arg,
                engine="phy",
                cca=cca,
                duration_s=8.0,
                warmup_s=1.5,
            )
            self.assertGreater(res["goodput_mbps"], 1.0)
            self.assertGreaterEqual(res["tcp_rtt_p50_ms"], 20.0)
            self.assertEqual(len(res["per_hop"]), 2)

    def test_05_5g_tdd_cellular_pf_scheduling_and_twohop(self) -> None:
        nr_sample = HD_SAMPLES_DIR / "5g_tdd_commute.hd.csv"
        fd_sample = HD_SAMPLES_DIR / "home_100m_fiber.fd.csv"

        single = _run_bench(
            self.binary,
            str(nr_sample),
            engine="fast",
            cca="bbr",
            duration_s=8.0,
            warmup_s=1.0,
        )
        self.assertGreater(single["goodput_mbps"], 1.0)

        twohop = _run_bench(
            self.binary,
            f"{nr_sample},{fd_sample}",
            engine="fast",
            cca="cubic",
            duration_s=8.0,
            warmup_s=1.0,
        )
        self.assertGreater(twohop["goodput_mbps"], 1.0)
        self.assertEqual(len(twohop["per_hop"]), 2)

        with tempfile.TemporaryDirectory(prefix="hd_t05_") as tmp:
            tdir = Path(tmp)
            nr0 = _write_hd_csv(
                tdir / "nr0.hd.csv",
                [
                    "0,NR_TDD,Carrier5G,cell-401,3500,100,-72,22,0.10,0,ELASTIC,FQ,0.25,200,100,,",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            nr4 = _write_hd_csv(
                tdir / "nr4.hd.csv",
                [
                    "0,NR_TDD,Carrier5G,cell-401,3500,100,-72,22,0.10,4,ELASTIC,FQ,0.25,200,100,,",
                    "6000,,,,,,,,,,,,,,,",
                ],
            )
            res0 = _run_bench(
                self.binary,
                str(nr0),
                engine="fast",
                cca="bbr",
                duration_s=6.0,
                warmup_s=1.0,
            )
            res4 = _run_bench(
                self.binary,
                str(nr4),
                engine="fast",
                cca="bbr",
                duration_s=6.0,
                warmup_s=1.0,
            )
            self.assertLess(res4["goodput_mbps"], res0["goodput_mbps"] * 0.35)

    def test_06_calibrate_wireless_closed_loop_recovery(self) -> None:
        with tempfile.TemporaryDirectory(prefix="hd_t06_") as tmp:
            tdir = Path(tmp)
            base_hd = _write_hd_csv(
                tdir / "base_wifi.hd.csv",
                [
                    "0,WIFI6,CalibAP,aa:bb:cc:00:00:51,5180,80,-55,27,0.15,1,ELASTIC,FQ,0.0,120,90,,",
                    "4000,,,,,,,,,,,,,,,",
                    "8000,,,,,,,,,,,,,,,",
                ],
            )
            ref_data: dict[str, dict[str, float]] = {}
            for cca in ("cubic", "bbr"):
                sim = _run_bench(
                    self.binary,
                    str(base_hd),
                    engine="fast",
                    cca=cca,
                    duration_s=6.0,
                    warmup_s=1.0,
                )
                ref_data[cca] = {
                    "goodput_mbps": sim["goodput_mbps"],
                    "rtt_p95_ms": sim["tcp_rtt_p95_ms"],
                }

            ref_json = tdir / "ref.json"
            ref_json.write_text(json.dumps(ref_data, indent=2), encoding="utf-8")

            perturbed_hd = _write_hd_csv(
                tdir / "perturbed_wifi.hd.csv",
                [
                    "0,WIFI6,CalibAP,aa:bb:cc:00:00:51,5180,80,-55,27,0.15,1,ELASTIC,FQ,0.0,120,90,,dl_scale=0.65; ul_scale=0.65",
                    "4000,,,,,,,,,,,,,,,",
                    "8000,,,,,,,,,,,,,,,",
                ],
            )
            out_hd = tdir / "calibrated_wifi.hd.csv"
            out_report = tdir / "calib_report.json"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(CALIBRATE_SCRIPT),
                    "--hd-trace",
                    str(perturbed_hd),
                    "--ref-json",
                    str(ref_json),
                    "--engine",
                    "fast",
                    "--duration",
                    "6.0",
                    "--warmup",
                    "1.0",
                    "--out-hd",
                    str(out_hd),
                    "--out-report",
                    str(out_report),
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                timeout=300,
            )
            self.assertEqual(
                proc.returncode,
                0,
                msg=f"calibrate_wireless.py failed:\n{proc.stdout}\n{proc.stderr}",
            )
            report = json.loads(out_report.read_text(encoding="utf-8"))
            self.assertTrue(out_hd.is_file())
            self.assertLess(report["mean_error"], 0.15)
            self.assertTrue(report["rank_preserved"])

    def test_07_run_bench_wireless_and_per_hop_selection(self) -> None:
        # 1. --list-datasets exposes both full-duplex and wireless-hd categories
        list_proc = subprocess.run(
            [sys.executable, str(BENCH_OVERLAY_DIR / "run_bench.py"), "--list-datasets"],
            check=True,
            capture_output=True,
            text=True,
        )
        self.assertIn("full-duplex", list_proc.stdout)
        self.assertIn("wireless-hd", list_proc.stdout)
        self.assertIn("wifi-hd", list_proc.stdout)
        self.assertIn("cellular-hd", list_proc.stdout)
        self.assertIn("mixed-multihop", list_proc.stdout)

        parser = run_bench.build_arg_parser()

        # 2. --datasets full-duplex/lumos & wireless-hd resolution
        grp_lumos = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "full-duplex/lumos"])
        )
        self.assertEqual([g["name"] for g in grp_lumos], ["lumos"])
        self.assertEqual(len(grp_lumos[0]["datasets"]), 26)

        grp_hd = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "wireless-hd"])
        )
        self.assertEqual(
            [g["name"] for g in grp_hd],
            ["cellular-hd", "mixed-multihop", "wifi-hd"],
        )
        self.assertEqual(sum(len(g["datasets"]) for g in grp_hd), 6)

        # 2b. `+` multi-hop cascade syntax in SELECTED_DATASETS / --datasets
        grp_plus = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "wireless-hd/wifi-hd + full-duplex/pantheon"])
        )
        self.assertEqual([g["name"] for g in grp_plus], ["wifi-hd_plus_pantheon"])
        self.assertEqual(len(grp_plus[0]["datasets"]), 2 * 14)
        for item in grp_plus[0]["datasets"]:
            self.assertEqual(len(item["hops"]), 2)
            self.assertTrue(item["hops"][0].endswith(".hd.csv"))
            self.assertIn("/full-duplex/pantheon/", item["hops"][1])

        grp_plus_filt = run_bench.resolve_dataset_groups(
            parser.parse_args([
                "--datasets",
                "wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv + full-duplex/pantheon:*aws*",
            ])
        )
        self.assertEqual([g["name"] for g in grp_plus_filt], ["home_wifi_living_to_bedroom_plus_pantheon"])
        self.assertGreaterEqual(len(grp_plus_filt[0]["datasets"]), 1)
        for item in grp_plus_filt[0]["datasets"]:
            self.assertTrue(item["hops"][0].endswith("home_wifi_living_to_bedroom.hd.csv"))
            self.assertIn("aws", Path(item["hops"][1]).name)

        grp_mixed = run_bench.resolve_dataset_groups(
            parser.parse_args(["--datasets", "full-duplex/leocc, wireless-hd/wifi-hd + full-duplex/leocc"])
        )
        self.assertEqual([g["name"] for g in grp_mixed], ["leocc", "wifi-hd_plus_leocc"])

        # 3a. --hop 1=wifi-hd --hop 2=fiber expands 2 cascades
        grp_wifi_fiber = run_bench.resolve_dataset_groups(
            parser.parse_args([
                "--hop", "1=wifi-hd",
                "--hop", "2=datasets/bench-for-ccas/wireless-hd/mixed-multihop/home_100m_fiber.fd.csv",
                "--hop-group-name", "wifi_to_fiber",
            ])
        )
        self.assertEqual([g["name"] for g in grp_wifi_fiber], ["wifi_to_fiber"])
        self.assertEqual(len(grp_wifi_fiber[0]["datasets"]), 2)

        # 3b. --hop 1=wireless-hd --hop 2=home_duplex.csv expands 3 two-hop cascades (ignores mixed-multihop)
        grp_hop_matrix = run_bench.resolve_dataset_groups(
            parser.parse_args([
                "--hop", "1=wireless-hd",
                "--hop", "2=datasets/bench-for-ccas/full-duplex/scenario-wired/home_duplex.csv",
                "--hop-group-name", "hd_to_wired",
            ])
        )
        self.assertEqual([g["name"] for g in grp_hop_matrix], ["hd_to_wired"])
        self.assertEqual(len(grp_hop_matrix[0]["datasets"]), 3)
        for item in grp_hop_matrix[0]["datasets"]:
            self.assertEqual(len(item["hops"]), 2)
            self.assertTrue(item["hops"][0].endswith(".hd.csv"))
            self.assertTrue(item["hops"][1].endswith("home_duplex.csv"))

        # 4. Reversed hop order (Hop 1 wired fiber, Hop 2 5G TDD wireless)
        grp_rev = run_bench.resolve_dataset_groups(
            parser.parse_args([
                "--hop", "1=datasets/bench-for-ccas/wireless-hd/mixed-multihop/home_100m_fiber.fd.csv",
                "--hop", "2=datasets/bench-for-ccas/wireless-hd/cellular-hd/5g_tdd_commute.hd.csv",
            ])
        )
        self.assertEqual(len(grp_rev[0]["datasets"]), 1)
        rev_hops = grp_rev[0]["datasets"][0]["hops"]
        self.assertTrue(rev_hops[0].endswith(".fd.csv"))
        self.assertTrue(rev_hops[1].endswith(".hd.csv"))

        # 5. Non-contiguous hop index rejected cleanly
        with self.assertRaises(ValueError):
            run_bench.resolve_dataset_groups(
                parser.parse_args([
                    "--hop", "1=wifi-hd",
                    "--hop", "3=datasets/bench-for-ccas/wireless-hd/mixed-multihop/home_100m_fiber.fd.csv",
                ])
            )

        # 6. Declarative _expand_hop_scenario preserves custom group and wireless_engine
        gname, expanded = run_bench._expand_hop_scenario({
            "name": "home_wifi_phy_cascade",
            "group": "custom-wifi",
            "wireless_engine": "phy",
            "hops": [
                "datasets/bench-for-ccas/wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv",
                "datasets/bench-for-ccas/wireless-hd/mixed-multihop/home_100m_fiber.fd.csv",
            ],
        })
        self.assertEqual(gname, "custom-wifi")
        self.assertEqual(expanded[0]["wireless_engine"], "phy")
        self.assertEqual(len(expanded[0]["hops"]), 2)

        # 7. End-to-end run_bench.py execution with --hop + --wireless-engine phy
        with tempfile.TemporaryDirectory(prefix="hd_runbench_") as tmp:
            out_dir = Path(tmp) / "out"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(BENCH_OVERLAY_DIR / "run_bench.py"),
                    "--hop", "1=datasets/bench-for-ccas/wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv",
                    "--hop", "2=datasets/bench-for-ccas/wireless-hd/mixed-multihop/home_100m_fiber.fd.csv",
                    "--hop-group-name", "wifi_phy_fiber",
                    "--wireless-engine", "phy",
                    "--workloads", "bulk",
                    "--ccas", "bbr",
                    "--repeats", "1",
                    "--duration", "5.0",
                    "--warmup", "1.0",
                    "--out-dir", str(out_dir),
                ],
                cwd=str(REPO_ROOT / "ns3"),
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(
                proc.returncode,
                0,
                msg=f"run_bench.py failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            sjson = out_dir / "wifi_phy_fiber" / "summary.json"
            smd = out_dir / "wifi_phy_fiber" / "summary.md"
            self.assertTrue(sjson.is_file())
            self.assertTrue(smd.is_file())
            payload = json.loads(sjson.read_text(encoding="utf-8"))
            self.assertEqual(len(payload["results"]), 1)
            rec = payload["results"][0]
            self.assertEqual(rec["wireless_engine"], "phy")
            self.assertGreater(rec["goodput_mbps"], 1.0)
            self.assertEqual(rec["hop_specs"][0]["type"], "HD/phy")
            self.assertEqual(rec["hop_specs"][1]["type"], "FD")
            md_txt = smd.read_text(encoding="utf-8")
            self.assertIn("无线仿真引擎", md_txt)
            self.assertIn("HD/phy", md_txt)
            self.assertIn("`wireless-hd/wifi-hd/home_wifi_living_to_bedroom` to `home_100m_fiber`", md_txt)
            self.assertNotIn("home_wifi_living_to_bedroom.hd_then_home_100m_fiber", md_txt)

        # 8. Direct check for wireless-hd + pantheon Markdown scenario label formatting
        import report_md

        pantheon_md = report_md.generate_markdown_report({
            "generated_at": "2026-11-29T14:20:00+00:00",
            "config": {
                "ccas": ["cubic", "bbr"],
                "workloads": ["bulk"],
                "sim_params": {"duration_s": 25.0, "http2_duration_s": 38.0, "warmup_s": 2.0, "repeats": 1},
                "datasets": [{
                    "name": "home_wifi_living_to_bedroom_then_aws_korea_to_china",
                    "hops": [
                        str(REPO_ROOT / "datasets/bench-for-ccas/wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv"),
                        str(REPO_ROOT / "datasets/bench-for-ccas/full-duplex/pantheon/aws_korea_to_china.csv"),
                    ],
                    "description": "Hop1:home_wifi_living_to_bedroom.hd.csv -> Hop2:aws_korea_to_china.csv",
                }],
            },
            "results": [
                {
                    "dataset": "home_wifi_living_to_bedroom_then_aws_korea_to_china",
                    "hops": 2, "workload": "bulk", "cca": "cubic", "wireless_engine": "fast",
                    "goodput_mbps": 30.0, "util": 0.80, "norm_power_mean": 0.50, "norm_power_p95": 0.30,
                    "qdelay_p50_ms": 10.0, "qdelay_p95_ms": 25.0, "retrans_pct": 0.1, "rto_count": 0,
                    "drop_tail": 0, "drop_policer": 0, "drop_phys": 0, "drop_flush": 0,
                    "per_hop": [{"hop": 1, "q95_ms": 5.0, "tail_drops": 0, "policer_drops": 0, "phys_drops": 0}],
                    "hop_specs": [{"hop": 1, "file": "home_wifi_living_to_bedroom.hd.csv", "type": "HD/fast"}],
                },
                {
                    "dataset": "home_wifi_living_to_bedroom_then_aws_korea_to_china",
                    "hops": 2, "workload": "bulk", "cca": "bbr", "wireless_engine": "fast",
                    "goodput_mbps": 32.0, "util": 0.85, "norm_power_mean": 0.65, "norm_power_p95": 0.45,
                    "qdelay_p50_ms": 6.0, "qdelay_p95_ms": 14.0, "retrans_pct": 0.0, "rto_count": 0,
                    "drop_tail": 0, "drop_policer": 0, "drop_phys": 0, "drop_flush": 0,
                    "per_hop": [{"hop": 1, "q95_ms": 2.0, "tail_drops": 0, "policer_drops": 0, "phys_drops": 0}],
                    "hop_specs": [{"hop": 1, "file": "home_wifi_living_to_bedroom.hd.csv", "type": "HD/fast"}],
                },
            ],
        })
        self.assertIn("`wireless-hd/wifi-hd/home_wifi_living_to_bedroom` to `aws_korea_to_china`", pantheon_md)
        self.assertNotIn("home_wifi_living_to_bedroom_then_aws_korea_to_china", pantheon_md)

    def test_08_tls_workload_handshake_records_and_wireless(self) -> None:
        fiber = HD_SAMPLES_DIR / "home_100m_fiber.fd.csv"
        wifi = HD_SAMPLES_DIR / "home_wifi_living_to_bedroom.hd.csv"

        def run_tls(
            hop_traces: str,
            workload: str = "http2_tls13",
            engine: str = "fast",
            cca: str = "bbr",
            rec_bytes: int = 16384,
        ) -> dict[str, Any]:
            cmd = [
                str(self.binary),
                f"--hopTraces={hop_traces}",
                f"--wirelessEngine={engine}",
                f"--cca={cca}",
                f"--workload={workload}",
                "--durationS=8.0",
                "--warmupS=1.0",
                "--loop=1",
                f"--tlsRecordBytes={rec_bytes}",
                "--tlsCertBytes=3840",
                "--seed=1",
                "--run=1",
            ]
            res = subprocess.run(
                cmd, cwd=str(NS3_ROOT), capture_output=True, text=True, timeout=180
            )
            if res.returncode != 0:
                raise AssertionError(
                    f"TLS bench failed (rc={res.returncode}): {' '.join(cmd)}\n"
                    f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
                )
            return run_bench.parse_bench_stdout(res.stdout)

        # 1. Wired HTTP/2 + TLS 1.3 vs TLS 1.2: 2-RTT vs 3-RTT handshake and 22 B vs 29 B record overhead
        tls13_16k = run_tls(str(fiber), workload="http2_tls13", engine="fast", cca="bbr", rec_bytes=16384)
        self.assertGreaterEqual(tls13_16k["tls_hs_n"], 2)
        self.assertGreaterEqual(tls13_16k["tls_hs_p50_ms"], 2.0 * tls13_16k["base_rtt_ms"] * 0.85)
        self.assertGreater(tls13_16k["tls_records_n"], 0)
        self.assertGreater(tls13_16k["tls_overhead_pct"], 0.0)
        self.assertGreaterEqual(tls13_16k["rct_n"], 10)
        self.assertGreaterEqual(tls13_16k["rct_slowdown_gmean"], 1.0)

        tls12_16k = run_tls(str(fiber), workload="http2_tls12", engine="fast", cca="bbr", rec_bytes=16384)
        self.assertGreaterEqual(tls12_16k["tls_hs_n"], 2)
        self.assertGreaterEqual(tls12_16k["tls_hs_p50_ms"], 3.0 * tls12_16k["base_rtt_ms"] * 0.85)
        self.assertGreater(tls12_16k["tls_hs_p50_ms"], tls13_16k["tls_hs_p50_ms"] * 1.25)
        self.assertGreater(tls12_16k["tls_overhead_pct"], tls13_16k["tls_overhead_pct"])
        self.assertGreaterEqual(tls12_16k["rct_n"], 10)

        # 2. Smaller TLS record size must produce strictly more TLS records & overhead %
        tls13_4k = run_tls(str(fiber), workload="http2_tls13", engine="fast", cca="bbr", rec_bytes=4096)
        self.assertGreater(tls13_4k["tls_records_n"], tls13_16k["tls_records_n"])
        self.assertGreater(tls13_4k["tls_overhead_pct"], tls13_16k["tls_overhead_pct"])

        # 3. Wireless + Fiber TLS 1.3 & TLS 1.2 on fast/phy engines
        for wl in ("http2_tls13", "http2_tls12"):
            for eng in ("fast", "phy"):
                mixed = run_tls(f"{wifi},{fiber}", workload=wl, engine=eng, cca="bbr", rec_bytes=16384)
                self.assertGreater(mixed["goodput_mbps"], 0.5)
                self.assertGreaterEqual(mixed["tls_hs_n"], 2)
                self.assertGreater(mixed["rct_n"], 0)

        # 4. End-to-end run_bench.py comparing plaintext http2 vs http2_tls13 vs http2_tls12
        with tempfile.TemporaryDirectory(prefix="hd_tls_bench_") as tmp:
            out_dir = Path(tmp) / "out"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(BENCH_OVERLAY_DIR / "run_bench.py"),
                    "--datasets", "wireless-hd/mixed-multihop:home_wifi_to_fiber",
                    "--workloads", "http2,http2_tls13,http2_tls12",
                    "--ccas", "cubic,bbr",
                    "--repeats", "1",
                    "--duration", "8.0",
                    "--warmup", "1.0",
                    "--out-dir", str(out_dir),
                ],
                cwd=str(REPO_ROOT / "ns3"),
                capture_output=True,
                text=True,
                timeout=180,
            )
            self.assertEqual(
                proc.returncode,
                0,
                msg=f"run_bench.py http2+tls failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            sjson = out_dir / "mixed-multihop" / "summary.json"
            smd = out_dir / "mixed-multihop" / "summary.md"
            self.assertTrue(sjson.is_file())
            self.assertTrue(smd.is_file())
            payload = json.loads(sjson.read_text(encoding="utf-8"))
            self.assertEqual(len(payload["results"]), 6)
            by_wl = {r["workload"]: r for r in payload["results"]}
            self.assertIn("http2", by_wl)
            self.assertIsNone(by_wl["http2"]["tls_hs_p95_ms"])
            for twl in ("http2_tls13", "http2_tls12"):
                self.assertIn(twl, by_wl)
                self.assertIsNotNone(by_wl[twl]["tls_hs_p95_ms"])
                self.assertGreater(by_wl[twl]["tls_records_n"], 0)
            md_txt = smd.read_text(encoding="utf-8")
            self.assertIn("### `http2` 完整指标明细", md_txt)
            self.assertIn("### `http2_tls13` 完整指标明细", md_txt)
            self.assertIn("### `http2_tls12` 完整指标明细", md_txt)
            self.assertIn("TLS 握手 P95", md_txt)


if __name__ == "__main__":
    unittest.main()
