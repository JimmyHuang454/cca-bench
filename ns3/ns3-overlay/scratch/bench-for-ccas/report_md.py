#!/usr/bin/env python3
"""
Human-friendly Markdown report generator for `bench-for-ccas`.

Scoring & Ranking Model:
  - Within each (dataset, workload), the best CCA earns `1.00` point.
  - Other CCAs earn normalized efficiency points in `[0, 1]`:
      * higher-is-better (e.g. `bulk` Norm Power): `val / best`
      * lower-is-better  (e.g. Slowdown):          `best / val`
  - Each workload gets its own summary ranking table summing points across all datasets.
  - The overall leaderboard ranks CCAs by the sum of all per-workload scores.

Highlights the best CCA in every metric column in bold (`**val** (best)`) and
annotates non-best CCAs with relative percentage deltas (`±X.X%`).
"""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any


def is_num(val: Any) -> bool:
    """Return True if val is a finite float/int (not bool or None)."""
    return isinstance(val, (int, float)) and not isinstance(val, bool) and math.isfinite(val)


def pick_best(vals: list[Any], higher_better: bool) -> float | None:
    """Return the best finite numeric value according to direction, or None if empty."""
    nums = [float(v) for v in vals if is_num(v)]
    if not nums:
        return None
    return max(nums) if higher_better else min(nums)


def is_best(val: Any, best: float | None) -> bool:
    """Check whether val ties with best within display tolerance."""
    if not is_num(val) or best is None:
        return False
    return abs(float(val) - best) <= max(1e-9, abs(best) * 5e-4)


def _score_val(val: Any, best: float | None, higher_better: bool) -> float | None:
    """Compute per-scenario normalized score in [0, 1]."""
    if not is_num(val) or best is None:
        return None
    fv = float(val)
    if higher_better:
        return max(0.0, min(1.0, fv / best)) if best > 0 else 0.0
    if fv <= 0 or best <= 0:
        return 0.0
    return max(0.0, min(1.0, best / fv))


def fmt_rel(
    val: Any,
    best: float | None,
    digits: int,
    higher_better: bool,
    unit: str = "",
    zero_unit: str | None = None,
    show_score: bool = False,
) -> str:
    """Format a metric with bold best marker, % delta, and optional 1-pt scenario score."""
    if not is_num(val):
        return "-"
    fval = float(val)
    base = f"{fval:.{digits}f}{unit}"
    if best is None:
        return base

    pts_str = ""
    if show_score:
        sc = _score_val(fval, best, higher_better=higher_better)
        if sc is not None:
            pts_str = f" · {sc:.2f}分"

    if is_best(fval, best):
        return f"**{base}** (best{pts_str})"
    if abs(best) <= 1e-9:
        z_unit = zero_unit if zero_unit is not None else unit
        return f"{base} ({fval - best:+.{digits}f}{z_unit}{pts_str})"
    pct = ((fval - best) / abs(best)) * 100.0
    return f"{base} ({pct:+.1f}%{pts_str})"


def _app_slowdown_val(rec: dict[str, Any]) -> float | None:
    """Extract the primary slowdown metric for non-bulk workloads."""
    for key in ("rct_slowdown_gmean", "rct_slowdown_mean", "fct_slowdown_mean"):
        v = rec.get(key)
        if is_num(v) and float(v) > 0:
            return float(v)
    return None


def _app_slowdown_p95_val(rec: dict[str, Any]) -> float | None:
    """Extract the P95 slowdown metric for non-bulk workloads."""
    for key in ("rct_slowdown_p95", "fct_slowdown_p95"):
        v = rec.get(key)
        if is_num(v) and float(v) > 0:
            return float(v)
    return None


def _app_p50_val(rec: dict[str, Any]) -> float | None:
    for key in ("rct_slowdown_p50", "fct_slowdown_p50"):
        v = rec.get(key)
        if is_num(v):
            return float(v)
    return None


def _strip_trace_ext(name: str) -> str:
    """Remove `.hd.csv`, `.fd.csv`, or `.csv` suffix case-insensitively."""
    low = name.lower()
    for ext in (".hd.csv", ".fd.csv", ".csv"):
        if low.endswith(ext):
            return name[: -len(ext)]
    return name


def _format_hop_display_name(path_str: str) -> str:
    """Render readable identifier for one hop trace (preserve wireless-hd path for *.hd.csv)."""
    norm = path_str.replace("\\", "/")
    is_hd = norm.lower().endswith(".hd.csv")
    stripped = _strip_trace_ext(norm)
    if is_hd:
        if "/wireless-hd/" in stripped:
            return "wireless-hd/" + stripped.split("/wireless-hd/", 1)[1]
        if stripped.startswith("wireless-hd/"):
            return stripped
        if "/datasets/" in stripped:
            return stripped.split("/datasets/", 1)[1]
        return Path(stripped).name
    return Path(stripped).name


def _format_dataset_name(
    ds_name: str, ds_meta: dict[str, dict[str, Any]] | None = None
) -> str:
    """Format scenario identifier cleanly (e.g. `` `wireless-hd/wifi-hd/a` to `b` ``)."""
    info = (ds_meta or {}).get(ds_name, {})
    sources = info.get("hops") or info.get("sources") or (
        [info["trace"]] if info.get("trace") else []
    )
    if len(sources) > 1:
        return " to ".join(f"`{_format_hop_display_name(str(s))}`" for s in sources)
    if len(sources) == 1 and str(sources[0]).lower().endswith(".hd.csv"):
        return f"`{_format_hop_display_name(str(sources[0]))}`"
    if "_then_" in ds_name and not sources:
        parts = [_strip_trace_ext(p) for p in ds_name.split("_then_") if p]
        if parts:
            return " to ".join(f"`{p}`" for p in parts)
    return f"`{ds_name}`"


def _dataset_label(ds_name: str, ds_meta: dict[str, dict[str, Any]]) -> str:
    """Render readable dataset cell with optional concise description."""
    info = ds_meta.get(ds_name, {})
    title = _format_dataset_name(ds_name, ds_meta)
    desc = str(info.get("description", "")).strip()
    if not desc or (desc.startswith("Hop1:") and " to " in title):
        return title
    short = desc[:48] + ("..." if len(desc) > 48 else "")
    return f"{title}<br><sub>{short}</sub>"


def _render_overall_ranking(
    overall_by_cca: list[dict[str, Any]], workloads: list[str]
) -> list[str]:
    """Render top-level summed leaderboard across all workloads."""
    if not overall_by_cca:
        return []

    sorted_ov = sorted(
        overall_by_cca,
        key=lambda r: (
            -float(r.get("total_score", 0.0)),
            -int(r.get("total_wins", 0)),
            r["cca"],
        ),
    )
    max_total = max((int(r.get("max_score", 0)) for r in sorted_ov), default=0)
    wl_max_map = {}
    for wl in workloads:
        wl_max_map[wl] = max(
            (int(r.get("workload_max_scores", {}).get(wl, 0)) for r in sorted_ov),
            default=0,
        )

    b_tot = pick_best([r.get("total_score") for r in sorted_ov], True)
    b_pct = pick_best([r.get("total_score_pct") for r in sorted_ov], True)
    b_wl = {
        wl: pick_best(
            [r.get("workload_scores", {}).get(wl) for r in sorted_ov], True
        )
        for wl in workloads
    }

    wl_headers = " | ".join(
        f"`{wl}` 得分 (满分 {wl_max_map[wl]}) ↑" for wl in workloads
    )
    wl_align = " | ".join("---:" for _ in workloads)
    lines = [
        f"## 总排名（所有 Workload 得分累加，满分 {max_total} 分）",
        "",
        "计分规则：在每个 `(场景, workload)` 中最优 CCA 得 **`1.00` 分**，其余 CCA 按相对最优效率比得分（`↑` 指标如 `Bulk Norm Power` 取 `val / best`；`↓` 指标如 `Slowdown` 取倒数比 `best / val`）；各 `workload` 累计得分之和即为总分。",
        "",
        f"| 排名 | CCA | 总分 (满分 {max_total}) ↑ | 总得分率 ↑ | {wl_headers} | 总胜场 |",
        f"| :-: | :--- | ---: | ---: | {wl_align} | :-: |",
    ]
    for rank, r in enumerate(sorted_ov, start=1):
        wl_cells = " | ".join(
            fmt_rel(
                r.get("workload_scores", {}).get(wl),
                b_wl[wl],
                digits=2,
                higher_better=True,
                unit="分",
            )
            for wl in workloads
        )
        wins_str = f"{r.get('total_wins', 0)}/{r.get('max_score', max_total)}"
        lines.append(
            "| {rank} | `{cca}` | {tot} | {pct} | {wl_cells} | {wins} |".format(
                rank=rank,
                cca=r["cca"],
                tot=fmt_rel(r.get("total_score"), b_tot, 2, True, "分"),
                pct=fmt_rel(r.get("total_score_pct"), b_pct, 1, True, "%"),
                wl_cells=wl_cells,
                wins=wins_str,
            )
        )
    lines.append("")
    return lines


def _render_workload_rankings(
    workloads: list[str],
    workload_rankings: dict[str, list[dict[str, Any]]],
) -> list[str]:
    """Render one dedicated ranked summary table for each workload."""
    if not workload_rankings:
        return []

    lines = ["## 分 Workload 专项总结排名", ""]
    for wl in workloads:
        entries = workload_rankings.get(wl, [])
        if not entries:
            continue
        entries = sorted(
            entries,
            key=lambda e: (-float(e.get("score", 0.0)), -int(e.get("wins", 0)), e["cca"]),
        )
        max_sc = max((int(e.get("max_score", 0)) for e in entries), default=0)
        b_sc = pick_best([e.get("score") for e in entries], True)
        b_pct = pick_best([e.get("score_pct") for e in entries], True)
        b_qd95 = pick_best([e.get("qdelay_p95_ms") for e in entries], False)
        b_retr = pick_best([e.get("retrans_pct") for e in entries], False)

        if wl == "bulk":
            b_np = pick_best([e.get("norm_power_mean") for e in entries], True)
            b_np95 = pick_best([e.get("norm_power_p95") for e in entries], True)
            b_thr = pick_best([e.get("goodput_mbps") for e in entries], True)
            lines.extend([
                f"### Workload: `bulk` 专项排名（基于 `Norm Power ↑`，满分 {max_sc} 分）",
                "",
                f"| 排名 | CCA | `bulk` 得分 (满分 {max_sc}) ↑ | 得分率 ↑ | Norm Power 均值 ↑ | P95 Norm Power ↑ | 均吞吐 ↑ | P95 排队 ↓ | 均重传率 ↓ | 胜场 |",
                "| :-: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :-: |",
            ])
            for rank, e in enumerate(entries, start=1):
                lines.append(
                    "| {rank} | `{cca}` | {sc} | {pct} | {np} | {np95} | {thr} | {qd95} | {retr} | {wins}/{ds} |".format(
                        rank=rank,
                        cca=e["cca"],
                        sc=fmt_rel(e.get("score"), b_sc, 2, True, "分"),
                        pct=fmt_rel(e.get("score_pct"), b_pct, 1, True, "%"),
                        np=fmt_rel(e.get("norm_power_mean"), b_np, 4, True),
                        np95=fmt_rel(e.get("norm_power_p95"), b_np95, 4, True),
                        thr=fmt_rel(e.get("goodput_mbps"), b_thr, 2, True, " Mbps"),
                        qd95=fmt_rel(e.get("qdelay_p95_ms"), b_qd95, 2, False, " ms"),
                        retr=fmt_rel(e.get("retrans_pct"), b_retr, 2, False, "%", " pp"),
                        wins=e.get("wins", 0),
                        ds=e.get("datasets", max_sc),
                    )
                )
        else:
            b_sd = pick_best([e.get("slowdown_gmean") for e in entries], False)
            b_sd95 = pick_best([e.get("slowdown_p95") for e in entries], False)
            b_thr = pick_best([e.get("goodput_mbps") for e in entries], True)
            lines.extend([
                f"### Workload: `{wl}` 专项排名（基于 `Slowdown ↓` 倒数效率分，满分 {max_sc} 分）",
                "",
                f"| 排名 | CCA | `{wl}` 得分 (满分 {max_sc}) ↑ | 得分率 ↑ | Slowdown (gmean) ↓ | Slowdown P95 ↓ | 均吞吐 ↑ | P95 排队 ↓ | 均重传率 ↓ | 胜场 |",
                "| :-: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :-: |",
            ])
            for rank, e in enumerate(entries, start=1):
                lines.append(
                    "| {rank} | `{cca}` | {sc} | {pct} | {sd} | {sd95} | {thr} | {qd95} | {retr} | {wins}/{ds} |".format(
                        rank=rank,
                        cca=e["cca"],
                        sc=fmt_rel(e.get("score"), b_sc, 2, True, "分"),
                        pct=fmt_rel(e.get("score_pct"), b_pct, 1, True, "%"),
                        sd=fmt_rel(e.get("slowdown_gmean"), b_sd, 2, False, "×"),
                        sd95=fmt_rel(e.get("slowdown_p95"), b_sd95, 2, False, "×"),
                        thr=fmt_rel(e.get("goodput_mbps"), b_thr, 2, True, " Mbps"),
                        qd95=fmt_rel(e.get("qdelay_p95_ms"), b_qd95, 2, False, " ms"),
                        retr=fmt_rel(e.get("retrans_pct"), b_retr, 2, False, "%", " pp"),
                        wins=e.get("wins", 0),
                        ds=e.get("datasets", max_sc),
                    )
                )
        lines.append("")
    return lines


def _render_scenario_matrix(
    title: str,
    subtitle: str,
    datasets_order: list[str],
    ds_meta: dict[str, dict[str, Any]],
    ccas: list[str],
    by_ds_cca: dict[tuple[str, str], dict[str, Any]],
    extractor: Any,
    digits: int,
    higher_better: bool,
    unit: str = "",
    zero_unit: str | None = None,
    show_score: bool = False,
) -> list[str]:
    """Build a Scenario × CCA matrix table bolding best and annotating % delta (+ optional score)."""
    if not any(
        is_num(extractor(by_ds_cca[(ds, c)]))
        for ds in datasets_order
        for c in ccas
        if (ds, c) in by_ds_cca
    ):
        return []

    cca_cols = " | ".join(f"`{c}`" for c in ccas)
    align_cols = " | ".join("---:" for _ in ccas)
    lines = [
        f"### {title}",
        "",
        subtitle,
        "",
        f"| 场景 | {cca_cols} | 最优 CCA |",
        f"| :--- | {align_cols} | :---: |",
    ]

    for ds in datasets_order:
        vals = {
            c: extractor(by_ds_cca[(ds, c)]) if (ds, c) in by_ds_cca else None
            for c in ccas
        }
        best = pick_best(list(vals.values()), higher_better=higher_better)
        winners = [f"`{c}`" for c in ccas if is_best(vals[c], best)]
        win_str = " / ".join(winners) if winners else "-"
        cells = [
            fmt_rel(
                vals[c],
                best,
                digits=digits,
                higher_better=higher_better,
                unit=unit,
                zero_unit=zero_unit,
                show_score=show_score,
            )
            for c in ccas
        ]
        lines.append(
            f"| {_dataset_label(ds, ds_meta)} | {' | '.join(cells)} | {win_str} |"
        )
    lines.append("")
    return lines


def _render_bulk_details(
    datasets_order: list[str],
    ccas: list[str],
    by_ds_cca: dict[tuple[str, str], dict[str, Any]],
    ds_meta: dict[str, dict[str, Any]] | None = None,
) -> list[str]:
    """Render full Bulk metric breakdown grouped by dataset with per-scenario best markers."""
    rows_exist = any((ds, c) in by_ds_cca for ds in datasets_order for c in ccas)
    if not rows_exist:
        return []

    lines = [
        "### Bulk 完整指标明细",
        "",
        "| 场景 | CCA | Goodput ↑ | Util ↑ | Norm Power ↑ | P95 Norm Power ↑ | QDelay P50 ↓ | QDelay P95 ↓ | 重传率 ↓ | RTO | 丢包 (Tail/Pol/Phys/Flush) |",
        "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |",
    ]

    for ds in datasets_order:
        grp = [by_ds_cca[(ds, c)] for c in ccas if (ds, c) in by_ds_cca]
        if not grp:
            continue
        b_tput = pick_best([r.get("goodput_mbps") for r in grp], True)
        b_util = pick_best([r.get("util") for r in grp], True)
        b_npm = pick_best([r.get("norm_power_mean") for r in grp], True)
        b_npp = pick_best([r.get("norm_power_p95") for r in grp], True)
        b_qd50 = pick_best([r.get("qdelay_p50_ms") for r in grp], False)
        b_qd95 = pick_best([r.get("qdelay_p95_ms") for r in grp], False)
        b_retr = pick_best([r.get("retrans_pct") for r in grp], False)

        for r in grp:
            drops = f"{r.get('drop_tail', 0)}/{r.get('drop_policer', 0)}/{r.get('drop_phys', 0)}/{r.get('drop_flush', 0)}"
            rto = r.get("rto_count", 0)
            lines.append(
                "| {ds} | `{cca}` | {tput} | {util} | {npm} | {npp} | {qd50} | {qd95} | {retr} | {rto} | {drops} |".format(
                    ds=_format_dataset_name(ds, ds_meta),
                    cca=r["cca"],
                    tput=fmt_rel(r.get("goodput_mbps"), b_tput, 2, True, " Mbps"),
                    util=fmt_rel(
                        (r["util"] * 100.0) if is_num(r.get("util")) else None,
                        (b_util * 100.0) if b_util is not None else None,
                        1,
                        True,
                        "%",
                    ),
                    npm=fmt_rel(r.get("norm_power_mean"), b_npm, 3, True),
                    npp=fmt_rel(r.get("norm_power_p95"), b_npp, 3, True),
                    qd50=fmt_rel(r.get("qdelay_p50_ms"), b_qd50, 2, False, " ms"),
                    qd95=fmt_rel(r.get("qdelay_p95_ms"), b_qd95, 2, False, " ms"),
                    retr=fmt_rel(r.get("retrans_pct"), b_retr, 2, False, "%", " pp"),
                    rto=rto,
                    drops=drops,
                )
            )
    lines.append("")
    return lines


def _render_app_details(
    workload: str,
    datasets_order: list[str],
    ccas: list[str],
    by_ds_cca: dict[tuple[str, str], dict[str, Any]],
    ds_meta: dict[str, dict[str, Any]] | None = None,
) -> list[str]:
    """Render full App/HTTP2/FCT/RCT metric breakdown grouped by dataset."""
    rows_exist = any((ds, c) in by_ds_cca for ds in datasets_order for c in ccas)
    if not rows_exist:
        return []

    is_fct = workload == "fct"
    sd_label = "Slowdown Mean ↓" if is_fct else "Slowdown gmean ↓"
    has_tls = any(
        is_num(by_ds_cca[(ds, c)].get("tls_hs_p95_ms"))
        for ds in datasets_order
        for c in ccas
        if (ds, c) in by_ds_cca
    )
    if has_tls:
        lines = [
            f"### `{workload}` 完整指标明细",
            "",
            f"| 场景 | CCA | Goodput ↑ | 完成数 n | {sd_label} | Slowdown P50 ↓ | Slowdown P95 ↓ | TLS 握手 P50 ↓ | TLS 握手 P95 ↓ | QDelay P95 ↓ | 重传率 ↓ | 丢包 (Tail/Pol/Phys) |",
            "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |",
        ]
    else:
        lines = [
            f"### `{workload}` 完整指标明细",
            "",
            f"| 场景 | CCA | Goodput ↑ | 完成数 n | {sd_label} | Slowdown P50 ↓ | Slowdown P95 ↓ | QDelay P95 ↓ | 重传率 ↓ | 丢包 (Tail/Pol/Phys) |",
            "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |",
        ]

    for ds in datasets_order:
        grp = [by_ds_cca[(ds, c)] for c in ccas if (ds, c) in by_ds_cca]
        if not grp:
            continue
        b_tput = pick_best([r.get("goodput_mbps") for r in grp], True)
        b_sd = pick_best([_app_slowdown_val(r) for r in grp], False)
        b_sd50 = pick_best([_app_p50_val(r) for r in grp], False)
        b_sd95 = pick_best([_app_slowdown_p95_val(r) for r in grp], False)
        b_hs50 = pick_best([r.get("tls_hs_p50_ms") for r in grp], False) if has_tls else None
        b_hs95 = pick_best([r.get("tls_hs_p95_ms") for r in grp], False) if has_tls else None
        b_qd95 = pick_best([r.get("qdelay_p95_ms") for r in grp], False)
        b_retr = pick_best([r.get("retrans_pct") for r in grp], False)

        for r in grp:
            cnt = r.get("fct_n") if is_fct else r.get("rct_n")
            cnt_str = str(cnt) if cnt is not None else "-"
            drops = f"{r.get('drop_tail', 0)}/{r.get('drop_policer', 0)}/{r.get('drop_phys', 0)}"
            if has_tls:
                lines.append(
                    "| {ds} | `{cca}` | {tput} | {cnt} | {sd} | {sd50} | {sd95} | {hs50} | {hs95} | {qd95} | {retr} | {drops} |".format(
                        ds=_format_dataset_name(ds, ds_meta),
                        cca=r["cca"],
                        tput=fmt_rel(r.get("goodput_mbps"), b_tput, 2, True, " Mbps"),
                        cnt=cnt_str,
                        sd=fmt_rel(_app_slowdown_val(r), b_sd, 2, False, "×"),
                        sd50=fmt_rel(_app_p50_val(r), b_sd50, 2, False, "×"),
                        sd95=fmt_rel(_app_slowdown_p95_val(r), b_sd95, 2, False, "×"),
                        hs50=fmt_rel(r.get("tls_hs_p50_ms"), b_hs50, 2, False, " ms"),
                        hs95=fmt_rel(r.get("tls_hs_p95_ms"), b_hs95, 2, False, " ms"),
                        qd95=fmt_rel(r.get("qdelay_p95_ms"), b_qd95, 2, False, " ms"),
                        retr=fmt_rel(r.get("retrans_pct"), b_retr, 2, False, "%", " pp"),
                        drops=drops,
                    )
                )
            else:
                lines.append(
                    "| {ds} | `{cca}` | {tput} | {cnt} | {sd} | {sd50} | {sd95} | {qd95} | {retr} | {drops} |".format(
                        ds=_format_dataset_name(ds, ds_meta),
                        cca=r["cca"],
                        tput=fmt_rel(r.get("goodput_mbps"), b_tput, 2, True, " Mbps"),
                        cnt=cnt_str,
                        sd=fmt_rel(_app_slowdown_val(r), b_sd, 2, False, "×"),
                        sd50=fmt_rel(_app_p50_val(r), b_sd50, 2, False, "×"),
                        sd95=fmt_rel(_app_slowdown_p95_val(r), b_sd95, 2, False, "×"),
                        qd95=fmt_rel(r.get("qdelay_p95_ms"), b_qd95, 2, False, " ms"),
                        retr=fmt_rel(r.get("retrans_pct"), b_retr, 2, False, "%", " pp"),
                        drops=drops,
                    )
                )
    lines.append("")
    return lines


def _render_multihop_details(
    results: list[dict[str, Any]],
    ds_meta: dict[str, dict[str, Any]] | None = None,
) -> list[str]:
    """Render per-hop breakdown when any dataset spans >1 hop."""
    hop_rows = [r for r in results if int(r.get("hops", 1)) > 1 and r.get("per_hop")]
    if not hop_rows:
        return []
    lines = [
        "### 多跳场景逐跳统计（`per_hop`）",
        "",
        "| 场景 | 负载 | CCA | Hop | 排队 P95 (ms) | Tail Drops | Policer Drops | Phys Drops |",
        "| :--- | :--- | :--- | :-: | ---: | ---: | ---: | ---: |",
    ]
    for r in hop_rows:
        hop_specs = r.get("hop_specs")
        for hp in r["per_hop"]:
            lines.append(
                "| {ds} | `{wl}` | `{cca}` | {hop_cell} | {q95:.2f} | {tail} | {pol} | {phys} |".format(
                    ds=_format_dataset_name(r["dataset"], ds_meta),
                    wl=r["workload"],
                    cca=r["cca"],
                    hop_cell=_format_hop_cell(hp, hop_specs),
                    q95=hp["q95_ms"],
                    tail=hp["tail_drops"],
                    pol=hp["policer_drops"],
                    phys=hp["phys_drops"],
                )
            )
    lines.append("")
    return lines


def _render_takeaways(
    ccas: list[str],
    datasets_order: list[str],
    bulk_by_ds_cca: dict[tuple[str, str], dict[str, Any]],
    app_by_ds_cca: dict[tuple[str, str], dict[str, Any]],
    overall_by_cca: list[dict[str, Any]],
    ds_meta: dict[str, dict[str, Any]] | None = None,
) -> list[str]:
    """Summarize each CCA's strongest and weakest scenarios automatically."""
    ov_map = {row["cca"]: row for row in overall_by_cca}
    lines = ["## 自动优劣势速览（Key Takeaways）", ""]

    for cca in ccas:
        ov = ov_map.get(cca, {})
        tot_sc = ov.get("total_score", 0.0)
        max_sc = ov.get("max_score", 0)
        b_wins = ov.get("bulk_wins", 0)
        b_tot = ov.get("bulk_datasets", 0)
        a_wins = ov.get("app_wins", 0)
        a_tot = ov.get("app_datasets", 0)

        best_lead: tuple[float, str, float, float] | None = None
        worst_lag: tuple[float, str, float, float, str, dict[str, Any]] | None = None

        for ds in datasets_order:
            vals = {
                c: bulk_by_ds_cca[(ds, c)].get("norm_power_mean")
                for c in ccas
                if (ds, c) in bulk_by_ds_cca and is_num(bulk_by_ds_cca[(ds, c)].get("norm_power_mean"))
            }
            if cca not in vals or len(vals) < 2:
                continue
            mine = float(vals[cca])
            others = [(c, float(v)) for c, v in vals.items() if c != cca]
            top_other_c, top_other_v = max(others, key=lambda kv: kv[1])
            best_v = max(mine, top_other_v)
            if mine >= top_other_v and top_other_v > 0:
                lead_pct = ((mine - top_other_v) / top_other_v) * 100.0
                if best_lead is None or lead_pct > best_lead[0]:
                    best_lead = (lead_pct, ds, mine, top_other_v)
            elif best_v > 0:
                lag_pct = ((best_v - mine) / best_v) * 100.0
                if worst_lag is None or lag_pct > worst_lag[0]:
                    worst_lag = (lag_pct, ds, mine, best_v, top_other_c, bulk_by_ds_cca[(ds, cca)])

        parts = [
            f"- **`{cca}`**（总分 `{tot_sc:.2f}/{max_sc}`；Bulk 胜 `{b_wins}/{b_tot}`，App 胜 `{a_wins}/{a_tot}`）："
        ]
        if best_lead is not None:
            parts.append(
                f"最强场景为 {_format_dataset_name(best_lead[1], ds_meta)}（Norm Power **{best_lead[2]:.3f}**，领先第二名 `+{best_lead[0]:.1f}%`）；"
            )
        if worst_lag is not None:
            rec = worst_lag[5]
            parts.append(
                f"最弱场景为 {_format_dataset_name(worst_lag[1], ds_meta)}（Norm Power `{worst_lag[2]:.3f}` vs 最优 `{worst_lag[4]}` 的 `{worst_lag[3]:.3f}`，"
                f"`-{worst_lag[0]:.1f}%`，对应 `goodput={rec.get('goodput_mbps', 0):.2f} Mbps`、`qdelay_p95={rec.get('qdelay_p95_ms', 0):.2f} ms`、`retrans={rec.get('retrans_pct', 0):.2f}%`）。"
            )
        elif app_by_ds_cca:
            worst_app: tuple[float, str, float, float, str] | None = None
            for ds in datasets_order:
                avals = {
                    c: _app_slowdown_val(app_by_ds_cca[(ds, c)])
                    for c in ccas
                    if (ds, c) in app_by_ds_cca
                }
                avals = {c: v for c, v in avals.items() if is_num(v)}
                if cca not in avals or len(avals) < 2:
                    continue
                mine_a = float(avals[cca])
                best_a_c, best_a_v = min(avals.items(), key=lambda kv: kv[1])
                if best_a_c != cca and best_a_v > 0:
                    lag_pct = ((mine_a - best_a_v) / best_a_v) * 100.0
                    if worst_app is None or lag_pct > worst_app[0]:
                        worst_app = (lag_pct, ds, mine_a, best_a_v, best_a_c)
            if worst_app is not None:
                parts.append(
                    f"App 端短板在 {_format_dataset_name(worst_app[1], ds_meta)}（Slowdown `{worst_app[2]:.2f}×` vs `{worst_app[4]}` 的 `{worst_app[3]:.2f}×`，`+{worst_app[0]:.1f}%`）。"
                )
        lines.append("".join(parts))

    lines.append("")
    return lines


def _format_hop_cell(hp: dict[str, Any], hop_specs: list[dict[str, Any]] | None) -> str:
    """Format hop index cell with trace basename and HD/FD tier when available."""
    hop_idx = hp["hop"]
    if hop_specs:
        for spec in hop_specs:
            if spec.get("hop") == hop_idx:
                fname = spec.get("file", "")
                htype = spec.get("type", "")
                if fname and htype:
                    return f"{hop_idx} (`{fname}` · {htype})"
                if fname:
                    return f"{hop_idx} (`{fname}`)"
    return str(hop_idx)


def generate_markdown_report(payload: dict[str, Any]) -> str:
    """Render a full human-readable Markdown benchmark report from a summary.json payload."""
    config = payload.get("config", {})
    sim_params = config.get("sim_params", {})
    ccas: list[str] = list(config.get("ccas", []))
    workloads: list[str] = list(config.get("workloads", []))
    datasets_cfg: list[dict[str, Any]] = list(config.get("datasets", []))
    overall_by_cca: list[dict[str, Any]] = list(payload.get("overall_by_cca", []))
    workload_rankings: dict[str, list[dict[str, Any]]] = dict(payload.get("workload_rankings", {}))
    results: list[dict[str, Any]] = list(payload.get("results", []))

    if not ccas:
        ccas = list(dict.fromkeys(r["cca"] for r in results))
    if not workloads:
        workloads = list(dict.fromkeys(r["workload"] for r in results))

    ds_meta: dict[str, dict[str, Any]] = {
        d["name"]: dict(d) for d in datasets_cfg if "name" in d
    }
    datasets_order: list[str] = [d["name"] for d in datasets_cfg if "name" in d]
    for r in results:
        ds_n = r["dataset"]
        if ds_n not in datasets_order:
            datasets_order.append(ds_n)
        meta_entry = ds_meta.setdefault(ds_n, {"name": ds_n})
        if r.get("sources") and not any(
            meta_entry.get(k) for k in ("hops", "sources", "trace")
        ):
            meta_entry["sources"] = r["sources"]

    repeats = int(sim_params.get("repeats", 1))
    phases = ", ".join(f"{(i - 1) / repeats:.2f}" for i in range(1, max(1, repeats) + 1))

    lines: list[str] = [
        "# bench-for-ccas 拥塞控制仿真对比报告",
        "",
        f"- **生成时间**: `{payload.get('generated_at', '-')}`",
    ]
    ds_group = str(config.get("dataset_group", "")).strip()
    if ds_group:
        lines.append(f"- **数据集分组**: `{ds_group}`")
    engines = list(dict.fromkeys(str(r["wireless_engine"]) for r in results if r.get("wireless_engine")))
    if engines:
        lines.append(f"- **无线仿真引擎**: {', '.join(f'`{e}`' for e in engines)}")
    lines.extend([
        f"- **对比算法**: {', '.join(f'`{c}`' for c in ccas)}",
        f"- **测试负载**: {', '.join(f'`{w}`' for w in workloads)}",
        f"- **测试数据集**: `{len(datasets_order)}` 组（每组重复 `{repeats}` 次，周期相位 `phaseFrac = {phases}`）",
        f"- **窗口参数**: `bulk/fct = {sim_params.get('duration_s', '-')}` s，`http2 = {sim_params.get('http2_duration_s', '-')}` s，`warmup = {sim_params.get('warmup_s', '-')}` s",
        "",
        "> **读表说明**：同一场景（同行或同组内）各项指标的最优结果均**加粗并标注 `(best)`**；其余算法旁括号内给出相对最优基准的**百分比差异**（若最优基准为 `0.00` 则直接显示绝对差值以免除零）。",
        "",
    ])

    # 1. Summed Overall Ranking
    lines.extend(_render_overall_ranking(overall_by_cca, workloads))

    # 2. Dedicated Per-Workload Rankings
    lines.extend(_render_workload_rankings(workloads, workload_rankings))

    # Index results per workload
    by_wl: dict[str, dict[tuple[str, str], dict[str, Any]]] = {}
    for r in results:
        by_wl.setdefault(r["workload"], {})[(r["dataset"], r["cca"])] = r

    # 3. Horizontal Scenario × CCA Matrices
    lines.extend(["## 分场景横向对比矩阵（以同场景最优为基准）", ""])
    bulk_map = by_wl.get("bulk", {})
    if bulk_map:
        lines.extend(
            _render_scenario_matrix(
                title="Bulk — 归一化 Power 均值（`Norm Power ↑` 与单场景得分）",
                subtitle=r"衡量 $\mathrm{Util} \cdot \frac{\mathrm{RTT}_{\mathrm{base}}}{\mathrm{RTT}_{\mathrm{base}} + \bar{d}_q}$（越大越好），单场景得分 = `val / best`（满分 `1.00` 分）。",
                datasets_order=datasets_order,
                ds_meta=ds_meta,
                ccas=ccas,
                by_ds_cca=bulk_map,
                extractor=lambda r: r.get("norm_power_mean"),
                digits=3,
                higher_better=True,
                show_score=True,
            )
        )
        lines.extend(
            _render_scenario_matrix(
                title="Bulk — 端到端 P95 排队时延（`e2e_qdelay P95 ↓`）",
                subtitle="纯队列滞留耗时（不含基础传播时延与丢包重传等待，越小越好）。",
                datasets_order=datasets_order,
                ds_meta=ds_meta,
                ccas=ccas,
                by_ds_cca=bulk_map,
                extractor=lambda r: r.get("qdelay_p95_ms"),
                digits=2,
                higher_better=False,
                unit=" ms",
            )
        )

    primary_app_map: dict[tuple[str, str], dict[str, Any]] = {}
    for wl in workloads:
        if wl == "bulk":
            continue
        wl_map = by_wl.get(wl, {})
        if not primary_app_map:
            primary_app_map = wl_map
        lines.extend(
            _render_scenario_matrix(
                title=f"`{wl}` — 完成时间膨胀比（`Slowdown ↓` 与单场景得分）",
                subtitle="应用层完成耗时相对无竞争理论最短耗时的倍数（越小越好），单场景得分 = `best / val`（即相对完成速度比，满分 `1.00` 分）。",
                datasets_order=datasets_order,
                ds_meta=ds_meta,
                ccas=ccas,
                by_ds_cca=wl_map,
                extractor=_app_slowdown_val,
                digits=2,
                higher_better=False,
                unit="×",
                show_score=True,
            )
        )

    # 4. Key Takeaways
    lines.extend(_render_takeaways(ccas, datasets_order, bulk_map, primary_app_map, overall_by_cca, ds_meta))

    # 5. Detailed Tables
    lines.extend(["## 分场景完整指标明细", ""])
    if bulk_map:
        lines.extend(_render_bulk_details(datasets_order, ccas, bulk_map, ds_meta))
    for wl in workloads:
        if wl == "bulk":
            continue
        wl_map = by_wl.get(wl, {})
        if wl_map:
            lines.extend(_render_app_details(wl, datasets_order, ccas, wl_map, ds_meta))
    lines.extend(_render_multihop_details(results, ds_meta))

    return "\n".join(lines)


def write_markdown_report(payload: dict[str, Any], md_path: Path) -> None:
    """Generate and write formatted Markdown summary to `md_path`."""
    md_text = generate_markdown_report(payload)
    md_path.parent.mkdir(parents=True, exist_ok=True)
    md_path.write_text(md_text, encoding="utf-8")
