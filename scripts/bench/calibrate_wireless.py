#!/usr/bin/env python3
"""Closed-loop multi-CCA calibration for half-duplex wireless (*.hd.csv) traces.

Grid-searches capacity scale (`dl_scale`, `ul_scale`) and medium busy_load offset
across multiple reference CCAs (e.g. cubic, bbr, copa, vegas) using bench-for-ccas,
preserving both absolute goodput/RTT accuracy and cross-CCA ranking.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parents[2]
BENCH_OVERLAY_DIR = REPO_ROOT / "ns3" / "ns3-overlay" / "scratch" / "bench-for-ccas"
if str(BENCH_OVERLAY_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_OVERLAY_DIR))

import run_bench  # noqa: E402


DEFAULT_SCALES = [0.6, 0.8, 1.0, 1.2, 1.4]
DEFAULT_BUSY_DELTAS = [-0.15, 0.0, 0.15]


def find_bench_binary() -> Path:
    """Locate the compiled ns3-dev-bench-for-ccas binary."""
    for cand in run_bench.BINARY_CANDIDATES:
        p = Path(cand)
        if p.is_file() and os.access(p, os.X_OK):
            return p
    raise FileNotFoundError(
        "bench-for-ccas binary not found; checked BINARY_CANDIDATES in run_bench.py"
    )


def _strip_scale_comments(comment: str) -> str:
    """Remove existing dl_scale=... / ul_scale=... hints from a comment cell."""
    if not comment:
        return ""
    parts = [p.strip() for p in comment.split(";") if p.strip()]
    kept = [
        p
        for p in parts
        if not re.match(r"^(dl_scale|ul_scale)\s*=", p, flags=re.IGNORECASE)
    ]
    return "; ".join(kept)


def patch_hd_trace(
    src_hd: Path, dst_hd: Path, scale: float, busy_delta: float
) -> None:
    """Write a modified *.hd.csv injecting dl_scale/ul_scale in row 0 and shifting busy_load."""
    with src_hd.open("r", encoding="utf-8", newline="") as f:
        rows = list(csv.reader(f))
    if len(rows) < 2:
        raise ValueError(f"Empty or header-only hd.csv: {src_hd}")

    header = rows[0]
    try:
        busy_idx = header.index("busy_load")
        comment_idx = header.index("comment")
    except ValueError as exc:
        raise ValueError(
            f"Unexpected hd.csv header in {src_hd}: missing busy_load or comment"
        ) from exc

    patched_rows: list[list[str]] = [header]
    for row_num, raw_row in enumerate(rows[1:]):
        row = list(raw_row)
        while len(row) < len(header):
            row.append("")

        busy_str = row[busy_idx].strip()
        if busy_str:
            try:
                val = float(busy_str) + busy_delta
                val = max(0.02, min(0.90, val))
                row[busy_idx] = f"{val:.3f}"
            except ValueError:
                pass

        cleaned_comment = _strip_scale_comments(row[comment_idx].strip())
        if row_num == 0:
            scale_hint = f"dl_scale={scale:.3f}; ul_scale={scale:.3f}"
            row[comment_idx] = (
                f"{scale_hint}; {cleaned_comment}" if cleaned_comment else scale_hint
            )
        else:
            row[comment_idx] = cleaned_comment

        patched_rows.append(row)

    dst_hd.parent.mkdir(parents=True, exist_ok=True)
    with dst_hd.open("w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f)
        writer.writerows(patched_rows)


def run_bench_for_cca(
    binary: Path,
    hd_trace: Path,
    fd_trace: Path | None,
    cca: str,
    engine: str,
    duration_s: float,
    warmup_s: float,
) -> dict[str, Any]:
    """Execute bench-for-ccas for a single CCA and parse RESULT stdout."""
    hop_arg = f"{hd_trace},{fd_trace}" if fd_trace is not None else str(hd_trace)
    cmd = [
        str(binary),
        f"--hopTraces={hop_arg}",
        f"--wirelessEngine={engine}",
        f"--cca={cca}",
        "--workload=bulk",
        f"--durationS={duration_s}",
        f"--warmupS={warmup_s}",
        "--loop=1",
        "--seed=1",
        "--run=1",
    ]
    res = subprocess.run(
        cmd,
        cwd=str(REPO_ROOT / "ns3" / "ns-3"),
        capture_output=True,
        text=True,
        timeout=180,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"bench-for-ccas failed (rc={res.returncode}) for {cca}:\n{res.stderr}\n{res.stdout}"
        )
    parsed = run_bench.parse_bench_stdout(res.stdout)
    if not parsed:
        raise RuntimeError(
            f"Failed to parse bench-for-ccas output for {cca}:\n{res.stdout}"
        )
    return parsed


def compute_rank_preserved(
    ref_metrics: dict[str, dict[str, float]],
    sim_metrics: dict[str, dict[str, Any]],
) -> bool:
    """Return True if pairwise goodput ordering across reference CCAs is preserved."""
    ccas = list(ref_metrics.keys())
    if len(ccas) < 2:
        return True
    for i in range(len(ccas)):
        for j in range(i + 1, len(ccas)):
            c1, c2 = ccas[i], ccas[j]
            ref_diff = ref_metrics[c1]["goodput_mbps"] - ref_metrics[c2]["goodput_mbps"]
            sim_diff = sim_metrics[c1]["goodput_mbps"] - sim_metrics[c2]["goodput_mbps"]
            if abs(ref_diff) < 1e-6:
                continue
            if (ref_diff > 0 and sim_diff < -1e-6) or (
                ref_diff < 0 and sim_diff > 1e-6
            ):
                return False
    return True


def calibrate(
    hd_trace: Path,
    ref_json: Path,
    out_hd: Path,
    out_report: Path,
    fd_trace: Path | None = None,
    engine: str = "fast",
    duration_s: float = 8.0,
    warmup_s: float = 1.0,
) -> dict[str, Any]:
    """Grid-search scale and busy_load offset to match reference multi-CCA metrics."""
    binary = find_bench_binary()
    ref_metrics: dict[str, dict[str, float]] = json.loads(
        ref_json.read_text(encoding="utf-8")
    )
    if not ref_metrics:
        raise ValueError(f"Reference JSON {ref_json} contains no CCAs")

    best_score = float("inf")
    best_params: dict[str, float] | None = None
    best_per_cca: dict[str, dict[str, Any]] = {}
    best_rank_preserved = False
    trials: list[dict[str, Any]] = []

    with tempfile.TemporaryDirectory(prefix="hd_calibrate_") as tmpdir:
        tmp_path = Path(tmpdir)
        for s_idx, scale in enumerate(DEFAULT_SCALES):
            for b_idx, busy_delta in enumerate(DEFAULT_BUSY_DELTAS):
                cand_hd = tmp_path / f"cand_{s_idx}_{b_idx}.hd.csv"
                patch_hd_trace(hd_trace, cand_hd, scale, busy_delta)

                sim_metrics: dict[str, dict[str, Any]] = {}
                cca_errors: list[float] = []
                for cca, ref in ref_metrics.items():
                    sim = run_bench_for_cca(
                        binary=binary,
                        hd_trace=cand_hd,
                        fd_trace=fd_trace,
                        cca=cca,
                        engine=engine,
                        duration_s=duration_s,
                        warmup_s=warmup_s,
                    )
                    ref_gp = float(ref["goodput_mbps"])
                    ref_rtt = float(ref["rtt_p95_ms"])
                    sim_gp = float(sim["goodput_mbps"])
                    sim_rtt = float(sim["tcp_rtt_p95_ms"])
                    err = (
                        0.6 * abs(sim_gp - ref_gp) / max(ref_gp, 1.0)
                        + 0.4 * abs(sim_rtt - ref_rtt) / max(ref_rtt, 1.0)
                    )
                    cca_errors.append(err)
                    sim_metrics[cca] = {
                        "ref_goodput_mbps": ref_gp,
                        "sim_goodput_mbps": sim_gp,
                        "ref_rtt_p95_ms": ref_rtt,
                        "sim_rtt_p95_ms": sim_rtt,
                        "error": err,
                    }

                mean_err = sum(cca_errors) / len(cca_errors)
                rank_ok = compute_rank_preserved(ref_metrics, {
                    k: {"goodput_mbps": v["sim_goodput_mbps"]}
                    for k, v in sim_metrics.items()
                })
                trials.append(
                    {
                        "scale": scale,
                        "busy_delta": busy_delta,
                        "mean_error": mean_err,
                        "rank_preserved": rank_ok,
                    }
                )

                # Prefer rank-preserving candidates slightly when scores tie closely
                selection_score = mean_err + (0.0 if rank_ok else 0.05)
                if selection_score < best_score:
                    best_score = selection_score
                    best_params = {
                        "scale": scale,
                        "busy_delta": busy_delta,
                        "mean_error": mean_err,
                    }
                    best_per_cca = sim_metrics
                    best_rank_preserved = rank_ok

    assert best_params is not None
    patch_hd_trace(
        hd_trace, out_hd, best_params["scale"], best_params["busy_delta"]
    )

    report = {
        "hd_trace": str(hd_trace),
        "fd_trace": str(fd_trace) if fd_trace is not None else None,
        "engine": engine,
        "best_scale": best_params["scale"],
        "best_busy_delta": best_params["busy_delta"],
        "mean_error": best_params["mean_error"],
        "rank_preserved": best_rank_preserved,
        "per_cca": best_per_cca,
        "trials": trials,
    }
    out_report.parent.mkdir(parents=True, exist_ok=True)
    out_report.write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Closed-loop multi-CCA calibration for *.hd.csv wireless traces."
    )
    parser.add_argument("--hd-trace", required=True, type=Path, help="Input *.hd.csv path")
    parser.add_argument(
        "--fd-trace", default=None, type=Path, help="Optional downstream *.fd.csv path"
    )
    parser.add_argument(
        "--ref-json",
        required=True,
        type=Path,
        help="JSON mapping CCA -> {goodput_mbps, rtt_p95_ms}",
    )
    parser.add_argument(
        "--engine",
        choices=("fast", "phy"),
        default="fast",
        help="ns-3 wireless engine (default: fast)",
    )
    parser.add_argument(
        "--duration", type=float, default=8.0, help="Simulation duration in seconds"
    )
    parser.add_argument(
        "--warmup", type=float, default=1.0, help="Warmup duration in seconds"
    )
    parser.add_argument(
        "--out-hd", required=True, type=Path, help="Output calibrated *.hd.csv path"
    )
    parser.add_argument(
        "--out-report", required=True, type=Path, help="Output JSON calibration report path"
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    report = calibrate(
        hd_trace=args.hd_trace,
        ref_json=args.ref_json,
        out_hd=args.out_hd,
        out_report=args.out_report,
        fd_trace=args.fd_trace,
        engine=args.engine,
        duration_s=args.duration,
        warmup_s=args.warmup,
    )
    print(
        f"CALIBRATED scale={report['best_scale']:.3f} "
        f"busy_delta={report['best_busy_delta']:+.3f} "
        f"mean_error={report['mean_error']:.4f} "
        f"rank_preserved={report['rank_preserved']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
