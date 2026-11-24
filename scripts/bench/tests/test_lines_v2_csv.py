#!/usr/bin/env python3
"""Unit and ns-3 parity tests for the independent Lines v2 slot-level format."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
BINARY = ROOT / 'ns3/ns-3/build/scratch/tcp-trace-bench/ns3-dev-tcp-trace-bench-optimized'
if str(ROOT / 'scripts/bench') not in sys.path:
    sys.path.insert(0, str(ROOT / 'scripts/bench'))
import lines_common  # noqa: E402


class LinesV2FormatTests(unittest.TestCase):
    def _run_ns3_v2(self, csv_path: Path, *, stop_s: float, default_delay_ms: float = 10.0) -> dict:
        if not BINARY.is_file():
            self.skipTest('build tcp-trace-bench first')
        res = subprocess.run([
            str(BINARY), '--profile=lines_v2', f'--lineFile={csv_path}',
            f'--defaultDelayMs={default_delay_ms}', f'--stopTime={stop_s}',
            '--ccs=cubic', '--segmentSize=1448', '--evalJson=1',
        ], text=True, capture_output=True, check=True)
        return json.loads(next(line for line in reversed(res.stdout.splitlines()) if line.startswith('{')))

    def test_01_multi_row_same_millisecond_and_delay_carry_forward(self):
        """Same-ms batches (1,2,20 / 1,1,30 / 1,1,-1) and empty delay carry-forward parse and simulate."""
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'lines_v2' / 'multi_batch.csv'
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(
                'time,cap,delay,queue,comment\n'
                '0,2,20,400,init\n'
                '1,2,20,,first two pkts at 20ms\n'
                '1,1,30,,third pkt at 30ms\n'
                '1,1,-1,,fourth pkt dropped\n'
                '2,3,,,continues 30ms delay and 400 pkts queue\n'
                '1000,0,,,end\n',
                encoding='utf-8',
            )
            parsed = lines_common.parse_line_v2_csv(p)
            self.assertEqual(parsed['version'], 2)
            self.assertEqual(parsed['end_ms'], 1000)
            self.assertEqual(parsed['up_queue_packets'], 400)

            ev1 = parsed['up_events'][1]
            self.assertEqual(ev1['ms'], 1)
            self.assertEqual(len(ev1['exact_batches']), 3)
            self.assertEqual(ev1['exact_batches'][0], {'count': 2.0, 'delay_ms': 20.0, 'drop': False})
            self.assertEqual(ev1['exact_batches'][1], {'count': 1.0, 'delay_ms': 30.0, 'drop': False})
            self.assertEqual(ev1['exact_batches'][2], {'count': 1.0, 'delay_ms': 30.0, 'drop': True})
            # Steady batches exclude the one-shot drop batch
            self.assertEqual(len(ev1['steady_batches']), 2)

            ev2 = parsed['up_events'][2]
            self.assertEqual(ev2['ms'], 2)
            # Empty delay at t=2 continues last valid delay 30.0 (not -1!)
            self.assertEqual(ev2['exact_batches'], [{'count': 3.0, 'delay_ms': 30.0, 'drop': False}])

            res = self._run_ns3_v2(p, stop_s=1.0)
            # Capacity is 2 pkts/ms at t=0 (24Mbps), 3 delivered pkts at t=1 (36Mbps), 3 pkts/ms on [2,1000) (36Mbps)
            expected_cap = (1 * 2.0 + 999 * 3.0) * 12.0 / 1000.0
            self.assertAlmostEqual(res['capacity_mbps'], expected_cap, places=3)
            self.assertGreater(res['throughput_mbps'], 0.0)

    def test_02_strictly_unitless_rejection(self):
        """Lines v2 rejects any unit suffix like ms, s, mbps, kb, %."""
        bad_cases = [
            'time,cap,delay\n0ms,2,20\n1000,0,\n',
            'time,cap,delay\n0,24mbps,20\n1000,0,\n',
            'time,cap,delay\n0,2,20ms\n1000,0,\n',
            'time,cap,delay,queue\n0,2,20,400kb\n1000,0,,\n',
        ]
        with tempfile.TemporaryDirectory() as tmp:
            for idx, text in enumerate(bad_cases):
                p = Path(tmp) / f'bad_{idx}.csv'
                p.write_text(text, encoding='utf-8')
                with self.assertRaises(ValueError, msg=f'case {idx} should fail'):
                    lines_common.parse_line_v2_csv(p)

    def test_03_dynamic_queue_shrink_and_drop_slots_in_ns3(self):
        """Verify dynamic queue shrink and delay=-1 slot drops trigger packet drops in ns-3."""
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / 'lines_v2' / 'queue_shrink.csv'
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(
                'time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue\n'
                '0,4,10,10,10,500,500\n'
                '300,2,10,-1,,,\n'
                '500,0,0,-1,-1,0,0\n'
                '600,3,10,15,10,100,500\n'
                '1000,0,0,,,,\n',
                encoding='utf-8',
            )
            disc = lines_common.discover(p)
            self.assertEqual(len(disc), 1)
            self.assertTrue(disc[0]['is_v2'])

            res = self._run_ns3_v2(p, stop_s=1.0)
            self.assertGreater(res['drop_rate'], 0.0)

    def test_04_sample_datasets_lines_v2_discover_and_simulate(self):
        """Verify sample scenarios in datasets/lines_v2/sample/ discover and run in ns-3."""
        sample_dir = ROOT / 'datasets' / 'lines_v2' / 'sample'
        scenarios = lines_common.discover(sample_dir)
        self.assertGreaterEqual(len(scenarios), 2)
        for sc in scenarios:
            self.assertTrue(sc['is_v2'])
            res = self._run_ns3_v2(sc['files']['line'], stop_s=sc['duration_s'])
            self.assertGreater(res['capacity_mbps'], 0.0)
            self.assertGreater(res['base_rtt_ms'], 0.0)

    def test_05_hold_vs_drop_outage_and_per_slot_delay_physics(self):
        """Verify in ns-3 that Hold outage (queue=600) preserves packets while Drop outage (queue=0) drops them."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'lines_v2'
            root.mkdir(parents=True, exist_ok=True)

            # Scenario A: Soft outage (Hold) - cap=0 from 300..400ms, queue stays 600, burst release 40 pkts at 400ms
            hold_csv = root / 'hold_outage.csv'
            hold_csv.write_text(
                'time,cap,delay,queue,comment\n'
                '0,4,10,600,steady 48Mbps\n'
                '300,0,,,hold outage 100ms (queue remains 600)\n'
                '400,40,,,RLC burst release\n'
                '410,4,,,back to steady\n'
                '1000,0,,,end\n',
                encoding='utf-8',
            )

            # Scenario B: Hard outage (Drop) - cap=0 and queue=0 from 300..400ms flushes & drops all packets
            drop_csv = root / 'drop_outage.csv'
            drop_csv.write_text(
                'time,cap,delay,queue,comment\n'
                '0,4,10,600,steady 48Mbps\n'
                '300,0,-1,0,hard outage 100ms (queue=0 flushes all buffered packets)\n'
                '400,4,10,600,recover\n'
                '1000,0,,,end\n',
                encoding='utf-8',
            )

            res_hold = self._run_ns3_v2(hold_csv, stop_s=1.0)
            res_drop = self._run_ns3_v2(drop_csv, stop_s=1.0)

            # Hard outage with queue=0 must suffer significantly higher packet drop rate and lower throughput
            self.assertGreater(res_drop['drop_rate'], res_hold['drop_rate'])
            self.assertGreater(res_hold['throughput_mbps'], res_drop['throughput_mbps'])

    def test_06_exact_same_ms_batches_base_rtt_and_loss_accounting(self):
        """Verify exact weighted base RTT and deterministic slot drop on 200,2,20 / 200,1,30 / 200,1,-1."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'lines_v2'
            root.mkdir(parents=True, exist_ok=True)

            # At t=200ms, the TCP flow has completed handshake and has queued packets at the gate:
            # 2 packets delivered @ 20ms, 1 packet delivered @ 30ms, and the 4th packet dropped (delay=-1).
            no_drop_csv = root / 'no_drop.csv'
            no_drop_csv.write_text(
                'time,cap,delay,queue\n'
                '0,2,20,500\n'
                '200,2,20,\n'
                '200,1,30,\n'
                '201,3,,\n'
                '1000,0,,\n',
                encoding='utf-8',
            )
            with_drop_csv = root / 'with_drop.csv'
            with_drop_csv.write_text(
                'time,cap,delay,queue\n'
                '0,2,20,500\n'
                '200,2,20,\n'
                '200,1,30,\n'
                '200,1,-1,\n'
                '201,3,,\n'
                '1000,0,,\n',
                encoding='utf-8',
            )
            r_no = self._run_ns3_v2(no_drop_csv, stop_s=1.0)
            r_dr = self._run_ns3_v2(with_drop_csv, stop_s=1.0)

            # Effective delivered capacity must be identical (the -1 slot does not add delivered capacity)
            self.assertAlmostEqual(r_no['capacity_mbps'], r_dr['capacity_mbps'], places=4)
            # Base RTT on [201, 1000) carries forward 30ms one-way (60ms RTT)
            self.assertAlmostEqual(r_no['base_rtt_ms'], r_dr['base_rtt_ms'], places=3)
            self.assertAlmostEqual(r_dr['base_rtt_ms'], (20.0 * 200 + 23.333333 * 1 + 30.0 * 799) * 2.0 / 1000.0, places=2)
            # The scenario with `200,1,-1` must record the deterministic 4th-packet slot drop
            self.assertGreater(r_dr['drop_rate'], r_no['drop_rate'])


if __name__ == '__main__':
    unittest.main()
