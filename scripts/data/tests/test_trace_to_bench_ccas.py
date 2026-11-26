import contextlib
import csv
import importlib.util
import io
import json
import tempfile
import unittest
from pathlib import Path

MODULE_PATH = Path(__file__).resolve().parents[1] / "trace_to_bench_ccas.py"
SPEC = importlib.util.spec_from_file_location("trace_to_bench_ccas", MODULE_PATH)
assert SPEC is not None and SPEC.loader is not None
mod = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mod)


def _read_csv_rows(path: Path) -> list[list[str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.reader(fh))


class TraceToBenchCcasTests(unittest.TestCase):
    def test_mahimahi_single_and_asymmetric_pair(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "traces"
            out = root / "out"

            # Single-file trace starting at t=2 (must hold 0 at t=0..1)
            nyc = src / "cellular-traces-nyc"
            nyc.mkdir(parents=True)
            (nyc / "sample.trace").write_text("2\n2\n4\n", encoding="utf-8")

            # Asymmetric .up/.down pair (cellular-traces-2018 / mahimahi)
            mahi = src / "mahimahi"
            mahi.mkdir(parents=True)
            (mahi / "lte.up").write_text("1\n1\n3\n", encoding="utf-8")
            (mahi / "lte.down").write_text("0\n0\n0\n2\n", encoding="utf-8")
            (mahi / "lte.up.raw").write_text("999\n", encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                rc = mod.main([
                    "--src-dir", str(src),
                    "--out-dir", str(out),
                    "--workers", "1",
                ])
            self.assertEqual(rc, 0)

            nyc_rows = _read_csv_rows(out / "cellular-traces-nyc" / "sample.csv")
            self.assertEqual(nyc_rows[0], ["time_ms", "dir", "speed", "delay_ms", "queue_capability", "comment"])
            self.assertEqual(nyc_rows[1][:5], ["0", "B", "0", "10", "340"])
            self.assertEqual(nyc_rows[2], ["2", "B", "2", "", "", ""])
            self.assertEqual(nyc_rows[3], ["3", "B", "0", "", "", ""])
            self.assertEqual(nyc_rows[4], ["4", "B", "1", "", "", ""])
            self.assertEqual(nyc_rows[5], ["5", "B", "0", "", "", "end"])

            mahi_rows = _read_csv_rows(out / "mahimahi" / "lte.csv")
            self.assertEqual(mahi_rows[1][:5], ["0", "U", "0", "10", "340"])
            self.assertEqual(mahi_rows[2][:5], ["0", "D", "3", "10", "340"])
            self.assertEqual(mahi_rows[-1], ["3", "B", "0", "", "", "end"])
            # Non-decreasing timestamps
            times = [int(r[0]) for r in mahi_rows[1:]]
            self.assertEqual(times, sorted(times))

    def test_leocc_dynamic_delay_merge(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "traces" / "leocc"
            out = root / "out"
            src.mkdir(parents=True)
            (src / "leo-bw.txt").write_text("0\n10\n10\n30\n", encoding="utf-8")
            (src / "leo-delay.txt").write_text("12\n12\n16\n14\n", encoding="utf-8")
            (src / "leo-delay-fixed.txt").write_text("11\n", encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                rc = mod.main([
                    "--src-dir", str(root / "traces"),
                    "--out-dir", str(out),
                    "--workers", "1",
                ])
            self.assertEqual(rc, 0)
            rows = _read_csv_rows(out / "leocc" / "leo-bw.csv")
            self.assertEqual(rows[1][:5], ["0", "B", "1", "12", "680"])
            self.assertEqual(rows[2][:4], ["1", "B", "0", ""])
            self.assertEqual(rows[3][:4], ["10", "B", "2", ""])
            self.assertEqual(rows[4][:4], ["11", "B", "0", ""])
            self.assertEqual(rows[5][:4], ["20", "B", "", "16"])
            self.assertEqual(rows[6][:4], ["30", "B", "1", "14"])
            self.assertEqual(rows[-1], ["31", "B", "0", "", "", "end"])

    def test_pantheon_all_14_and_periodic_stubs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pantheon = root / "traces" / "pantheon"
            out = root / "out"
            pantheon.mkdir(parents=True)

            # 6 calibrated + 5 stubs + 3 steady 60s traces = 14
            (pantheon / "0.57mbps-poisson.trace").write_text("100\n200\n", encoding="utf-8")
            (pantheon / "2.64mbps-poisson.trace").write_text("0\n10\n", encoding="utf-8")
            (pantheon / "3.04mbps-poisson.trace").write_text("0\n5\n", encoding="utf-8")
            (pantheon / "77.72mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "100.42mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "114.68mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "10mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "50mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "100mbps.trace").write_text("0\n1\n", encoding="utf-8")
            (pantheon / "12mbps.trace").write_text("1\n", encoding="utf-8")
            (pantheon / "60mbps.trace").write_text("1\n1\n1\n1\n1\n", encoding="utf-8")
            (pantheon / "108mbps.trace").write_text("1\n" * 9, encoding="utf-8")
            (pantheon / "0.12mbps.trace").write_text("100\n", encoding="utf-8")
            (pantheon / "10-every-200.trace").write_text("200\n" * 10, encoding="utf-8")
            (pantheon / "README.md").write_text("# readme\n", encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                rc = mod.main([
                    "--src-dir", str(root / "traces"),
                    "--out-dir", str(out),
                    "--workers", "1",
                ])
            self.assertEqual(rc, 0)
            generated = sorted((out / "pantheon").glob("*.csv"))
            self.assertEqual(len(generated), 14)

            # 12mbps.trace stub -> 1 pkt/ms for 1000 ms (exact 12 Mbps)
            r_12 = _read_csv_rows(out / "pantheon" / "12mbps.csv")
            self.assertEqual(r_12[1][:4], ["0", "B", "1", "10"])
            self.assertEqual(r_12[2], ["1000", "B", "0", "", "", "end"])

            # 0.12mbps.trace stub -> 1 pkt every 100 ms (exact 0.12 Mbps)
            r_012 = _read_csv_rows(out / "pantheon" / "0.12mbps.csv")
            self.assertEqual(r_012[1][:4], ["0", "B", "1", "10"])
            self.assertEqual(r_012[2], ["1", "B", "0", "", "", ""])
            self.assertEqual(r_012[3], ["100", "B", "0", "", "", "end"])

            # 10-every-200.trace stub -> 10 pkts at ms 0, 0 afterward, period 200 ms (exact 0.60 Mbps)
            r_200 = _read_csv_rows(out / "pantheon" / "10-every-200.csv")
            self.assertEqual(r_200[1][:4], ["0", "B", "10", "10"])
            self.assertEqual(r_200[2], ["1", "B", "0", "", "", ""])
            self.assertEqual(r_200[3], ["200", "B", "0", "", "", "end"])

            # Calibrated path delay check
            r_nepal = _read_csv_rows(out / "pantheon" / "nepal_to_aws_india.csv")
            self.assertEqual(r_nepal[1][3], "28")
            self.assertGreaterEqual(int(r_nepal[1][4]), 128)

    def test_opennetlab_bresenham_rate_and_loss_slots(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "traces"
            out = root / "out"

            fcc = src / "opennetlab-fcc-wired"
            fcc.mkdir(parents=True)
            fcc_json = {
                "uplink": {
                    "trace_pattern": [
                        {"duration": 5000.0, "capacity": 272, "loss": 0.0, "rtt": 21},
                        {"duration": 5000.0, "capacity": 1500, "loss": 0.0, "rtt": 25},
                    ]
                },
                "downlink": {},
            }
            (fcc / "fcc_sample.json").write_text(json.dumps(fcc_json), encoding="utf-8")

            mm = src / "opennetlab-mmwave-5g"
            mm.mkdir(parents=True)
            mm_json = {
                "uplink": {
                    "trace_pattern": [
                        {"duration": 2000.0, "capacity": 24000, "loss": 5.0, "rtt": 40.0},
                    ]
                },
                "downlink": {},
            }
            (mm / "mm_loss.json").write_text(json.dumps(mm_json), encoding="utf-8")

            with contextlib.redirect_stdout(io.StringIO()):
                rc = mod.main([
                    "--src-dir", str(src),
                    "--out-dir", str(out),
                    "--workers", "1",
                ])
            self.assertEqual(rc, 0)

            # Check sub-12Mbps Bresenham packet conservation on FCC
            fcc_rows = _read_csv_rows(out / "opennetlab-fcc-wired" / "fcc_sample.csv")
            self.assertEqual(fcc_rows[1][4], "64")  # FCC profile queue
            # Integrate packet opportunities over [0, 10000)
            events = fcc_rows[1:-1]
            cur_spd = 0
            prev_t = 0
            total_pkts = 0
            for r in events:
                t = int(r[0])
                if t > prev_t:
                    total_pkts += cur_spd * (t - prev_t)
                    prev_t = t
                if r[2] != "":
                    cur_spd = int(r[2])
            end_ms = int(fcc_rows[-1][0])
            total_pkts += cur_spd * (end_ms - prev_t)
            expected_pkts = (5000 * 272 + 5000 * 1500) / 12000.0
            self.assertAlmostEqual(total_pkts, expected_pkts, delta=1.5)

            # Check -1 drop slots present on lossy mmWave 5G and queue=1365
            mm_rows = _read_csv_rows(out / "opennetlab-mmwave-5g" / "mm_loss.csv")
            self.assertEqual(mm_rows[1][4], "1365")
            drop_rows = [r for r in mm_rows[1:-1] if r[3] == "-1"]
            self.assertGreater(len(drop_rows), 50)
            # First row at t=0 must set valid delay >= 0 and queue_capability > 0
            self.assertEqual(mm_rows[1][0], "0")
            self.assertNotEqual(mm_rows[1][3], "-1")
            self.assertEqual(mm_rows[1][4], "1365")

    def test_profile_queue_bdp_floor(self) -> None:
        # 1000 Mbps * 100 ms RTT => BDP = 8333.3 pkts; 1.5*BDP = 12500 -> clamped to MAX_QUEUE_PKTS (11185)
        q_clamped = mod.compute_queue_pkts(
            dataset="lumos",
            avg_dir_mbps=1000.0,
            avg_base_rtt_ms=100.0,
            queue_mode="profile",
            queue_pkts_override=None,
        )
        self.assertEqual(q_clamped, mod.MAX_QUEUE_PKTS)

        # 500 Mbps * 20 ms RTT => BDP = 833 pkts, 1.5*BDP = 1250 -> lumos profile 2730 wins
        q_lumos = mod.compute_queue_pkts(
            dataset="lumos",
            avg_dir_mbps=500.0,
            avg_base_rtt_ms=20.0,
            queue_mode="profile",
            queue_pkts_override=None,
        )
        self.assertEqual(q_lumos, 2730)


if __name__ == "__main__":
    unittest.main()
