#!/usr/bin/env python3
"""Convert raw trace datasets under datasets/traces/ into 6-column bench-for-ccas Lines CSVs.

Target CSV schema (`bench-for-ccas`):
    time_ms,dir,speed,delay_ms,queue_capability,comment

Units:
    - time_ms          : non-decreasing integer ms (starts at 0, ends with `<end_ms>,B,0,,,end`)
    - dir              : U (uplink), D (downlink), or B (both)
    - speed            : integer 1500 B packets/ms (1 pkt/ms = 12 Mbps; 0 = hold/stop)
    - delay_ms         : one-way propagation/per-packet delay in ms (-1 = one-shot physical drop)
    - queue_capability : integer 1500 B packets (set for both U and D at t=0)
"""

from __future__ import annotations

import argparse
import concurrent.futures
import csv
import hashlib
import json
import math
import os
import random
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, Iterator

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SRC_DIR = ROOT / "datasets" / "traces"
DEFAULT_OUT_DIR = ROOT / "datasets" / "bench-for-ccas" / "full-duplex"

PACKET_BYTES = 1500
MAX_QUEUE_PKTS = 11185  # ~16 MiB (11185 * 1500 B)
MIN_QUEUE_PKTS = 64     # ~96 KiB

# Official Pantheon calibrated real-world paths (Yan et al., USENIX ATC'18).
# Maps source .trace filename -> (output_stem, one_way_delay_ms, kind, description).
PANTHEON_CALIBRATED: dict[str, tuple[str, float, str, str]] = {
    "0.57mbps-poisson.trace": (
        "nepal_to_aws_india",
        28.0,
        "cellular",
        "Pantheon calibrated: Nepal cellular to AWS India (0.57mbps-poisson, mm-delay 28ms)",
    ),
    "2.64mbps-poisson.trace": (
        "mexico_cell_to_aws_ca",
        88.0,
        "cellular",
        "Pantheon calibrated: Mexico cellular to AWS California (2.64mbps-poisson, mm-delay 88ms)",
    ),
    "3.04mbps-poisson.trace": (
        "aws_brazil_to_colombia_cell",
        130.0,
        "cellular",
        "Pantheon calibrated: AWS Brazil to Colombia cellular (3.04mbps-poisson, mm-delay 130ms)",
    ),
    "77.72mbps.trace": (
        "aws_korea_to_china",
        51.0,
        "wan",
        "Pantheon calibrated: AWS Korea to China wired (77.72mbps, mm-delay 51ms)",
    ),
    "100.42mbps.trace": (
        "india_to_aws_india",
        27.0,
        "wan",
        "Pantheon calibrated: India wired to AWS India (100.42mbps, mm-delay 27ms)",
    ),
    "114.68mbps.trace": (
        "aws_ca_to_mexico",
        45.0,
        "wan",
        "Pantheon calibrated: AWS California to Mexico wired (114.68mbps, mm-delay 45ms)",
    ),
}

PROFILE_BASE_QUEUE_PKTS: dict[str, int] = {
    "lumos": 2730,                 # ~4 MB (5G mmWave gNodeB)
    "opennetlab-mmwave-5g": 1365,  # ~2 MB (5G mmWave uplink PDCP)
    "leocc": 680,                  # ~1 MB (Starlink LEO handover buffer)
    "mahimahi": 340,               # ~512 KB (4G LTE eNB RLC)
    "cellular-traces-2018": 340,   # ~512 KB (4G LTE subway)
    "cellular-traces-nyc": 340,    # ~512 KB (4G LTE NYC)
    "opennetlab-norway-3g": 100,   # ~150 KB (3G RNC/NodeB)
    "opennetlab-fcc-wired": 64,    # ~96 KB (residential wired CPE)
    "synthetic": 340,              # ~512 KB (synthetic benchmarks)
}


@dataclass(frozen=True)
class TickOp:
    """Normalized per-direction schedule row before CSV serialization."""

    ms: int
    speed: int | None
    delay_ms: float | None = None
    is_drop: bool = False


@dataclass(frozen=True)
class MahimahiStream:
    """Streaming summary of a Mahimahi packet-delivery-ms file."""

    events: list[tuple[int, int]]
    end_ms: int
    total_pkts: int
    avg_mbps: float
    is_stub: bool = False


@dataclass(frozen=True)
class SceneSpec:
    """Single trace conversion job descriptor."""

    dataset: str
    scene_name: str
    kind: str  # "pair", "single", "leocc", "opennetlab"
    up_path: Path
    down_path: Path
    delay_path: Path | None
    target_path: Path
    fixed_delay_ms: float | None = None
    pantheon_kind: str | None = None
    comment_prefix: str | None = None


def format_delay(delay_ms: float) -> str:
    """Format a delay value in ms cleanly (rounded to microseconds)."""
    if delay_ms < 0:
        return "-1"
    rounded = round(delay_ms, 3)
    if rounded == 0.0:
        return "0"
    return f"{rounded:g}"


def stream_mahimahi_events(path: Path) -> MahimahiStream:
    """Stream-parse a Mahimahi packet-delivery-ms trace in O(transitions) memory.

    Detects periodic single-timestamp stubs (min_t == max_t > 0) and expands
    their true Mahimahi period `P = max_t` rather than `max_t + 1`.
    """
    events: list[tuple[int, int]] = []
    prev_t = -1
    group_count = 0
    cur_speed: int | None = None
    total_pkts = 0
    min_t: int | None = None
    max_t = -1

    def flush_group(t: int, count: int) -> None:
        nonlocal cur_speed
        if cur_speed is None:
            if t > 0:
                events.append((0, 0))
                cur_speed = 0
        elif t > prev_t_flushed + 1 and cur_speed != 0:
            events.append((prev_t_flushed + 1, 0))
            cur_speed = 0
        if count != cur_speed:
            events.append((t, count))
            cur_speed = count

    prev_t_flushed = -1
    with path.open(encoding="utf-8") as fh:
        for line_no, raw in enumerate(fh, 1):
            s = raw.strip()
            if not s or s.startswith("#"):
                continue
            if not s.isdigit():
                raise ValueError(f"{path}:{line_no}: invalid nonnegative integer timestamp: {s!r}")
            at = int(s)
            if at < prev_t:
                raise ValueError(f"{path}:{line_no}: timestamps must be nondecreasing ({at} < {prev_t})")
            total_pkts += 1
            if min_t is None:
                min_t = at
            max_t = at

            if at == prev_t:
                group_count += 1
            else:
                if prev_t >= 0:
                    flush_group(prev_t, group_count)
                    prev_t_flushed = prev_t
                prev_t = at
                group_count = 1

    if total_pkts == 0 or min_t is None:
        raise ValueError(f"{path}: no packet timestamps found")

    if min_t == max_t and max_t > 0:
        period = max_t
        if period == 1:
            return MahimahiStream(
                events=[(0, total_pkts)],
                end_ms=1000,
                total_pkts=total_pkts,
                avg_mbps=total_pkts * 12.0,
                is_stub=True,
            )
        return MahimahiStream(
            events=[(0, total_pkts), (1, 0)],
            end_ms=period,
            total_pkts=total_pkts,
            avg_mbps=total_pkts * 12.0 / period,
            is_stub=True,
        )

    flush_group(prev_t, group_count)
    end_ms = prev_t + 1
    avg_mbps = total_pkts * 12.0 / end_ms
    return MahimahiStream(
        events=events,
        end_ms=end_ms,
        total_pkts=total_pkts,
        avg_mbps=avg_mbps,
        is_stub=False,
    )


def read_leocc_delay_events(path: Path) -> tuple[list[tuple[int, float]], int, float]:
    """Read 10 ms-sampled one-way delay trace and return (events, end_ms, avg_delay_ms)."""
    events: list[tuple[int, float]] = []
    prev_val: float | None = None
    total_sum = 0.0
    count = 0
    with path.open(encoding="utf-8") as fh:
        for line_no, raw in enumerate(fh, 1):
            s = raw.strip()
            if not s or s.startswith("#"):
                continue
            try:
                val = float(s)
            except ValueError:
                raise ValueError(f"{path}:{line_no}: invalid delay value: {s!r}") from None
            if not math.isfinite(val) or val < 0.0:
                raise ValueError(f"{path}:{line_no}: invalid nonnegative delay: {s!r}")
            t_ms = count * 10
            if prev_val is None or val != prev_val:
                events.append((t_ms, val))
                prev_val = val
            total_sum += val
            count += 1
    if count == 0:
        raise ValueError(f"{path}: no delay samples found")
    return events, count * 10, total_sum / count


def compute_queue_pkts(
    *,
    dataset: str,
    avg_dir_mbps: float,
    avg_base_rtt_ms: float,
    queue_mode: str,
    queue_pkts_override: int | None,
    pantheon_kind: str | None = None,
) -> int:
    """Compute realistic or auto-scaled queue_capability in 1500 B packets."""
    if queue_pkts_override is not None:
        return queue_pkts_override

    bdp_pkts = (avg_dir_mbps * 1e6 / 8.0) * (avg_base_rtt_ms / 1000.0) / PACKET_BYTES
    if queue_mode == "auto":
        depth_80ms = 0.080 * (avg_dir_mbps * 1e6 / 8.0) / PACKET_BYTES
        q = math.ceil(max(1.5 * bdp_pkts, depth_80ms))
        return min(MAX_QUEUE_PKTS, max(MIN_QUEUE_PKTS, q))

    if dataset == "pantheon":
        if pantheon_kind == "cellular":
            base_q = max(128, math.ceil(2.0 * bdp_pkts))
        else:
            depth_100ms = 0.100 * (avg_dir_mbps * 1e6 / 8.0) / PACKET_BYTES
            base_q = min(1365, max(MIN_QUEUE_PKTS, math.ceil(max(2.0 * bdp_pkts, depth_100ms))))
    else:
        base_q = PROFILE_BASE_QUEUE_PKTS.get(dataset, 340)

    bdp_floor = math.ceil(1.5 * bdp_pkts)
    return min(MAX_QUEUE_PKTS, max(base_q, bdp_floor, MIN_QUEUE_PKTS))


def _clip_avg_mbps_and_delay(
    speed_events: list[tuple[int, int]],
    delay_events: list[tuple[int, float]],
    end_ms: int,
) -> tuple[float, float]:
    """Compute time-weighted average Mbps and one-way delay on [0, end_ms)."""
    if end_ms <= 0:
        return 0.0, 0.0

    pkt_sum = 0
    for idx, (t, spd) in enumerate(speed_events):
        if t >= end_ms:
            break
        next_t = min(end_ms, speed_events[idx + 1][0]) if idx + 1 < len(speed_events) else end_ms
        if next_t > t:
            pkt_sum += spd * (next_t - t)

    delay_sum = 0.0
    for idx, (t, d) in enumerate(delay_events):
        if t >= end_ms:
            break
        next_t = min(end_ms, delay_events[idx + 1][0]) if idx + 1 < len(delay_events) else end_ms
        if next_t > t:
            delay_sum += d * (next_t - t)

    return pkt_sum * 12.0 / end_ms, delay_sum / end_ms


def _merge_speed_and_delay_ops(
    speed_events: list[tuple[int, int]],
    delay_events: list[tuple[int, float]],
    end_ms: int,
) -> list[TickOp]:
    """Merge sorted (ms, speed) and (ms, delay_ms) change streams on [0, end_ms)."""
    spd_map = {t: s for t, s in speed_events if t < end_ms}
    dly_map = {t: d for t, d in delay_events if t < end_ms}
    all_times = sorted(set(spd_map) | set(dly_map))
    ops: list[TickOp] = []
    for t in all_times:
        ops.append(TickOp(ms=t, speed=spd_map.get(t), delay_ms=dly_map.get(t), is_drop=False))
    return ops


def _make_loss_rng(loss_seed: int, dataset: str, scene_name: str, direction: str) -> random.Random:
    digest = hashlib.sha256(f"{loss_seed}:{dataset}:{scene_name}:{direction}".encode("utf-8")).digest()
    return random.Random(int.from_bytes(digest[:8], "big"))


def _build_opennetlab_ops(
    pattern: list[dict],
    *,
    default_delay_ms: float,
    ignore_loss: bool,
    rng: random.Random,
    source: Path,
) -> tuple[list[TickOp], int, float, float]:
    """Convert an OpenNetLab trace_pattern into Bresenham-paced TickOps.

    Returns (ops, end_ms, nominal_avg_mbps, avg_one_way_delay_ms).
    """
    if not isinstance(pattern, list) or not pattern:
        raise ValueError(f"{source}: trace_pattern must be a non-empty list")

    ops: list[TickOp] = []
    acc = 0.0
    elapsed_ms = 0.0
    cur_normal_speed: int | None = None
    cur_delay: float | None = None
    nominal_pkts = 0
    delay_ms_sum = 0.0

    for idx, seg in enumerate(pattern):
        if not isinstance(seg, dict):
            raise ValueError(f"{source}: segment {idx} must be a JSON object")
        dur = float(seg.get("duration", 0.0))
        if not math.isfinite(dur) or dur <= 0.0:
            raise ValueError(f"{source}: segment {idx} has invalid duration {dur!r}")
        cap_kbps = float(seg.get("capacity", 0.0))
        if not math.isfinite(cap_kbps) or cap_kbps < 0.0:
            raise ValueError(f"{source}: segment {idx} has invalid capacity {cap_kbps!r}")

        t_start = int(round(elapsed_ms))
        elapsed_ms += dur
        t_end = int(round(elapsed_ms))
        if t_end <= t_start:
            continue

        raw_rtt = seg.get("rtt")
        if raw_rtt is not None:
            rtt_ms = float(raw_rtt)
            if not math.isfinite(rtt_ms) or rtt_ms < 0.0:
                raise ValueError(f"{source}: segment {idx} has invalid rtt {rtt_ms!r}")
            seg_delay = round(rtt_ms / 2.0, 3) if rtt_ms > 0.0 else default_delay_ms
        else:
            seg_delay = default_delay_ms

        loss_pct = 0.0
        if not ignore_loss and seg.get("loss") is not None:
            loss_pct = float(seg["loss"])
            if not math.isfinite(loss_pct) or loss_pct < 0.0:
                raise ValueError(f"{source}: segment {idx} has invalid loss {loss_pct!r}")
        loss_prob = min(1.0, loss_pct / 100.0) if loss_pct > 0.0 else 0.0

        rate_pkts_per_ms = cap_kbps / 12000.0
        delay_ms_sum += seg_delay * (t_end - t_start)

        for t in range(t_start, t_end):
            acc += rate_pkts_per_ms
            k = int(math.floor(acc + 1e-12))
            acc -= k
            nominal_pkts += k

            drop_count = 0
            if loss_prob > 0.0 and k > 0:
                for _ in range(k):
                    if rng.random() < loss_prob:
                        drop_count += 1
            normal_count = k - drop_count

            need_delay = (cur_delay is None) or (seg_delay != cur_delay)
            if drop_count == 0:
                if cur_normal_speed is None or normal_count != cur_normal_speed or need_delay:
                    ops.append(
                        TickOp(
                            ms=t,
                            speed=normal_count if (cur_normal_speed is None or normal_count != cur_normal_speed) else None,
                            delay_ms=seg_delay if need_delay else None,
                            is_drop=False,
                        )
                    )
                    cur_normal_speed = normal_count
                    cur_delay = seg_delay
                continue

            if normal_count > 0:
                pre = rng.randint(0, normal_count)
                post = normal_count - pre
                if pre > 0:
                    ops.append(
                        TickOp(
                            ms=t,
                            speed=pre,
                            delay_ms=seg_delay if need_delay else None,
                            is_drop=False,
                        )
                    )
                    ops.append(TickOp(ms=t, speed=drop_count, delay_ms=-1.0, is_drop=True))
                    if post > 0:
                        ops.append(TickOp(ms=t, speed=post, delay_ms=None, is_drop=False))
                else:
                    if t == 0 or need_delay:
                        ops.append(
                            TickOp(
                                ms=t,
                                speed=0,
                                delay_ms=seg_delay if need_delay else None,
                                is_drop=False,
                            )
                        )
                    ops.append(TickOp(ms=t, speed=drop_count, delay_ms=-1.0, is_drop=True))
                    ops.append(TickOp(ms=t, speed=post, delay_ms=None, is_drop=False))
                cur_normal_speed = normal_count
                cur_delay = seg_delay
            else:
                if cur_normal_speed is None or cur_normal_speed != 0 or need_delay:
                    ops.append(
                        TickOp(
                            ms=t,
                            speed=0,
                            delay_ms=seg_delay if need_delay else None,
                            is_drop=False,
                        )
                    )
                    cur_normal_speed = 0
                    cur_delay = seg_delay
                ops.append(TickOp(ms=t, speed=drop_count, delay_ms=-1.0, is_drop=True))

    end_ms = int(round(elapsed_ms))
    if not ops or end_ms <= 0:
        raise ValueError(f"{source}: trace_pattern produced no valid intervals")

    avg_mbps = nominal_pkts * 12.0 / end_ms
    avg_delay = delay_ms_sum / end_ms
    return ops, end_ms, avg_mbps, avg_delay


def _write_csv_atomic(target_path: Path, write_fn: Callable[[csv.writer], None]) -> None:
    target_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{target_path.stem}-", suffix=".tmp", dir=target_path.parent)
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="") as fh:
            writer = csv.writer(fh, lineterminator="\n")
            writer.writerow(["time_ms", "dir", "speed", "delay_ms", "queue_capability", "comment"])
            write_fn(writer)
        os.replace(tmp_path, target_path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _emit_direction_ops(
    writer: csv.writer,
    tagged_ops: Iterable[tuple[str, TickOp]],
    *,
    up_queue: int,
    down_queue: int,
    up_comment: str,
    down_comment: str,
    end_ms: int,
) -> None:
    """Write normalized per-direction TickOps ensuring t=0 initializes queue & comment."""
    dir_rank = {"B": 0, "U": 1, "D": 2}
    # Python sort is stable, preserving intra-ms batch order for identical (ms, dir).
    ordered = sorted(tagged_ops, key=lambda item: (item[1].ms, dir_rank[item[0]]))
    init_done = {"B": False, "U": False, "D": False}

    for direction, op in ordered:
        if op.ms >= end_ms:
            continue
        q_str = ""
        c_str = ""
        if op.ms == 0 and not op.is_drop and not init_done[direction]:
            init_done[direction] = True
            if direction in ("B", "U"):
                q_str = str(up_queue)
                c_str = up_comment
            else:
                q_str = str(down_queue)
                c_str = down_comment
        spd_str = "" if op.speed is None else str(op.speed)
        dly_str = "" if op.delay_ms is None else ("-1" if op.is_drop else format_delay(op.delay_ms))
        writer.writerow([str(op.ms), direction, spd_str, dly_str, q_str, c_str])

    writer.writerow([str(end_ms), "B", "0", "", "", "end"])


def convert_scene(
    spec: SceneSpec,
    *,
    default_delay_ms: float,
    queue_mode: str,
    queue_pkts_override: int | None,
    ignore_loss: bool,
    loss_seed: int,
) -> tuple[Path, int, int, int]:
    """Convert one SceneSpec into a 6-column bench-for-ccas CSV file.

    Returns (target_path, end_ms, up_queue_pkts, down_queue_pkts).
    """
    if spec.kind == "single":
        stream = stream_mahimahi_events(spec.up_path)
        one_way_d = spec.fixed_delay_ms if spec.fixed_delay_ms is not None else default_delay_ms
        end_ms = stream.end_ms
        avg_mbps = stream.avg_mbps
        q_pkts = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=avg_mbps,
            avg_base_rtt_ms=2.0 * one_way_d,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
            pantheon_kind=spec.pantheon_kind,
        )
        ops = _merge_speed_and_delay_ops(stream.events, [(0, one_way_d)], end_ms)
        prefix = f"{spec.comment_prefix}; " if spec.comment_prefix else ""
        comment = (
            f"{prefix}{spec.dataset}/{spec.scene_name}: "
            f"avg={avg_mbps:.2f}Mbps delay={format_delay(one_way_d)}ms "
            f"(RTT={format_delay(2.0 * one_way_d)}ms) q={q_pkts}pkts"
        )
        _write_csv_atomic(
            spec.target_path,
            lambda w: _emit_direction_ops(
                w,
                (("B", op) for op in ops),
                up_queue=q_pkts,
                down_queue=q_pkts,
                up_comment=comment,
                down_comment=comment,
                end_ms=end_ms,
            ),
        )
        return spec.target_path, end_ms, q_pkts, q_pkts

    if spec.kind == "pair":
        up_stream = stream_mahimahi_events(spec.up_path)
        down_stream = stream_mahimahi_events(spec.down_path)
        end_ms = min(up_stream.end_ms, down_stream.end_ms)
        one_way_d = spec.fixed_delay_ms if spec.fixed_delay_ms is not None else default_delay_ms
        up_avg_mbps, up_d = _clip_avg_mbps_and_delay(up_stream.events, [(0, one_way_d)], end_ms)
        down_avg_mbps, down_d = _clip_avg_mbps_and_delay(down_stream.events, [(0, one_way_d)], end_ms)
        base_rtt_ms = up_d + down_d
        up_q = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=up_avg_mbps,
            avg_base_rtt_ms=base_rtt_ms,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
        )
        down_q = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=down_avg_mbps,
            avg_base_rtt_ms=base_rtt_ms,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
        )
        u_ops = _merge_speed_and_delay_ops(up_stream.events, [(0, one_way_d)], end_ms)
        d_ops = _merge_speed_and_delay_ops(down_stream.events, [(0, one_way_d)], end_ms)
        u_comment = (
            f"{spec.dataset}/{spec.scene_name} U: avg={up_avg_mbps:.2f}Mbps "
            f"delay={format_delay(up_d)}ms q={up_q}pkts"
        )
        d_comment = (
            f"{spec.dataset}/{spec.scene_name} D: avg={down_avg_mbps:.2f}Mbps "
            f"delay={format_delay(down_d)}ms q={down_q}pkts"
        )
        _write_csv_atomic(
            spec.target_path,
            lambda w: _emit_direction_ops(
                w,
                [("U", op) for op in u_ops] + [("D", op) for op in d_ops],
                up_queue=up_q,
                down_queue=down_q,
                up_comment=u_comment,
                down_comment=d_comment,
                end_ms=end_ms,
            ),
        )
        return spec.target_path, end_ms, up_q, down_q

    if spec.kind == "leocc":
        assert spec.delay_path is not None
        bw_stream = stream_mahimahi_events(spec.up_path)
        delay_events, delay_end_ms, _ = read_leocc_delay_events(spec.delay_path)
        end_ms = min(bw_stream.end_ms, delay_end_ms)
        avg_mbps, avg_delay = _clip_avg_mbps_and_delay(bw_stream.events, delay_events, end_ms)
        q_pkts = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=avg_mbps,
            avg_base_rtt_ms=2.0 * avg_delay,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
        )
        ops = _merge_speed_and_delay_ops(bw_stream.events, delay_events, end_ms)
        comment = (
            f"{spec.dataset}/{spec.scene_name}: avg={avg_mbps:.2f}Mbps "
            f"avg_delay={avg_delay:.2f}ms (RTT={2.0 * avg_delay:.2f}ms) q={q_pkts}pkts"
        )
        _write_csv_atomic(
            spec.target_path,
            lambda w: _emit_direction_ops(
                w,
                (("B", op) for op in ops),
                up_queue=q_pkts,
                down_queue=q_pkts,
                up_comment=comment,
                down_comment=comment,
                end_ms=end_ms,
            ),
        )
        return spec.target_path, end_ms, q_pkts, q_pkts

    if spec.kind == "opennetlab":
        try:
            data = json.loads(spec.up_path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            raise ValueError(f"{spec.up_path}: invalid JSON: {exc}") from None
        if not isinstance(data, dict):
            raise ValueError(f"{spec.up_path}: expected top-level JSON object")
        ul_pat = (data.get("uplink") or {}).get("trace_pattern")
        dl_pat = (data.get("downlink") or {}).get("trace_pattern")
        if not ul_pat:
            raise ValueError(f"{spec.up_path}: missing uplink.trace_pattern")

        u_ops, ul_end, u_avg_mbps, u_avg_delay = _build_opennetlab_ops(
            ul_pat,
            default_delay_ms=default_delay_ms,
            ignore_loss=ignore_loss,
            rng=_make_loss_rng(loss_seed, spec.dataset, spec.scene_name, "U"),
            source=spec.up_path,
        )
        if not dl_pat:
            end_ms = ul_end
            q_pkts = compute_queue_pkts(
                dataset=spec.dataset,
                avg_dir_mbps=u_avg_mbps,
                avg_base_rtt_ms=2.0 * u_avg_delay,
                queue_mode=queue_mode,
                queue_pkts_override=queue_pkts_override,
            )
            comment = (
                f"{spec.dataset}/{spec.scene_name}: avg={u_avg_mbps:.2f}Mbps "
                f"avg_delay={u_avg_delay:.2f}ms (RTT={2.0 * u_avg_delay:.2f}ms) q={q_pkts}pkts"
            )
            _write_csv_atomic(
                spec.target_path,
                lambda w: _emit_direction_ops(
                    w,
                    (("B", op) for op in u_ops),
                    up_queue=q_pkts,
                    down_queue=q_pkts,
                    up_comment=comment,
                    down_comment=comment,
                    end_ms=end_ms,
                ),
            )
            return spec.target_path, end_ms, q_pkts, q_pkts

        d_ops, dl_end, d_avg_mbps, d_avg_delay = _build_opennetlab_ops(
            dl_pat,
            default_delay_ms=default_delay_ms,
            ignore_loss=ignore_loss,
            rng=_make_loss_rng(loss_seed, spec.dataset, spec.scene_name, "D"),
            source=spec.up_path,
        )
        end_ms = min(ul_end, dl_end)
        base_rtt_ms = u_avg_delay + d_avg_delay
        up_q = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=u_avg_mbps,
            avg_base_rtt_ms=base_rtt_ms,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
        )
        down_q = compute_queue_pkts(
            dataset=spec.dataset,
            avg_dir_mbps=d_avg_mbps,
            avg_base_rtt_ms=base_rtt_ms,
            queue_mode=queue_mode,
            queue_pkts_override=queue_pkts_override,
        )
        u_comment = (
            f"{spec.dataset}/{spec.scene_name} U: avg={u_avg_mbps:.2f}Mbps "
            f"avg_delay={u_avg_delay:.2f}ms q={up_q}pkts"
        )
        d_comment = (
            f"{spec.dataset}/{spec.scene_name} D: avg={d_avg_mbps:.2f}Mbps "
            f"avg_delay={d_avg_delay:.2f}ms q={down_q}pkts"
        )
        _write_csv_atomic(
            spec.target_path,
            lambda w: _emit_direction_ops(
                w,
                [("U", op) for op in u_ops] + [("D", op) for op in d_ops],
                up_queue=up_q,
                down_queue=down_q,
                up_comment=u_comment,
                down_comment=d_comment,
                end_ms=end_ms,
            ),
        )
        return spec.target_path, end_ms, up_q, down_q

    raise ValueError(f"Unsupported scene kind: {spec.kind!r}")


def discover_dataset_scenes(dataset_dir: Path, out_root: Path) -> list[SceneSpec]:
    """Discover all trace scenes inside one dataset subdirectory."""
    dataset = dataset_dir.name
    dest_dir = out_root / dataset
    specs: list[SceneSpec] = []

    if dataset == "pantheon" or any((dataset_dir / fn).is_file() for fn in PANTHEON_CALIBRATED):
        traces = sorted(dataset_dir.glob("*.trace"))
        for tr in traces:
            if tr.name in PANTHEON_CALIBRATED:
                stem, delay_ms, p_kind, desc = PANTHEON_CALIBRATED[tr.name]
                specs.append(
                    SceneSpec(
                        dataset=dataset,
                        scene_name=stem,
                        kind="single",
                        up_path=tr,
                        down_path=tr,
                        delay_path=None,
                        target_path=dest_dir / f"{stem}.csv",
                        fixed_delay_ms=delay_ms,
                        pantheon_kind=p_kind,
                        comment_prefix=desc,
                    )
                )
            else:
                specs.append(
                    SceneSpec(
                        dataset=dataset,
                        scene_name=tr.stem,
                        kind="single",
                        up_path=tr,
                        down_path=tr,
                        delay_path=None,
                        target_path=dest_dir / f"{tr.stem}.csv",
                        pantheon_kind="wan",
                    )
                )
        if not specs:
            raise ValueError(f"{dataset_dir}: no .trace files found")
        return specs

    # .down/.up pairs (Lumos uses symmetric .down; Mahimahi & cellular-traces-2018 pair .up/.down)
    for down in sorted(dataset_dir.glob("*.down")):
        stem = down.stem
        is_lumos = dataset == "lumos" or stem.startswith(("5g_trace_", "4g_trace_"))
        if is_lumos:
            specs.append(
                SceneSpec(
                    dataset=dataset,
                    scene_name=stem,
                    kind="single",
                    up_path=down,
                    down_path=down,
                    delay_path=None,
                    target_path=dest_dir / f"{stem}.csv",
                )
            )
        else:
            up = down.with_suffix(".up")
            if not up.is_file():
                raise ValueError(f"{dataset_dir}: missing uplink file {up}")
            specs.append(
                SceneSpec(
                    dataset=dataset,
                    scene_name=stem,
                    kind="pair",
                    up_path=up,
                    down_path=down,
                    delay_path=None,
                    target_path=dest_dir / f"{stem}.csv",
                )
            )

    # LeoCC bandwidth + 10 ms delay trace
    leo_files = sorted(dataset_dir.glob("bw_*.txt"))
    if (dataset_dir / "leo-bw.txt").is_file():
        leo_files.append(dataset_dir / "leo-bw.txt")
    for bw in leo_files:
        delay_cand = (
            dataset_dir / "leo-delay.txt"
            if bw.name == "leo-bw.txt"
            else dataset_dir / f"delay_{bw.name[len('bw_'):]}"
        )
        if delay_cand.is_file():
            specs.append(
                SceneSpec(
                    dataset=dataset,
                    scene_name=bw.stem,
                    kind="leocc",
                    up_path=bw,
                    down_path=bw,
                    delay_path=delay_cand,
                    target_path=dest_dir / f"{bw.stem}.csv",
                )
            )
        else:
            specs.append(
                SceneSpec(
                    dataset=dataset,
                    scene_name=bw.stem,
                    kind="single",
                    up_path=bw,
                    down_path=bw,
                    delay_path=None,
                    target_path=dest_dir / f"{bw.stem}.csv",
                )
            )

    # Single-file Mahimahi *.trace (cellular-traces-nyc, synthetic)
    for tr in sorted(dataset_dir.glob("*.trace")):
        specs.append(
            SceneSpec(
                dataset=dataset,
                scene_name=tr.stem,
                kind="single",
                up_path=tr,
                down_path=tr,
                delay_path=None,
                target_path=dest_dir / f"{tr.stem}.csv",
            )
        )

    # OpenNetLab JSON traces (*.json)
    for jf in sorted(dataset_dir.glob("*.json")):
        specs.append(
            SceneSpec(
                dataset=dataset,
                scene_name=jf.stem,
                kind="opennetlab",
                up_path=jf,
                down_path=jf,
                delay_path=None,
                target_path=dest_dir / f"{jf.stem}.csv",
            )
        )

    if not specs:
        raise ValueError(f"{dataset_dir}: no supported traces found")
    return specs


def _worker_convert(args: tuple[SceneSpec, float, str, int | None, bool, int]) -> tuple[str, str, int, int, int]:
    spec, default_delay_ms, queue_mode, queue_pkts_override, ignore_loss, loss_seed = args
    path, end_ms, uq, dq = convert_scene(
        spec,
        default_delay_ms=default_delay_ms,
        queue_mode=queue_mode,
        queue_pkts_override=queue_pkts_override,
        ignore_loss=ignore_loss,
        loss_seed=loss_seed,
    )
    return spec.dataset, path.name, end_ms, uq, dq


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--src-dir", type=Path, default=DEFAULT_SRC_DIR, help="Root directory containing raw trace dataset folders")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="Root output directory for <dataset>/<scene>.csv")
    parser.add_argument("--dataset", action="append", help="Dataset subdirectory name to convert (repeatable; default converts all)")
    parser.add_argument("--default-delay-ms", type=float, default=10.0, help="Fallback one-way delay in ms when source lacks delay")
    parser.add_argument("--queue-mode", choices=["profile", "auto"], default="profile", help="Queue sizing mode")
    parser.add_argument("--queue-pkts", type=int, default=None, help="Override queue_capability with fixed 1500B packets")
    parser.add_argument("--ignore-loss", action="store_true", help="Ignore OpenNetLab loss percentages instead of emitting -1 drop slots")
    parser.add_argument("--loss-seed", type=int, default=2026, help="Base deterministic RNG seed for -1 drop slots")
    parser.add_argument("--workers", type=int, default=min(8, os.cpu_count() or 4), help="Parallel worker processes")
    parser.add_argument("--overwrite", action="store_true", help="Overwrite existing output CSV files")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if not math.isfinite(args.default_delay_ms) or args.default_delay_ms < 0.0:
        parser.error("--default-delay-ms must be nonnegative")
    if args.queue_pkts is not None and args.queue_pkts < 0:
        parser.error("--queue-pkts must be nonnegative")
    if args.workers < 1:
        parser.error("--workers must be >= 1")
    if not args.src_dir.is_dir():
        raise SystemExit(f"error: source directory not found: {args.src_dir}")

    if args.dataset:
        dataset_dirs = []
        for name in args.dataset:
            d = args.src_dir / name
            if not d.is_dir():
                raise SystemExit(f"error: dataset directory not found: {d}")
            dataset_dirs.append(d)
    else:
        dataset_dirs = sorted(p for p in args.src_dir.iterdir() if p.is_dir())
        if not dataset_dirs:
            raise SystemExit(f"error: no dataset subdirectories found under {args.src_dir}")

    all_specs: list[SceneSpec] = []
    for d in dataset_dirs:
        all_specs.extend(discover_dataset_scenes(d, args.out_dir))

    targets = [s.target_path for s in all_specs]
    if len(set(targets)) != len(targets):
        raise SystemExit("error: multiple inputs map to the same output CSV path")
    if not args.overwrite:
        existing = [p for p in targets if p.exists()]
        if existing:
            raise SystemExit(f"error: output already exists (pass --overwrite to replace): {existing[0]}")

    tasks = [
        (spec, args.default_delay_ms, args.queue_mode, args.queue_pkts, args.ignore_loss, args.loss_seed)
        for spec in all_specs
    ]
    # Run heaviest files (e.g. lumos) first so multi-core workers stay balanced.
    tasks.sort(key=lambda t: t[0].up_path.stat().st_size, reverse=True)

    counts: dict[str, int] = {}
    if args.workers == 1 or len(tasks) <= 1:
        for t in tasks:
            ds, fname, end_ms, uq, dq = _worker_convert(t)
            counts[ds] = counts.get(ds, 0) + 1
    else:
        with concurrent.futures.ProcessPoolExecutor(max_workers=args.workers) as pool:
            for ds, fname, end_ms, uq, dq in pool.map(_worker_convert, tasks):
                counts[ds] = counts.get(ds, 0) + 1

    total = sum(counts.values())
    for ds in sorted(counts):
        print(f"  {ds}: {counts[ds]} CSVs -> {args.out_dir / ds}")
    print(f"Converted {total} traces total into {args.out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
