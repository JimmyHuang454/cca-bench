#!/usr/bin/env python3
"""
Deterministic generator for categorized real-world `bench-for-ccas` scenario datasets.

Generates 3 curated full-duplex scenario datasets under `datasets/bench-for-ccas/full-duplex/`:
  1. `scenario-wireless/` (16 single-hop wireless/cellular/satellite scenarios + manifest.json)
  2. `scenario-wired/`    (8 single-hop wired/broadband/WAN/DC scenarios + manifest.json)
  3. `scenario-multihop/` (3 multi-hop cascade scenarios in subdirs + manifest.json)

Units in 6-column `Lines` CSV (`bench-for-ccas`):
  - Packet size = 1500 B
  - speed = integer packets/ms (1 pkt/ms = 12 Mbps; 0 = hold/stop)
  - delay_ms = one-way propagation/per-packet delay in ms (-1 = one-shot physical drop)
  - queue_capability = integer packets (1 pkt = 1500 B; 0 = bufferless policer / flush)
"""

from __future__ import annotations

import csv
import json
import random
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
OUT_ROOT = ROOT / "datasets" / "bench-for-ccas" / "full-duplex"

Row = tuple[int | str, str, int | str, float | int | str, int | str, str]


def write_lines_csv(out_path: Path, rows: list[Row]) -> Path:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f, lineterminator="\n")
        writer.writerow(["time_ms", "dir", "speed", "delay_ms", "queue_capability", "comment"])
        for row in rows:
            writer.writerow(row)
    return out_path


def write_manifest(group_dir: Path, group_name: str, description: str, scenarios: list[dict[str, Any]]) -> Path:
    manifest_path = group_dir / "manifest.json"
    payload = {
        "group": group_name,
        "description": description,
        "scenarios": scenarios,
    }
    manifest_path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return manifest_path


def _append_drop_tick(
    rows: list[Row],
    t_ms: int,
    total_speed: int,
    delay_ms: float | int,
    rng: random.Random,
    comment: str,
) -> None:
    """Inject 1 physical-loss packet at a uniformly random intra-ms slot and restore at t+1."""
    k = rng.randint(0, total_speed - 1)
    if k > 0:
        rows.append((t_ms, "U", k, delay_ms, "", "同 ms 前序正常包"))
    rows.append((t_ms, "U", 1, -1, "", comment))
    rem = total_speed - 1 - k
    if rem > 0:
        rows.append((t_ms, "U", rem, delay_ms, "", "同 ms 后序正常包"))
    rows.append((t_ms + 1, "U", total_speed, delay_ms, "", "恢复稳态速率"))


def _append_jitter_tick(
    rows: list[Row],
    t_ms: int,
    total_speed: int,
    base_delay: float | int,
    jitter_delay: float | int,
    jit_pkts: int,
    comment: str,
) -> None:
    """Inject a 1-ms jitter burst without ever emitting speed=0 when total_speed==1."""
    jp = min(max(1, jit_pkts), total_speed)
    normal = total_speed - jp
    if normal > 0:
        rows.append((t_ms, "U", normal, base_delay, "", "同 ms 前序正常包"))
    rows.append((t_ms, "U", jp, jitter_delay, "", comment))
    rows.append((t_ms + 1, "U", total_speed, base_delay, "", "恢复稳态"))


def _inject_segment_impairments(
    events: list[Row],
    seg_start: int,
    seg_end: int,
    speed: int,
    base_delay: int,
    rng: random.Random,
    loss_prob: float,
    jit_per_sec: int,
    jit_add_range: tuple[int, int],
    jit_comment: str,
    drop_comment: str,
    blocked_ms: set[int] | None = None,
) -> None:
    """Add non-colliding jitter bursts and physical drops across [seg_start, seg_end)."""
    if speed <= 0 or seg_end - seg_start < 400:
        return
    used: set[int] = set(blocked_ms) if blocked_ms else set()
    for t in (seg_start, seg_start + 1, seg_start + 2, seg_end - 2, seg_end - 1, seg_end):
        used.add(t)

    if jit_per_sec > 0:
        for s_t in range(seg_start, seg_end - 200, 1000):
            slice_hi = min(s_t + 980, seg_end - 5)
            if slice_hi <= s_t + 100:
                continue
            offsets = [250 + i * (700 // max(1, jit_per_sec)) for i in range(jit_per_sec)]
            for off in offsets:
                t = s_t + off + rng.randint(-30, 30)
                if t <= seg_start + 5 or t >= seg_end - 4 or t >= slice_hi:
                    continue
                if t in used or (t + 1) in used or (t - 1) in used:
                    continue
                used.update((t - 1, t, t + 1))
                jit_dly = base_delay + rng.randint(jit_add_range[0], jit_add_range[1])
                _append_jitter_tick(events, t, speed, base_delay, jit_dly, min(2, speed), jit_comment)

    if loss_prob > 0.0:
        step = max(8, round(1.0 / (loss_prob * speed)))
        t = seg_start + 17
        while t < seg_end - 5:
            if t not in used and (t + 1) not in used and (t - 1) not in used:
                used.update((t - 1, t, t + 1))
                _append_drop_tick(events, t, speed, base_delay, rng, drop_comment)
            t += step


# ==============================================================================
# 1. scenario-wireless (16 single-hop scenarios)
# ==============================================================================

def gen_4g_lte_driving(out_dir: Path) -> Path:
    rng = random.Random(2024)
    rows: list[Row] = [
        (0, "U", 2, 30, 340, "4G LTE 车载起步: 24 Mbps / 30 ms(RTT~58ms) / 512 KB(340包)队列"),
        (0, "D", 8, 28, 340, "下行: 96 Mbps / 28 ms / 512 KB(340包)队列"),
    ]
    init_spds = [4, 6, 3, 1, 2, 5, 4, 2, 5, 6, 3, 2, 4, 5, 3]
    handovers = {
        7000: (7500, 120),
        23000: (23500, 110),
        41000: (41500, 150),
        59000: (59500, 100),
        77000: (77500, 140),
        95000: (95500, 120),
        111000: (111500, 110),
    }
    segments: list[tuple[int, int, int, int]] = []
    cur_u_dly = 32
    cur_d_dly = 28
    cur_spd = 3
    for i, spd in enumerate(init_spds):
        t_ms = (i + 1) * 1000
        # Cell distance / scheduling delay drift in [28, 44] ms U / [26, 38] ms D
        u_dly = 42 - spd * 2 + (2 if spd <= 2 else 0)
        d_dly = 36 - spd + (2 if spd <= 2 else 0)
        segments.append((t_ms, spd, u_dly, d_dly))
    for t_ms in range(16000, 120000, 1000):
        delta = rng.choice((-2, -1, 0, 1, 2))
        cur_spd = max(1, min(6, cur_spd + delta))
        if t_ms in handovers and cur_spd < 4:
            cur_spd = rng.choice((4, 5, 6))
        cur_u_dly = max(28, min(44, 42 - cur_spd * 2 + rng.choice((-2, 0, 2))))
        cur_d_dly = max(26, min(38, 36 - cur_spd + rng.choice((-1, 0, 2))))
        segments.append((t_ms, cur_spd, cur_u_dly, cur_d_dly))

    events: list[Row] = []
    # 0..1000ms initial segment impairments
    _inject_segment_impairments(
        events, 0, 1000, 2, 30, rng,
        loss_prob=0.002, jit_per_sec=1, jit_add_range=(10, 20),
        jit_comment="4G RLC/HARQ 抖动", drop_comment="4G 车载空口随机丢包(-1)",
    )
    for t_ms, spd, u_dly, d_dly in segments:
        events.append((t_ms, "U", spd, u_dly, "", f"t={t_ms}ms LTE 变化 -> {spd*12} Mbps / {u_dly} ms"))
        events.append((t_ms, "D", max(6, spd + 4), d_dly, "", f"下行同步 {d_dly} ms"))
        blocked: set[int] = set()
        if t_ms in handovers:
            t_ho, hold_ms = handovers[t_ms]
            rem = spd - 3
            for bt in range(t_ho - 5, t_ho + hold_ms + 6):
                blocked.add(bt)
            events.extend([
                (t_ho, "U", 0, "", "", f"eNB 小区切换 Hold {hold_ms} ms: 关闸暂存"),
                (t_ho + hold_ms, "U", 1, -1, "", "切换恢复瞬态 1 包物理丢包"),
                (t_ho + hold_ms, "U", 2, u_dly + 20, "", "切换后首 ms 2 包抖动 +20 ms"),
                (t_ho + hold_ms, "U", rem, u_dly, "", f"切换后首 ms 第 {rem} 余包正常 {u_dly} ms"),
                (t_ho + hold_ms + 1, "U", spd, u_dly, "", f"恢复 {spd} 包/ms ({spd*12} Mbps) 稳态排空"),
            ])
        _inject_segment_impairments(
            events, t_ms, t_ms + 1000, spd, u_dly, rng,
            loss_prob=0.004 if spd <= 2 else 0.001,
            jit_per_sec=2 if spd <= 2 else 1,
            jit_add_range=(12, 24),
            jit_comment="4G RLC/HARQ 重传抖动",
            drop_comment="4G 车载空口物理丢包(-1)",
            blocked_ms=blocked,
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "4g_lte_driving.csv", rows)


def gen_5g_sub6_2mb(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 20, 12, 1365, "5G Sub-6G 初始好信号: 240 Mbps / 12 ms / 2 MB(1365包)队列"),
        (0, "D", 25, 12, 1365, "下行: 300 Mbps / 12 ms / 2 MB(1365包)队列"),
    ]
    cycles = [
        [(3500, 5, "调度竞争带宽骤降至 60 Mbps (5 包/ms)"),
         (7000, 15, "无线资源恢复至 180 Mbps (15 包/ms)"),
         (10500, 3, "弱信号带宽回落至 36 Mbps (3 包/ms)"),
         (13000, 20, "恢复 240 Mbps (20 包/ms)")],
        [(18000, 8, "空口负载上升降至 96 Mbps (8 包/ms)"),
         (22000, 4, "深衰落带宽跌至 48 Mbps (4 包/ms)"),
         (26000, 18, "资源恢复升至 216 Mbps (18 包/ms)")],
        [(30000, 12, "多用户竞争降至 144 Mbps (12 包/ms)"),
         (34000, 3, "弱信号回落至 36 Mbps (3 包/ms)"),
         (38000, 15, "调度恢复至 180 Mbps (15 包/ms)"),
         (42500, 20, "重回峰值 240 Mbps (20 包/ms)")],
        [(46500, 6, "小区边缘带宽降至 72 Mbps (6 包/ms)"),
         (50500, 14, "CA 载波聚合恢复 168 Mbps (14 包/ms)"),
         (54500, 4, "突发遮挡弱信号降至 48 Mbps (4 包/ms)"),
         (58000, 16, "信号改善升至 192 Mbps (16 包/ms)")],
        [(62000, 5, "空口干扰竞争降至 60 Mbps (5 包/ms)"),
         (66000, 18, "干扰消退恢复 216 Mbps (18 包/ms)"),
         (70500, 3, "弱覆盖深衰落降至 36 Mbps (3 包/ms)"),
         (73500, 12, "邻区释放恢复 144 Mbps (12 包/ms)")],
        [(77500, 20, "信道良好升至 240 Mbps (20 包/ms)"),
         (81500, 4, "阴影衰落回落至 48 Mbps (4 包/ms)"),
         (85500, 10, "中速稳态 120 Mbps (10 包/ms)")],
        [(89500, 15, "载波重配升至 180 Mbps (15 包/ms)"),
         (93500, 3, "弱信号深度回落至 36 Mbps (3 包/ms)"),
         (97000, 18, "恢复高速接入 216 Mbps (18 包/ms)"),
         (101500, 8, "共享信道降为 96 Mbps (8 包/ms)")],
        [(105500, 4, "边缘弱信号降至 48 Mbps (4 包/ms)"),
         (109500, 16, "调度增强升至 192 Mbps (16 包/ms)"),
         (114000, 6, "竞争加剧降至 72 Mbps (6 包/ms)"),
         (117000, 20, "末段恢复 240 Mbps (20 包/ms)")],
    ]
    flat_phases = [item for grp in cycles for item in grp]
    for idx, (t_start, spd, desc) in enumerate(flat_phases):
        rows.append((t_start, "U", spd, 12, "", desc))
        if spd <= 5:
            next_t = flat_phases[idx + 1][0] if idx + 1 < len(flat_phases) else 120000
            for t in range(t_start + 250, min(t_start + 2250, next_t - 150), 400):
                rows.extend([
                    (t, "U", max(1, spd - 2), 12, "", "同 ms 前序包正常"),
                    (t, "U", min(2, spd), 22, "", "HARQ 单包重传抖动 +10 ms"),
                    (t + 1, "U", spd, 12, "", f"恢复 {spd} 包/ms 稳态"),
                ])
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "5g_sub6_2mb.csv", rows)


def gen_5g_mmwave_blockage(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 40, 8, 2730, "5G mmWave LOS: 480 Mbps / 8 ms / 4 MB(2730包)队列"),
        (0, "D", 40, 8, 2730, "下行对称: 480 Mbps / 8 ms / 4 MB(2730包)队列"),
    ]
    cycles = [
        (4000, 60, 4, 16, 9500, 40, 35),
        (19000, 80, 5, 16, 25000, 50, 40),
        (34000, 50, 4, 18, 39500, 40, 32),
        (49000, 70, 6, 16, 55000, 35, 38),
        (64000, 60, 4, 17, 70000, 45, 40),
        (79000, 80, 5, 16, 85500, 40, 36),
        (94000, 55, 4, 18, 99500, 35, 35),
        (108000, 65, 5, 16, 114000, 40, 40),
    ]
    for t_blk, hold_blk, nlos_spd, nlos_dly, t_rec, hold_rec, los_spd in cycles:
        rows.extend([
            (t_blk, "U", 0, "", "", f"波束切换 Hold {hold_blk} ms: 关闸停发暂存队列"),
            (t_blk + hold_blk, "U", 2, -1, "", "遮挡切换首 ms 瞬态物理丢包 2 包"),
            (t_blk + hold_blk, "U", nlos_spd - 2, nlos_dly, "", f"切换降速至 {nlos_spd*12} Mbps 与绕行时延 {nlos_dly} ms"),
            (t_blk + hold_blk + 1, "U", nlos_spd, nlos_dly, "", f"恢复 {nlos_spd} 包/ms ({nlos_spd*12} Mbps) NLOS 稳态排空队列"),
            (t_rec, "U", 0, "", "", f"波束切回 LOS Hold {hold_rec} ms"),
            (t_rec + hold_rec, "U", los_spd, 8, "", f"恢复 {los_spd*12} Mbps ({los_spd} 包/ms) / 8 ms"),
        ])
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "5g_mmwave_blockage.csv", rows)


def gen_5g_highspeed_rail(out_dir: Path) -> Path:
    rng = random.Random(2025)
    rows: list[Row] = [
        (0, "U", 15, 22, 1365, "高铁 5G 初始宏站覆盖: 180 Mbps / 22 ms(RTT=44ms) / 2 MB(1365包)队列"),
        (0, "D", 25, 22, 1365, "下行: 300 Mbps / 22 ms / 2 MB(1365包)队列"),
    ]
    cycles = [
        # (t_dop, u_dop, d_dop, dly_dop, t_in, h_in, u_tun, d_tun, dly_tun, t_out, h_out, u_rec, u_full, t_full)
        (2500, 8, 15, 34, 5000, 220, 3, 6, 48, 9500, 140, 12, 15, 13000),
        (19500, 9, 16, 32, 22000, 200, 4, 8, 46, 26500, 130, 13, 15, 30000),
        (36500, 7, 14, 38, 39000, 260, 3, 6, 56, 44000, 180, 12, 14, 47500),
        (53500, 10, 18, 32, 56000, 180, 5, 8, 46, 60500, 120, 14, 15, 64000),
        (70500, 8, 15, 35, 73000, 240, 3, 7, 52, 77500, 150, 12, 15, 81000),
        (87500, 7, 14, 36, 90000, 210, 4, 6, 50, 94500, 140, 13, 15, 98000),
        (104500, 9, 16, 34, 107000, 190, 3, 6, 54, 111500, 130, 12, 15, 115500),
    ]
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 2500, 15, 22, rng,
        loss_prob=0.001, jit_per_sec=1, jit_add_range=(10, 18),
        jit_comment="高铁宏站微抖动", drop_comment="高铁宏站随机丢包(-1)",
    )
    for idx, (t_dop, u_dop, d_dop, dly_dop, t_in, h_in, u_tun, d_tun, dly_tun,
              t_out, h_out, u_rec, u_full, t_full) in enumerate(cycles):
        next_t = cycles[idx + 1][0] if idx + 1 < len(cycles) else 120000
        events.extend([
            (t_dop, "U", u_dop, dly_dop, "", f"高铁多普勒频偏: 降至 {u_dop*12} Mbps / {dly_dop} ms"),
            (t_dop, "D", d_dop, dly_dop, "", f"下行同步至 {d_dop*12} Mbps / {dly_dop} ms"),
            (t_in, "U", 0, "", "", f"高速进隧道重选 Hold {h_in} ms: 关闸暂存不清空"),
            (t_in, "D", 0, "", "", f"下行同步 Hold {h_in} ms"),
            (t_in + h_in, "U", 1, -1, "", "切入隧道弱覆盖区瞬态丢包 1 包"),
            (t_in + h_in, "U", u_tun - 1, dly_tun, "", f"切换首 ms 余包 {dly_tun} ms(RTT={dly_tun*2}ms)"),
            (t_in + h_in, "D", d_tun, dly_tun, "", f"下行切入 {d_tun*12} Mbps / {dly_tun} ms"),
            (t_in + h_in + 1, "U", u_tun, dly_tun, "", f"隧道中继稳态: {u_tun*12} Mbps / {dly_tun} ms"),
            (t_out, "U", 0, "", "", f"出隧道二次切换 Hold {h_out} ms"),
            (t_out, "D", 0, "", "", f"下行同步 Hold {h_out} ms"),
            (t_out + h_out, "U", 1, -1, "", "切回宏站瞬态丢包 1 包"),
            (t_out + h_out, "U", u_rec - 1, 22, "", "切回宏站首 ms 余包 22 ms"),
            (t_out + h_out, "D", 25, 22, "", "下行恢复 300 Mbps / 22 ms"),
            (t_out + h_out + 1, "U", u_rec, 22, "", f"宏站稳态排空: {u_rec*12} Mbps / 22 ms"),
            (t_full, "U", u_full, 22, "", f"完全恢复 {u_full*12} Mbps / 22 ms"),
        ])
        _inject_segment_impairments(
            events, t_dop, t_in, u_dop, dly_dop, rng,
            loss_prob=0.005, jit_per_sec=2, jit_add_range=(12, 26),
            jit_comment="高铁多普勒 HARQ 抖动", drop_comment="高铁小区边缘物理丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_in + h_in + 2, t_out, u_tun, dly_tun, rng,
            loss_prob=0.006, jit_per_sec=2, jit_add_range=(15, 30),
            jit_comment="高铁隧道中继抖动", drop_comment="高铁隧道弱覆盖丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_out + h_out + 2, t_full, u_rec, 22, rng,
            loss_prob=0.001, jit_per_sec=1, jit_add_range=(10, 18),
            jit_comment="高铁切回宏站抖动", drop_comment="高铁随机丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_full, next_t, u_full, 22, rng,
            loss_prob=0.001, jit_per_sec=1, jit_add_range=(10, 18),
            jit_comment="高铁宏站微抖动", drop_comment="高铁随机丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "5g_highspeed_rail.csv", rows)


def gen_leo_starlink_handover(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 10, 20, 680, "LEO 首星窗口: 120 Mbps / 20 ms(RTT~40ms) / 1 MB(680包)"),
        (0, "D", 15, 20, 680, "下行对称时延: 180 Mbps / 20 ms / 1 MB(680包)"),
    ]
    handovers = [
        (5000, 40, True, 7, 15, 35, "切入高倾角新星(RTT~70ms)"),
        (10000, 40, False, 12, 15, 16, "切入低仰角近星: 144 Mbps / 16 ms(RTT~32ms)"),
        (15000, 40, True, 8, 14, 28, "15s 定期切星窗口: 96 Mbps / 28 ms(RTT~56ms)"),
        (30000, 40, False, 11, 16, 18, "30s 定期切星窗口: 132 Mbps / 18 ms(RTT~36ms)"),
        (45000, 40, True, 7, 12, 34, "45s 定期切星高倾角星: 84 Mbps / 34 ms(RTT~68ms)"),
        (60000, 40, False, 10, 18, 22, "60s 定期切星窗口: 120 Mbps / 22 ms(RTT~44ms)"),
        (75000, 40, True, 9, 15, 30, "75s 定期切星窗口: 108 Mbps / 30 ms(RTT~60ms)"),
        (90000, 40, False, 12, 16, 17, "90s 定期切星近顶星: 144 Mbps / 17 ms(RTT~34ms)"),
        (105000, 40, True, 8, 14, 26, "105s 定期切星窗口: 96 Mbps / 26 ms(RTT~52ms)"),
    ]
    for t_ho, hold_ms, with_drop, u_spd, d_spd, dly, desc in handovers:
        rows.extend([
            (t_ho, "U", 0, "", "", f"星间波束切换 Hold {hold_ms} ms"),
            (t_ho, "D", 0, "", "", f"下行同步切换 Hold {hold_ms} ms"),
        ])
        if with_drop:
            rows.extend([
                (t_ho + hold_ms, "U", 1, -1, "", "切星瞬间 1 包随机丢包"),
                (t_ho + hold_ms, "U", u_spd - 1, dly, "", f"{desc}余包"),
                (t_ho + hold_ms, "D", d_spd, dly, "", f"下行切入 {dly} ms"),
                (t_ho + hold_ms + 1, "U", u_spd, dly, "", f"新星稳态: {u_spd*12} Mbps / {dly} ms"),
            ])
        else:
            rows.extend([
                (t_ho + hold_ms, "U", u_spd, dly, "", desc),
                (t_ho + hold_ms, "D", d_spd, dly, "", f"下行切入 {dly} ms"),
            ])
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "leo_starlink_handover.csv", rows)


def gen_wifi6_contention(out_dir: Path) -> Path:
    rng = random.Random(2026)
    phase_speeds = {0: 15, 3000: 6, 6000: 12, 9000: 4}
    extra_phases = [
        (12000, 10), (16000, 15), (20000, 5), (24000, 12), (28000, 8), (32000, 4),
        (36000, 14), (40000, 6), (44000, 12), (48000, 5), (52000, 15), (56000, 8),
        (60000, 4), (64000, 10), (68000, 15), (72000, 6), (76000, 12), (80000, 5),
        (84000, 14), (88000, 8), (92000, 4), (96000, 12), (100000, 6), (104000, 15),
        (108000, 8), (112000, 5), (116000, 12),
    ]
    phase_speeds.update(extra_phases)
    rows: list[Row] = [
        (0, "U", 15, 3, 256, "Wi-Fi 6 初始空口: 180 Mbps / 3 ms / 384 KB(256包)队列"),
        (0, "D", 20, 3, 256, "下行: 240 Mbps / 3 ms / 384 KB(256包)队列"),
    ]
    events: list[Row] = []
    cur_speed = 15
    for sec_start in range(0, 120000, 1000):
        if sec_start > 0 and sec_start in phase_speeds:
            cur_speed = phase_speeds[sec_start]
            events.append((sec_start, "U", cur_speed, 3, "", f"信道占用变化 -> {cur_speed*12} Mbps"))

        for off in (250, 500, 750):
            t = sec_start + off
            jit = rng.randint(12, 25)
            events.extend([
                (t, "U", max(1, cur_speed - 2), 3, "", "正常发出"),
                (t, "U", min(2, cur_speed), jit, "", f"CSMA/CA 退避单包抖动 {jit} ms"),
                (t + 1, "U", cur_speed, 3, "", "恢复稳态"),
            ])

        for off in (137, 383, 641, 877):
            _append_drop_tick(events, sec_start + off, cur_speed, 3, rng, "空口干扰物理丢包(-1)")

    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "wifi6_contention.csv", rows)


def gen_wifi_weak_signal_loss(out_dir: Path) -> Path:
    """Weak-signal through-wall Wi-Fi (24-60 Mbps, RTT 8 ms, 256 KB queue, ~2% physical loss + L2 jitter)."""
    rng = random.Random(2028)
    phase_speeds = {0: 5, 3000: 2, 6000: 4, 9000: 3}
    extra_phases = [
        (12000, 5), (16000, 2), (20000, 4), (24000, 3), (28000, 5), (32000, 2),
        (36000, 3), (40000, 4), (44000, 2), (48000, 5), (52000, 3), (56000, 4),
        (60000, 2), (64000, 5), (68000, 3), (72000, 2), (76000, 4), (80000, 5),
        (84000, 3), (88000, 2), (92000, 4), (96000, 5), (100000, 3), (104000, 2),
        (108000, 4), (112000, 3), (116000, 5),
    ]
    phase_speeds.update(extra_phases)
    rows: list[Row] = [
        (0, "U", 5, 4, 170, "弱信号穿墙 Wi-Fi: 60 Mbps / 4 ms(RTT=8ms) / 256 KB(170包)队列 / ~2%物理误码"),
        (0, "D", 10, 4, 170, "下行: 120 Mbps / 4 ms / 256 KB(170包)队列"),
    ]
    events: list[Row] = []
    cur_speed = 5
    for sec_start in range(0, 120000, 1000):
        if sec_start > 0 and sec_start in phase_speeds:
            cur_speed = phase_speeds[sec_start]
            events.append((sec_start, "U", cur_speed, 4, "", f"穿墙信号衰减波动 -> {cur_speed*12} Mbps"))

        jitter_offs = (311, 723)
        for off in jitter_offs:
            t = sec_start + off
            jit = rng.randint(15, 30)
            events.extend([
                (t, "U", cur_speed - 1, 4, "", "正常发出"),
                (t, "U", 1, jit, "", f"L2 链路层重传微抖动 {jit} ms"),
                (t + 1, "U", cur_speed, 4, "", "恢复稳态"),
            ])

        forbidden = {0, 1, 310, 311, 312, 722, 723, 724}
        step = max(10, round(50 / cur_speed))
        for off in range(17, 985, step):
            if off in forbidden or (off + 1) in forbidden:
                continue
            _append_drop_tick(events, sec_start + off, cur_speed, 4, rng, "~2% 弱信号空口物理丢包(-1)")

    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "wifi_weak_signal_loss.csv", rows)


def gen_cellular_hold_vs_flush(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 4, 12, 400, "上行初始: 48 Mbps / 12 ms / 400 包队列"),
        (0, "D", 8, 10, 400, "下行初始: 96 Mbps / 10 ms / 400 包队列"),
        (2500, "U", 0, "", "", "上行触发 80 ms 平滑保护倒换暂存(Hold): 停发但不清空队列"),
        (2580, "U", 5, 12, "", "倒换恢复瞬间释放: 前 5 包正常 12 ms"),
        (2580, "U", 2, 18, "", "第 6-7 包绕行延迟 18 ms"),
        (2580, "U", 1, -1, "", "第 8 包瞬态误码物理丢包(-1)"),
        (2581, "U", 4, 12, "", "恢复上行稳态排空暂存包"),
        (6000, "B", 0, -1, 0, "双向硬件复位硬中断清队(Flush): 立即清空积压包"),
        (6100, "U", 3, 18, 250, "重连切换至备用线路上行: 36 Mbps / 18 ms / 250 包"),
        (6100, "D", 6, 14, 400, "重连切换至备用线路下行: 72 Mbps / 14 ms / 400 包"),
    ]
    cycles = [
        # (base_ms, u_a, d_a, dly_ua, dly_da, hold_ms, u_b, d_b, dly_ub, dly_db, q_b)
        (10000, 5, 10, 11, 10, 90, 3, 6, 17, 14, 280),
        (22000, 6, 12, 10, 10, 110, 4, 7, 16, 13, 300),
        (34000, 4, 8, 12, 11, 70, 3, 6, 18, 14, 250),
        (46000, 5, 10, 11, 10, 120, 4, 8, 15, 13, 320),
        (58000, 6, 12, 10, 10, 80, 3, 6, 18, 14, 260),
        (70000, 4, 9, 12, 11, 100, 5, 8, 15, 12, 350),
        (82000, 5, 10, 11, 10, 60, 3, 6, 17, 14, 250),
        (94000, 6, 12, 10, 10, 110, 4, 7, 16, 13, 300),
        (106000, 5, 10, 12, 10, 90, 4, 8, 15, 13, 320),
    ]
    for base, u_a, d_a, dly_ua, dly_da, hold_ms, u_b, d_b, dly_ub, dly_db, q_b in cycles:
        t_hold = base + 3000
        t_rel = t_hold + hold_ms
        t_flush = base + 7000
        t_reconn = t_flush + 100
        rows.extend([
            (base, "U", u_a, dly_ua, 400, f"回切/恢复主承载上行: {u_a*12} Mbps / {dly_ua} ms / 400 包"),
            (base, "D", d_a, dly_da, 400, f"主承载下行: {d_a*12} Mbps / {dly_da} ms / 400 包"),
            (t_hold, "U", 0, "", "", f"上行触发 {hold_ms} ms 平滑保护倒换暂存(Hold): 停发但不清空队列"),
            (t_rel, "U", 5, dly_ua, "", f"倒换恢复瞬间释放: 前 5 包正常 {dly_ua} ms"),
            (t_rel, "U", 2, dly_ua + 6, "", f"第 6-7 包绕行延迟 {dly_ua + 6} ms"),
            (t_rel, "U", 1, -1, "", "第 8 包瞬态误码物理丢包(-1)"),
            (t_rel + 1, "U", u_a, dly_ua, "", f"恢复上行稳态 {u_a} 包/ms 排空暂存包"),
            (t_flush, "B", 0, -1, 0, "双向硬件复位硬中断清队(Flush): 立即清空积压包"),
            (t_reconn, "U", u_b, dly_ub, q_b, f"重连切换至备用线路上行: {u_b*12} Mbps / {dly_ub} ms / {q_b} 包"),
            (t_reconn, "D", d_b, dly_db, 400, f"重连切换至备用线路下行: {d_b*12} Mbps / {dly_db} ms / 400 包"),
        ])
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "cellular_hold_vs_flush.csv", rows)


def gen_4g_highway_highspeed(out_dir: Path) -> Path:
    """120 km/h intercity highway 4G LTE (12-60 Mbps, RTT 64-124 ms, frequent macro eNB handovers & edge loss)."""
    rng = random.Random(2031)
    rows: list[Row] = [
        (0, "U", 4, 34, 340, "高速 4G 起步: 48 Mbps / 34 ms(RTT~64ms) / 512 KB(340包)队列"),
        (0, "D", 8, 30, 340, "下行: 96 Mbps / 30 ms / 512 KB(340包)队列"),
    ]
    handovers = {
        11000: (11400, 150),
        24000: (24500, 180),
        37000: (37400, 140),
        50000: (50500, 210),
        63000: (63500, 160),
        76000: (76400, 190),
        89000: (89500, 130),
        102000: (102500, 170),
        114000: (114400, 150),
    }
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 1000, 4, 34, rng,
        loss_prob=0.003, jit_per_sec=1, jit_add_range=(12, 22),
        jit_comment="高速 4G HARQ 抖动", drop_comment="高速 4G 空口丢包(-1)",
    )
    cur_spd = 4
    for t_ms in range(1000, 120000, 1000):
        cur_spd = max(1, min(5, cur_spd + rng.choice((-2, -1, 0, 1, 2))))
        if t_ms in handovers and cur_spd < 4:
            cur_spd = rng.choice((4, 5))
        # Distant highway macro cells: U 32-66 ms, D 30-58 ms
        u_dly = max(32, min(66, 62 - cur_spd * 6 + rng.choice((-2, 0, 4))))
        d_dly = max(30, min(58, 54 - cur_spd * 5 + rng.choice((-2, 0, 4))))
        events.append((t_ms, "U", cur_spd, u_dly, "", f"t={t_ms}ms 高速 4G -> {cur_spd*12} Mbps / {u_dly} ms"))
        events.append((t_ms, "D", max(5, cur_spd + 3), d_dly, "", f"下行同步 {d_dly} ms"))
        blocked: set[int] = set()
        if t_ms in handovers:
            t_ho, hold_ms = handovers[t_ms]
            rem = cur_spd - 3
            for bt in range(t_ho - 5, t_ho + hold_ms + 6):
                blocked.add(bt)
            events.extend([
                (t_ho, "U", 0, "", "", f"高速跨站切换 Hold {hold_ms} ms"),
                (t_ho, "D", 0, "", "", f"下行同步 Hold {hold_ms} ms"),
                (t_ho + hold_ms, "U", 1, -1, "", "切换瞬态 1 包丢包"),
                (t_ho + hold_ms, "U", 2, u_dly + 25, "", "切换恢复抖动 +25 ms"),
                (t_ho + hold_ms, "U", rem, u_dly, "", f"切换首 ms 余 {rem} 包正常 {u_dly} ms"),
                (t_ho + hold_ms, "D", max(5, cur_spd + 3), d_dly, "", f"下行恢复 {d_dly} ms"),
                (t_ho + hold_ms + 1, "U", cur_spd, u_dly, "", f"恢复 {cur_spd*12} Mbps 稳态"),
            ])
        _inject_segment_impairments(
            events, t_ms, t_ms + 1000, cur_spd, u_dly, rng,
            loss_prob=0.010 if cur_spd <= 2 else 0.003,
            jit_per_sec=2 if cur_spd <= 2 else 1,
            jit_add_range=(15, 35) if cur_spd <= 2 else (10, 22),
            jit_comment="高速 4G 多普勒/HARQ 抖动",
            drop_comment="高速 4G 弱覆盖随机丢包(-1)",
            blocked_ms=blocked,
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "4g_highway_highspeed.csv", rows)


def gen_4g_highspeed_rail_weak(out_dir: Path) -> Path:
    """300 km/h 4G LTE high-speed rail corridor (12-48 Mbps, RTT 70-150 ms, 200-350 ms tunnel Holds, ~1-1.5% loss)."""
    rng = random.Random(2032)
    rows: list[Row] = [
        (0, "U", 4, 36, 340, "高铁 4G 宏站: 48 Mbps / 36 ms(RTT=72ms) / 512 KB(340包)队列"),
        (0, "D", 8, 35, 340, "下行: 96 Mbps / 35 ms / 512 KB(340包)队列"),
    ]
    cycles = [
        # (t_dop, u_dop, d_dop, dly_dop, t_in, h_in, u_tun, d_tun, dly_tun, t_out, h_out, u_rec, t_full)
        (2500, 2, 5, 50, 5500, 260, 1, 3, 68, 10500, 160, 3, 13500),
        (19500, 2, 4, 54, 22500, 300, 1, 2, 72, 27500, 180, 4, 30500),
        (36500, 2, 5, 48, 39500, 220, 1, 3, 66, 44500, 150, 3, 47500),
        (53500, 2, 4, 52, 56500, 350, 1, 2, 75, 62000, 200, 4, 65000),
        (71000, 2, 5, 50, 74000, 280, 1, 3, 70, 79000, 170, 3, 82000),
        (88000, 2, 4, 54, 91000, 320, 1, 2, 74, 96500, 190, 4, 99500),
        (105500, 2, 5, 49, 108500, 240, 1, 3, 68, 113500, 160, 4, 116500),
    ]
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 2500, 4, 36, rng,
        loss_prob=0.005, jit_per_sec=1, jit_add_range=(15, 28),
        jit_comment="高铁 4G 宏站 HARQ 抖动", drop_comment="高铁 4G 宏站物理丢包(-1)",
    )
    for idx, (t_dop, u_dop, d_dop, dly_dop, t_in, h_in, u_tun, d_tun, dly_tun,
              t_out, h_out, u_rec, t_full) in enumerate(cycles):
        next_t = cycles[idx + 1][0] if idx + 1 < len(cycles) else 120000
        events.extend([
            (t_dop, "U", u_dop, dly_dop, "", f"高铁 4G 多普勒小区边缘: {u_dop*12} Mbps / {dly_dop} ms"),
            (t_dop, "D", d_dop, dly_dop, "", f"下行同步 {d_dop*12} Mbps / {dly_dop} ms"),
            (t_in, "U", 0, "", "", f"高铁 4G 进隧道重选 Hold {h_in} ms"),
            (t_in, "D", 0, "", "", f"下行同步 Hold {h_in} ms"),
            (t_in + h_in, "U", 1, -1, "", "进隧道瞬间物理丢包 1 包"),
            (t_in + h_in, "D", d_tun, dly_tun, "", f"下行切入隧道 {dly_tun} ms"),
            (t_in + h_in + 1, "U", u_tun, dly_tun, "", f"隧道弱信号稳态: {u_tun*12} Mbps / {dly_tun} ms"),
            (t_out, "U", 0, "", "", f"高铁 4G 出隧道重选 Hold {h_out} ms"),
            (t_out, "D", 0, "", "", f"下行同步 Hold {h_out} ms"),
            (t_out + h_out, "U", 1, -1, "", "出隧道切换瞬态丢包 1 包"),
            (t_out + h_out, "U", u_rec - 1, 38, "", "出隧道余包 38 ms"),
            (t_out + h_out, "D", 8, 35, "", "下行恢复 96 Mbps / 35 ms"),
            (t_out + h_out + 1, "U", u_rec, 38, "", f"恢复宏站 {u_rec*12} Mbps / 38 ms"),
            (t_full, "U", 4, 36, "", "完全恢复 48 Mbps / 36 ms"),
        ])
        _inject_segment_impairments(
            events, t_dop, t_in, u_dop, dly_dop, rng,
            loss_prob=0.012, jit_per_sec=2, jit_add_range=(20, 40),
            jit_comment="高铁 4G 强多普勒抖动", drop_comment="高铁 4G 强多普勒丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_in + h_in + 2, t_out, u_tun, dly_tun, rng,
            loss_prob=0.015, jit_per_sec=2, jit_add_range=(22, 45),
            jit_comment="高铁 4G 隧道重传抖动", drop_comment="高铁 4G 隧道误码丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_out + h_out + 2, t_full, u_rec, 38, rng,
            loss_prob=0.005, jit_per_sec=1, jit_add_range=(15, 28),
            jit_comment="高铁 4G 宏站 HARQ 抖动", drop_comment="高铁 4G 宏站物理丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_full, next_t, 4, 36, rng,
            loss_prob=0.004, jit_per_sec=1, jit_add_range=(14, 25),
            jit_comment="高铁 4G 宏站微抖动", drop_comment="高铁 4G 随机丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "4g_highspeed_rail_weak.csv", rows)


def gen_5g_highway_nsa_handover(out_dir: Path) -> Path:
    """5G NSA/SA highway mixed coverage (36-180 Mbps, RTT 38-86 ms, 5G<->4G fallback handovers)."""
    rng = random.Random(2033)
    rows: list[Row] = [
        (0, "U", 12, 20, 1024, "高速 5G NSA 初始: 144 Mbps / 20 ms(RTT~40ms) / 1.5 MB(1024包)队列"),
        (0, "D", 20, 19, 1024, "下行: 240 Mbps / 19 ms / 1.5 MB(1024包)队列"),
    ]
    cycles = [
        # (t_fb_ho, h_fb, u_4g, d_4g, dly_u4, dly_d4, t_rec_ho, h_rec, u_5g, d_5g, dly_u5, dly_d5)
        (4500, 120, 4, 8, 38, 35, 10500, 100, 14, 22, 20, 19),
        (19500, 150, 3, 6, 43, 39, 25500, 110, 12, 20, 21, 20),
        (34500, 130, 5, 9, 36, 34, 40500, 100, 15, 24, 19, 19),
        (49500, 180, 3, 7, 42, 38, 56000, 120, 11, 18, 22, 20),
        (64500, 140, 4, 8, 39, 35, 70500, 100, 15, 22, 20, 19),
        (79500, 160, 3, 6, 43, 40, 86000, 110, 13, 20, 21, 19),
        (94500, 120, 5, 8, 35, 34, 100500, 100, 14, 22, 20, 19),
        (109500, 150, 4, 7, 40, 36, 115000, 100, 12, 20, 21, 20),
    ]
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 4500, 12, 20, rng,
        loss_prob=0.001, jit_per_sec=1, jit_add_range=(10, 18),
        jit_comment="5G 高速微抖动", drop_comment="5G 高速随机丢包(-1)",
    )
    for idx, (t_fb, h_fb, u_4g, d_4g, du4, dd4, t_rec, h_rec, u_5g, d_5g, du5, dd5) in enumerate(cycles):
        next_t = cycles[idx + 1][0] if idx + 1 < len(cycles) else 120000
        events.extend([
            (t_fb, "U", 0, "", "", f"高速 5G 回落 4G 切换 Hold {h_fb} ms"),
            (t_fb, "D", 0, "", "", f"下行同步 Hold {h_fb} ms"),
            (t_fb + h_fb, "U", 1, -1, "", "5G->4G 回落瞬态丢包 1 包"),
            (t_fb + h_fb, "U", u_4g - 1, du4 + 18, "", "回落首 ms 抖动 +18 ms"),
            (t_fb + h_fb, "D", d_4g, dd4, "", f"下行回落 4G: {d_4g*12} Mbps / {dd4} ms"),
            (t_fb + h_fb + 1, "U", u_4g, du4, "", f"4G 边缘稳态: {u_4g*12} Mbps / {du4} ms"),
            (t_rec, "U", 0, "", "", f"重新接入 5G 宏站 Hold {h_rec} ms"),
            (t_rec, "D", 0, "", "", f"下行同步 Hold {h_rec} ms"),
            (t_rec + h_rec, "U", 1, -1, "", "4G->5G 重接入瞬态丢包 1 包"),
            (t_rec + h_rec, "U", u_5g - 1, du5, "", f"恢复 5G 余包 {du5} ms"),
            (t_rec + h_rec, "D", d_5g, dd5, "", f"下行恢复 5G: {d_5g*12} Mbps / {dd5} ms"),
            (t_rec + h_rec + 1, "U", u_5g, du5, "", f"5G 稳态: {u_5g*12} Mbps / {du5} ms"),
        ])
        _inject_segment_impairments(
            events, t_fb + h_fb + 2, t_rec, u_4g, du4, rng,
            loss_prob=0.004, jit_per_sec=2, jit_add_range=(12, 24),
            jit_comment="4G 回落段 HARQ 抖动", drop_comment="4G 回落段物理丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_rec + h_rec + 2, next_t, u_5g, du5, rng,
            loss_prob=0.001, jit_per_sec=1, jit_add_range=(10, 18),
            jit_comment="5G 高速微抖动", drop_comment="5G 高速随机丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "5g_highway_nsa_handover.csv", rows)


def gen_leo_starlink_high_bdp_jitter(out_dir: Path) -> Path:
    """High-BDP jittery LEO Starlink link (180-360 Mbps, RTT 52-96 ms, 15s reconfig & ~0.2% loss)."""
    rng = random.Random(2034)
    rows: list[Row] = [
        (0, "U", 24, 30, 2730, "Starlink 高带宽链路起步: 288 Mbps / 30 ms(RTT=60ms) / 4 MB(2730包)队列"),
        (0, "D", 30, 30, 2730, "下行: 360 Mbps / 30 ms / 4 MB(2730包)队列"),
    ]
    switches = [
        (5000, 45, 18, 25, 42, "早段星间切换: 216 Mbps / 42 ms(RTT=84ms)"),
        (15000, 50, 28, 30, 27, "15s 切星重配: 336 Mbps / 27 ms(RTT=54ms)"),
        (30000, 45, 20, 26, 38, "30s 切星重配: 240 Mbps / 38 ms(RTT=76ms)"),
        (45000, 60, 15, 22, 48, "45s 高倾角切换: 180 Mbps / 48 ms(RTT=96ms)"),
        (60000, 45, 30, 32, 26, "60s 近顶星切换: 360 Mbps / 26 ms(RTT=52ms)"),
        (75000, 50, 22, 28, 35, "75s 切星重配: 264 Mbps / 35 ms(RTT=70ms)"),
        (90000, 45, 26, 30, 29, "90s 切星重配: 312 Mbps / 29 ms(RTT=58ms)"),
        (105000, 55, 18, 25, 40, "105s 切星重配: 216 Mbps / 40 ms(RTT=80ms)"),
    ]
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 5000, 24, 30, rng,
        loss_prob=0.002, jit_per_sec=3, jit_add_range=(12, 28),
        jit_comment="Starlink 调度微抖动", drop_comment="Starlink 随机物理丢包(-1)",
    )
    for idx, (t_sw, hold_ms, u_spd, d_spd, dly, desc) in enumerate(switches):
        next_t = switches[idx + 1][0] if idx + 1 < len(switches) else 120000
        events.extend([
            (t_sw, "U", 0, "", "", f"Starlink 重配切星 Hold {hold_ms} ms"),
            (t_sw, "D", 0, "", "", f"下行同步 Hold {hold_ms} ms"),
            (t_sw + hold_ms, "U", 1, -1, "", "切星瞬间 1 包物理丢包"),
            (t_sw + hold_ms, "U", u_spd - 1, dly, "", f"{desc} 首 ms 余包"),
            (t_sw + hold_ms, "D", d_spd, dly, "", f"下行同步 {dly} ms"),
            (t_sw + hold_ms + 1, "U", u_spd, dly, "", f"{desc} 稳态"),
        ])
        _inject_segment_impairments(
            events, t_sw + hold_ms + 2, next_t, u_spd, dly, rng,
            loss_prob=0.002, jit_per_sec=3, jit_add_range=(12, 28),
            jit_comment="Starlink 调度微抖动", drop_comment="Starlink 随机物理丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "leo_starlink_high_bdp_jitter.csv", rows)


def gen_geo_satellite_lossy(out_dir: Path) -> Path:
    """Geostationary (GEO) satellite lossy link (12-36 Mbps, RTT 520-620 ms, ~2% loss & jitter)."""
    rng = random.Random(2035)
    rows: list[Row] = [
        (0, "U", 2, 270, 1365, "GEO 高轨卫星起步: 24 Mbps / 270 ms(RTT=540ms) / 2 MB(1365包)队列"),
        (0, "D", 5, 270, 1365, "下行: 60 Mbps / 270 ms / 2 MB(1365包)队列"),
    ]
    phases = [
        (0, 2, 5, 270, "初始高轨晴空窗口"),
        (20000, 1, 4, 300, "雨衰带宽降至 12 Mbps / 300 ms(RTT=600ms)"),
        (40000, 3, 6, 260, "波束增益恢复升至 36 Mbps / 260 ms(RTT=520ms)"),
        (60000, 2, 5, 285, "信关站倒换波动: 24 Mbps / 285 ms(RTT=570ms)"),
        (80000, 1, 4, 310, "强雨衰回落至 12 Mbps / 310 ms(RTT=620ms)"),
        (100000, 3, 6, 265, "链路恢复至 36 Mbps / 265 ms(RTT=530ms)"),
    ]
    events: list[Row] = []
    for idx, (t_s, u_spd, d_spd, dly, desc) in enumerate(phases):
        next_t = phases[idx + 1][0] if idx + 1 < len(phases) else 120000
        if t_s > 0:
            events.extend([
                (t_s, "U", u_spd, dly, "", desc),
                (t_s, "D", d_spd, dly, "", f"下行同步 {dly} ms"),
            ])
        _inject_segment_impairments(
            events, t_s, next_t, u_spd, dly, rng,
            loss_prob=0.020, jit_per_sec=2, jit_add_range=(20, 50),
            jit_comment="GEO 卫星大气衰落微抖动", drop_comment="GEO 卫星 ~2% 物理误码丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "geo_satellite_lossy.csv", rows)


def gen_cellular_remote_high_delay_loss(out_dir: Path) -> Path:
    """Remote weak 4G cellular high-delay & high-loss link (12-36 Mbps, RTT 140-240 ms, ~3% loss & deep fades)."""
    rng = random.Random(2036)
    rows: list[Row] = [
        (0, "U", 2, 85, 340, "偏远弱信号 4G 起步: 24 Mbps / 85 ms(RTT=160ms) / 512 KB(340包)队列"),
        (0, "D", 4, 75, 340, "下行: 48 Mbps / 75 ms / 512 KB(340包)队列"),
    ]
    phases = [
        (0, 2, 4, 85, 75, None, "初始远距直连 24 Mbps / 85 ms"),
        (15000, 1, 3, 120, 100, (16000, 200), "深衰落降至 12 Mbps / 120 ms(RTT=220ms)"),
        (30000, 3, 5, 75, 65, None, "信道短时改善 36 Mbps / 75 ms(RTT=140ms)"),
        (45000, 1, 3, 130, 110, (46000, 240), "远端重选深衰落 12 Mbps / 130 ms(RTT=240ms)"),
        (60000, 2, 4, 95, 85, (72000, 160), "中低速波动 24 Mbps / 95 ms(RTT=180ms)"),
        (80000, 1, 3, 115, 95, (85000, 220), "山区遮挡降至 12 Mbps / 115 ms(RTT=210ms)"),
        (100000, 3, 5, 80, 70, (110000, 150), "恢复至 36 Mbps / 80 ms(RTT=150ms)"),
    ]
    events: list[Row] = []
    for idx, (t_s, u_spd, d_spd, u_dly, d_dly, fade_ho, desc) in enumerate(phases):
        next_t = phases[idx + 1][0] if idx + 1 < len(phases) else 120000
        if t_s > 0:
            events.extend([
                (t_s, "U", u_spd, u_dly, "", desc),
                (t_s, "D", d_spd, d_dly, "", f"下行同步 {d_dly} ms"),
            ])
        blocked: set[int] = set()
        if fade_ho is not None:
            t_ho, hold_ms = fade_ho
            for bt in range(t_ho - 5, t_ho + hold_ms + 6):
                blocked.add(bt)
            events.extend([
                (t_ho, "U", 0, "", "", f"深衰落中断重传 Hold {hold_ms} ms"),
                (t_ho, "D", 0, "", "", f"下行同步 Hold {hold_ms} ms"),
                (t_ho + hold_ms, "U", 1, -1, "", "深衰落恢复瞬态丢包(-1)"),
                (t_ho + hold_ms, "D", d_spd, d_dly, "", f"下行恢复 {d_dly} ms"),
                (t_ho + hold_ms + 1, "U", u_spd, u_dly, "", f"恢复 {u_spd*12} Mbps / {u_dly} ms"),
            ])
        _inject_segment_impairments(
            events, t_s, next_t, u_spd, u_dly, rng,
            loss_prob=0.030, jit_per_sec=2, jit_add_range=(25, 60),
            jit_comment="远距 4G HARQ 强抖动", drop_comment="远距 4G ~3% 空口误码丢包(-1)",
            blocked_ms=blocked,
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "cellular_remote_high_delay_loss.csv", rows)


def gen_subway_commute_deep_fade(out_dir: Path) -> Path:
    """Urban subway commute alternating station high speed (96-120 Mbps, RTT ~40 ms) and tunnel deep fades (RTT 90-120 ms)."""
    rng = random.Random(2037)
    rows: list[Row] = [
        (0, "U", 8, 20, 680, "地铁车站 5G 起步: 96 Mbps / 20 ms(RTT=40ms) / 1 MB(680包)队列"),
        (0, "D", 16, 20, 680, "下行: 192 Mbps / 20 ms / 1 MB(680包)队列"),
    ]
    cycles = [
        # (t_tun_in, hold_in, flush_in, u_tun, d_tun, dly_tun, t_stn, hold_out, u_stn, d_stn, dly_stn)
        (6000, 220, False, 2, 4, 48, 16000, 150, 10, 18, 18),
        (24000, 280, True, 1, 3, 58, 35000, 160, 8, 16, 20),
        (43000, 200, False, 2, 4, 46, 53000, 150, 9, 16, 19),
        (62000, 300, True, 1, 3, 60, 73000, 180, 10, 18, 18),
        (82000, 240, False, 2, 4, 50, 92000, 160, 8, 16, 22),
        (101000, 260, False, 1, 3, 55, 111000, 150, 10, 18, 19),
    ]
    events: list[Row] = []
    _inject_segment_impairments(
        events, 0, 6000, 8, 20, rng,
        loss_prob=0.002, jit_per_sec=1, jit_add_range=(10, 20),
        jit_comment="地铁站台微抖动", drop_comment="地铁站台随机丢包(-1)",
    )
    for idx, (t_in, h_in, flush_in, u_tun, d_tun, dly_tun, t_stn, h_out, u_stn, d_stn, dly_stn) in enumerate(cycles):
        next_t = cycles[idx + 1][0] if idx + 1 < len(cycles) else 120000
        if flush_in:
            events.append((t_in, "B", 0, -1, 0, f"进隧道断连硬清队 Flush ({h_in} ms)"))
        else:
            events.extend([
                (t_in, "U", 0, "", "", f"进地铁隧道切换 Hold {h_in} ms"),
                (t_in, "D", 0, "", "", f"下行同步 Hold {h_in} ms"),
            ])
        events.extend([
            (t_in + h_in, "U", 1, -1, "", "进隧道瞬态丢包(-1)"),
            (t_in + h_in, "D", d_tun, dly_tun, "", f"下行切入隧道 {dly_tun} ms"),
            (t_in + h_in + 1, "U", u_tun, dly_tun, 680 if flush_in else "", f"隧道弱信号: {u_tun*12} Mbps / {dly_tun} ms"),
            (t_stn, "U", 0, "", "", f"到站切回宏站 Hold {h_out} ms"),
            (t_stn, "D", 0, "", "", f"下行同步 Hold {h_out} ms"),
            (t_stn + h_out, "U", u_stn - 1, dly_stn, "", f"到站首 ms 恢复 {dly_stn} ms"),
            (t_stn + h_out, "D", d_stn, dly_stn, "", f"下行恢复站台 {dly_stn} ms"),
            (t_stn + h_out + 1, "U", u_stn, dly_stn, "", f"站台高速稳态: {u_stn*12} Mbps / {dly_stn} ms"),
        ])
        _inject_segment_impairments(
            events, t_in + h_in + 2, t_stn, u_tun, dly_tun, rng,
            loss_prob=0.015, jit_per_sec=2, jit_add_range=(15, 35),
            jit_comment="地铁隧道重传抖动", drop_comment="地铁隧道深衰落丢包(-1)",
        )
        _inject_segment_impairments(
            events, t_stn + h_out + 2, next_t, u_stn, dly_stn, rng,
            loss_prob=0.002, jit_per_sec=1, jit_add_range=(10, 20),
            jit_comment="地铁站台微抖动", drop_comment="地铁站台随机丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "subway_commute_deep_fade.csv", rows)


def gen_wifi_campus_roaming_loss(out_dir: Path) -> Path:
    """Campus/enterprise Wi-Fi roaming & co-channel interference (24-120 Mbps, RTT 16-50 ms, AP handoffs, ~0.5-1.5% loss)."""
    rng = random.Random(2038)
    rows: list[Row] = [
        (0, "U", 8, 10, 256, "校园网 Wi-Fi 初始 AP: 96 Mbps / 10 ms(RTT=20ms) / 384 KB(256包)队列"),
        (0, "D", 14, 10, 256, "下行: 168 Mbps / 10 ms / 384 KB(256包)队列"),
    ]
    phases = [
        (0, None, False, 8, 14, 10, 0.005, "初始干净教室 AP"),
        (18000, 100, False, 3, 6, 22, 0.015, "走廊漫游 AP1->AP2 强同频干扰"),
        (38000, 120, True, 10, 16, 8, 0.005, "重关联切换至核心区空闲 AP3"),
        (58000, 90, False, 2, 5, 25, 0.015, "公共区漫游高拥塞与高误码"),
        (78000, 140, False, 6, 12, 14, 0.008, "漫游进入办公区中等负载 AP4"),
        (98000, 110, True, 4, 8, 18, 0.012, "末段漫游至边缘干扰区 AP5"),
    ]
    events: list[Row] = []
    for idx, (t_s, hold_ms, use_flush, u_spd, d_spd, dly, lp, desc) in enumerate(phases):
        next_t = phases[idx + 1][0] if idx + 1 < len(phases) else 120000
        seg_start = t_s
        if t_s > 0 and hold_ms is not None:
            if use_flush:
                events.append((t_s, "B", 0, -1, 0, f"Wi-Fi 漫游硬重连清队 Flush ({hold_ms} ms)"))
            else:
                events.extend([
                    (t_s, "U", 0, "", "", f"Wi-Fi AP 漫游 Hold {hold_ms} ms"),
                    (t_s, "D", 0, "", "", f"下行漫游 Hold {hold_ms} ms"),
                ])
            events.extend([
                (t_s + hold_ms, "U", 1, -1, "", "漫游首 ms 关联丢包(-1)"),
                (t_s + hold_ms, "U", u_spd - 1, dly, 256 if use_flush else "", f"{desc} 首 ms 余包"),
                (t_s + hold_ms, "D", d_spd, dly, 256 if use_flush else "", f"下行恢复 {dly} ms"),
                (t_s + hold_ms + 1, "U", u_spd, dly, "", f"{desc}: {u_spd*12} Mbps / {dly} ms"),
            ])
            seg_start = t_s + hold_ms + 2
        _inject_segment_impairments(
            events, seg_start, next_t, u_spd, dly, rng,
            loss_prob=lp, jit_per_sec=3, jit_add_range=(15, 40),
            jit_comment="Wi-Fi CSMA/CA 退避抖动", drop_comment="Wi-Fi 同频干扰物理丢包(-1)",
        )
    events.sort(key=lambda r: int(r[0]))
    rows.extend(events)
    rows.append((120000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "wifi_campus_roaming_loss.csv", rows)


# ==============================================================================
# 2. scenario-wired (8 single-hop scenarios)
# ==============================================================================

def gen_home_duplex(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 4, 12, 300, "上行初始稳态: 48 Mbps / 12 ms / 300 包队列"),
        (0, "D", 8, 10, 400, "下行初始稳态: 96 Mbps / 10 ms / 400 包队列"),
        (3000, "U", 2, 15, 200, "晚高峰仅上行受挤至 24 Mbps / 15 ms / 200 包"),
        (5000, "U", 1, 15, "", "第 5000 ms 第 1 包正常"),
        (5000, "U", 1, 24, "", "第 5000 ms 第 2 包微卡顿"),
        (5001, "U", 2, 15, "", "第 5001 ms 恢复稳态 2 包/ms"),
        (5500, "U", 1, -1, "", "低队列物理随机丢包"),
        (5500, "U", 1, 15, "", "同毫秒正常包"),
        (5501, "U", 2, 15, "", "恢复稳态"),
        (7000, "U", 4, 12, 300, "上行恢复 48 Mbps / 12 ms / 300 包队列"),
        (10000, "B", 0, "", "", "周期结束行"),
    ]
    return write_lines_csv(out_dir / "home_duplex.csv", rows)


def gen_home_ack_aggregation(out_dir: Path) -> Path:
    """DOCSIS / Wi-Fi reverse-path ACK aggregation causing periodic 20 ms ACK stalls + bursts."""
    rows: list[Row] = [
        (0, "U", 5, 10, 300, "DOCSIS/Wi-Fi 反向 ACK 聚包场景: 上行稳态 60 Mbps / 10 ms / 300 包队列"),
        (0, "D", 10, 10, 300, "下行稳态: 120 Mbps / 10 ms / 300 包队列"),
    ]
    for t in range(200, 12000, 100):
        rows.extend([
            (t, "D", 0, "", "", "下行反向信道 20 ms 媒体竞争/授权等待 Hold (ACK 聚合)"),
            (t + 20, "D", 20, 10, "", "下行取得发射机会突发排空积压 ACK (240 Mbps)"),
            (t + 21, "D", 10, 10, "", "恢复下行 120 Mbps 稳态"),
        ])
    rows.append((12000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "home_ack_aggregation.csv", rows)


def gen_policer_hardcap(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 6, 10, 0, "无缓冲 Policer 模式: 每 ms 最多直通 6 包(72 Mbps), 超 speed 直接丢包"),
        (0, "D", 20, 8, 400, "下行保持带缓冲路由器: 240 Mbps / 8 ms / 400 包队列"),
        (4000, "U", 3, "", "", "Policer 阈值收紧至 3 包/ms(36 Mbps), 仍保持 queue=0"),
        (8000, "U", 3, "", 200, "切为带 200 包缓冲整形路由器模式"),
        (12000, "B", 0, "", "", "周期结束行"),
    ]
    return write_lines_csv(out_dir / "policer_hardcap.csv", rows)


def gen_wan_shallow_buffer(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 10, 25, 64, "浅队列 WAN: 120 Mbps / 25 ms(RTT=50ms,BDP=500包) / 仅 96 KB(64包)队列"),
        (0, "D", 20, 25, 200, "下行: 240 Mbps / 25 ms / 200 包"),
        (4000, "U", 6, 25, "", "背景流竞争降至 72 Mbps (6 包/ms)"),
        (8000, "U", 10, 25, "", "竞争退场恢复 120 Mbps (10 包/ms)"),
        (12000, "B", 0, "", "", "周期结束行"),
    ]
    return write_lines_csv(out_dir / "wan_shallow_buffer.csv", rows)


def gen_wan_bufferbloat_2mb(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 3, 15, 1365, "重度 Bufferbloat CPE: 36 Mbps / 15 ms(RTT=30ms) / 2 MB(1365包)超大队列"),
        (0, "D", 10, 15, 680, "下行: 120 Mbps / 15 ms / 1 MB(680包)"),
        (5000, "U", 2, 15, "", "晚高峰回落至 24 Mbps (满队排队可超 680 ms)"),
        (8000, "U", 3, 15, "", "恢复 36 Mbps"),
        (12000, "B", 0, "", "", "周期结束行"),
    ]
    return write_lines_csv(out_dir / "wan_bufferbloat_2mb.csv", rows)


def gen_wan_random_loss_1pct(out_dir: Path) -> Path:
    rng = random.Random(2027)
    rows: list[Row] = [
        (0, "U", 10, 45, 680, "高 BDP 1%随机丢包链路: 120 Mbps / 45 ms(RTT=90ms) / 1 MB(680包)队列"),
        (0, "D", 15, 45, 680, "下行: 180 Mbps / 45 ms / 1 MB(680包)队列"),
    ]
    for t in range(13, 10000, 10):
        _append_drop_tick(rows, t, 10, 45, rng, "1% 非拥塞物理随机丢包(-1)")
    rows.append((10000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "wan_random_loss_1pct.csv", rows)


def gen_wan_intercontinental_lfn(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 20, 80, 4000, "跨洲长肥管道 LFN: 240 Mbps / 80 ms(RTT=160ms,BDP=3200包) / ~6 MB(4000包)队列"),
        (0, "D", 25, 80, 4000, "下行: 300 Mbps / 80 ms / ~6 MB(4000包)队列"),
        (6000, "U", 10, 80, "", "跨海路由共享竞争回落至 120 Mbps (10 包/ms)"),
        (12000, "U", 20, 80, "", "背景流退出恢复 240 Mbps (20 包/ms)"),
        (18000, "B", 0, "", "", "周期结束行"),
    ]
    return write_lines_csv(out_dir / "wan_intercontinental_lfn.csv", rows)


def gen_dc_microburst_shallow(out_dir: Path) -> Path:
    rows: list[Row] = [
        (0, "U", 40, 1, 64, "数据中心/边缘浅缓存交换机: 480 Mbps / 1 ms(RTT=2ms) / 96 KB(64包)浅队列"),
        (0, "D", 40, 1, 64, "下行对称: 480 Mbps / 1 ms / 64 包队列"),
    ]
    for t in range(1000, 10000, 2000):
        rows.extend([
            (t, "U", 10, 1, "", "Incast 微突发抢占: 可用速率骤降至 120 Mbps (10 包/ms)"),
            (t + 250, "U", 40, 1, "", "微突发结束恢复 480 Mbps"),
        ])
    rows.append((10000, "B", 0, "", "", "周期结束行"))
    return write_lines_csv(out_dir / "dc_microburst_shallow.csv", rows)


# ==============================================================================
# 3. scenario-multihop (3 multi-hop cascades)
# ==============================================================================

def gen_multihop_edge_policer_to_core_router(cascade_dir: Path) -> list[str]:
    hop1_rows: list[Row] = [
        (0, "U", 8, 2, 0, "跳 1 链路无缓冲硬限速: 上行最多直通 8 包/ms(96 Mbps)"),
        (0, "D", 40, 2, 200, "跳 1 下行: 480 Mbps / 2 ms / 200 包"),
        (10000, "B", 0, "", "", "结束行"),
    ]
    hop2_rows: list[Row] = [
        (0, "U", 4, 8, 80, "跳 2 下游慢速路由器: 上行 4 包/ms(48 Mbps) / 8 ms / 80 包队列"),
        (0, "D", 40, 8, 400, "跳 2 下行: 480 Mbps / 8 ms / 400 包"),
        (10000, "B", 0, "", "", "结束行"),
    ]
    h1 = write_lines_csv(cascade_dir / "hop1_policer.csv", hop1_rows)
    h2 = write_lines_csv(cascade_dir / "hop2_router.csv", hop2_rows)
    return [f"{cascade_dir.name}/{h1.name}", f"{cascade_dir.name}/{h2.name}"]


def gen_multihop_wifi_ap_to_wan_bufferbloat(cascade_dir: Path) -> list[str]:
    rng = random.Random(2029)
    hop1_rows: list[Row] = [
        (0, "U", 15, 3, 256, "跳 1 Wi-Fi 6 AP: 180 Mbps / 3 ms / 256 包队列"),
        (0, "D", 20, 3, 256, "跳 1 下行: 240 Mbps / 3 ms / 256 包队列"),
    ]
    events: list[Row] = []
    phase_speeds = {0: 15, 3000: 8, 6000: 12, 9000: 8}
    cur_speed = 15
    for sec_start in range(0, 12000, 1000):
        if sec_start > 0 and sec_start in phase_speeds:
            cur_speed = phase_speeds[sec_start]
            events.append((sec_start, "U", cur_speed, 3, "", f"Wi-Fi 信道变化 -> {cur_speed*12} Mbps"))
        for off in (250, 500, 750):
            t = sec_start + off
            jit = rng.randint(10, 22)
            events.extend([
                (t, "U", cur_speed - 2, 3, "", "正常发出"),
                (t, "U", 2, jit, "", f"CSMA/CA 退避抖动 {jit} ms"),
                (t + 1, "U", cur_speed, 3, "", "恢复稳态"),
            ])
        for off in (137, 383, 641, 877):
            _append_drop_tick(events, sec_start + off, cur_speed, 3, rng, "Wi-Fi 空口物理丢包(-1)")
    events.sort(key=lambda r: int(r[0]))
    hop1_rows.extend(events)
    hop1_rows.append((12000, "B", 0, "", "", "结束行"))

    hop2_rows: list[Row] = [
        (0, "U", 3, 15, 1365, "跳 2 重度 Bufferbloat 宽带 CPE: 36 Mbps / 15 ms / 2 MB(1365包)队列"),
        (0, "D", 10, 15, 680, "跳 2 下行: 120 Mbps / 15 ms / 1 MB(680包)"),
        (5000, "U", 2, 15, "", "晚高峰窄带拥挤降至 24 Mbps"),
        (8000, "U", 3, 15, "", "恢复 36 Mbps"),
        (12000, "B", 0, "", "", "结束行"),
    ]
    h1 = write_lines_csv(cascade_dir / "hop1_wifi6_ap.csv", hop1_rows)
    h2 = write_lines_csv(cascade_dir / "hop2_wan_cpe.csv", hop2_rows)
    return [f"{cascade_dir.name}/{h1.name}", f"{cascade_dir.name}/{h2.name}"]


def gen_multihop_lte_access_to_isp_policer(cascade_dir: Path) -> list[str]:
    hop1_rows: list[Row] = [
        (0, "U", 4, 20, 340, "跳 1 4G LTE 无线接入: 48 Mbps / 20 ms / 512 KB(340包)队列"),
        (0, "D", 10, 20, 340, "跳 1 下行: 120 Mbps / 20 ms / 340 包队列"),
        (3000, "U", 6, 20, "", "无线信道改善升至 72 Mbps (6 包/ms)"),
        (6000, "U", 0, "", "", "eNB 基站切换 Hold 80 ms: 关闸暂存"),
        (6080, "U", 1, -1, "", "切换恢复瞬态 1 包丢包"),
        (6080, "U", 3, 20, "", "切入新小区首 ms 释放"),
        (6081, "U", 4, 20, "", "稳态 48 Mbps"),
        (9000, "U", 2, 20, "", "小区边缘信号回落至 24 Mbps (2 包/ms)"),
        (12000, "B", 0, "", "", "结束行"),
    ]
    hop2_rows: list[Row] = [
        (0, "U", 4, 10, 0, "跳 2 ISP 边缘无缓冲硬限速 Policer: 48 Mbps(4包/ms) / 10 ms / queue=0"),
        (0, "D", 20, 10, 400, "跳 2 下行: 240 Mbps / 10 ms / 400 包队列"),
        (4500, "U", 3, 10, "", "ISP 策略收紧硬限速至 36 Mbps (3 包/ms), 仍保持 queue=0"),
        (9500, "U", 4, 10, "", "恢复 48 Mbps 硬限速"),
        (12000, "B", 0, "", "", "结束行"),
    ]
    h1 = write_lines_csv(cascade_dir / "hop1_lte_enb.csv", hop1_rows)
    h2 = write_lines_csv(cascade_dir / "hop2_isp_policer.csv", hop2_rows)
    return [f"{cascade_dir.name}/{h1.name}", f"{cascade_dir.name}/{h2.name}"]


def main() -> int:
    wireless_dir = OUT_ROOT / "scenario-wireless"
    wireless_specs = [
        ("4g_lte_driving", gen_4g_lte_driving, "4G LTE urban vehicular driving (12-72 Mbps, RTT 56-84 ms, eNB handover Hold & HARQ jitter, 512 KB queue)"),
        ("4g_highway_highspeed", gen_4g_highway_highspeed, "4G LTE 120 km/h highway (12-60 Mbps, RTT 64-124 ms, frequent eNB handovers & edge ~1% loss, 512 KB queue)"),
        ("4g_highspeed_rail_weak", gen_4g_highspeed_rail_weak, "4G LTE 300 km/h high-speed rail weak corridor (12-48 Mbps, RTT 70-150 ms, 200-350 ms tunnel Holds, ~1-1.5% loss)"),
        ("5g_sub6_2mb", gen_5g_sub6_2mb, "5G Sub-6G (36-240 Mbps, RTT 24 ms, HARQ jitter, 2 MB / 1365 pkts queue)"),
        ("5g_highway_nsa_handover", gen_5g_highway_nsa_handover, "5G NSA/SA highway mixed coverage (36-180 Mbps, RTT 38-86 ms, 5G<->4G fallback handovers, 1.5 MB queue)"),
        ("5g_mmwave_blockage", gen_5g_mmwave_blockage, "5G mmWave blockage (48-480 Mbps, 60 ms Hold, 4 MB / 2730 pkts queue)"),
        ("5g_highspeed_rail", gen_5g_highspeed_rail, "5G high-speed rail tunnel handover (36-180 Mbps, RTT 44-112 ms, 180-260 ms Hold & Doppler HARQ jitter/loss)"),
        ("leo_starlink_handover", gen_leo_starlink_handover, "LEO Starlink handover (84-144 Mbps, RTT 32->70->40 ms, 1 MB / 680 pkts queue)"),
        ("leo_starlink_high_bdp_jitter", gen_leo_starlink_high_bdp_jitter, "LEO Starlink high-BDP jittery link (180-360 Mbps, RTT 52-96 ms, 15s reconfig & ~0.2% loss, 4 MB queue)"),
        ("geo_satellite_lossy", gen_geo_satellite_lossy, "GEO satellite high-delay lossy link (12-36 Mbps, RTT 520-620 ms, ~2% loss & jitter, 2 MB queue)"),
        ("cellular_remote_high_delay_loss", gen_cellular_remote_high_delay_loss, "Remote weak 4G cellular (12-36 Mbps, RTT 140-240 ms, ~3% physical loss & deep fades, 512 KB queue)"),
        ("subway_commute_deep_fade", gen_subway_commute_deep_fade, "Urban subway commute (station 96-120 Mbps RTT ~40 ms <-> tunnel 12-24 Mbps RTT 90-120 ms, Hold/Flush)"),
        ("wifi6_contention", gen_wifi6_contention, "Wi-Fi 6 airtime contention (48-180 Mbps, CSMA/CA jitter & ~0.5% loss, 384 KB queue)"),
        ("wifi_weak_signal_loss", gen_wifi_weak_signal_loss, "Weak-signal through-wall Wi-Fi (24-60 Mbps, RTT 8 ms, ~2% loss & L2 jitter, 256 KB queue)"),
        ("wifi_campus_roaming_loss", gen_wifi_campus_roaming_loss, "Campus/enterprise Wi-Fi roaming & interference (24-120 Mbps, RTT 16-50 ms, AP handoffs & 0.5-1.5% loss)"),
        ("cellular_hold_vs_flush", gen_cellular_hold_vs_flush, "Cellular link outage: smooth Hold vs hardware reset queue Flush"),
    ]
    wireless_manifest = []
    for name, fn, desc in wireless_specs:
        p = fn(wireless_dir)
        wireless_manifest.append({"name": name, "trace": p.name, "description": desc})
        print(f"Generated: {p}")
    write_manifest(
        wireless_dir,
        "scenario-wireless",
        "Curated real-world wireless, cellular, Wi-Fi, and LEO satellite bottleneck scenarios",
        wireless_manifest,
    )

    wired_dir = OUT_ROOT / "scenario-wired"
    wired_specs = [
        ("home_duplex", gen_home_duplex, "Asymmetric residential broadband (~48/96 Mbps, evening congestion & micro-jitter)"),
        ("home_ack_aggregation", gen_home_ack_aggregation, "DOCSIS/Wi-Fi reverse-path ACK aggregation (60 Mbps up, 20 ms periodic ACK Hold + burst)"),
        ("policer_hardcap", gen_policer_hardcap, "Bufferless ISP Policer cap (72->36 Mbps, queue=0) transitioning to 200-pkt shaper"),
        ("wan_shallow_buffer", gen_wan_shallow_buffer, "Shallow-buffer WAN (72-120 Mbps, RTT 50 ms, 96 KB / 64 pkts ~0.13 BDP)"),
        ("wan_bufferbloat_2mb", gen_wan_bufferbloat_2mb, "Bufferbloated CPE (24-36 Mbps, RTT 30 ms, 2 MB / 1365 pkts > 15 BDP)"),
        ("wan_random_loss_1pct", gen_wan_random_loss_1pct, "LFN 1% random physical loss (120 Mbps, RTT 90 ms, 1 MB / 680 pkts queue)"),
        ("wan_intercontinental_lfn", gen_wan_intercontinental_lfn, "Intercontinental LFN (120-240 Mbps, RTT 160 ms, 6 MB / 4000 pkts ~1.25 BDP)"),
        ("dc_microburst_shallow", gen_dc_microburst_shallow, "Datacenter/edge shallow switch (480->120 Mbps microbursts, RTT 2 ms, 64 pkts queue)"),
    ]
    wired_manifest = []
    for name, fn, desc in wired_specs:
        p = fn(wired_dir)
        wired_manifest.append({"name": name, "trace": p.name, "description": desc})
        print(f"Generated: {p}")
    write_manifest(
        wired_dir,
        "scenario-wired",
        "Curated real-world residential broadband, policer, WAN/LFN, and datacenter scenarios",
        wired_manifest,
    )

    multihop_dir = OUT_ROOT / "scenario-multihop"
    multihop_specs = [
        ("edge_policer_to_core_router", gen_multihop_edge_policer_to_core_router, "Two-hop cascade: unbuffered edge policer (96 Mbps, q=0) -> buffered core router (48 Mbps, 80 pkts)"),
        ("wifi_ap_to_wan_bufferbloat", gen_multihop_wifi_ap_to_wan_bufferbloat, "Two-hop cascade: Wi-Fi 6 AP (jitter & loss) -> bufferbloated WAN CPE (24-36 Mbps, 2 MB queue)"),
        ("lte_access_to_isp_policer", gen_multihop_lte_access_to_isp_policer, "Two-hop cascade: 4G LTE eNB (handover Hold, 340 pkts) -> unbuffered ISP Policer (48->36 Mbps, q=0)"),
    ]
    multihop_manifest = []
    for name, fn, desc in multihop_specs:
        hops = fn(multihop_dir / name)
        multihop_manifest.append({"name": name, "hops": hops, "description": desc})
        print(f"Generated cascade: {multihop_dir / name} ({', '.join(hops)})")
    write_manifest(
        multihop_dir,
        "scenario-multihop",
        "Curated multi-hop cascade bottleneck scenarios (wireless/access + WAN/policer)",
        multihop_manifest,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
