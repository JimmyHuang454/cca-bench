#!/usr/bin/env python3
"""
Configurable benchmark runner for ns-3 `bench-for-ccas`.

All tunable parameters (CCAs, workloads, workload CSV files, datasets,
repeats/phase-shift, parallelism, and simulation knobs) live in the
TOP CONFIGURATION BLOCK below and can be overridden via CLI or Makefile.

Usage examples (run from `/Users/qwe/Desktop/my/project/copa-delta-repro/ns3`, or any directory):
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py --list-datasets
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py --datasets full-duplex/lumos
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py --datasets "wireless-hd/wifi-hd + full-duplex/pantheon"
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py --datasets "wireless-hd/wifi-hd + full-duplex/pantheon" --wireless-engine phy
  python3 ns3-overlay/scratch/bench-for-ccas/run_bench.py --hops h1.hd.csv,h2.fd.csv --workloads bulk,http2 --ccas cubic,bbr,copa
"""

from __future__ import annotations

import argparse
import concurrent.futures
import csv
import datetime as dt
import fnmatch
import itertools
import json
import math
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

# ==============================================================================
# TOP CONFIGURATION BLOCK (Edit here for persistent defaults)
# ==============================================================================

# 1. Congestion Control Algorithms to compare
#    Supported by bench-for-ccas: cubic, bbr, bbr2, bbr3, vegas, newreno,
#    copa, copa-nc, copa-auto-v3 (and v3a/v3b, -nc), copa-auto-v2, copa-auto, mortise_copa
CCAS: list[str] = ["cubic", "bbr", "copa", "copa-nc", "copa-auto-v3", "copa-auto-v3-nc", "copa-auto-v4", "copa-auto-v4-nc", "copa-auto-v5", "copa-auto-v5-nc"]

# 2. Workloads to run on each dataset
#    Supported:
#      - "bulk"        : long-lived saturated TCP (evaluates Normalized Power)
#      - "http2"       : plaintext HTTP/2 multiplexed frames (`http2_plain` / `h2c`, evaluates RCT & Slowdown)
#      - "http2_tls13" : HTTP/2 over TLS 1.3 (2-RTT TCP+TLS handshake, +22 B AEAD record overhead)
#      - "http2_tls12" : HTTP/2 over TLS 1.2 (3-RTT TCP+TLS handshake, +29 B AES-GCM record overhead)
#      - "fct"         : Poisson mixed-size short/long flows + optional background
#      - "rct"         : fixed-size periodic request/frame completions
WORKLOADS: list[str] = ["bulk", "http2", "http2_tls13", "http2_tls12", "app"]

# 3. Default trace files for trace-driven workloads
WORKLOAD_FILES: dict[str, str] = {
    "http2": "datasets/workloads/http2_mux_rr.csv",
    "http2_plain": "datasets/workloads/http2_mux_rr.csv",
    "h2c": "datasets/workloads/http2_mux_rr.csv",
    "http2_rr": "datasets/workloads/http2_mux_rr.csv",
    "http2_srpt": "datasets/workloads/http2_mux_srpt.csv",
    "websearch": "datasets/workloads/websearch.csv",
    "pageload": "datasets/workloads/pageload.csv",
}

TRACE_WORKLOADS = set(WORKLOAD_FILES.keys()) | {"app"}
TLS_WORKLOADS = {"tls", "tls13", "tls12", "https", "https12", "http2_tls", "http2_tls13", "http2_tls12"}

# 4. Dataset root & selection (single root; full-duplex + wireless-hd)
#    All datasets live under DATASET_ROOT (`--list-datasets` shows all choices):
#      - Full-duplex (`full-duplex/<group>`):
#          "full-duplex/scenario-wireless", "full-duplex/scenario-wired", "full-duplex/scenario-multihop",
#          "full-duplex/lumos", "full-duplex/pantheon", "full-duplex/mahimahi", "full-duplex/leocc", ...
#      - Wireless half-duplex (`wireless-hd/<group>`):
#          "wireless-hd/wifi-hd", "wireless-hd/cellular-hd", "wireless-hd/mixed-multihop"
#      - Category shortcuts: "full-duplex", "wireless-hd", "all"
#      - Multi-hop cascade (`+`): combine any Hop 1 + Hop 2 (+ ...) directly here, e.g.:
#          "wireless-hd/wifi-hd + full-duplex/pantheon"
#          "wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv + full-duplex/pantheon"
#          "wireless-hd/wifi-hd:home_* + full-duplex/pantheon:*aws*"
DATASET_ROOT: str = "datasets/bench-for-ccas"
SELECTED_DATASETS: list[str] = [
    # "full-duplex/scenario-wireless",
    "full-duplex/mahimahi",
    # "full-duplex/lumos",
    # "wireless-hd/wifi-hd + full-duplex/pantheon",
    # "wireless-hd/wifi-hd/home_wifi_living_to_bedroom.hd.csv + full-duplex/pantheon",
]

# 5. Simulation & Workload Parameters (forwarded to `bench-for-ccas`)
SIM_PARAMS: dict[str, Any] = {
    "duration_s": 25.0,       # Simulation duration for bulk/fct/rct (seconds)
    "http2_duration_s": 38.0, # Simulation duration for trace-driven http2 workloads (seconds)
    "warmup_s": 2.0,          # Warmup exclusion window for e2e metrics (seconds)
    "repeats": 2,             # Repeats per (dataset, workload, cca) with phase shift (rep-1)/repeats
    "parallel": min(8, os.cpu_count() or 4),  # Concurrent ns-3 worker processes
    "loop": True,             # Loop trace rows if simulation outlasts trace duration
    "duplex": False,          # Enable bidirectional competing TCP traffic
    "pacing": True,           # Enable ns-3 TCP packet pacing
    "preserve_order": True,   # Reorder-preserving hop queuing
    "wireless_engine": "fast",  # Wireless tier for *.hd.csv: "fast" (shared airtime/PF+TDD) | "phy" (802.11ax when Hop 1 is Wi-Fi; later *.hd.csv use fast, *.fd.csv use LinesLinkGate)
    # FCT workload knobs
    "flow_rate": 5.0,         # Poisson arrival rate (flows/s) when workload="fct"
    "bg_flow": True,          # Include 1 persistent background bulk flow in FCT mode
    "seed": 42,               # Base RNG seed (incremented per repeat)
    # RCT / TLS workload knobs
    "req_size_kb": 64,        # Request/frame size in KB when workload="rct"
    "req_interval_ms": 40,    # Request inter-arrival period in ms when workload="rct"
    "tls_record_bytes": 16384,# Max TLS 1.3 record plaintext payload [B] when workload="tls"
    "tls_cert_bytes": 3840,   # TLS 1.3 ServerHello+Cert flight size [B] when workload="tls"
    # Runner behavior
    "auto_build": False,      # Run `./ns3 build bench-for-ccas` before executing
    "output_dir": "results/bench-for-ccas",  # Root output dir; each dataset writes to <output_dir>/<dataset>/
}

# ==============================================================================
# INTERNAL CONSTANTS & REGEX PARSERS
# ==============================================================================

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))
import report_md  # noqa: E402

DATASET_CATEGORIES: tuple[str, ...] = ("full-duplex", "wireless-hd")


def _detect_dirs() -> tuple[Path, Path | None]:
    """Detect (NS3_ROOT, OVERLAY_DIR) whether invoked from ns3-overlay/ or ns-3/."""
    parent2 = SCRIPT_DIR.parent.parent
    if (parent2 / "ns3").is_file():
        overlay_candidate = parent2.parent / "ns3-overlay"
        return parent2, (overlay_candidate if overlay_candidate.is_dir() else None)
    if parent2.name == "ns3-overlay":
        return parent2.parent / "ns-3", parent2
    return parent2, None


NS3_ROOT, OVERLAY_DIR = _detect_dirs()

BINARY_CANDIDATES = [
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-optimized",
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-default",
    NS3_ROOT / "build/scratch/bench-for-ccas/ns3-dev-bench-for-ccas-debug",
]

RE_RESULT_PREFIX = re.compile(
    r"cca=(?P<cca>\S+)\s+workload=(?P<workload>\S+)\s+hops=(?P<hops>\d+)\s+"
    r"goodput_mbps=(?P<goodput_mbps>[0-9.]+)"
    r"(?:\s+rev_goodput_mbps=(?P<rev_goodput_mbps>[0-9.]+))?"
    r"\s+cap_mbps=(?P<cap_mbps>[0-9.]+)\s+base_rtt_ms=(?P<base_rtt_ms>[0-9.]+)"
    r"\s+util=(?P<util>[0-9.]+)\s+norm_power\(mean=(?P<np_mean>[0-9.]+),p95=(?P<np_p95>[0-9.]+)\)"
    r"\s+e2e_qdelay\((?P<qd_p50>[0-9.]+)/(?P<qd_p95>[0-9.]+)/(?P<qd_p99>[0-9.]+)\)"
    r"\s+tcp_rtt\((?P<rtt_p50>[0-9.]+)/(?P<rtt_p95>[0-9.]+)/(?P<rtt_p99>[0-9.]+)\)"
    r"\s+retrans\(pkts=(?P<retrans_pkts>\d+),pct=(?P<retrans_pct>[0-9.]+)%,rto=(?P<rto>\d+)\)"
    r"\s+drops\(tail=(?P<drop_tail>\d+),policer=(?P<drop_policer>\d+),phys=(?P<drop_phys>\d+),"
    r"flush=(?P<drop_flush>\d+),down=(?P<drop_down>\d+)\)"
)

RE_FCT_SLOWDOWN = re.compile(
    r"fct_slowdown\(mean=(?P<mean>[0-9.]+),p50=(?P<p50>[0-9.]+),"
    r"p95=(?P<p95>[0-9.]+),p99=(?P<p99>[0-9.]+),n=(?P<n>\d+)\)"
)

RE_RCT = re.compile(
    r"\brct\((?P<p50>[0-9.]+)/(?P<p95>[0-9.]+)/(?P<p99>[0-9.]+),n=(?P<n>\d+)\)\s+"
    r"rct_slowdown\((?P<sd_mean>[0-9.]+)/(?P<sd_p50>[0-9.]+)/(?P<sd_p95>[0-9.]+)/(?P<sd_p99>[0-9.]+)"
    r"(?:,gmean=(?P<sd_gmean>[0-9.]+))?\)"
)

RE_FCT_BUCKETS = re.compile(
    r"FCT_BUCKETS:\s+"
    r"small<100KB\(n=(?P<small_n>\d+),p50=(?P<small_p50>[0-9.]+),p95=(?P<small_p95>[0-9.]+),p99=(?P<small_p99>[0-9.]+)\)\s+"
    r"med\(n=(?P<med_n>\d+),p50=(?P<med_p50>[0-9.]+),p95=(?P<med_p95>[0-9.]+),p99=(?P<med_p99>[0-9.]+)\)\s+"
    r"large>=1MB\(n=(?P<large_n>\d+),p50=(?P<large_p50>[0-9.]+),p95=(?P<large_p95>[0-9.]+),p99=(?P<large_p99>[0-9.]+)\)"
)

RE_HOP_ITEM = re.compile(
    r"hop(?P<idx>\d+)\(q95=(?P<q95>[0-9.]+),tail=(?P<tail>\d+),"
    r"policer=(?P<policer>\d+),phys=(?P<phys>\d+)\)"
)

RE_TLS_STATS = re.compile(
    r"TLS_STATS:(?:\s+tls=(?P<tls_ver>\S+))?\s+"
    r"handshakes\(n=(?P<hs_n>\d+),p50=(?P<hs_p50>[0-9.]+),p95=(?P<hs_p95>[0-9.]+),p99=(?P<hs_p99>[0-9.]+)\)\s+"
    r"records\(n=(?P<rec_n>\d+),wire_mb=[0-9.]+,overhead_pct=(?P<oh_pct>[0-9.]+)%\)"
)

METRIC_COLUMNS = [
    "goodput_mbps",
    "rev_goodput_mbps",
    "cap_mbps",
    "base_rtt_ms",
    "util",
    "norm_power_mean",
    "norm_power_p95",
    "qdelay_p50_ms",
    "qdelay_p95_ms",
    "qdelay_p99_ms",
    "tcp_rtt_p50_ms",
    "tcp_rtt_p95_ms",
    "tcp_rtt_p99_ms",
    "retrans_pkts",
    "retrans_pct",
    "rto_count",
    "drop_tail",
    "drop_policer",
    "drop_phys",
    "drop_flush",
    "drop_down",
    "fct_slowdown_mean",
    "fct_slowdown_p50",
    "fct_slowdown_p95",
    "fct_slowdown_p99",
    "fct_n",
    "fct_small_n",
    "fct_small_p50",
    "fct_small_p95",
    "fct_small_p99",
    "fct_med_n",
    "fct_med_p50",
    "fct_med_p95",
    "fct_med_p99",
    "fct_large_n",
    "fct_large_p50",
    "fct_large_p95",
    "fct_large_p99",
    "rct_p50_ms",
    "rct_p95_ms",
    "rct_p99_ms",
    "rct_n",
    "rct_slowdown_mean",
    "rct_slowdown_p50",
    "rct_slowdown_p95",
    "rct_slowdown_p99",
    "rct_slowdown_gmean",
    "tls_hs_n",
    "tls_hs_p50_ms",
    "tls_hs_p95_ms",
    "tls_hs_p99_ms",
    "tls_records_n",
    "tls_overhead_pct",
    "wall_time_s",
]

RUNS_CSV_COLUMNS = [
    "dataset",
    "hops",
    "workload",
    "cca",
    "repeat",
    "phase_frac",
    *METRIC_COLUMNS,
    "timeseries_csv",
]

SUMMARY_CSV_COLUMNS = [
    "dataset",
    "hops",
    "workload",
    "cca",
    "repeats",
    *METRIC_COLUMNS,
    "timeseries_csv",
]

COUNT_FIELDS = {
    "retrans_pkts",
    "rto_count",
    "drop_tail",
    "drop_policer",
    "drop_phys",
    "drop_flush",
    "drop_down",
    "fct_n",
    "fct_small_n",
    "fct_med_n",
    "fct_large_n",
    "rct_n",
    "tls_hs_n",
    "tls_records_n",
}

FOUR_DEC_FIELDS = {"util", "norm_power_mean", "norm_power_p95"}
THREE_DEC_FIELDS = {"wall_time_s"}


def _bool_str(val: bool) -> str:
    """Format Python bool for ns-3 CommandLine parsing."""
    return "true" if val else "false"


def _resolve_path(path_str: str) -> Path:
    """Resolve a path via absolute, CWD, SCRIPT_DIR, NS3_ROOT, OVERLAY_DIR, ns3/, or repo root."""
    p = Path(path_str)
    if p.is_absolute():
        return p
    if p.exists():
        return p.resolve()
    candidates = [SCRIPT_DIR / p, NS3_ROOT / p]
    if OVERLAY_DIR is not None:
        candidates.extend([OVERLAY_DIR / p, OVERLAY_DIR.parent / p, OVERLAY_DIR.parent.parent / p])
    for cand in candidates:
        if cand.exists():
            return cand.resolve()
    return (SCRIPT_DIR / p).resolve()


def _resolve_out_dir(path_str: str, from_cli: bool) -> Path:
    """Resolve output directory cleanly outside ns3-overlay by default."""
    p = Path(path_str)
    if p.is_absolute():
        return p
    if from_cli:
        return (Path.cwd() / p).resolve()
    base = OVERLAY_DIR.parent if OVERLAY_DIR is not None else NS3_ROOT
    return (base / p).resolve()


def _sanitize_name(name: str) -> str:
    """Normalize dataset names into filesystem-safe identifiers."""
    return re.sub(r"[^A-Za-z0-9_.-]+", "_", name).strip("_") or "dataset"


def _sync_and_build_binary() -> None:
    """Sync ns3-overlay/scratch/bench-for-ccas into ns-3/scratch/ and build."""
    if OVERLAY_DIR is not None:
        overlay_src = OVERLAY_DIR / "scratch" / "bench-for-ccas"
        ns3_dst = NS3_ROOT / "scratch" / "bench-for-ccas"
        if overlay_src.is_dir() and overlay_src.resolve() != ns3_dst.resolve():
            print(f"[sync] {overlay_src} -> {ns3_dst}", flush=True)
            shutil.copytree(overlay_src, ns3_dst, dirs_exist_ok=True)
    print("[build] Running `./ns3 build bench-for-ccas` ...", flush=True)
    subprocess.run(["./ns3", "build", "bench-for-ccas"], cwd=NS3_ROOT, check=True)


def find_or_build_binary(auto_build: bool) -> Path:
    """Locate the compiled bench-for-ccas executable, syncing/building if requested or missing."""
    if auto_build:
        _sync_and_build_binary()

    for candidate in BINARY_CANDIDATES:
        if candidate.is_file():
            return candidate

    print("[build] Compiled binary not found; syncing & building `bench-for-ccas` ...", flush=True)
    _sync_and_build_binary()

    for candidate in BINARY_CANDIDATES:
        if candidate.is_file():
            return candidate

    raise FileNotFoundError(
        "Could not find bench-for-ccas binary after `./ns3 build bench-for-ccas`."
    )


def _load_manifest_group(dir_path: Path, group_name: str) -> dict[str, Any]:
    """Load a dataset group described by `dir_path / manifest.json`."""
    manifest_path = dir_path / "manifest.json"
    payload = json.loads(manifest_path.read_text(encoding="utf-8"))
    raw_scenarios = payload.get("scenarios", [])
    if not isinstance(raw_scenarios, list) or not raw_scenarios:
        raise ValueError(f"Empty or invalid scenarios list in {manifest_path}")

    resolved_items: list[dict[str, Any]] = []
    for entry in raw_scenarios:
        if not isinstance(entry, dict) or "name" not in entry:
            raise ValueError(f"Invalid scenario entry in {manifest_path}: {entry!r}")
        item: dict[str, Any] = {
            "name": _sanitize_name(str(entry["name"])),
            "description": str(entry.get("description", "")),
        }
        if "wireless_engine" in entry and entry["wireless_engine"] is not None:
            eng = str(entry["wireless_engine"]).strip().lower()
            if eng not in ("fast", "phy"):
                raise ValueError(
                    f"Invalid wireless_engine {entry['wireless_engine']!r} in {manifest_path}"
                )
            item["wireless_engine"] = eng
        if "hops" in entry:
            hops: list[str] = []
            for rel_hop in entry["hops"]:
                hp = (dir_path / str(rel_hop)).resolve()
                if not hp.is_file():
                    raise FileNotFoundError(f"Manifest hop trace missing: {hp}")
                hops.append(str(hp))
            item["hops"] = hops
        elif "trace" in entry:
            tp = (dir_path / str(entry["trace"])).resolve()
            if not tp.is_file():
                raise FileNotFoundError(f"Manifest trace missing: {tp}")
            item["trace"] = str(tp)
        else:
            raise ValueError(f"Manifest entry missing 'trace' or 'hops' in {manifest_path}: {entry!r}")
        resolved_items.append(item)

    return {
        "name": _sanitize_name(str(payload.get("group") or group_name)),
        "source_dir": str(dir_path),
        "datasets": resolved_items,
    }


def _discover_groups_from_dir(d: Path) -> list[dict[str, Any]]:
    """Discover dataset groups under directory `d`.

    - If `d` contains `manifest.json`, load it directly as one group.
    - Direct `*.csv` files in `d` form group `d.name`.
    - Subdirectories containing `manifest.json` or `*.csv` files form one group
      per dataset directory (e.g. `datasets/bench-for-ccas` yields one group
      per dataset subdir).
    """
    if (d / "manifest.json").is_file():
        grp = _load_manifest_group(d, _sanitize_name(d.name))
        if d.parent.name in DATASET_CATEGORIES:
            grp["category"] = d.parent.name
        return [grp]

    groups: list[dict[str, Any]] = []
    dir_category = d.name if d.name in DATASET_CATEGORIES else (
        d.parent.name if d.parent.name in DATASET_CATEGORIES else ""
    )

    def _make_entries(csvs: list[Path]) -> list[dict[str, Any]]:
        return [
            {
                "name": _sanitize_name(p.stem),
                "trace": str(p),
                "description": f"Directory single-hop trace ({p.name})",
            }
            for p in csvs
        ]

    direct_csvs = sorted(p for p in d.glob("*.csv") if p.is_file())
    if direct_csvs:
        groups.append(
            {
                "name": _sanitize_name(d.name),
                "category": dir_category,
                "source_dir": str(d),
                "datasets": _make_entries(direct_csvs),
            }
        )

    manifest_dirs: list[Path] = []
    sub_dirs: list[Path] = []
    for root, dirnames, filenames in os.walk(d):
        dirnames[:] = sorted(
            dn for dn in dirnames if not dn.startswith(".") and dn != "__pycache__"
        )
        root_path = Path(root)
        if root_path == d:
            continue
        if "manifest.json" in filenames:
            manifest_dirs.append(root_path)
            dirnames[:] = []
            continue
        if any(fn.endswith(".csv") for fn in filenames):
            sub_dirs.append(root_path)

    discovered: list[tuple[str, Path, bool]] = [
        (sub.relative_to(d).as_posix(), sub, True) for sub in manifest_dirs
    ] + [
        (sub.relative_to(d).as_posix(), sub, False) for sub in sub_dirs
    ]
    for _, sub, has_manifest in sorted(discovered, key=lambda item: item[0]):
        rel_parts = sub.relative_to(d).parts
        item_category = dir_category
        name_parts = rel_parts
        if rel_parts[0] in DATASET_CATEGORIES and len(rel_parts) >= 2:
            item_category = rel_parts[0]
            name_parts = rel_parts[1:]
        if len(name_parts) == 1:
            gname = _sanitize_name(name_parts[0])
        else:
            gname = "/".join(_sanitize_name(part) for part in name_parts)
        if has_manifest:
            grp = _load_manifest_group(sub, gname)
            if item_category:
                grp["category"] = item_category
            groups.append(grp)
        else:
            csvs = sorted(p for p in sub.glob("*.csv") if p.is_file())
            if csvs:
                groups.append(
                    {
                        "name": gname,
                        "category": item_category,
                        "source_dir": str(sub),
                        "datasets": _make_entries(csvs),
                    }
                )

    if not groups:
        raise FileNotFoundError(f"No *.csv traces found in {d}")
    return groups


def is_hd_trace(path_str: str) -> bool:
    """Return True if trace path uses the half-duplex wireless *.hd.csv suffix."""
    return Path(path_str).name.lower().endswith(".hd.csv")


def _hop_tag(path_str: str, hop_idx: int, engine: str) -> str:
    """Return human-readable hop engine tag (`HD/phy`, `HD/fast`, or `FD`)."""
    if is_hd_trace(path_str):
        return "HD/phy" if (hop_idx == 1 and engine == "phy") else "HD/fast"
    return "FD"


def list_available_datasets() -> list[dict[str, Any]]:
    """Return metadata for all dataset groups discovered under `DATASET_ROOT`."""
    available: list[dict[str, Any]] = []
    ds_root = _resolve_path(DATASET_ROOT)
    if ds_root.is_dir():
        for grp in _discover_groups_from_dir(ds_root):
            available.append(
                {
                    "name": grp["name"],
                    "category": grp.get("category", ""),
                    "path": grp["source_dir"],
                    "count": len(grp["datasets"]),
                    "kind": "manifest" if (Path(grp["source_dir"]) / "manifest.json").is_file() else "directory",
                }
            )
    return available


def _append_or_merge_group(
    groups_by_name: dict[str, dict[str, Any]],
    group_name: str,
    items: list[dict[str, Any]],
    source_dir: str | None = None,
) -> None:
    grp = groups_by_name.get(group_name)
    if grp is None:
        grp = {
            "name": group_name,
            "source_dir": source_dir or "",
            "datasets": [],
            "_seen": set(),
        }
        groups_by_name[group_name] = grp
    seen: set[tuple[str, tuple[str, ...]]] = grp["_seen"]
    for item in items:
        key_paths = tuple(item["hops"]) if "hops" in item else (item.get("trace", ""),)
        dedup_key = (item["name"], key_paths)
        if dedup_key not in seen:
            seen.add(dedup_key)
            grp["datasets"].append(item)


def _split_selector_filter(token: str) -> tuple[str, str | None]:
    """Split optional `:glob` filter suffix from a selector token."""
    if ":" not in token:
        return token, None
    lhs, rhs = token.rsplit(":", 1)
    if len(lhs) <= 1 or not rhs or "/" in rhs or "\\" in rhs:
        return token, None
    return lhs, rhs


def _filter_groups_by_glob(
    groups: list[dict[str, Any]], glob_pat: str, orig_token: str
) -> list[dict[str, Any]]:
    filtered: list[dict[str, Any]] = []
    for grp in groups:
        matched: list[dict[str, Any]] = []
        for item in grp["datasets"]:
            srcs = item["hops"] if "hops" in item else [item.get("trace", "")]
            if fnmatch.fnmatch(item["name"], glob_pat) or (
                srcs and all(fnmatch.fnmatch(Path(s).name, glob_pat) for s in srcs if s)
            ):
                matched.append(item)
        if matched:
            filtered.append({**grp, "datasets": matched})
    if not filtered:
        raise FileNotFoundError(
            f"No dataset entries matched filter {glob_pat!r} in selector {orig_token!r}"
        )
    return filtered


def _hop_expr_group_name(parts: list[str]) -> str:
    """Build clean group folder name from `+` multi-hop selector segments."""
    stems: list[str] = []
    for raw in parts:
        base, _ = _split_selector_filter(raw.strip())
        leaf = Path(base.rstrip("/")).name or base
        for ext in (".hd.csv", ".fd.csv", ".csv"):
            if leaf.lower().endswith(ext):
                leaf = leaf[: -len(ext)]
                break
        stems.append(_sanitize_name(leaf))
    return "_plus_".join(s for s in stems if s) or "multihop"


def _resolve_selector_token(token: str) -> list[dict[str, Any]]:
    """Resolve a dataset selector name, path, `selector:glob`, or `hop1 + hop2` cascade."""
    norm = token.strip()
    if not norm:
        return []

    ds_root = _resolve_path(DATASET_ROOT)
    if "+" in norm and not (ds_root / norm).exists() and not _resolve_path(norm).exists():
        hop_parts = [p.strip() for p in norm.split("+")]
        if any(not p for p in hop_parts):
            raise ValueError(f"Empty hop segment in multi-hop selector: {token!r}")
        gname, items = _expand_hop_scenario(
            {"hops": hop_parts, "group": _hop_expr_group_name(hop_parts)}
        )
        return [{"name": gname, "source_dir": "", "datasets": items}]

    base_tok, glob_pat = _split_selector_filter(norm)
    groups: list[dict[str, Any]] | None = None

    if base_tok == "all":
        if not ds_root.is_dir():
            raise NotADirectoryError(f"DATASET_ROOT directory not found: {ds_root}")
        groups = _discover_groups_from_dir(ds_root)
    else:
        candidates = [ds_root / base_tok] + [
            ds_root / cat / base_tok for cat in DATASET_CATEGORIES
        ]
        for cand in candidates:
            if cand.is_dir():
                groups = _discover_groups_from_dir(cand)
                break
            if cand.is_file():
                groups = [
                    {
                        "name": _sanitize_name(cand.parent.name) or "custom",
                        "source_dir": str(cand.parent),
                        "datasets": [
                            {
                                "name": _sanitize_name(cand.stem),
                                "trace": str(cand),
                                "description": f"Single-hop trace ({cand.name})",
                            }
                        ],
                    }
                ]
                break

        if groups is None:
            path_cand = _resolve_path(base_tok)
            if path_cand.is_dir():
                groups = _discover_groups_from_dir(path_cand)
            elif path_cand.is_file():
                groups = [
                    {
                        "name": _sanitize_name(path_cand.parent.name) or "custom",
                        "source_dir": str(path_cand.parent),
                        "datasets": [
                            {
                                "name": _sanitize_name(path_cand.stem),
                                "trace": str(path_cand),
                                "description": f"Single-hop trace ({path_cand.name})",
                            }
                        ],
                    }
                ]

    if groups is None:
        avail_names = ", ".join(d["name"] for d in list_available_datasets())
        raise FileNotFoundError(
            f"Dataset selector not found: {token!r}. Available groups: {avail_names}, "
            f"{', '.join(DATASET_CATEGORIES)}, all"
        )

    if glob_pat:
        return _filter_groups_by_glob(groups, glob_pat, norm)
    return groups


def _expand_hop_slot(slot: str | dict[str, Any] | list[Any]) -> list[dict[str, Any]]:
    """Expand one hop selector (file, group, directory, `selector:glob`, dict, or list) into hop options."""
    if isinstance(slot, list):
        combined: list[dict[str, Any]] = []
        seen: set[tuple[str, ...]] = set()
        for sub in slot:
            for opt in _expand_hop_slot(sub):
                key = tuple(opt["hops"])
                if key not in seen:
                    seen.add(key)
                    combined.append(opt)
        if not combined:
            raise FileNotFoundError(f"No traces resolved for hop slot list: {slot!r}")
        return combined

    if isinstance(slot, dict):
        if "dataset" not in slot:
            raise ValueError(f"Dict hop slot missing 'dataset' key: {slot!r}")
        sel = str(slot["dataset"]).strip()
        flt = str(slot.get("filter", "")).strip()
        token = f"{sel}:{flt}" if flt else sel
    else:
        token = str(slot).strip()

    if not token:
        raise ValueError(f"Empty hop slot specification: {slot!r}")

    base_tok, glob_pat = _split_selector_filter(token)
    if not glob_pat:
        direct_path = _resolve_path(base_tok)
        if direct_path.is_file():
            return [{"name": _sanitize_name(direct_path.stem), "hops": [str(direct_path)]}]

    groups = _resolve_selector_token(token)
    options: list[dict[str, Any]] = []
    seen_paths: set[tuple[str, ...]] = set()
    for grp in groups:
        for item in grp["datasets"]:
            hop_files = list(item["hops"]) if "hops" in item else [str(item["trace"])]
            key = tuple(hop_files)
            if key not in seen_paths:
                seen_paths.add(key)
                options.append({"name": str(item["name"]), "hops": hop_files})
    if (
        not glob_pat
        and any(len(opt["hops"]) == 1 for opt in options)
        and any(len(opt["hops"]) > 1 for opt in options)
    ):
        options = [opt for opt in options if len(opt["hops"]) == 1]
    if not options:
        raise FileNotFoundError(f"No traces resolved for hop slot {token!r}")
    return options


def _expand_hop_scenario(
    spec: dict[str, Any], default_group: str = "custom-hops"
) -> tuple[str, list[dict[str, Any]]]:
    """Expand a multi-hop scenario spec (with optional Cartesian hop slots) into runnable entries."""
    raw_hops = spec.get("hops")
    if not isinstance(raw_hops, list) or not raw_hops:
        raise ValueError(f"HOP_SCENARIOS entry requires non-empty 'hops' list: {spec!r}")

    expanded_slots = [_expand_hop_slot(slot) for slot in raw_hops]
    combos = list(itertools.product(*expanded_slots))
    group_name = _sanitize_name(str(spec.get("group") or default_group))

    eng: str | None = None
    if "wireless_engine" in spec and spec["wireless_engine"] is not None:
        eng = str(spec["wireless_engine"]).strip().lower()
        if eng not in ("fast", "phy"):
            raise ValueError(f"Invalid wireless_engine {spec['wireless_engine']!r} in {spec!r}")

    base_name = _sanitize_name(str(spec["name"])) if spec.get("name") else ""
    custom_desc = str(spec.get("description", "")).strip()

    items: list[dict[str, Any]] = []
    for idx, combo in enumerate(combos, start=1):
        flat_hops = [hp for part in combo for hp in part["hops"]]
        combo_label = "_then_".join(part["name"] for part in combo)
        if len(combos) == 1 and base_name:
            name = base_name
        elif len(combos) > 1 and base_name:
            name = _sanitize_name(f"{base_name}__{combo_label}")
        else:
            name = _sanitize_name(combo_label) or f"cascade_{idx}"
        auto_desc = " -> ".join(f"Hop{i + 1}:{Path(h).name}" for i, h in enumerate(flat_hops))
        entry: dict[str, Any] = {
            "name": name,
            "hops": flat_hops,
            "description": custom_desc or auto_desc,
        }
        if eng is not None:
            entry["wireless_engine"] = eng
        items.append(entry)

    return group_name, items


def resolve_dataset_groups(args: argparse.Namespace) -> list[dict[str, Any]]:
    """Build grouped dataset lists from CLI overrides or top-level SELECTED_DATASETS / HOP_SCENARIOS."""
    groups_by_name: dict[str, dict[str, Any]] = {}

    cli_datasets_args = getattr(args, "datasets", None) or []
    cli_dir_args = getattr(args, "dataset_dir", None) or []
    cli_file_args = getattr(args, "dataset", None) or []
    cli_hops_args = getattr(args, "hops", None) or []
    cli_hop_indexed = getattr(args, "hop", None) or []

    has_cli_override = bool(
        cli_datasets_args or cli_dir_args or cli_file_args or cli_hops_args or cli_hop_indexed
    )
    hop_group = _sanitize_name(getattr(args, "hop_group_name", None) or "hops")

    for raw_arg in cli_datasets_args:
        for tok in raw_arg.split(","):
            tok = tok.strip()
            if not tok:
                continue
            for grp in _resolve_selector_token(tok):
                _append_or_merge_group(
                    groups_by_name, grp["name"], grp["datasets"], grp.get("source_dir")
                )

    for dir_arg in cli_dir_args:
        d = _resolve_path(dir_arg)
        if not d.is_dir():
            raise NotADirectoryError(f"Dataset directory not found: {dir_arg}")
        for grp in _discover_groups_from_dir(d):
            _append_or_merge_group(
                groups_by_name, grp["name"], grp["datasets"], grp.get("source_dir")
            )

    for trace_arg in cli_file_args:
        p = _resolve_path(trace_arg)
        if not p.is_file():
            raise FileNotFoundError(f"Dataset file not found: {trace_arg}")
        gname = _sanitize_name(p.parent.name) or "custom"
        _append_or_merge_group(
            groups_by_name,
            gname,
            [
                {
                    "name": _sanitize_name(p.stem),
                    "trace": str(p),
                    "description": f"CLI single-hop trace ({p.name})",
                }
            ],
            str(p.parent),
        )

    for hops_arg in cli_hops_args:
        hop_parts = [h.strip() for h in hops_arg.split(",") if h.strip()]
        if not hop_parts:
            raise ValueError(f"Empty --hops specification: {hops_arg!r}")
        gname, items = _expand_hop_scenario(
            {"hops": hop_parts, "group": hop_group}, default_group=hop_group
        )
        _append_or_merge_group(groups_by_name, gname, items)

    if cli_hop_indexed:
        by_idx: dict[int, list[str]] = {}
        for raw in cli_hop_indexed:
            if "=" not in raw:
                raise ValueError(f"Invalid --hop specification {raw!r}; expected INDEX=SELECTOR")
            idx_str, sel = raw.split("=", 1)
            try:
                hop_idx = int(idx_str.strip())
            except ValueError as exc:
                raise ValueError(f"Invalid hop index in --hop {raw!r}; must be integer >= 1") from exc
            sel = sel.strip()
            if hop_idx < 1 or not sel:
                raise ValueError(f"Invalid --hop specification {raw!r}; expected INDEX>=1 and selector")
            by_idx.setdefault(hop_idx, []).append(sel)

        max_idx = max(by_idx)
        missing = [k for k in range(1, max_idx + 1) if k not in by_idx]
        if missing:
            raise ValueError(
                f"Missing hop index(es) {missing}; --hop indices must be contiguous 1..{max_idx}"
            )
        ordered_slots: list[Any] = [
            by_idx[k][0] if len(by_idx[k]) == 1 else by_idx[k] for k in range(1, max_idx + 1)
        ]
        gname, items = _expand_hop_scenario(
            {"hops": ordered_slots, "group": hop_group}, default_group=hop_group
        )
        _append_or_merge_group(groups_by_name, gname, items)

    if not has_cli_override:
        for tok in SELECTED_DATASETS:
            if isinstance(tok, dict):
                gname, items = _expand_hop_scenario(tok, default_group="custom-hops")
                _append_or_merge_group(groups_by_name, gname, items)
            else:
                for grp in _resolve_selector_token(tok):
                    _append_or_merge_group(
                        groups_by_name, grp["name"], grp["datasets"], grp.get("source_dir")
                    )

    result: list[dict[str, Any]] = []
    for grp in groups_by_name.values():
        grp.pop("_seen", None)
        result.append(grp)
    if not result:
        raise ValueError("No datasets selected.")
    return result


def resolve_datasets(args: argparse.Namespace) -> list[dict[str, Any]]:
    """Build flattened dataset list across all resolved dataset groups."""
    return [ds for grp in resolve_dataset_groups(args) for ds in grp["datasets"]]


def resolve_workload_file(workload: str, cli_workload_file: str | None) -> str | None:
    """Resolve CSV workload file for trace-driven workloads (http2, app, websearch, etc.)."""
    wl = workload.lower()
    if wl not in TRACE_WORKLOADS:
        return None
    raw_path = cli_workload_file or WORKLOAD_FILES.get(wl) or WORKLOAD_FILES["http2"]
    resolved = _resolve_path(raw_path)
    if not resolved.is_file():
        raise FileNotFoundError(
            f"Workload trace file not found for workload={workload!r}: {raw_path}"
        )
    return str(resolved)


def parse_bench_stdout(stdout: str) -> dict[str, Any]:
    """Parse RESULT, optional FCT_BUCKETS, and optional HOPS lines from bench-for-ccas."""
    result_line = ""
    buckets_line = ""
    hops_line = ""
    tls_line = ""

    for raw in stdout.splitlines():
        line = raw.strip()
        if line.startswith("RESULT "):
            result_line = line
        elif line.startswith("FCT_BUCKETS:"):
            buckets_line = line
        elif line.startswith("HOPS:"):
            hops_line = line
        elif line.startswith("TLS_STATS:"):
            tls_line = line

    if not result_line:
        raise ValueError(f"Missing RESULT line in bench-for-ccas stdout:\n{stdout}")

    m = RE_RESULT_PREFIX.search(result_line)
    if not m:
        raise ValueError(f"Failed to parse RESULT line:\n{result_line}")

    parsed: dict[str, Any] = {
        "cca": m.group("cca"),
        "workload": m.group("workload"),
        "hops": int(m.group("hops")),
        "goodput_mbps": float(m.group("goodput_mbps")),
        "rev_goodput_mbps": (
            float(m.group("rev_goodput_mbps")) if m.group("rev_goodput_mbps") is not None else None
        ),
        "cap_mbps": float(m.group("cap_mbps")),
        "base_rtt_ms": float(m.group("base_rtt_ms")),
        "util": float(m.group("util")),
        "norm_power_mean": float(m.group("np_mean")),
        "norm_power_p95": float(m.group("np_p95")),
        "qdelay_p50_ms": float(m.group("qd_p50")),
        "qdelay_p95_ms": float(m.group("qd_p95")),
        "qdelay_p99_ms": float(m.group("qd_p99")),
        "tcp_rtt_p50_ms": float(m.group("rtt_p50")),
        "tcp_rtt_p95_ms": float(m.group("rtt_p95")),
        "tcp_rtt_p99_ms": float(m.group("rtt_p99")),
        "retrans_pkts": int(m.group("retrans_pkts")),
        "retrans_pct": float(m.group("retrans_pct")),
        "rto_count": int(m.group("rto")),
        "drop_tail": int(m.group("drop_tail")),
        "drop_policer": int(m.group("drop_policer")),
        "drop_phys": int(m.group("drop_phys")),
        "drop_flush": int(m.group("drop_flush")),
        "drop_down": int(m.group("drop_down")),
        "fct_slowdown_mean": None,
        "fct_slowdown_p50": None,
        "fct_slowdown_p95": None,
        "fct_slowdown_p99": None,
        "fct_n": None,
        "fct_small_n": None,
        "fct_small_p50": None,
        "fct_small_p95": None,
        "fct_small_p99": None,
        "fct_med_n": None,
        "fct_med_p50": None,
        "fct_med_p95": None,
        "fct_med_p99": None,
        "fct_large_n": None,
        "fct_large_p50": None,
        "fct_large_p95": None,
        "fct_large_p99": None,
        "rct_p50_ms": None,
        "rct_p95_ms": None,
        "rct_p99_ms": None,
        "rct_n": None,
        "rct_slowdown_mean": None,
        "rct_slowdown_p50": None,
        "rct_slowdown_p95": None,
        "rct_slowdown_p99": None,
        "rct_slowdown_gmean": None,
        "tls_hs_n": None,
        "tls_hs_p50_ms": None,
        "tls_hs_p95_ms": None,
        "tls_hs_p99_ms": None,
        "tls_records_n": None,
        "tls_overhead_pct": None,
        "per_hop": [],
    }

    m_fct = RE_FCT_SLOWDOWN.search(result_line)
    if m_fct:
        parsed["fct_slowdown_mean"] = float(m_fct.group("mean"))
        parsed["fct_slowdown_p50"] = float(m_fct.group("p50"))
        parsed["fct_slowdown_p95"] = float(m_fct.group("p95"))
        parsed["fct_slowdown_p99"] = float(m_fct.group("p99"))
        parsed["fct_n"] = int(m_fct.group("n"))

    m_rct = RE_RCT.search(result_line)
    if m_rct:
        parsed["rct_p50_ms"] = float(m_rct.group("p50"))
        parsed["rct_p95_ms"] = float(m_rct.group("p95"))
        parsed["rct_p99_ms"] = float(m_rct.group("p99"))
        parsed["rct_n"] = int(m_rct.group("n"))
        parsed["rct_slowdown_mean"] = float(m_rct.group("sd_mean"))
        parsed["rct_slowdown_p50"] = float(m_rct.group("sd_p50"))
        parsed["rct_slowdown_p95"] = float(m_rct.group("sd_p95"))
        parsed["rct_slowdown_p99"] = float(m_rct.group("sd_p99"))
        if m_rct.group("sd_gmean") is not None:
            parsed["rct_slowdown_gmean"] = float(m_rct.group("sd_gmean"))

    if buckets_line:
        m_b = RE_FCT_BUCKETS.search(buckets_line)
        if not m_b:
            raise ValueError(f"Failed to parse FCT_BUCKETS line:\n{buckets_line}")
        for bucket in ("small", "med", "large"):
            parsed[f"fct_{bucket}_n"] = int(m_b.group(f"{bucket}_n"))
            parsed[f"fct_{bucket}_p50"] = float(m_b.group(f"{bucket}_p50"))
            parsed[f"fct_{bucket}_p95"] = float(m_b.group(f"{bucket}_p95"))
            parsed[f"fct_{bucket}_p99"] = float(m_b.group(f"{bucket}_p99"))

    if hops_line:
        parsed["per_hop"] = [
            {
                "hop": int(hm.group("idx")),
                "q95_ms": float(hm.group("q95")),
                "tail_drops": int(hm.group("tail")),
                "policer_drops": int(hm.group("policer")),
                "phys_drops": int(hm.group("phys")),
            }
            for hm in RE_HOP_ITEM.finditer(hops_line)
        ]

    if tls_line:
        m_t = RE_TLS_STATS.search(tls_line)
        if not m_t:
            raise ValueError(f"Failed to parse TLS_STATS line:\n{tls_line}")
        parsed["tls_hs_n"] = int(m_t.group("hs_n"))
        parsed["tls_hs_p50_ms"] = float(m_t.group("hs_p50"))
        parsed["tls_hs_p95_ms"] = float(m_t.group("hs_p95"))
        parsed["tls_hs_p99_ms"] = float(m_t.group("hs_p99"))
        parsed["tls_records_n"] = int(m_t.group("rec_n"))
        parsed["tls_overhead_pct"] = float(m_t.group("oh_pct"))

    return parsed


def run_single_case(
    binary: Path,
    dataset: dict[str, Any],
    workload: str,
    cca: str,
    repeat_idx: int,
    phase_frac: float,
    seed_val: int,
    duration_s: float,
    workload_file: str | None,
    params: dict[str, Any],
    ts_path: Path,
) -> dict[str, Any]:
    """Execute one (dataset, workload, cca, repeat) benchmark run and parse outputs."""
    cmd: list[str] = [str(binary)]
    sources = dataset["hops"] if "hops" in dataset else [dataset["trace"]]
    has_hd = any(is_hd_trace(s) for s in sources)
    eff_engine = str(
        params.get("wireless_engine_cli")
        or dataset.get("wireless_engine")
        or params.get("wireless_engine", "fast")
    )

    if "hops" in dataset:
        cmd.append(f"--hopTraces={','.join(dataset['hops'])}")
    else:
        cmd.append(f"--traceLines={dataset['trace']}")

    cmd.append(f"--wirelessEngine={eff_engine}")

    cmd.extend(
        [
            f"--cca={cca}",
            f"--workload={workload}",
            f"--durationS={duration_s}",
            f"--warmupS={params['warmup_s']}",
            f"--phaseFrac={phase_frac:.6f}",
            f"--seed={seed_val}",
            f"--run={repeat_idx}",
            f"--loop={_bool_str(params['loop'])}",
            f"--duplex={_bool_str(params['duplex'])}",
            f"--pacing={_bool_str(params['pacing'])}",
            f"--preserveOrder={_bool_str(params['preserve_order'])}",
            f"--outCsv={ts_path}",
        ]
    )

    if workload_file:
        cmd.append(f"--workloadFile={workload_file}")
    elif workload == "fct":
        cmd.extend(
            [
                f"--flowRate={params['flow_rate']}",
                f"--bgFlow={_bool_str(params['bg_flow'])}",
            ]
        )
    elif workload == "rct":
        cmd.extend(
            [
                f"--reqSizeKB={params['req_size_kb']}",
                f"--reqIntervalMs={params['req_interval_ms']}",
            ]
        )
    elif workload.lower() in TLS_WORKLOADS:
        cmd.extend(
            [
                f"--tlsRecordBytes={params['tls_record_bytes']}",
                f"--tlsCertBytes={params['tls_cert_bytes']}",
            ]
        )

    t0 = time.monotonic()
    proc = subprocess.run(cmd, cwd=NS3_ROOT, capture_output=True, text=True)
    wall_s = round(time.monotonic() - t0, 3)

    if proc.returncode != 0:
        raise RuntimeError(
            f"bench-for-ccas failed (rc={proc.returncode}) for "
            f"{dataset['name']}/{workload}/{cca}/rep{repeat_idx}:\n"
            f"CMD: {' '.join(cmd)}\nSTDERR:\n{proc.stderr}\nSTDOUT:\n{proc.stdout}"
        )

    parsed = parse_bench_stdout(proc.stdout)
    parsed["dataset"] = dataset["name"]
    parsed["dataset_description"] = dataset.get("description", "")
    parsed["sources"] = sources
    parsed["wireless_engine"] = eff_engine if has_hd else None
    parsed["hop_specs"] = [
        {"hop": i + 1, "file": Path(s).name, "type": _hop_tag(s, i + 1, eff_engine)}
        for i, s in enumerate(sources)
    ]
    parsed["repeat"] = repeat_idx
    parsed["phase_frac"] = round(phase_frac, 4)
    parsed["duration_s"] = duration_s
    if workload_file:
        parsed["workload_file"] = workload_file
    parsed["wall_time_s"] = wall_s
    parsed["timeseries_csv"] = str(ts_path.relative_to(ts_path.parent.parent))
    return parsed


def _round_metric(col: str, val: float) -> int | float:
    if col in COUNT_FIELDS:
        return int(round(val)) if abs(val - round(val)) < 1e-6 else round(val, 2)
    if col in FOUR_DEC_FIELDS:
        return round(val, 4)
    if col in THREE_DEC_FIELDS:
        return round(val, 3)
    return round(val, 2)


def aggregate_runs(run_records: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Aggregate repeat runs per (dataset, workload, cca) using arithmetic means."""
    grouped: dict[tuple[str, str, str], list[dict[str, Any]]] = {}
    for rec in run_records:
        key = (rec["dataset"], rec["workload"], rec["cca"])
        grouped.setdefault(key, []).append(rec)

    agg_records: list[dict[str, Any]] = []
    for key, grp in grouped.items():
        first = grp[0]
        agg: dict[str, Any] = {
            "dataset": key[0],
            "dataset_description": first.get("dataset_description", ""),
            "hops": first["hops"],
            "workload": key[1],
            "cca": key[2],
            "repeats": len(grp),
            "sources": first["sources"],
            "timeseries_csv": first["timeseries_csv"],
        }
        if first.get("wireless_engine"):
            agg["wireless_engine"] = first["wireless_engine"]
        if first.get("hop_specs"):
            agg["hop_specs"] = first["hop_specs"]
        if "workload_file" in first:
            agg["workload_file"] = first["workload_file"]

        for col in METRIC_COLUMNS:
            vals = [float(r[col]) for r in grp if r.get(col) is not None]
            if vals:
                agg[col] = _round_metric(col, sum(vals) / len(vals))
            else:
                agg[col] = None

        if first.get("per_hop"):
            by_hop: dict[int, list[dict[str, Any]]] = {}
            for r in grp:
                for hp in r.get("per_hop", []):
                    by_hop.setdefault(hp["hop"], []).append(hp)
            agg["per_hop"] = [
                {
                    "hop": hop_idx,
                    "q95_ms": round(sum(h["q95_ms"] for h in hlist) / len(hlist), 2),
                    "tail_drops": _round_metric(
                        "drop_tail", sum(h["tail_drops"] for h in hlist) / len(hlist)
                    ),
                    "policer_drops": _round_metric(
                        "drop_policer", sum(h["policer_drops"] for h in hlist) / len(hlist)
                    ),
                    "phys_drops": _round_metric(
                        "drop_phys", sum(h["phys_drops"] for h in hlist) / len(hlist)
                    ),
                }
                for hop_idx, hlist in sorted(by_hop.items())
            ]
        else:
            agg["per_hop"] = []

        agg_records.append(agg)

    return agg_records


def _geomean(vals: list[float]) -> float | None:
    pos = [v for v in vals if v > 0]
    if not pos:
        return None
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def _count_wins(
    rows: list[dict[str, Any]], cca: str, extractor: Any, higher_better: bool
) -> int:
    by_ds: dict[str, list[tuple[str, float]]] = {}
    for r in rows:
        v = extractor(r)
        if v is not None and math.isfinite(v):
            by_ds.setdefault(r["dataset"], []).append((r["cca"], float(v)))
    wins = 0
    for items in by_ds.values():
        best = max(v for _, v in items) if higher_better else min(v for _, v in items)
        for c, v in items:
            if c == cca and abs(v - best) <= max(1e-9, abs(best) * 5e-4):
                wins += 1
                break
    return wins


def _app_sd_val(r: dict[str, Any]) -> float | None:
    if r.get("rct_slowdown_gmean") is not None:
        return float(r["rct_slowdown_gmean"])
    if r.get("rct_slowdown_mean") is not None:
        return float(r["rct_slowdown_mean"])
    if r.get("fct_slowdown_mean") is not None:
        return float(r["fct_slowdown_mean"])
    return None


def _app_sd_p95_val(r: dict[str, Any]) -> float | None:
    if r.get("rct_slowdown_p95") is not None:
        return float(r["rct_slowdown_p95"])
    if r.get("fct_slowdown_p95") is not None:
        return float(r["fct_slowdown_p95"])
    return None


def _scenario_score(val: float | None, best: float | None, higher_better: bool) -> float:
    """Per-scenario normalized efficiency score in [0, 1] relative to best CCA."""
    if val is None or best is None or not math.isfinite(val) or not math.isfinite(best):
        return 0.0
    if higher_better:
        if best <= 0.0:
            return 0.0
        return max(0.0, min(1.0, val / best))
    if val <= 0.0 or best <= 0.0:
        return 0.0
    return max(0.0, min(1.0, best / val))


def _mean_field(rows: list[dict[str, Any]], key: str) -> float | None:
    vals = [float(r[key]) for r in rows if r.get(key) is not None and math.isfinite(float(r[key]))]
    return (sum(vals) / len(vals)) if vals else None


def compute_workload_rankings(
    agg_records: list[dict[str, Any]],
    ccas: list[str],
    workloads: list[str] | None = None,
) -> dict[str, list[dict[str, Any]]]:
    """Compute per-workload 1-pt-per-scenario scores, wins, and rankings."""
    wl_list = list(workloads) if workloads else list(dict.fromkeys(r["workload"] for r in agg_records))
    rankings: dict[str, list[dict[str, Any]]] = {}

    for wl in wl_list:
        wl_rows = [r for r in agg_records if r["workload"] == wl]
        if not wl_rows:
            continue
        is_bulk = wl == "bulk"
        higher_better = is_bulk
        extractor = (lambda r: r.get("norm_power_mean")) if is_bulk else _app_sd_val

        by_ds: dict[str, list[tuple[str, float]]] = {}
        for r in wl_rows:
            v = extractor(r)
            if v is not None and math.isfinite(float(v)):
                by_ds.setdefault(r["dataset"], []).append((r["cca"], float(v)))

        best_by_ds: dict[str, float] = {}
        for ds, items in by_ds.items():
            best_by_ds[ds] = max(v for _, v in items) if higher_better else min(v for _, v in items)

        wl_entries: list[dict[str, Any]] = []
        for cca in ccas:
            c_rows = [r for r in wl_rows if r["cca"] == cca]
            score_sum = 0.0
            wins = 0
            for r in c_rows:
                ds = r["dataset"]
                v = extractor(r)
                best = best_by_ds.get(ds)
                if v is not None and best is not None:
                    fv = float(v)
                    score_sum += _scenario_score(fv, best, higher_better=higher_better)
                    if abs(fv - best) <= max(1e-9, abs(best) * 5e-4):
                        wins += 1

            ds_cnt = len(c_rows)
            entry: dict[str, Any] = {
                "cca": cca,
                "workload": wl,
                "datasets": ds_cnt,
                "wins": wins,
                "score": round(score_sum, 2),
                "max_score": ds_cnt,
                "score_pct": round(score_sum / ds_cnt * 100.0, 1) if ds_cnt > 0 else None,
                "goodput_mbps": round(v, 2) if (v := _mean_field(c_rows, "goodput_mbps")) is not None else None,
                "qdelay_p95_ms": round(v, 2) if (v := _mean_field(c_rows, "qdelay_p95_ms")) is not None else None,
                "retrans_pct": round(v, 2) if (v := _mean_field(c_rows, "retrans_pct")) is not None else None,
            }
            if is_bulk:
                np_m = _mean_field(c_rows, "norm_power_mean")
                np_95 = _mean_field(c_rows, "norm_power_p95")
                entry["norm_power_mean"] = round(np_m, 4) if np_m is not None else None
                entry["norm_power_p95"] = round(np_95, 4) if np_95 is not None else None
            else:
                sd_g = _geomean([v for r in c_rows if (v := _app_sd_val(r)) is not None])
                sd_95 = _geomean([v for r in c_rows if (v := _app_sd_p95_val(r)) is not None])
                entry["slowdown_gmean"] = round(sd_g, 2) if sd_g is not None else None
                entry["slowdown_p95"] = round(sd_95, 2) if sd_95 is not None else None
            wl_entries.append(entry)

        wl_entries.sort(key=lambda e: (-e["score"], -e["wins"], e["cca"]))
        for rank, entry in enumerate(wl_entries, start=1):
            entry["rank"] = rank
        rankings[wl] = wl_entries

    return rankings


def compute_overall_by_cca(
    agg_records: list[dict[str, Any]],
    ccas: list[str],
    workload_rankings: dict[str, list[dict[str, Any]]] | None = None,
) -> list[dict[str, Any]]:
    """Compute overall CCA ranking by summing per-workload scores + summary metrics."""
    if workload_rankings is None:
        workload_rankings = compute_workload_rankings(agg_records, ccas)

    all_bulk_rows = [r for r in agg_records if r["workload"] == "bulk"]
    app_wls = TRACE_WORKLOADS | TLS_WORKLOADS
    all_app_rows = [r for r in agg_records if r["workload"].lower() in app_wls]
    if not all_app_rows:
        all_app_rows = [r for r in agg_records if r["workload"] in ("fct", "rct")]

    wl_by_cca: dict[str, dict[str, dict[str, Any]]] = {c: {} for c in ccas}
    for wl, entries in workload_rankings.items():
        for entry in entries:
            wl_by_cca.setdefault(entry["cca"], {})[wl] = entry

    summary: list[dict[str, Any]] = []
    for cca in ccas:
        bulk_rows = [r for r in all_bulk_rows if r["cca"] == cca]
        app_rows = [r for r in all_app_rows if r["cca"] == cca]

        bulk_np = _mean_field(bulk_rows, "norm_power_mean")
        bulk_np_p95 = _mean_field(bulk_rows, "norm_power_p95")
        bulk_tput = _mean_field(bulk_rows, "goodput_mbps")
        bulk_qd95 = _mean_field(bulk_rows, "qdelay_p95_ms")

        app_sd = _geomean([v for r in app_rows if (v := _app_sd_val(r)) is not None])
        app_sd_p95 = _geomean([v for r in app_rows if (v := _app_sd_p95_val(r)) is not None])
        comp = (
            math.sqrt(bulk_np / app_sd)
            if (bulk_np is not None and app_sd is not None and bulk_np > 0 and app_sd > 0)
            else None
        )

        wl_entries = wl_by_cca.get(cca, {})
        wl_scores = {wl: e["score"] for wl, e in wl_entries.items()}
        wl_max = {wl: e["max_score"] for wl, e in wl_entries.items()}
        total_score = round(sum(wl_scores.values()), 2)
        max_score = sum(wl_max.values())
        total_pct = round(total_score / max_score * 100.0, 1) if max_score > 0 else None
        total_wins = sum(int(e["wins"]) for e in wl_entries.values())

        bulk_wins = wl_entries["bulk"]["wins"] if "bulk" in wl_entries else 0
        app_wins = _count_wins(all_app_rows, cca, _app_sd_val, higher_better=False)

        summary.append(
            {
                "cca": cca,
                "total_score": total_score,
                "max_score": max_score,
                "total_score_pct": total_pct,
                "total_wins": total_wins,
                "workload_scores": wl_scores,
                "workload_max_scores": wl_max,
                "bulk_datasets": len(bulk_rows),
                "bulk_wins": bulk_wins,
                "bulk_goodput_mbps": round(bulk_tput, 2) if bulk_tput is not None else None,
                "bulk_qdelay_p95_ms": round(bulk_qd95, 2) if bulk_qd95 is not None else None,
                "bulk_norm_power_mean": round(bulk_np, 4) if bulk_np is not None else None,
                "bulk_norm_power_p95": round(bulk_np_p95, 4) if bulk_np_p95 is not None else None,
                "app_datasets": len(app_rows),
                "app_wins": app_wins,
                "app_slowdown_gmean": round(app_sd, 2) if app_sd is not None else None,
                "app_slowdown_p95": round(app_sd_p95, 2) if app_sd_p95 is not None else None,
                "composite_score": round(comp, 4) if comp is not None else None,
            }
        )

    summary.sort(key=lambda row: (-row["total_score"], -row["total_wins"], row["cca"]))
    for rank, row in enumerate(summary, start=1):
        row["rank"] = rank
    return summary


def write_csv_table(
    records: list[dict[str, Any]], columns: list[str], csv_path: Path
) -> None:
    """Write flat CSV table suitable for pandas/R/Excel plotting."""
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=columns)
        writer.writeheader()
        for rec in records:
            row = {col: ("" if rec.get(col) is None else rec[col]) for col in columns}
            writer.writerow(row)


def write_summary_json(
    agg_records: list[dict[str, Any]],
    run_records: list[dict[str, Any]],
    overall: list[dict[str, Any]],
    workload_rankings: dict[str, list[dict[str, Any]]],
    json_path: Path,
    params: dict[str, Any],
    datasets: list[dict[str, Any]],
    ccas: list[str],
    workloads: list[str],
    dataset_group: str | None = None,
) -> dict[str, Any]:
    """Write structured JSON with config snapshot, per-workload & overall rankings, and run metrics."""
    config_obj: dict[str, Any] = {
        "ccas": ccas,
        "workloads": workloads,
        "sim_params": params,
        "datasets": datasets,
    }
    if dataset_group:
        config_obj["dataset_group"] = dataset_group
    payload = {
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
        "ns3_root": str(NS3_ROOT),
        "config": config_obj,
        "overall_by_cca": overall,
        "workload_rankings": workload_rankings,
        "results": agg_records,
        "runs": run_records,
    }
    with json_path.open("w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2, ensure_ascii=False)
    return payload


def _fmt_opt(val: float | int | None, fmt: str = "{:.2f}") -> str:
    return "-" if val is None else fmt.format(val)


def print_summary_tables(
    agg_records: list[dict[str, Any]], overall: list[dict[str, Any]]
) -> None:
    """Print aligned per-dataset and cross-dataset CCA summary tables."""
    headers = [
        ("Dataset", 18, "<"),
        ("Work", 6, "<"),
        ("CCA", 16, "<"),
        ("Goodput", 8, ">"),
        ("QD(p50/p95)", 13, ">"),
        ("NormPwr(m/p95)", 14, ">"),
        ("Retr%", 7, ">"),
        ("Slowdown(g/p95)", 15, ">"),
    ]
    header_line = "  ".join(f"{name:{align}{w}}" for name, w, align in headers)
    sep_line = "-" * len(header_line)
    print()
    print(header_line)
    print(sep_line)

    for r in agg_records:
        qd = f"{r['qdelay_p50_ms']:.2f}/{r['qdelay_p95_ms']:.2f}"
        np_str = f"{r['norm_power_mean']:.3f}/{r['norm_power_p95']:.3f}"
        if r["workload"] == "fct" and r["fct_slowdown_mean"] is not None:
            sd = f"{r['fct_slowdown_mean']:.2f}/{r['fct_slowdown_p95']:.2f}"
        elif r["rct_slowdown_p95"] is not None:
            g = r["rct_slowdown_gmean"] if r.get("rct_slowdown_gmean") is not None else r["rct_slowdown_mean"]
            sd = f"{g:.2f}/{r['rct_slowdown_p95']:.2f}"
        else:
            sd = "-"

        cells = [
            f"{r['dataset'][:18]:<18}",
            f"{r['workload'][:6]:<6}",
            f"{r['cca'][:16]:<16}",
            f"{r['goodput_mbps']:>8.2f}",
            f"{qd:>13}",
            f"{np_str:>14}",
            f"{r['retrans_pct']:>6.2f}%",
            f"{sd:>15}",
        ]
        print("  ".join(cells))
    print(sep_line)

    print("\n=== Overall By CCA (Sum of Per-Workload Scenario Scores) ===")
    ov_headers = [
        ("Rank", 4, ">"),
        ("CCA", 16, "<"),
        ("TotalScore", 11, ">"),
        ("Score%", 7, ">"),
        ("Wins", 5, ">"),
        ("BulkThr", 8, ">"),
        ("BulkQD95", 9, ">"),
        ("NormPwr(↑)", 10, ">"),
        ("AppSD_g(↓)", 10, ">"),
    ]
    ov_line = "  ".join(f"{name:{align}{w}}" for name, w, align in ov_headers)
    ov_sep = "-" * len(ov_line)
    print(ov_line)
    print(ov_sep)
    for row in overall:
        score_str = f"{row['total_score']:.2f}/{row['max_score']}"
        pct_str = f"{row['total_score_pct']:.1f}%" if row.get("total_score_pct") is not None else "-"
        cells = [
            f"{row.get('rank', '-'):>4}",
            f"{row['cca'][:16]:<16}",
            f"{score_str:>11}",
            f"{pct_str:>7}",
            f"{row.get('total_wins', 0):>5d}",
            f"{_fmt_opt(row['bulk_goodput_mbps']):>8}",
            f"{_fmt_opt(row['bulk_qdelay_p95_ms']):>9}",
            f"{_fmt_opt(row['bulk_norm_power_mean'], '{:.4f}'):>10}",
            f"{_fmt_opt(row['app_slowdown_gmean']):>10}",
        ]
        print("  ".join(cells))
    print(ov_sep)


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Configurable batch runner for ns-3 bench-for-ccas.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--list-datasets",
        action="store_true",
        help="List all runnable dataset groups under DATASET_ROOT and exit.",
    )
    parser.add_argument(
        "--datasets",
        action="append",
        help=(
            "Comma-separated selectors (repeatable; e.g. full-duplex/lumos, "
            "\"wireless-hd/wifi-hd + full-duplex/pantheon\", wireless-hd, all). "
            "Overrides top-level SELECTED_DATASETS."
        ),
    )
    parser.add_argument(
        "--dataset",
        action="append",
        help="Single-hop Lines CSV path (repeatable). Overrides top-level SELECTED_DATASETS.",
    )
    parser.add_argument(
        "--dataset-dir",
        action="append",
        help=(
            "Directory of *.csv traces OR parent directory containing multiple dataset "
            "subdirectories (repeatable; all datasets under it are run and output separately)."
        ),
    )
    parser.add_argument(
        "--hops",
        action="append",
        help=(
            "Comma-separated multi-hop cascade using trace paths, group names, dirs, "
            "or `selector:glob` (e.g. h1.hd.csv,h2.fd.csv or wireless-hd:*.hd.csv,home.fd.csv). Repeatable."
        ),
    )
    parser.add_argument(
        "--hop",
        action="append",
        help=(
            "Assign trace/dataset/glob to a specific 1-based hop index: INDEX=SELECTOR "
            "(e.g. --hop 1=datasets/wireless/hd_samples:*.hd.csv --hop 2=home_100m_fiber.fd.csv). "
            "Repeatable per hop index (expands Cartesian product across hops)."
        ),
    )
    parser.add_argument(
        "--hop-group-name",
        default="hops",
        help="Output dataset group folder name when using --hops or --hop.",
    )
    parser.add_argument(
        "--ccas",
        help="Comma-separated CCA list overriding top-level CCAS.",
    )
    parser.add_argument(
        "--workloads",
        help="Comma-separated workload list (bulk,http2,http2_tls13,http2_tls12,http2_srpt,rct,fct) overriding WORKLOADS.",
    )
    parser.add_argument(
        "--workload-file",
        help="Override workload CSV path (time,size) for trace-driven workloads like http2.",
    )
    parser.add_argument("--repeats", type=int, help="Number of phase-shifted repeats per case.")
    parser.add_argument("--parallel", type=int, help="Max concurrent ns-3 runs.")
    parser.add_argument("--duration", type=float, help="Override simulation duration_s.")
    parser.add_argument("--warmup", type=float, help="Override warmup_s.")
    parser.add_argument("--no-loop", action="store_true", help="Disable trace looping.")
    parser.add_argument("--duplex", action="store_true", help="Enable bidirectional competing traffic.")
    parser.add_argument("--no-pacing", action="store_true", help="Disable TCP pacing.")
    parser.add_argument("--no-preserve-order", action="store_true", help="Disable preserveOrder hop flag.")
    parser.add_argument("--flow-rate", type=float, help="Override FCT Poisson flow arrival rate.")
    parser.add_argument("--no-bg-flow", action="store_true", help="Disable FCT background bulk flow.")
    parser.add_argument("--seed", type=int, help="Override base RNG seed.")
    parser.add_argument("--req-size-kb", type=int, help="Override RCT request size in KB.")
    parser.add_argument("--req-interval-ms", type=int, help="Override RCT interval in ms.")
    parser.add_argument("--tls-record-bytes", type=int, help="Override max TLS 1.3 plaintext record size in B.")
    parser.add_argument("--tls-cert-bytes", type=int, help="Override TLS 1.3 ServerHello+Cert size in B.")
    parser.add_argument(
        "--wireless-engine",
        choices=["fast", "phy"],
        help="Wireless engine tier for *.hd.csv traces: fast (shared airtime/PF+TDD) | phy (802.11ax MAC/PHY).",
    )
    parser.add_argument(
        "--out-dir",
        help="Root output directory; each dataset group writes to <out-dir>/<dataset_group>/.",
    )
    parser.add_argument("--build", action="store_true", help="Rebuild bench-for-ccas before running.")
    parser.add_argument(
        "--report-only",
        help="Re-render summary.md from an existing output directory (single or parent) or summary.json without running ns-3.",
    )
    return parser


def _render_report_for_json(json_path: Path) -> Path:
    """Re-compute rankings and write summary.md alongside `json_path`."""
    payload = json.loads(json_path.read_text(encoding="utf-8"))
    cfg_ccas = payload.get("config", {}).get("ccas") or list(
        dict.fromkeys(r["cca"] for r in payload.get("results", []))
    )
    cfg_workloads = payload.get("config", {}).get("workloads") or list(
        dict.fromkeys(r["workload"] for r in payload.get("results", []))
    )
    if payload.get("results"):
        wl_ranks = compute_workload_rankings(
            payload["results"], cfg_ccas, cfg_workloads
        )
        payload["workload_rankings"] = wl_ranks
        payload["overall_by_cca"] = compute_overall_by_cca(
            payload["results"], cfg_ccas, wl_ranks
        )
    md_path = json_path.parent / "summary.md"
    report_md.write_markdown_report(payload, md_path)
    return md_path


def run_dataset_group(
    *,
    group: dict[str, Any],
    binary: Path,
    ccas: list[str],
    workloads: list[str],
    workload_file_map: dict[str, str | None],
    params: dict[str, Any],
    duration_from_cli: bool,
    out_root: Path,
    group_idx: int,
    total_groups: int,
) -> Path:
    """Run all (trace, workload, cca, repeat) jobs for one dataset group and write outputs."""
    group_name = group["name"]
    datasets = group["datasets"]
    group_out_dir = out_root / group_name
    ts_dir = group_out_dir / "timeseries"
    ts_dir.mkdir(parents=True, exist_ok=True)

    print(
        f"\n=== Dataset [{group_idx}/{total_groups}]: {group_name} "
        f"({len(datasets)} traces) -> {group_out_dir} ===",
        flush=True,
    )
    if any("hops" in ds or is_hd_trace(ds.get("trace", "")) for ds in datasets):
        for ds in datasets:
            srcs = ds["hops"] if "hops" in ds else [ds["trace"]]
            eng = str(
                params.get("wireless_engine_cli")
                or ds.get("wireless_engine")
                or params.get("wireless_engine", "fast")
            )
            hop_desc = " -> ".join(
                f"Hop{i + 1}:{Path(s).name}[{_hop_tag(s, i + 1, eng)}]"
                for i, s in enumerate(srcs)
            )
            print(f"  * {ds['name']}: {hop_desc}", flush=True)

    repeats = max(1, int(params["repeats"]))
    base_seed = int(params["seed"])
    jobs: list[dict[str, Any]] = []
    idx = 0
    for ds in datasets:
        for wl in workloads:
            wf_path = workload_file_map.get(wl)
            if duration_from_cli:
                dur_s = float(params["duration_s"])
            elif wl.lower() in TRACE_WORKLOADS:
                dur_s = float(params["http2_duration_s"])
            else:
                dur_s = float(params["duration_s"])

            for cca in ccas:
                for rep in range(1, repeats + 1):
                    idx += 1
                    phase_frac = (rep - 1) / repeats
                    suffix = f"_rep{rep}" if repeats > 1 else ""
                    ts_file = ts_dir / f"{_sanitize_name(ds['name'])}_{wl}_{cca}{suffix}.csv"
                    jobs.append(
                        {
                            "job_idx": idx,
                            "dataset": ds,
                            "workload": wl,
                            "cca": cca,
                            "repeat": rep,
                            "phase_frac": phase_frac,
                            "seed": base_seed + rep - 1,
                            "duration_s": dur_s,
                            "workload_file": wf_path,
                            "ts_file": ts_file,
                        }
                    )

    total = len(jobs)
    results_by_idx: dict[int, dict[str, Any]] = {}
    print_lock = threading.Lock()
    done_count = 0

    def _run_job(job: dict[str, Any]) -> tuple[int, dict[str, Any]]:
        nonlocal done_count
        rec = run_single_case(
            binary=binary,
            dataset=job["dataset"],
            workload=job["workload"],
            cca=job["cca"],
            repeat_idx=job["repeat"],
            phase_frac=job["phase_frac"],
            seed_val=job["seed"],
            duration_s=job["duration_s"],
            workload_file=job["workload_file"],
            params=params,
            ts_path=job["ts_file"],
        )
        with print_lock:
            done_count += 1
            print(
                f"[{group_name} {done_count}/{total}] {job['dataset']['name']} {job['workload']} "
                f"{job['cca']} rep={job['repeat']}/{repeats} (phase={job['phase_frac']:.2f}) -> "
                f"goodput={rec['goodput_mbps']:.2f}Mbps norm_pwr={rec['norm_power_mean']:.3f}",
                flush=True,
            )
        return job["job_idx"], rec

    max_workers = max(1, int(params["parallel"]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        futures = [pool.submit(_run_job, job) for job in jobs]
        for fut in concurrent.futures.as_completed(futures):
            j_idx, rec = fut.result()
            results_by_idx[j_idx] = rec

    run_records = [results_by_idx[j["job_idx"]] for j in jobs]
    agg_records = aggregate_runs(run_records)
    workload_rankings = compute_workload_rankings(agg_records, ccas, workloads)
    overall = compute_overall_by_cca(agg_records, ccas, workload_rankings)

    summary_csv = group_out_dir / "summary.csv"
    runs_csv = group_out_dir / "summary_runs.csv"
    summary_json = group_out_dir / "summary.json"
    summary_md = group_out_dir / "summary.md"
    write_csv_table(agg_records, SUMMARY_CSV_COLUMNS, summary_csv)
    write_csv_table(run_records, RUNS_CSV_COLUMNS, runs_csv)
    payload = write_summary_json(
        agg_records,
        run_records,
        overall,
        workload_rankings,
        summary_json,
        params,
        datasets,
        ccas,
        workloads,
        dataset_group=group_name,
    )
    report_md.write_markdown_report(payload, summary_md)

    print_summary_tables(agg_records, overall)
    print(f"\nOutputs written to: {group_out_dir}")
    print(f"  - {summary_csv}")
    print(f"  - {runs_csv}")
    print(f"  - {summary_json}")
    print(f"  - {summary_md}")
    print(f"  - {ts_dir}/*.csv ({len(run_records)} files)")
    return group_out_dir


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.list_datasets:
        avail = list_available_datasets()
        fd_list = [d for d in avail if d.get("category") != "wireless-hd"]
        hd_list = [d for d in avail if d.get("category") == "wireless-hd"]
        print("=== Full-Duplex (Lines 6-col *.fd.csv / *.csv) [selector: full-duplex] ===")
        for d in fd_list:
            sel = f"full-duplex/{d['name']}" if d.get("category") == "full-duplex" else d["name"]
            print(f"  {sel:<36} {d['count']:>4d} traces  ({d['path']})")
        print("\n=== Wireless Half-Duplex Simulation (*.hd.csv) [selector: wireless-hd] ===")
        for d in hd_list:
            sel = f"wireless-hd/{d['name']}"
            print(f"  {sel:<36} {d['count']:>4d} traces  ({d['path']})")
        print("\nShortcuts & Multi-hop (`+`):")
        print(f"  {'full-duplex':<36} {sum(d['count'] for d in fd_list):>4d} traces  (all full-duplex Lines groups)")
        print(f"  {'wireless-hd':<36} {sum(d['count'] for d in hd_list):>4d} traces  (all half-duplex wireless/mixed groups)")
        print(f"  {'all':<36} {sum(d['count'] for d in avail):>4d} traces  (all groups under {_resolve_path(DATASET_ROOT)})")
        print('  "wireless-hd/wifi-hd + full-duplex/pantheon"   (two-hop cascade via `+`)')
        return 0

    if args.report_only:
        target = Path(args.report_only)
        if not target.is_absolute():
            cwd_cand = (Path.cwd() / target).resolve()
            if cwd_cand.exists():
                target = cwd_cand
            elif OVERLAY_DIR is not None and (OVERLAY_DIR.parent / target).exists():
                target = (OVERLAY_DIR.parent / target).resolve()
            else:
                target = (NS3_ROOT / target).resolve()
        if target.is_file() or (target / "summary.json").is_file():
            json_paths = [target if target.is_file() else (target / "summary.json")]
        elif target.is_dir():
            json_paths = sorted(target.rglob("summary.json"))
            if not json_paths:
                raise FileNotFoundError(f"summary.json not found under {target}")
        else:
            raise FileNotFoundError(f"summary.json not found at {target}")
        for json_path in json_paths:
            md_path = _render_report_for_json(json_path)
            print(f"Markdown report written to: {md_path}")
        return 0

    params = dict(SIM_PARAMS)
    duration_from_cli = args.duration is not None
    if args.duration is not None:
        params["duration_s"] = args.duration
    if args.warmup is not None:
        params["warmup_s"] = args.warmup
    if args.repeats is not None:
        params["repeats"] = max(1, args.repeats)
    if args.parallel is not None:
        params["parallel"] = max(1, args.parallel)
    if args.no_loop:
        params["loop"] = False
    if args.duplex:
        params["duplex"] = True
    if args.no_pacing:
        params["pacing"] = False
    if args.no_preserve_order:
        params["preserve_order"] = False
    if args.flow_rate is not None:
        params["flow_rate"] = args.flow_rate
    if args.no_bg_flow:
        params["bg_flow"] = False
    if args.seed is not None:
        params["seed"] = args.seed
    if args.req_size_kb is not None:
        params["req_size_kb"] = args.req_size_kb
    if args.req_interval_ms is not None:
        params["req_interval_ms"] = args.req_interval_ms
    if args.tls_record_bytes is not None:
        params["tls_record_bytes"] = args.tls_record_bytes
    if args.tls_cert_bytes is not None:
        params["tls_cert_bytes"] = args.tls_cert_bytes
    params["wireless_engine_cli"] = args.wireless_engine
    if args.wireless_engine is not None:
        params["wireless_engine"] = args.wireless_engine
    else:
        params["wireless_engine"] = SIM_PARAMS.get("wireless_engine", "fast")
    if args.out_dir is not None:
        params["output_dir"] = args.out_dir
    if args.build:
        params["auto_build"] = True

    ccas = [c.strip() for c in args.ccas.split(",") if c.strip()] if args.ccas else list(CCAS)
    workloads = (
        [w.strip() for w in args.workloads.split(",") if w.strip()]
        if args.workloads
        else list(WORKLOADS)
    )
    dataset_groups = resolve_dataset_groups(args)
    workload_file_map = {
        wl: resolve_workload_file(wl, args.workload_file) for wl in workloads
    }

    out_root = _resolve_out_dir(params["output_dir"], from_cli=args.out_dir is not None)
    binary = find_or_build_binary(params["auto_build"])

    out_dirs: list[Path] = []
    total_groups = len(dataset_groups)
    for g_idx, group in enumerate(dataset_groups, start=1):
        out_dirs.append(
            run_dataset_group(
                group=group,
                binary=binary,
                ccas=ccas,
                workloads=workloads,
                workload_file_map=workload_file_map,
                params=params,
                duration_from_cli=duration_from_cli,
                out_root=out_root,
                group_idx=g_idx,
                total_groups=total_groups,
            )
        )

    if len(out_dirs) > 1:
        print(f"\nCompleted {len(out_dirs)} dataset groups under {out_root}:")
        for od in out_dirs:
            print(f"  - {od}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
