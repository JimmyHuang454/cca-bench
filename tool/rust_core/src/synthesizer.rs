//! Synthesizers transforming raw bidirectional UDP probe logs and radio telemetry into:
//! 1. Full-Duplex 6-column `Lines` CSV (`*.fd.csv`):
//!    `time_ms,dir,speed,delay_ms,queue_capability,comment`
//!    Implementing the 5-step de-aliasing pipeline from `plan.md`:
//!    (1) NTP asymmetric OWD decomposition + RTT_min self-check + lower-envelope drift removal
//!    (2) Byte-equivalent dynamic queue inversion & Policer (`queue_capability = 0`) detection
//!    (3) 25 ms sliding-window standing queue stripping (preserving 0.5 ms per-packet micro-stalls)
//!    (4) 3-way loss differential separation (FIFO vs Policer vs AQM using p_sat vs p_drain)
//!    (5) Micro-drain speed mask carry-forward & change-driven U/D/B compression
//! 2. Half-Duplex 17-column Wireless Mobility CSV (`*.hd.csv`):
//!    `time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment`
//!    Supporting multi-window TDD-Probing calibration, 4-tier busy_load fusion (CCA > QBSS > GW_PROBE > RSRQ),
//!    elastic grab-share `bg_mode` inference, and gateway-probe `ap_qdisc` (`FIFO`/`FQ`) detection.

use crate::proto::{
    ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE, PKT_INIT_FLOOR_PROBE, PKT_LIGHT_TRAIN,
    PKT_SATURATION_DATA, PKT_TDD_CONCURRENT, PKT_TDD_DL, PKT_TDD_UL,
};
use std::collections::BTreeMap;

#[derive(Debug, Clone, PartialEq)]
pub struct V2Batch {
    pub count: u32,
    /// None = continue last_valid_delay (renders as `""`);
    /// Some(-1.0) = drop slot (renders as `"-1"`);
    /// Some(d >= 0.0) = explicit one-way delay in ms.
    pub delay_ms: Option<f64>,
}

#[derive(Debug, Clone, Default)]
pub struct DirectionTick {
    pub batches: Vec<V2Batch>,
    pub queue_packets: Option<u32>,
}

#[derive(Debug, Clone)]
pub struct SynthesisSummary {
    pub duration_ms: u64,
    pub avg_up_pkts_per_ms: f64,
    pub avg_down_pkts_per_ms: f64,
    pub base_up_delay_ms: f64,
    pub base_down_delay_ms: f64,
    pub est_up_queue_packets: u32,
    pub est_down_queue_packets: u32,
    pub up_non_congestion_drops: u32,
    pub down_non_congestion_drops: u32,
    pub total_csv_rows: usize,
    /// |d_ntp_up + d_ntp_down - RTT_min| self-check discrepancy in ms (0 when unsynced).
    pub clock_self_check_diff_ms: f64,
}

#[derive(Debug, Clone)]
pub struct SynthesisOutput {
    pub csv_text: String,
    pub summary: SynthesisSummary,
}

#[derive(Debug, Clone)]
struct AnalyzedDirection {
    ticks: BTreeMap<u64, DirectionTick>,
    init_delay_ms: f64,
    init_queue_pkts: u32,
    avg_pkts_per_ms: f64,
    non_congestion_drops: u32,
}

fn is_light_probe_type(pkt_type: u8) -> bool {
    pkt_type == PKT_DRAIN_DELAY_PROBE || pkt_type == PKT_INIT_FLOOR_PROBE
}

/// Extract clean minimum RTT (in ms) from floor/drain probes first, falling back to all packets.
fn extract_min_rtt_ms(up_records: &[RawPacketRecord], down_records: &[RawPacketRecord]) -> f64 {
    let mut light_min_us = u64::MAX;
    let mut any_min_us = u64::MAX;
    for r in up_records.iter().chain(down_records.iter()) {
        if r.rtt_echo_us > 100 && r.rtt_echo_us < 2_000_000 {
            any_min_us = any_min_us.min(r.rtt_echo_us);
            if is_light_probe_type(r.pkt_type) {
                light_min_us = light_min_us.min(r.rtt_echo_us);
            }
        }
    }
    let chosen = if light_min_us != u64::MAX {
        light_min_us
    } else {
        any_min_us
    };
    if chosen != u64::MAX {
        ((chosen as f64) / 1000.0).clamp(1.0, 1000.0)
    } else {
        20.0
    }
}

/// Compute raw minimum OWD `(rx_us - tx_us) / 1000.0` over light probes (fallback all packets).
fn extract_raw_min_owd_ms(records: &[RawPacketRecord]) -> Option<f64> {
    if records.is_empty() {
        return None;
    }
    let mut light_min = f64::INFINITY;
    let mut any_min = f64::INFINITY;
    for r in records {
        let diff_ms = ((r.rx_us as i128 - r.tx_us as i128) as f64) / 1000.0;
        if diff_ms.is_finite() {
            any_min = any_min.min(diff_ms);
            if is_light_probe_type(r.pkt_type) {
                light_min = light_min.min(diff_ms);
            }
        }
    }
    let val = if light_min.is_finite() {
        light_min
    } else {
        any_min
    };
    if val.is_finite() {
        Some(val)
    } else {
        None
    }
}

/// Resolve asymmetric `(base_up_ms, base_down_ms, self_check_diff_ms)` using `plan.md` Step 1:
/// - When `clock_synced == true`, uses NTP-compensated OWD minimums and normalizes proportionally
///   against `RTT_min` so `base_up + base_down == RTT_min` and both stay strictly positive.
/// - Falls back gracefully to `RTT_min / 2` when unsynced or when NTP self-check diverges.
fn resolve_asymmetric_base_owd_ms(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    clock_synced: bool,
) -> (f64, f64, f64) {
    let rtt_min = extract_min_rtt_ms(up_records, down_records);
    let sym = ((rtt_min * 0.5) * 10.0).round() / 10.0;

    if !clock_synced {
        return (sym.max(0.5), sym.max(0.5), 0.0);
    }

    let (Some(d_up), Some(d_down)) = (
        extract_raw_min_owd_ms(up_records),
        extract_raw_min_owd_ms(down_records),
    ) else {
        return (sym.max(0.5), sym.max(0.5), 0.0);
    };

    let sum = d_up + d_down;
    let diff = (sum - rtt_min).abs();
    let max_tol = (rtt_min * 0.5).max(5.0);

    if d_up > 0.2 && d_down > 0.2 && sum > 0.4 && diff <= max_tol {
        let base_up = (rtt_min * (d_up / sum)).clamp(0.5, (rtt_min - 0.5).max(0.5));
        let base_down = (rtt_min - base_up).max(0.5);
        (
            (base_up * 10.0).round() / 10.0,
            (base_down * 10.0).round() / 10.0,
            (diff * 100.0).round() / 100.0,
        )
    } else {
        (sym.max(0.5), sym.max(0.5), (diff * 100.0).round() / 100.0)
    }
}

/// Remove linear clock offset & residual skew between sender `tx_us` and receiver `rx_us`,
/// returning calibrated one-way transit times `d_i >= base_one_way_ms` for every record.
fn calibrate_one_way_delays_with_base_ms(
    records: &[RawPacketRecord],
    override_base_ms: Option<f64>,
) -> (Vec<f64>, f64) {
    if records.is_empty() {
        return (Vec::new(), override_base_ms.unwrap_or(10.0));
    }

    let base_one_way_ms = if let Some(b) = override_base_ms {
        b.clamp(0.5, 500.0)
    } else {
        let mut min_rtt_us = u64::MAX;
        for r in records {
            if r.rtt_echo_us > 100 && r.rtt_echo_us < 2_000_000 {
                min_rtt_us = min_rtt_us.min(r.rtt_echo_us);
            }
        }
        if min_rtt_us != u64::MAX {
            ((min_rtt_us as f64) / 2000.0).clamp(0.5, 500.0)
        } else {
            10.0
        }
    };

    let t0_tx = records[0].tx_us as f64;
    let mut raw_points: Vec<(f64, f64)> = Vec::with_capacity(records.len());
    for r in records {
        let x_s = ((r.tx_us as f64) - t0_tx) / 1_000_000.0;
        let y_ms = ((r.rx_us as i128 - r.tx_us as i128) as f64) / 1000.0;
        raw_points.push((x_s, y_ms));
    }

    // Build lower-envelope anchor points across 1-second buckets to estimate linear residual clock skew.
    let mut bucket_mins: BTreeMap<i64, (f64, f64)> = BTreeMap::new();
    for &(x_s, y_ms) in &raw_points {
        let b = (x_s.floor() as i64).max(0);
        bucket_mins
            .entry(b)
            .and_modify(|cur| {
                if y_ms < cur.1 {
                    *cur = (x_s, y_ms);
                }
            })
            .or_insert((x_s, y_ms));
    }

    let anchors: Vec<(f64, f64)> = bucket_mins.into_values().collect();
    let (slope, intercept) = if anchors.len() >= 2 {
        // Compute robust pairwise median slope over lower-envelope anchors when >= 3 buckets,
        // else endpoint slope (clamped within +/- 5 ms/s).
        let s = if anchors.len() >= 3 {
            let mut slopes = Vec::new();
            for i in 0..anchors.len() {
                for j in (i + 1)..anchors.len() {
                    let dx = anchors[j].0 - anchors[i].0;
                    if dx > 0.2 {
                        let cand = ((anchors[j].1 - anchors[i].1) / dx).clamp(-5.0, 5.0);
                        slopes.push(cand);
                    }
                }
            }
            if slopes.is_empty() {
                0.0
            } else {
                slopes.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
                slopes[slopes.len() / 2]
            }
        } else {
            let first = anchors[0];
            let last = anchors[anchors.len() - 1];
            let dx = last.0 - first.0;
            if dx > 0.2 {
                ((last.1 - first.1) / dx).clamp(-5.0, 5.0)
            } else {
                0.0
            }
        };
        let min_res = anchors
            .iter()
            .map(|&(x, y)| y - s * x)
            .fold(f64::INFINITY, f64::min);
        (s, min_res)
    } else {
        (0.0, raw_points[0].1)
    };

    let mut delays = Vec::with_capacity(records.len());
    for (x_s, y_ms) in raw_points {
        let excess_ms = (y_ms - (slope * x_s + intercept)).max(0.0);
        delays.push(base_one_way_ms + excess_ms);
    }
    (delays, (base_one_way_ms * 10.0).round() / 10.0)
}

fn calibrate_one_way_delays_ms(records: &[RawPacketRecord]) -> (Vec<f64>, f64) {
    calibrate_one_way_delays_with_base_ms(records, None)
}

fn analyze_direction(
    records: &[RawPacketRecord],
    duration_ms: u64,
    override_base_ms: Option<f64>,
) -> AnalyzedDirection {
    let dur = duration_ms.max(100);
    if records.is_empty() {
        let init_d = override_base_ms.unwrap_or(10.0);
        let mut ticks = BTreeMap::new();
        ticks.insert(
            0,
            DirectionTick {
                batches: vec![V2Batch {
                    count: 1,
                    delay_ms: Some(init_d),
                }],
                queue_packets: Some(200),
            },
        );
        return AnalyzedDirection {
            ticks,
            init_delay_ms: init_d,
            init_queue_pkts: 200,
            avg_pkts_per_ms: 1.0,
            non_congestion_drops: 0,
        };
    }

    let mut sorted = records.to_vec();
    sorted.sort_by_key(|r| (r.rx_us, r.seq));
    let (one_way_ms, base_delay_ms) =
        calibrate_one_way_delays_with_base_ms(&sorted, override_base_ms);
    let rx_start_us = sorted[0].rx_us;

    // Step 2: Per-cycle (2000 ms) byte-equivalent delivery rate, Policer / AQM / FIFO classification,
    // and dynamic queue inversion via Little's Law.
    const CYCLE_MS: u64 = 2000;
    struct CycleStats {
        min_d: f64,
        max_d: f64,
        sat_pkts: u32,
        sat_wire_bytes: u64,
        sat_missing: u32,
        drain_pkts: u32,
        drain_missing: u32,
        min_ms: u64,
        max_ms: u64,
    }
    let mut cycle_map: BTreeMap<u64, CycleStats> = BTreeMap::new();
    let mut prev_seq_scan: Option<u32> = None;

    for (idx, r) in sorted.iter().enumerate() {
        let rel_ms = ((r.rx_us.saturating_sub(rx_start_us)) / 1000).min(dur - 1);
        let c_idx = rel_ms / CYCLE_MS;
        let d = one_way_ms[idx];
        let entry = cycle_map.entry(c_idx).or_insert(CycleStats {
            min_d: d,
            max_d: d,
            sat_pkts: 0,
            sat_wire_bytes: 0,
            sat_missing: 0,
            drain_pkts: 0,
            drain_missing: 0,
            min_ms: rel_ms,
            max_ms: rel_ms,
        });
        entry.min_d = entry.min_d.min(d);
        entry.max_d = entry.max_d.max(d);
        entry.min_ms = entry.min_ms.min(rel_ms);
        entry.max_ms = entry.max_ms.max(rel_ms);

        let gap = prev_seq_scan
            .map(|ps| {
                if r.seq > ps + 1 {
                    (r.seq - ps - 1).min(64)
                } else {
                    0
                }
            })
            .unwrap_or(0);
        prev_seq_scan = Some(r.seq);

        if r.pkt_type == PKT_SATURATION_DATA {
            entry.sat_pkts += 1;
            entry.sat_wire_bytes += (r.size_bytes as u64) + 28; // IPv4 + UDP header overhead
            entry.sat_missing += gap;
        } else if is_light_probe_type(r.pkt_type) {
            entry.drain_pkts += 1;
            entry.drain_missing += gap;
        }
    }

    let mut cycle_queues: BTreeMap<u64, u32> = BTreeMap::new();
    let mut cycle_base_d: BTreeMap<u64, f64> = BTreeMap::new();
    let mut cycle_max_qdelay: BTreeMap<u64, f64> = BTreeMap::new();
    let mut cycle_is_policer_or_aqm: BTreeMap<u64, bool> = BTreeMap::new();

    for (&c_idx, st) in &cycle_map {
        let span_ms = (st.max_ms.saturating_sub(st.min_ms)).max(1) as f64;
        // Byte-equivalent 1500 B packet rate (handles PPPoE 1464 B / 1400 B / 1200 B PMTU accurately)
        let equiv_1500_pkts = (st.sat_wire_bytes as f64) / 1500.0;
        let rate_pkts_per_ms = (equiv_1500_pkts / span_ms).max(0.2);
        let max_qd = (st.max_d - st.min_d).max(0.0);

        let p_sat = if st.sat_pkts + st.sat_missing > 0 {
            (st.sat_missing as f64) / ((st.sat_pkts + st.sat_missing) as f64)
        } else {
            0.0
        };
        let p_drain = if st.drain_pkts + st.drain_missing > 0 {
            (st.drain_missing as f64) / ((st.drain_pkts + st.drain_missing) as f64)
        } else {
            0.0
        };

        // Policer identification (plan.md Step 2):
        // Flat near-zero queue (< 3 ms) while saturation loss is much higher than drain loss
        let is_policer =
            max_qd < 3.0 && st.sat_pkts >= 10 && p_sat >= 0.05 && p_sat > (p_drain * 3.0 + 0.03);
        // AQM / FQ-CoDel identification:
        // Low controlled queue (3..20 ms) while saturation loss >> drain loss
        let is_aqm = !is_policer
            && (3.0..=20.0).contains(&max_qd)
            && st.sat_pkts >= 10
            && p_sat >= 0.03
            && p_sat > (p_drain * 4.0 + 0.02);

        let est_q = if is_policer {
            0u32
        } else if max_qd > 2.0 {
            ((max_qd * rate_pkts_per_ms).round() as u32).clamp(32, 4000)
        } else {
            ((rate_pkts_per_ms * 40.0).round() as u32).clamp(64, 2000)
        };
        cycle_queues.insert(c_idx, est_q);
        cycle_base_d.insert(c_idx, (st.min_d * 10.0).round() / 10.0);
        cycle_max_qdelay.insert(c_idx, max_qd);
        cycle_is_policer_or_aqm.insert(c_idx, is_policer || is_aqm);
    }

    let init_queue_pkts = cycle_queues.values().next().copied().unwrap_or(250);

    // Steps 3 & 4: 25 ms sliding-window standing queue stripping + 3-way loss differential separation
    let mut ticks: BTreeMap<u64, DirectionTick> = BTreeMap::new();
    let mut prev_seq: Option<u32> = None;
    let mut total_sat_wire_bytes = 0u64;
    let mut non_congestion_drops = 0u32;
    let mut recent_delays: Vec<(u64, f64)> = Vec::new();
    let mut light_probe_ms: std::collections::BTreeSet<u64> = std::collections::BTreeSet::new();

    for (idx, r) in sorted.iter().enumerate() {
        let rel_ms = ((r.rx_us.saturating_sub(rx_start_us)) / 1000).min(dur - 1);
        let c_idx = rel_ms / CYCLE_MS;
        let d_raw = one_way_ms[idx];
        let c_base = cycle_base_d.get(&c_idx).copied().unwrap_or(base_delay_ms);
        let c_max_qd = cycle_max_qdelay.get(&c_idx).copied().unwrap_or(10.0);
        let policer_or_aqm = cycle_is_policer_or_aqm.get(&c_idx).copied().unwrap_or(false);

        while !recent_delays.is_empty() && rel_ms.saturating_sub(recent_delays[0].0) > 25 {
            recent_delays.remove(0);
        }
        recent_delays.push((rel_ms, d_raw));
        let local_standing_min = recent_delays
            .iter()
            .map(|x| x.1)
            .fold(d_raw, f64::min);

        let micro_stall = (d_raw - local_standing_min).max(0.0);
        let eff_pkt_delay = ((c_base + micro_stall) * 2.0).round() / 2.0; // 0.5 ms precision

        if r.pkt_type != PKT_SATURATION_DATA && !is_light_probe_type(r.pkt_type) {
            continue;
        }
        if is_light_probe_type(r.pkt_type) {
            light_probe_ms.insert(rel_ms);
        }

        // Sequence gap -> 3-way loss differential separation (FIFO vs Policer vs AQM)
        if let Some(p_seq) = prev_seq {
            if r.seq > p_seq + 1 {
                let gap = (r.seq - p_seq - 1).min(8);
                let standing_qd = (local_standing_min - c_base).max(0.0);
                let is_non_congestion = if policer_or_aqm {
                    // For Policer or AQM: filter ALL saturation-phase drops; only keep light-load drops!
                    is_light_probe_type(r.pkt_type)
                } else {
                    // Standard FIFO tail-drop: low queue or drain probe -> random physical drop (-1)
                    is_light_probe_type(r.pkt_type)
                        || standing_qd <= (0.45 * c_max_qd).max(3.0)
                };
                if is_non_congestion {
                    non_congestion_drops += gap;
                    let tick_entry = ticks.entry(rel_ms).or_default();
                    tick_entry.batches.push(V2Batch {
                        count: gap,
                        delay_ms: Some(-1.0),
                    });
                }
            }
        }
        prev_seq = Some(r.seq);

        if r.pkt_type == PKT_SATURATION_DATA {
            total_sat_wire_bytes += (r.size_bytes as u64) + 28;
            let tick_entry = ticks.entry(rel_ms).or_default();
            if let Some(last_b) = tick_entry.batches.last_mut() {
                if last_b.delay_ms == Some(eff_pkt_delay) {
                    last_b.count += 1;
                    continue;
                }
            }
            tick_entry.batches.push(V2Batch {
                count: 1,
                delay_ms: Some(eff_pkt_delay),
            });
        }
    }

    // Attach dynamic queue updates at cycle boundaries whenever queue changes by >= 15% (or switches to/from 0).
    let mut last_q = init_queue_pkts;
    for (&c_idx, &q_val) in &cycle_queues {
        let t_cycle = (c_idx * CYCLE_MS).min(dur - 1);
        if t_cycle == 0 {
            ticks.entry(0).or_default().queue_packets = Some(q_val);
            last_q = q_val;
        } else {
            let switched_policer = (q_val == 0) != (last_q == 0);
            let diff = (q_val as i64 - last_q as i64).unsigned_abs() as f64;
            if switched_policer || diff / (last_q.max(1) as f64) >= 0.15 {
                let entry = ticks.entry(t_cycle).or_default();
                entry.queue_packets = Some(q_val);
                last_q = q_val;
            }
        }
    }

    // Ensure t = 0 exists and carries valid initial normal batch & queue
    let avg_pkts_per_ms = ((total_sat_wire_bytes as f64 / 1500.0) / (dur as f64)).max(1.0);
    let init_cap_default = (avg_pkts_per_ms.round() as u32).max(1);
    let t0 = ticks.entry(0).or_default();
    if t0.queue_packets.is_none() {
        t0.queue_packets = Some(init_queue_pkts);
    }
    if t0.batches.is_empty() || t0.batches.iter().all(|b| b.delay_ms == Some(-1.0)) {
        t0.batches.insert(
            0,
            V2Batch {
                count: init_cap_default,
                delay_ms: Some(base_delay_ms),
            },
        );
    }

    // Step 5: Micro-drain speed mask carry-forward (only emit `speed = 0` for genuine saturation outages)
    let active_times: Vec<u64> = ticks.keys().copied().collect();
    for (i, &t_act) in active_times.iter().enumerate() {
        let next_t = active_times.get(i + 1).copied().unwrap_or(dur);
        let has_normal = ticks[&t_act]
            .batches
            .iter()
            .any(|b| b.delay_ms != Some(-1.0) && b.count > 0);
        let phase = (t_act + 1) % CYCLE_MS;
        let in_floor_or_drain =
            (t_act + 1) <= 210 || phase >= 1650 || light_probe_ms.contains(&(t_act + 1));
        let gap_ms = next_t.saturating_sub(t_act);
        let spans_light_probe = light_probe_ms
            .range((t_act + 1)..next_t)
            .next()
            .is_some();
        if has_normal
            && next_t > t_act + 1
            && gap_ms >= 3
            && !in_floor_or_drain
            && !spans_light_probe
            && active_times.len() > 4
        {
            ticks.entry(t_act + 1).or_insert_with(|| DirectionTick {
                batches: vec![V2Batch {
                    count: 0,
                    delay_ms: None,
                }],
                queue_packets: None,
            });
        }
    }

    // Empty-delay carry-forward compression (`-1` never overwrites remembered_delay)
    let mut remembered_delay: Option<f64> = None;
    for (&t, tick) in ticks.iter_mut() {
        for b in &mut tick.batches {
            if let Some(d) = b.delay_ms {
                if d < 0.0 {
                    continue;
                }
                if t > 0 && remembered_delay == Some(d) {
                    b.delay_ms = None;
                } else {
                    remembered_delay = Some(d);
                }
            }
        }
    }

    AnalyzedDirection {
        ticks,
        init_delay_ms: base_delay_ms,
        init_queue_pkts,
        avg_pkts_per_ms,
        non_congestion_drops,
    }
}

fn fmt_delay_opt(d: Option<f64>) -> String {
    match d {
        None => String::new(),
        Some(v) if v < 0.0 => "-1".to_string(),
        Some(v) => {
            if (v - v.round()).abs() < 1e-6 {
                format!("{}", v.round() as i64)
            } else {
                format!("{:.2}", v)
                    .trim_end_matches('0')
                    .trim_end_matches('.')
                    .to_string()
            }
        }
    }
}

fn csv_escape(s: &str) -> String {
    if s.contains(',') || s.contains('"') || s.contains('\n') {
        format!("\"{}\"", s.replace('"', "\"\""))
    } else {
        s.to_string()
    }
}

/// Synthesize a standard 6-column Full-Duplex `Lines` CSV (`*.fd.csv`) without NTP sync (symmetric fallback).
pub fn synthesize_lines_v2(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    notes: &[ContextNote],
    duration_ms: u64,
) -> SynthesisOutput {
    synthesize_lines_v2_with_sync(up_records, down_records, notes, duration_ms, false)
}

/// Synthesize a standard 6-column Full-Duplex `Lines` CSV (`*.fd.csv`):
/// `time_ms,dir,speed,delay_ms,queue_capability,comment`
pub fn synthesize_lines_v2_with_sync(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    notes: &[ContextNote],
    duration_ms: u64,
    clock_synced: bool,
) -> SynthesisOutput {
    let end_ms = duration_ms.max(100);
    let (base_up_ms, base_down_ms, self_check_diff_ms) =
        resolve_asymmetric_base_owd_ms(up_records, down_records, clock_synced);

    let up = analyze_direction(up_records, end_ms, Some(base_up_ms));
    let down = analyze_direction(down_records, end_ms, Some(base_down_ms));

    let mut note_map: BTreeMap<u64, String> = BTreeMap::new();
    for n in notes {
        let t = n.time_ms.min(end_ms);
        note_map
            .entry(t)
            .and_modify(|cur| {
                cur.push_str(" | ");
                cur.push_str(&n.note);
            })
            .or_insert_with(|| n.note.clone());
    }

    let mut all_times: Vec<u64> = up
        .ticks
        .keys()
        .chain(down.ticks.keys())
        .chain(note_map.keys())
        .copied()
        .filter(|&t| t < end_ms)
        .collect();
    all_times.sort_unstable();
    all_times.dedup();

    let mut lines: Vec<String> = Vec::new();
    lines.push("time_ms,dir,speed,delay_ms,queue_capability,comment".to_string());

    let mut total_rows = 0usize;
    let mut prev_up_speed: Option<u32> = None;
    let mut prev_down_speed: Option<u32> = None;

    for t in all_times {
        let up_tick = up.ticks.get(&t);
        let down_tick = down.ticks.get(&t);
        let mut pending_comment = note_map.get(&t).cloned();

        // Helper to emit rows for one direction (`U` or `D`) with redundant steady-row skipping
        let emit_dir = |dir_label: &str,
                        tick: Option<&DirectionTick>,
                        prev_speed: &mut Option<u32>,
                        cmt: &mut Option<String>,
                        lines: &mut Vec<String>,
                        total_rows: &mut usize| {
            let Some(tk) = tick else {
                return;
            };
            let q_opt = tk.queue_packets;
            if tk.batches.is_empty() {
                if q_opt.is_some() || cmt.is_some() {
                    let q_s = q_opt.map(|q| q.to_string()).unwrap_or_default();
                    let c_s = cmt.take().map(|s| csv_escape(&s)).unwrap_or_default();
                    lines.push(format!("{t},{dir_label},,,{q_s},{c_s}"));
                    *total_rows += 1;
                }
                return;
            }
            // Skip redundant single-batch unchanged rows after t=0 unless queue or comment present
            if t > 0
                && tk.batches.len() == 1
                && q_opt.is_none()
                && cmt.is_none()
                && tk.batches[0].delay_ms.is_none()
                && *prev_speed == Some(tk.batches[0].count)
            {
                return;
            }

            let mut normal_sum = 0u32;
            let mut saw_normal = false;
            for (idx, b) in tk.batches.iter().enumerate() {
                let speed_s = if t > 0
                    && tk.batches.len() == 1
                    && b.delay_ms != Some(-1.0)
                    && *prev_speed == Some(b.count)
                {
                    String::new()
                } else {
                    b.count.to_string()
                };
                if b.delay_ms != Some(-1.0) {
                    normal_sum = normal_sum.saturating_add(b.count);
                    saw_normal = true;
                }
                let delay_s = fmt_delay_opt(b.delay_ms);
                let q_s = if idx == 0 {
                    q_opt.map(|q| q.to_string()).unwrap_or_default()
                } else {
                    String::new()
                };
                let c_s = if idx == 0 {
                    cmt.take().map(|s| csv_escape(&s)).unwrap_or_default()
                } else {
                    String::new()
                };
                lines.push(format!("{t},{dir_label},{speed_s},{delay_s},{q_s},{c_s}"));
                *total_rows += 1;
            }
            if saw_normal {
                *prev_speed = Some(normal_sum);
            }
        };

        emit_dir(
            "U",
            up_tick,
            &mut prev_up_speed,
            &mut pending_comment,
            &mut lines,
            &mut total_rows,
        );
        emit_dir(
            "D",
            down_tick,
            &mut prev_down_speed,
            &mut pending_comment,
            &mut lines,
            &mut total_rows,
        );

        // If a context note arrived at a timestamp with neither U nor D changes, emit a comment-only B row
        if let Some(cmt) = pending_comment.take() {
            lines.push(format!("{t},B,,,,{}", csv_escape(&cmt)));
            total_rows += 1;
        }
    }

    // Final end_ms sentinel row with `dir=B, speed=0`
    let end_comment = note_map
        .get(&end_ms)
        .map(|s| csv_escape(s))
        .unwrap_or_else(|| "end".to_string());
    lines.push(format!("{end_ms},B,0,,,{end_comment}"));
    total_rows += 1;

    let csv_text = lines.join("\n") + "\n";
    let summary = SynthesisSummary {
        duration_ms: end_ms,
        avg_up_pkts_per_ms: up.avg_pkts_per_ms,
        avg_down_pkts_per_ms: down.avg_pkts_per_ms,
        base_up_delay_ms: up.init_delay_ms,
        base_down_delay_ms: down.init_delay_ms,
        est_up_queue_packets: up.init_queue_pkts,
        est_down_queue_packets: down.init_queue_pkts,
        up_non_congestion_drops: up.non_congestion_drops,
        down_non_congestion_drops: down.non_congestion_drops,
        total_csv_rows: total_rows,
        clock_self_check_diff_ms: self_check_diff_ms,
    };
    SynthesisOutput { csv_text, summary }
}

// ---------------------------------------------------------------------------
// Half-Duplex Wireless Mobility & Multi-User Contention Synthesizer (`*.hd.csv`)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
struct ParsedRadioNote {
    time_ms: u64,
    tech: String,
    ssid: String,
    id: String,
    rssi_dbm: i32,
    rsrq_db: i32,
    sinr_db: i32,
    tx_mbps: u32,
    rx_mbps: u32,
    freq_mhz: u32,
    bw_mhz: u32,
    obss_count: u32,
    qbss_util_pct: i32,
    sta_cnt: i32,
    cca_pct: i32,
    gw_rtt_ms: f64,
    gw_p10_ms: f64,
    gw_p90_ms: f64,
    cqi: i32,
    ap_qdisc: String,
    bg_mode: String,
    tdd_ul_ratio: Option<f64>,
    slow_sta: bool,
}

fn parse_radio_sample_note(time_ms: u64, note: &str) -> Option<ParsedRadioNote> {
    if !note.contains("RADIO_SAMPLE") {
        return None;
    }
    let mut tech = "WIFI6".to_string();
    let mut ssid = "WIFI_NET".to_string();
    let mut id = "AP_0".to_string();
    let mut rssi_dbm = -62i32;
    let mut rsrq_db = -3i32;
    let mut sinr_db = 25i32;
    let mut tx_mbps = 0u32;
    let mut rx_mbps = 0u32;
    let mut freq_mhz = 5180u32;
    let mut bw_mhz = 0u32;
    let mut obss_count = 0u32;
    let mut qbss_util_pct = -1i32;
    let mut sta_cnt = -1i32;
    let mut cca_pct = -1i32;
    let mut gw_rtt_ms = -1.0f64;
    let mut gw_p10_ms = -1.0f64;
    let mut gw_p90_ms = -1.0f64;
    let mut cqi = -1i32;
    let mut ap_qdisc = String::new();
    let mut bg_mode = String::new();
    let mut tdd_ul_ratio = None;
    let mut slow_sta = false;

    for tok in note.split_whitespace() {
        if let Some((k, v)) = tok.split_once('=') {
            match k {
                "tech" => {
                    let up = v.to_uppercase();
                    tech = match up.as_str() {
                        "WIFI" => "WIFI6".to_string(),
                        "NR" => "NR_TDD".to_string(),
                        "LTE" => "LTE_FDD".to_string(),
                        _ => up,
                    };
                }
                "ssid" => ssid = v.to_string(),
                "id" => id = v.to_string(),
                "rssi" => rssi_dbm = v.parse().unwrap_or(-65),
                "rsrq" => rsrq_db = v.parse().unwrap_or(-6),
                "sinr" => sinr_db = v.parse().unwrap_or(20),
                "tx_mbps" => tx_mbps = v.parse().unwrap_or(0),
                "rx_mbps" => rx_mbps = v.parse().unwrap_or(0),
                "freq" => freq_mhz = v.parse().unwrap_or(5180),
                "bw" => bw_mhz = v.parse().unwrap_or(0),
                "obss" => obss_count = v.parse().unwrap_or(0),
                "qbss" => qbss_util_pct = v.parse().unwrap_or(-1),
                "sta_cnt" => sta_cnt = v.parse().unwrap_or(-1),
                "cca" => cca_pct = v.parse().unwrap_or(-1),
                "gw_rtt" => gw_rtt_ms = v.parse().unwrap_or(-1.0),
                "gw_p10" => gw_p10_ms = v.parse().unwrap_or(-1.0),
                "gw_p90" => gw_p90_ms = v.parse().unwrap_or(-1.0),
                "cqi" => cqi = v.parse().unwrap_or(-1),
                "qdisc" => ap_qdisc = v.to_uppercase(),
                "bg_mode" => bg_mode = v.to_uppercase(),
                "tdd_ul" => tdd_ul_ratio = v.parse::<f64>().ok(),
                "slow_sta" => slow_sta = v == "1" || v.eq_ignore_ascii_case("true"),
                _ => {}
            }
        }
    }

    if bw_mhz == 0 {
        bw_mhz = if tech.starts_with("WIFI") {
            if freq_mhz >= 4900 {
                80
            } else {
                20
            }
        } else if tech.starts_with("NR") {
            100
        } else {
            20
        };
    }

    Some(ParsedRadioNote {
        time_ms,
        tech,
        ssid,
        id,
        rssi_dbm,
        rsrq_db,
        sinr_db,
        tx_mbps,
        rx_mbps,
        freq_mhz,
        bw_mhz,
        obss_count,
        qbss_util_pct,
        sta_cnt,
        cca_pct,
        gw_rtt_ms,
        gw_p10_ms,
        gw_p90_ms,
        cqi,
        ap_qdisc,
        bg_mode,
        tdd_ul_ratio,
        slow_sta,
    })
}

#[derive(Debug, Clone, Default)]
struct TddCalibrationStats {
    window_start_ms: u64,
    dl_ref_mbps: f64,
    ul_ref_mbps: f64,
    ap_queue_pkts: Option<u32>,
    sta_queue_pkts: Option<u32>,
    eta_hd: Option<f64>,
    wake_ms: Option<f64>,
}

fn is_tdd_packet_type(t: u8) -> bool {
    matches!(
        t,
        PKT_TDD_DL | PKT_TDD_UL | PKT_LIGHT_TRAIN | PKT_TDD_CONCURRENT
    )
}

fn measure_tdd_phase_rate_and_q(
    recs: &[(u64, &RawPacketRecord, f64)],
    target_type: u8,
) -> (f64, Option<u32>) {
    let mut bytes_sum = 0u64;
    let mut min_rx = u64::MAX;
    let mut max_rx = 0u64;
    let mut min_d = f64::INFINITY;
    let mut max_d = 0.0f64;
    let mut count = 0u32;

    for &(_, r, d) in recs {
        if r.pkt_type != target_type {
            continue;
        }
        count += 1;
        bytes_sum += (r.size_bytes as u64) + 28;
        min_rx = min_rx.min(r.rx_us);
        max_rx = max_rx.max(r.rx_us);
        min_d = min_d.min(d);
        max_d = max_d.max(d);
    }
    if count < 4 || max_rx <= min_rx {
        return (0.0, None);
    }
    let span_s = ((max_rx - min_rx) as f64) / 1_000_000.0;
    let mbps = (bytes_sum as f64 * 8.0) / (span_s.max(0.01) * 1_000_000.0);
    let q_pkts = if max_d.is_finite() && min_d.is_finite() && (max_d - min_d) > 2.0 {
        let qd_ms = max_d - min_d;
        let pkts_per_ms = (mbps / 12.0).max(0.2);
        Some(((qd_ms * pkts_per_ms).round() as u32).clamp(32, 4000))
    } else {
        None
    };
    (mbps, q_pkts)
}

/// Extract one or more event-triggered TDD calibration windows from raw uplink/downlink records.
fn extract_tdd_calibration_windows(
    up_records: &[RawPacketRecord],
    up_delays: &[f64],
    down_records: &[RawPacketRecord],
    down_delays: &[f64],
) -> Vec<TddCalibrationStats> {
    let up_t0 = up_records.first().map(|r| r.rx_us).unwrap_or(0);
    let dn_t0 = down_records.first().map(|r| r.rx_us).unwrap_or(0);

    let mut tdd_times_ms: Vec<u64> = Vec::new();
    for r in up_records {
        if is_tdd_packet_type(r.pkt_type) {
            tdd_times_ms.push(r.rx_us.saturating_sub(up_t0) / 1000);
        }
    }
    for r in down_records {
        if is_tdd_packet_type(r.pkt_type) {
            tdd_times_ms.push(r.rx_us.saturating_sub(dn_t0) / 1000);
        }
    }
    if tdd_times_ms.is_empty() {
        return Vec::new();
    }
    tdd_times_ms.sort_unstable();

    // Cluster TDD activity into distinct calibration windows (separated by >= 2200 ms silence)
    let mut win_bounds: Vec<(u64, u64)> = Vec::new();
    let mut cur_start = tdd_times_ms[0];
    let mut cur_end = tdd_times_ms[0];
    for &t in tdd_times_ms.iter().skip(1) {
        if t > cur_end + 2200 {
            win_bounds.push((cur_start, cur_end + 500));
            cur_start = t;
            cur_end = t;
        } else {
            cur_end = t;
        }
    }
    win_bounds.push((cur_start, cur_end + 500));

    let mut results = Vec::new();
    for (w_start, w_end) in win_bounds {
        let up_slice: Vec<(u64, &RawPacketRecord, f64)> = up_records
            .iter()
            .enumerate()
            .filter_map(|(i, r)| {
                let rel = r.rx_us.saturating_sub(up_t0) / 1000;
                if is_tdd_packet_type(r.pkt_type) && rel >= w_start && rel <= w_end {
                    Some((rel, r, up_delays.get(i).copied().unwrap_or(5.0)))
                } else {
                    None
                }
            })
            .collect();
        let dn_slice: Vec<(u64, &RawPacketRecord, f64)> = down_records
            .iter()
            .enumerate()
            .filter_map(|(i, r)| {
                let rel = r.rx_us.saturating_sub(dn_t0) / 1000;
                if is_tdd_packet_type(r.pkt_type) && rel >= w_start && rel <= w_end {
                    Some((rel, r, down_delays.get(i).copied().unwrap_or(5.0)))
                } else {
                    None
                }
            })
            .collect();

        let (dl_ref_mbps, ap_queue_pkts) = measure_tdd_phase_rate_and_q(&dn_slice, PKT_TDD_DL);
        let (ul_ref_mbps, sta_queue_pkts) = measure_tdd_phase_rate_and_q(&up_slice, PKT_TDD_UL);
        let (sim_dl, _) = measure_tdd_phase_rate_and_q(&dn_slice, PKT_TDD_CONCURRENT);
        let (sim_ul, _) = measure_tdd_phase_rate_and_q(&up_slice, PKT_TDD_CONCURRENT);

        let eta_hd = if dl_ref_mbps > 0.5 && ul_ref_mbps > 0.5 && (sim_dl > 0.1 || sim_ul > 0.1) {
            Some(((sim_dl / dl_ref_mbps) + (sim_ul / ul_ref_mbps)).clamp(0.40, 2.00))
        } else {
            None
        };

        let mut train_delays: Vec<f64> = dn_slice
            .iter()
            .filter(|(_, r, _)| r.pkt_type == PKT_LIGHT_TRAIN)
            .map(|(_, _, d)| *d)
            .collect();
        let wake_ms = if train_delays.len() >= 3 {
            let first = train_delays[0];
            train_delays.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
            let median = train_delays[train_delays.len() / 2];
            if first > median + 1.5 {
                Some((first - median).clamp(0.0, 100.0))
            } else {
                None
            }
        } else {
            None
        };

        results.push(TddCalibrationStats {
            window_start_ms: w_start,
            dl_ref_mbps,
            ul_ref_mbps,
            ap_queue_pkts,
            sta_queue_pkts,
            eta_hd,
            wake_ms,
        });
    }
    results
}

fn estimate_ap_or_cell_queue_packets(
    rs: &ParsedRadioNote,
    up_cap_pkts_ms: u32,
    down_cap_pkts_ms: u32,
    observed_chirp_qd_ms: f64,
) -> (u32, u32) {
    let (base_up_q, base_down_q) = if rs.tech.starts_with("WIFI") {
        if rs.freq_mhz >= 4900 {
            (240u32, 520u32)
        } else {
            (120u32, 160u32)
        }
    } else if rs.tech.starts_with("NR") {
        (420u32, 960u32)
    } else if rs.tech.starts_with("LTE") {
        (450u32, 900u32)
    } else {
        (240u32, 480u32)
    };

    let chirp_scale = if observed_chirp_qd_ms > 3.0 {
        (1.0 + (observed_chirp_qd_ms - 3.0) * 0.03).clamp(0.75, 1.8)
    } else {
        1.0
    };

    let id_hash: u32 = rs
        .id
        .bytes()
        .fold(0u32, |acc, b| acc.wrapping_mul(31).wrapping_add(b as u32));
    let hw_factor = 0.90 + ((id_hash % 21) as f64) * 0.01;

    let bdp_floor_up = (up_cap_pkts_ms * 10).clamp(64, 1500);
    let bdp_floor_down = (down_cap_pkts_ms * 12).clamp(96, 2500);

    let est_up = (((base_up_q as f64) * chirp_scale * hw_factor).round() as u32)
        .max(bdp_floor_up / 2)
        .clamp(64, 3000);
    let est_down = (((base_down_q as f64) * chirp_scale * hw_factor).round() as u32)
        .max(bdp_floor_down / 2)
        .clamp(96, 4000);
    (est_up, est_down)
}

fn estimate_radio_phy_pkts_per_ms(
    tech: &str,
    bw_mhz: u32,
    rssi_dbm: i32,
    sinr_db: i32,
    reported_tx_mbps: u32,
    reported_rx_mbps: u32,
) -> (u32, u32) {
    let snr_eff = if sinr_db > -20 {
        sinr_db as f64
    } else {
        (rssi_dbm + 95) as f64
    };
    let bw_scale = if tech.starts_with("WIFI") {
        (bw_mhz.max(20) as f64 / 80.0).clamp(0.25, 2.0)
    } else {
        (bw_mhz.max(10) as f64 / 100.0).clamp(0.15, 2.0)
    };

    let model_down_mbps = if tech.starts_with("WIFI") {
        let base80 = if rssi_dbm >= -55 {
            520.0
        } else if rssi_dbm >= -65 {
            380.0
        } else if rssi_dbm >= -72 {
            240.0
        } else if rssi_dbm >= -80 {
            120.0
        } else if rssi_dbm >= -86 {
            48.0
        } else {
            18.0
        };
        (base80 * bw_scale).clamp(6.0, 1600.0)
    } else {
        let lin_sinr = 10.0f64.powf(snr_eff.clamp(-5.0, 35.0) / 10.0);
        let se = (0.95 * (1.0 + lin_sinr).log2()).clamp(0.35, 7.2);
        ((bw_mhz.max(5) as f64) * 0.85 * se).clamp(8.0, 1800.0)
    };
    let model_up_mbps = if tech.starts_with("WIFI") {
        (model_down_mbps * 0.82).max(6.0)
    } else {
        (model_down_mbps * 0.30).max(6.0)
    };

    let up_mbps = if reported_tx_mbps > 0 && reported_tx_mbps < 5000 {
        0.55 * (reported_tx_mbps as f64) * 0.65 + 0.45 * model_up_mbps
    } else {
        model_up_mbps
    };
    let down_mbps = if reported_rx_mbps > 0 && reported_rx_mbps < 5000 {
        0.55 * (reported_rx_mbps as f64) * 0.65 + 0.45 * model_down_mbps
    } else {
        model_down_mbps
    };

    let up_pkts = ((up_mbps / 12.0).round() as u32).clamp(1, 200);
    let down_pkts = ((down_mbps / 12.0).round() as u32).clamp(1, 250);
    (up_pkts, down_pkts)
}

/// Synthesize a 17-column Half-Duplex Wireless Mobility Trace (`*.hd.csv`) from
/// lightweight heartbeats, event-triggered TDD-Probing + Light Packet Train windows,
/// first-hop gateway probes, and OS radio KPI samples.
pub fn synthesize_radio_mobility_v2(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    notes: &[ContextNote],
    duration_ms: u64,
) -> SynthesisOutput {
    let end_ms = duration_ms.max(100);
    let (up_delays, base_up_ms) = calibrate_one_way_delays_ms(up_records);
    let (down_delays, base_down_ms) = calibrate_one_way_delays_ms(down_records);
    let tdd_windows =
        extract_tdd_calibration_windows(up_records, &up_delays, down_records, &down_delays);
    let primary_tdd = tdd_windows.first().cloned().unwrap_or_default();

    let mut radio_samples: Vec<ParsedRadioNote> = Vec::new();
    let mut user_tags: BTreeMap<u64, Vec<String>> = BTreeMap::new();
    let mut init_header_note = String::new();

    for n in notes {
        let t = n.time_ms.min(end_ms.saturating_sub(1));
        if let Some(rs) = parse_radio_sample_note(t, &n.note) {
            radio_samples.push(rs);
        } else if n.note.contains("TRIGGER_TDD") {
            // Internal event trigger marker — don't pollute comment rows
            continue;
        } else if t == 0 && init_header_note.is_empty() {
            init_header_note = n.note.clone();
        } else {
            user_tags.entry(t).or_default().push(n.note.clone());
        }
    }

    const WIN_MS: u64 = 100;
    struct HeartbeatWin {
        min_up_d: f64,
        max_up_d: f64,
        min_down_d: f64,
        max_down_d: f64,
        up_loss: u32,
        down_loss: u32,
    }
    let mut hb_windows: BTreeMap<u64, HeartbeatWin> = BTreeMap::new();
    if !up_records.is_empty() {
        let t0 = up_records[0].rx_us;
        let mut prev_seq: Option<u32> = None;
        for (i, r) in up_records.iter().enumerate() {
            let rel_ms = ((r.rx_us.saturating_sub(t0)) / 1000).min(end_ms - 1);
            let w = (rel_ms / WIN_MS) * WIN_MS;
            let d = up_delays.get(i).copied().unwrap_or(base_up_ms);
            let entry = hb_windows.entry(w).or_insert(HeartbeatWin {
                min_up_d: d,
                max_up_d: d,
                min_down_d: base_down_ms,
                max_down_d: base_down_ms,
                up_loss: 0,
                down_loss: 0,
            });
            entry.min_up_d = entry.min_up_d.min(d);
            entry.max_up_d = entry.max_up_d.max(d);
            if let Some(ps) = prev_seq {
                if r.seq > ps + 1 {
                    entry.up_loss += (r.seq - ps - 1).min(4);
                }
            }
            prev_seq = Some(r.seq);
        }
    }
    if !down_records.is_empty() {
        let t0 = down_records[0].rx_us;
        let mut prev_seq: Option<u32> = None;
        for (i, r) in down_records.iter().enumerate() {
            let rel_ms = ((r.rx_us.saturating_sub(t0)) / 1000).min(end_ms - 1);
            let w = (rel_ms / WIN_MS) * WIN_MS;
            let d = down_delays.get(i).copied().unwrap_or(base_down_ms);
            let entry = hb_windows.entry(w).or_insert(HeartbeatWin {
                min_up_d: base_up_ms,
                max_up_d: base_up_ms,
                min_down_d: d,
                max_down_d: d,
                up_loss: 0,
                down_loss: 0,
            });
            entry.min_down_d = entry.min_down_d.min(d);
            entry.max_down_d = entry.max_down_d.max(d);
            if let Some(ps) = prev_seq {
                if r.seq > ps + 1 {
                    entry.down_loss += (r.seq - ps - 1).min(4);
                }
            }
            prev_seq = Some(r.seq);
        }
    }

    if radio_samples.is_empty() {
        let mut cur_t = 0u64;
        while cur_t < end_ms {
            let w = (cur_t / WIN_MS) * WIN_MS;
            let jitter = hb_windows
                .get(&w)
                .map(|hw| (hw.max_up_d - hw.min_up_d) + (hw.max_down_d - hw.min_down_d))
                .unwrap_or(1.0);
            let synth_rssi = (-54.0 - (jitter * 1.8).min(34.0)).round() as i32;
            let synth_sinr = (32.0 - (jitter * 1.5).min(26.0)).round() as i32;
            radio_samples.push(ParsedRadioNote {
                time_ms: cur_t,
                tech: "WIFI6".to_string(),
                ssid: "WIFI_NET".to_string(),
                id: "AP_ROOM_5G".to_string(),
                rssi_dbm: synth_rssi,
                rsrq_db: -4,
                sinr_db: synth_sinr,
                tx_mbps: 0,
                rx_mbps: 0,
                freq_mhz: 5180,
                bw_mhz: 80,
                obss_count: 0,
                qbss_util_pct: -1,
                sta_cnt: -1,
                cca_pct: -1,
                gw_rtt_ms: -1.0,
                gw_p10_ms: -1.0,
                gw_p90_ms: -1.0,
                cqi: -1,
                ap_qdisc: String::new(),
                bg_mode: String::new(),
                tdd_ul_ratio: None,
                slow_sta: false,
            });
            cur_t += 200;
        }
    }

    radio_samples.sort_by_key(|s| s.time_ms);
    if radio_samples[0].time_ms != 0 {
        let mut first = radio_samples[0].clone();
        first.time_ms = 0;
        radio_samples.insert(0, first);
    }

    let mut lines: Vec<String> = Vec::new();
    lines.push(
        "time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment".to_string(),
    );

    let mut prev_tech = String::new();
    let mut prev_ssid = String::new();
    let mut prev_id = String::new();
    let mut prev_freq = 0u32;
    let mut prev_bw = 0u32;
    let mut prev_rssi = 0i32;
    let mut prev_sinr = 0i32;
    let mut prev_busy_pct = 999i32;
    let mut prev_bg_users = u32::MAX;
    let mut prev_bg_mode = String::new();
    let mut prev_qdisc = String::new();
    let mut prev_tdd_ul = String::new();
    let mut prev_ap_q = 0u32;
    let mut prev_sta_q = 0u32;
    let mut applied_tdd_idx: Option<usize> = None;

    let mut init_up_q = 240u32;
    let mut init_down_q = 520u32;
    let mut up_cap_sum = 0.0;
    let mut down_cap_sum = 0.0;
    let mut up_drops_total = 0u32;
    let mut down_drops_total = 0u32;
    let mut total_rows = 0usize;

    for (idx, rs) in radio_samples.iter().enumerate() {
        let t = rs.time_ms;
        let w = (t / WIN_MS) * WIN_MS;
        let hw = hb_windows.get(&w);
        let jitter_ms = hw
            .map(|h| ((h.max_up_d - h.min_up_d) + (h.max_down_d - h.min_down_d)) * 0.5)
            .unwrap_or(0.5);
        let gw_spread_ms = if rs.gw_p90_ms > 0.0 && rs.gw_p10_ms >= 0.0 {
            (rs.gw_p90_ms - rs.gw_p10_ms).max(0.0)
        } else {
            0.0
        };

        // 4-tier busy_load fusion (plan.md: L1 CCA > L2 QBSS > L3 GW_PROBE > L4 RSRQ)
        let jitter_load = (jitter_ms / 25.0).clamp(0.0, 0.85);
        let (busy_load, busy_src) = if rs.tech.starts_with("WIFI") {
            let obss_floor = ((rs.obss_count.min(12) as f64) * 0.025).min(0.30);
            if rs.cca_pct >= 0 {
                // L1: Hardware CCA (already subtracts self tx/rx when collected via iw survey)
                ((rs.cca_pct as f64 / 100.0).clamp(0.02, 0.95), "CCA")
            } else if rs.qbss_util_pct >= 0 {
                // L2: 802.11e QBSS Channel Utilization cross-checked with first-hop gateway / heartbeat jitter
                let qbss_load = (rs.qbss_util_pct as f64 / 100.0).clamp(0.0, 0.92);
                let aux_load = if gw_spread_ms > 0.0 {
                    (gw_spread_ms / 18.0).clamp(0.0, 0.85)
                } else {
                    jitter_load
                };
                (
                    (0.65 * qbss_load + 0.35 * aux_load)
                        .max(obss_floor)
                        .clamp(0.02, 0.92),
                    "QBSS",
                )
            } else if rs.gw_rtt_ms > 0.0 || gw_spread_ms > 0.0 {
                // L3: First-hop default gateway probe backoff spread (P90 - P10) + OBSS floor
                let gw_rtt_load = ((rs.gw_rtt_ms - 2.0) / 20.0).clamp(0.0, 0.85);
                let gw_j_load = (gw_spread_ms / 18.0).clamp(0.0, 0.85);
                (
                    gw_rtt_load.max(gw_j_load).max(obss_floor).clamp(0.02, 0.90),
                    "GW_PROBE",
                )
            } else {
                (jitter_load.max(obss_floor).clamp(0.02, 0.90), "PROBE")
            }
        } else {
            // L4: Cellular RSRQ physical PRB load + heartbeat micro-jitter
            let rsrq_load =
                ((rs.rsrq_db.abs().saturating_sub(4)) as f64 / 16.0).clamp(0.0, 0.85);
            ((0.5 * rsrq_load + 0.5 * jitter_load).clamp(0.02, 0.90), "RSRQ")
        };
        let busy_pct = (busy_load * 100.0).round() as i32;

        let (uncontended_up_pkts, uncontended_down_pkts) = estimate_radio_phy_pkts_per_ms(
            &rs.tech,
            rs.bw_mhz,
            rs.rssi_dbm,
            rs.sinr_db,
            rs.tx_mbps,
            rs.rx_mbps,
        );

        // Match nearest newly completed TDD calibration window (at t=0 or post-handover)
        let matched_tdd_idx = tdd_windows.iter().enumerate().find_map(|(wi, tw)| {
            if applied_tdd_idx == Some(wi) {
                return None;
            }
            let delta = t.abs_diff(tw.window_start_ms);
            if (idx == 0 && wi == 0) || delta <= 2500 {
                Some(wi)
            } else {
                None
            }
        });
        let active_tdd = matched_tdd_idx
            .map(|wi| &tdd_windows[wi])
            .or_else(|| if idx == 0 { tdd_windows.first() } else { None });

        // Elastic grab-share inference (plan.md line 479)
        let mut inferred_elastic_users: Option<u32> = None;
        let mut inferred_bg_mode: Option<&'static str> = None;
        if let Some(tw) = active_tdd {
            if rs.tech.starts_with("WIFI") && tw.dl_ref_mbps > 1.0 && busy_load >= 0.20 {
                let c_phy_eff = ((uncontended_down_pkts as f64) * 12.0).max(24.0);
                let alpha_grab = (tw.dl_ref_mbps / c_phy_eff).clamp(0.05, 1.0);
                let idle_free = (1.0 - busy_load).max(0.05);
                if alpha_grab > idle_free + 0.12 {
                    inferred_bg_mode = Some("ELASTIC");
                    let n_el = ((1.0 / alpha_grab) - 1.0).round().clamp(1.0, 12.0) as u32;
                    inferred_elastic_users = Some(n_el);
                } else if gw_spread_ms >= 6.0 || jitter_ms >= 6.0 {
                    inferred_bg_mode = Some("BURSTY");
                } else {
                    inferred_bg_mode = Some("INELASTIC");
                }
            }
        }

        let bg_users: u32 = if rs.sta_cnt > 1 {
            (rs.sta_cnt - 1) as u32
        } else if !rs.tech.starts_with("WIFI")
            && active_tdd.map(|w| w.dl_ref_mbps > 1.0).unwrap_or(false)
        {
            let c_solo = (uncontended_down_pkts as f64) * 12.0;
            let dl_ref = active_tdd.unwrap().dl_ref_mbps;
            ((c_solo / dl_ref) - 1.0).round().clamp(0.0, 16.0) as u32
        } else if let Some(n_el) = inferred_elastic_users {
            n_el
        } else if busy_load >= 0.60 {
            2
        } else if busy_load >= 0.25 {
            1
        } else {
            0
        };

        let bg_mode = if !rs.bg_mode.is_empty() {
            rs.bg_mode.clone()
        } else if let Some(m) = inferred_bg_mode {
            m.to_string()
        } else if !rs.tech.starts_with("WIFI") || bg_users <= 2 {
            "ELASTIC".to_string()
        } else {
            "BURSTY".to_string()
        };

        // AP queue isolation inference (FIFO vs FQ) using first-hop gateway probe RTT under load
        let ap_qdisc = if !rs.ap_qdisc.is_empty() {
            rs.ap_qdisc.clone()
        } else if !rs.tech.starts_with("WIFI") {
            "FQ".to_string()
        } else if rs.gw_rtt_ms > 0.0 && busy_load >= 0.25 {
            if rs.gw_rtt_ms < 8.5 {
                "FQ".to_string()
            } else {
                "FIFO".to_string()
            }
        } else {
            "FIFO".to_string()
        };

        let tdd_ul_str = if let Some(r) = rs.tdd_ul_ratio {
            format!("{r:.2}")
        } else if rs.tech.contains("TDD") {
            "0.20".to_string()
        } else {
            String::new()
        };

        let (mut est_up_q, mut est_down_q) = estimate_ap_or_cell_queue_packets(
            rs,
            uncontended_up_pkts,
            uncontended_down_pkts,
            jitter_ms,
        );
        if let Some(tw) = active_tdd {
            if let Some(q_ap) = tw.ap_queue_pkts {
                est_down_q = q_ap;
            }
            if let Some(q_sta) = tw.sta_queue_pkts {
                est_up_q = q_sta;
            }
        }
        if idx == 0 {
            init_up_q = est_up_q;
            init_down_q = est_down_q;
        }

        let is_handover =
            idx > 0 && (rs.id != prev_id || rs.tech != prev_tech || rs.freq_mhz != prev_freq);
        let both_wifi = rs.tech.starts_with("WIFI") && prev_tech.starts_with("WIFI");
        let is_inter_rat = idx > 0 && !both_wifi && rs.tech != prev_tech;
        let is_different_ssid =
            idx > 0 && both_wifi && rs.ssid != prev_ssid;
        let is_band_steer = idx > 0
            && both_wifi
            && !is_different_ssid
            && rs.freq_mhz != prev_freq;
        let rssi_changed = idx == 0 || rs.rssi_dbm.abs_diff(prev_rssi) >= 2;
        let sinr_changed = idx == 0 || rs.sinr_db.abs_diff(prev_sinr) >= 2;
        let busy_changed = (busy_pct - prev_busy_pct).abs() >= 8;
        let users_changed = bg_users != prev_bg_users || bg_mode != prev_bg_mode;
        let has_new_tdd = matched_tdd_idx.is_some();
        let has_user_tag = user_tags.contains_key(&t);

        if idx > 0
            && !is_handover
            && !rssi_changed
            && !sinr_changed
            && !busy_changed
            && !users_changed
            && !has_new_tdd
            && !has_user_tag
        {
            continue;
        }

        if let Some(wi) = matched_tdd_idx {
            applied_tdd_idx = Some(wi);
        }

        let event_str = if is_handover {
            if is_inter_rat || is_different_ssid {
                "HARD_HO_FLUSH".to_string()
            } else if is_band_steer {
                "ROAM_HOLD_35MS".to_string()
            } else if rs.tech.starts_with("WIFI") {
                "ROAM_HOLD_45MS".to_string()
            } else {
                "SOFT_HO_HOLD_50MS".to_string()
            }
        } else {
            String::new()
        };

        let slow_sta_detected = rs.slow_sta
            || (rs.tech.starts_with("WIFI")
                && gw_spread_ms >= 5.0
                && rs.gw_rtt_ms > 0.0
                && hw.map(|h| h.up_loss + h.down_loss == 0).unwrap_or(true));

        let mut cmt = String::new();
        if idx == 0 {
            if !init_header_note.is_empty() {
                cmt.push_str(&init_header_note);
            }
            if !cmt.is_empty() {
                cmt.push_str(" | ");
            }
            cmt.push_str(&format!("src={busy_src}"));
        }
        if let Some(tw) = active_tdd {
            if idx > 0 {
                if !cmt.is_empty() {
                    cmt.push_str(" | ");
                }
                cmt.push_str(&format!("recal_src={busy_src}"));
            }
            if let Some(eta) = tw.eta_hd {
                cmt.push_str(&format!("; eta_hd={eta:.2}"));
            }
            if tw.dl_ref_mbps > 0.5 {
                cmt.push_str(&format!("; dl_ref={:.0}M", tw.dl_ref_mbps));
            }
            if tw.ul_ref_mbps > 0.5 {
                cmt.push_str(&format!("; ul_ref={:.0}M", tw.ul_ref_mbps));
            }
            if let Some(wake) = tw.wake_ms {
                cmt.push_str(&format!("; wake_ms={wake:.1}"));
            }
        }
        if slow_sta_detected {
            if !cmt.is_empty() {
                cmt.push_str("; ");
            }
            cmt.push_str("slow_sta");
        }
        if rs.cqi >= 0 {
            if !cmt.is_empty() {
                cmt.push_str("; ");
            }
            cmt.push_str(&format!("cqi={}", rs.cqi));
        }
        if is_handover {
            if !cmt.is_empty() {
                cmt.push_str(" | ");
            }
            cmt.push_str(&format!("{prev_tech}:{prev_id}->{}:{}", rs.tech, rs.id));
        }
        if let Some(tags) = user_tags.get(&t) {
            for tag in tags {
                if !cmt.is_empty() {
                    cmt.push_str(" | ");
                }
                cmt.push_str(tag);
            }
        }

        // Change-driven empty-cell carry-forward for t > 0
        let c_tech = if idx == 0 || rs.tech != prev_tech {
            rs.tech.as_str()
        } else {
            ""
        };
        let c_ssid = if idx == 0 || rs.ssid != prev_ssid {
            rs.ssid.as_str()
        } else {
            ""
        };
        let c_id = if idx == 0 || rs.id != prev_id {
            rs.id.as_str()
        } else {
            ""
        };
        let c_freq = if idx == 0 || rs.freq_mhz != prev_freq {
            rs.freq_mhz.to_string()
        } else {
            String::new()
        };
        let c_bw = if idx == 0 || rs.bw_mhz != prev_bw {
            rs.bw_mhz.to_string()
        } else {
            String::new()
        };
        let c_rssi = if idx == 0 || rs.rssi_dbm != prev_rssi {
            rs.rssi_dbm.to_string()
        } else {
            String::new()
        };
        let c_sinr = if idx == 0 || rs.sinr_db != prev_sinr {
            rs.sinr_db.to_string()
        } else {
            String::new()
        };
        let c_busy = if idx == 0 || busy_changed {
            format!("{busy_load:.2}")
        } else {
            String::new()
        };
        let c_users = if idx == 0 || bg_users != prev_bg_users {
            bg_users.to_string()
        } else {
            String::new()
        };
        let c_mode = if idx == 0 || bg_mode != prev_bg_mode {
            bg_mode.as_str()
        } else {
            ""
        };
        let c_qdisc = if idx == 0 || ap_qdisc != prev_qdisc {
            ap_qdisc.as_str()
        } else {
            ""
        };
        let c_tdd = if idx == 0 || tdd_ul_str != prev_tdd_ul {
            tdd_ul_str.as_str()
        } else {
            ""
        };
        let c_ap_q = if idx == 0 || est_down_q != prev_ap_q {
            est_down_q.to_string()
        } else {
            String::new()
        };
        let c_sta_q = if idx == 0 || est_up_q != prev_sta_q {
            est_up_q.to_string()
        } else {
            String::new()
        };

        lines.push(format!(
            "{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}",
            t,
            c_tech,
            csv_escape(c_ssid),
            csv_escape(c_id),
            c_freq,
            c_bw,
            c_rssi,
            c_sinr,
            c_busy,
            c_users,
            c_mode,
            c_qdisc,
            c_tdd,
            c_ap_q,
            c_sta_q,
            event_str,
            csv_escape(&cmt),
        ));
        total_rows += 1;

        if let Some(h) = hw {
            up_drops_total += h.up_loss;
            down_drops_total += h.down_loss;
        }

        up_cap_sum += uncontended_up_pkts as f64;
        down_cap_sum += uncontended_down_pkts as f64;
        prev_tech = rs.tech.clone();
        prev_ssid = rs.ssid.clone();
        prev_id = rs.id.clone();
        prev_freq = rs.freq_mhz;
        prev_bw = rs.bw_mhz;
        prev_rssi = rs.rssi_dbm;
        prev_sinr = rs.sinr_db;
        prev_busy_pct = busy_pct;
        prev_bg_users = bg_users;
        prev_bg_mode = bg_mode;
        prev_qdisc = ap_qdisc;
        prev_tdd_ul = tdd_ul_str;
        prev_ap_q = est_down_q;
        prev_sta_q = est_up_q;
    }

    lines.push(format!("{end_ms},,,,,,,,,,,,,,,END,end"));
    total_rows += 1;

    let n_samples = (radio_samples.len().max(1)) as f64;
    let avg_down_pkts = if primary_tdd.dl_ref_mbps > 0.5 {
        primary_tdd.dl_ref_mbps / 12.0
    } else {
        (down_cap_sum / n_samples).max(1.0)
    };
    let avg_up_pkts = if primary_tdd.ul_ref_mbps > 0.5 {
        primary_tdd.ul_ref_mbps / 12.0
    } else {
        (up_cap_sum / n_samples).max(1.0)
    };

    let csv_text = lines.join("\n") + "\n";
    let summary = SynthesisSummary {
        duration_ms: end_ms,
        avg_up_pkts_per_ms: avg_up_pkts,
        avg_down_pkts_per_ms: avg_down_pkts,
        base_up_delay_ms: base_up_ms,
        base_down_delay_ms: base_down_ms,
        est_up_queue_packets: init_up_q,
        est_down_queue_packets: init_down_q,
        up_non_congestion_drops: up_drops_total,
        down_non_congestion_drops: down_drops_total,
        total_csv_rows: total_rows,
        clock_self_check_diff_ms: 0.0,
    };
    SynthesisOutput { csv_text, summary }
}
