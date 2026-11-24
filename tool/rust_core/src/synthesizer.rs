//! Synthesizer that transforms raw bidirectional UDP probe logs into a Lines v2 CSV file.
//!
//! Features:
//! 1. Lower Convex Hull linear clock-skew removal across drain-slot minimum delay anchors.
//! 2. Self-induced queueing delay stripping to recover per-batch propagation/HARQ delay (`delay >= 0`).
//! 3. Non-congestion physical packet loss identification (`delay = -1` drop slots) separated from
//!    saturation buffer-overflow tail drops.
//! 4. Time-varying bottleneck buffer size estimation (`queue` in 1500B packets) per 2s pulse cycle.
//! 5. Compact unitless output conforming strictly to `datasets/lines_v2/FORMAT.md`:
//!    empty `delay` cells continue the last valid (`>= 0`) delay, and `delay = -1` encodes drop slots.

use crate::proto::{
    ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE, PKT_SATURATION_DATA,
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

/// Remove linear clock offset & skew between sender `tx_us` and receiver `rx_us`,
/// returning calibrated one-way transit times `d_i >= base_one_way_ms` for every record.
fn calibrate_one_way_delays_ms(records: &[RawPacketRecord]) -> (Vec<f64>, f64) {
    if records.is_empty() {
        return (Vec::new(), 10.0);
    }

    // Estimate minimum baseline RTT from echo timestamps when available, else 20 ms default.
    let mut min_rtt_us = u64::MAX;
    for r in records {
        if r.rtt_echo_us > 100 && r.rtt_echo_us < 2_000_000 {
            min_rtt_us = min_rtt_us.min(r.rtt_echo_us);
        }
    }
    let base_one_way_ms = if min_rtt_us != u64::MAX {
        ((min_rtt_us as f64) / 2000.0).clamp(0.5, 500.0)
    } else {
        10.0
    };

    let t0_tx = records[0].tx_us as f64;
    // Raw uncalibrated diffs in milliseconds: raw_d_i = (rx_us - tx_us) / 1000.0
    let mut raw_points: Vec<(f64, f64)> = Vec::with_capacity(records.len());
    for r in records {
        let x_s = ((r.tx_us as f64) - t0_tx) / 1_000_000.0;
        let y_ms = ((r.rx_us as i128 - r.tx_us as i128) as f64) / 1000.0;
        raw_points.push((x_s, y_ms));
    }

    // Build lower-envelope anchor points across 1-second buckets to estimate linear clock skew.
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
        let first = anchors[0];
        let last = anchors[anchors.len() - 1];
        let dx = last.0 - first.0;
        let s = if dx > 0.2 {
            ((last.1 - first.1) / dx).clamp(-5.0, 5.0) // clamp skew within +/- 5 ms/s
        } else {
            0.0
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

fn analyze_direction(records: &[RawPacketRecord], duration_ms: u64) -> AnalyzedDirection {
    let dur = duration_ms.max(100);
    if records.is_empty() {
        let mut ticks = BTreeMap::new();
        ticks.insert(
            0,
            DirectionTick {
                batches: vec![V2Batch {
                    count: 1,
                    delay_ms: Some(10.0),
                }],
                queue_packets: Some(200),
            },
        );
        return AnalyzedDirection {
            ticks,
            init_delay_ms: 10.0,
            init_queue_pkts: 200,
            avg_pkts_per_ms: 1.0,
            non_congestion_drops: 0,
        };
    }

    let mut sorted = records.to_vec();
    sorted.sort_by_key(|r| (r.rx_us, r.seq));
    let (one_way_ms, base_delay_ms) = calibrate_one_way_delays_ms(&sorted);
    let rx_start_us = sorted[0].rx_us;

    // 1. Estimate per-cycle (2000 ms) max queueing delay & average delivery rate -> dynamic `queue`
    // and strip self-induced standing queue delay so `delay` reflects propagation + L2 micro-stall.
    const CYCLE_MS: u64 = 2000;
    struct CycleStats {
        min_d: f64,
        max_d: f64,
        sat_pkts: u32,
        min_ms: u64,
        max_ms: u64,
    }
    let mut cycle_map: BTreeMap<u64, CycleStats> = BTreeMap::new();
    for (idx, r) in sorted.iter().enumerate() {
        let rel_ms = ((r.rx_us.saturating_sub(rx_start_us)) / 1000).min(dur - 1);
        let c_idx = rel_ms / CYCLE_MS;
        let d = one_way_ms[idx];
        let entry = cycle_map.entry(c_idx).or_insert(CycleStats {
            min_d: d,
            max_d: d,
            sat_pkts: 0,
            min_ms: rel_ms,
            max_ms: rel_ms,
        });
        entry.min_d = entry.min_d.min(d);
        entry.max_d = entry.max_d.max(d);
        entry.min_ms = entry.min_ms.min(rel_ms);
        entry.max_ms = entry.max_ms.max(rel_ms);
        if r.pkt_type == PKT_SATURATION_DATA {
            entry.sat_pkts += 1;
        }
    }

    let mut cycle_queues: BTreeMap<u64, u32> = BTreeMap::new();
    let mut cycle_base_d: BTreeMap<u64, f64> = BTreeMap::new();
    let mut cycle_max_qdelay: BTreeMap<u64, f64> = BTreeMap::new();
    for (&c_idx, st) in &cycle_map {
        let span_ms = (st.max_ms.saturating_sub(st.min_ms)).max(1) as f64;
        let rate_pkts_per_ms = (st.sat_pkts as f64 / span_ms).max(0.2);
        let max_qd = (st.max_d - st.min_d).max(0.0);
        // Queue capacity in 1500B packets estimated from peak standing queue * delivery rate,
        // clamped to realistic router/base-station range [32, 4000] packets.
        let est_q = if max_qd > 2.0 {
            ((max_qd * rate_pkts_per_ms).round() as u32).clamp(32, 4000)
        } else {
            ((rate_pkts_per_ms * 40.0).round() as u32).clamp(64, 2000)
        };
        cycle_queues.insert(c_idx, est_q);
        cycle_base_d.insert(c_idx, (st.min_d * 10.0).round() / 10.0);
        cycle_max_qdelay.insert(c_idx, max_qd);
    }

    let init_queue_pkts = cycle_queues.values().next().copied().unwrap_or(250);

    // 2. Group saturation packet arrivals by millisecond and detect sequence gaps.
    // Within each millisecond, consecutive packets with distinct propagation/HARQ micro-delay
    // (quantized to 0.5 ms) become separate batches on the same millisecond!
    let mut ticks: BTreeMap<u64, DirectionTick> = BTreeMap::new();
    let mut prev_seq: Option<u32> = None;
    let mut total_sat_pkts = 0u64;
    let mut non_congestion_drops = 0u32;

    // Track sliding window minimum delay over last 25 ms to separate bulk bufferbloat ramp
    // from single-packet HARQ / L2 retransmission micro-stalls.
    let mut recent_delays: Vec<(u64, f64)> = Vec::new();

    for (idx, r) in sorted.iter().enumerate() {
        let rel_ms = ((r.rx_us.saturating_sub(rx_start_us)) / 1000).min(dur - 1);
        let c_idx = rel_ms / CYCLE_MS;
        let d_raw = one_way_ms[idx];
        let c_base = cycle_base_d.get(&c_idx).copied().unwrap_or(base_delay_ms);
        let c_max_qd = cycle_max_qdelay.get(&c_idx).copied().unwrap_or(10.0);

        while !recent_delays.is_empty() && rel_ms.saturating_sub(recent_delays[0].0) > 25 {
            recent_delays.remove(0);
        }
        recent_delays.push((rel_ms, d_raw));
        let local_standing_min = recent_delays
            .iter()
            .map(|x| x.1)
            .fold(d_raw, f64::min);

        // Strip standing bufferbloat queue `(local_standing_min - c_base)`, keeping
        // base propagation delay `c_base` + per-packet air-interface stall `(d_raw - local_standing_min)`.
        let micro_stall = (d_raw - local_standing_min).max(0.0);
        let eff_pkt_delay = ((c_base + micro_stall) * 2.0).round() / 2.0; // 0.5 ms precision

        if r.pkt_type != PKT_SATURATION_DATA && r.pkt_type != PKT_DRAIN_DELAY_PROBE {
            continue;
        }

        // Check for sequence gap -> distinguish non-congestion loss (`delay = -1`) from overflow drop.
        if let Some(p_seq) = prev_seq {
            if r.seq > p_seq + 1 {
                let gap = (r.seq - p_seq - 1).min(8);
                let standing_qd = (local_standing_min - c_base).max(0.0);
                // If the queue was not near saturation (< 45% of cycle max qdelay or during drain probe),
                // the missing packets were lost on the physical channel -> emit `delay = -1` drop slot!
                let is_non_congestion =
                    r.pkt_type == PKT_DRAIN_DELAY_PROBE || standing_qd <= (0.45 * c_max_qd).max(3.0);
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
            total_sat_pkts += 1;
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

    // Attach dynamic queue updates at cycle boundaries whenever the estimated queue shifts by >= 15%.
    let mut last_q = init_queue_pkts;
    for (&c_idx, &q_val) in &cycle_queues {
        let t_cycle = (c_idx * CYCLE_MS).min(dur - 1);
        if t_cycle == 0 {
            ticks.entry(0).or_default().queue_packets = Some(q_val);
            last_q = q_val;
        } else {
            let diff = (q_val as i64 - last_q as i64).unsigned_abs() as f64;
            if diff / (last_q.max(1) as f64) >= 0.15 {
                let entry = ticks.entry(t_cycle).or_default();
                entry.queue_packets = Some(q_val);
                last_q = q_val;
            }
        }
    }

    // Ensure t = 0 exists and has at least one initial batch.
    let avg_pkts_per_ms = (total_sat_pkts as f64 / (dur as f64)).max(1.0);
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

    // Insert explicit 0-capacity transition on silent milliseconds following active bursts
    // so millisecond micro-bursts and outages are faithfully preserved.
    let active_times: Vec<u64> = ticks.keys().copied().collect();
    for (i, &t_act) in active_times.iter().enumerate() {
        let next_t = active_times.get(i + 1).copied().unwrap_or(dur);
        let has_normal = ticks[&t_act]
            .batches
            .iter()
            .any(|b| b.delay_ms != Some(-1.0) && b.count > 0);
        // If there is a silent gap of >= 2 ms in a high-resolution capture, mark t_act + 1 as 0 capacity
        // unless we are inside the 150 ms micro-drain slot (where steady capacity carries through).
        let in_drain_slot = (t_act % CYCLE_MS) >= 1840;
        if has_normal && next_t > t_act + 1 && !in_drain_slot && active_times.len() > 4 {
            ticks.entry(t_act + 1).or_insert_with(|| DirectionTick {
                batches: vec![V2Batch {
                    count: 0,
                    delay_ms: None,
                }],
                queue_packets: None,
            });
        }
    }

    // Apply empty-delay carry-forward compression: any batch whose delay equals `last_valid_delay`
    // after `t = 0` sets `delay_ms = None` so the CSV cell is written as empty `""`!
    let mut remembered_delay: Option<f64> = None;
    for (&t, tick) in ticks.iter_mut() {
        for b in &mut tick.batches {
            if let Some(d) = b.delay_ms {
                if d < 0.0 {
                    // Drop slot (-1): keep Some(-1.0) and do NOT overwrite remembered_delay.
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

/// Synthesize a complete `Lines v2` CSV file from uplink & downlink raw packet logs and context notes.
pub fn synthesize_lines_v2(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    notes: &[ContextNote],
    duration_ms: u64,
) -> SynthesisOutput {
    let end_ms = duration_ms.max(100);
    let up = analyze_direction(up_records, end_ms);
    let down = analyze_direction(down_records, end_ms);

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
        .copied()
        .filter(|&t| t < end_ms)
        .collect();
    all_times.sort_unstable();
    all_times.dedup();

    let mut lines: Vec<String> = Vec::new();
    lines.push("time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment".to_string());

    let mut total_rows = 0usize;
    for t in all_times {
        let up_tick = up.ticks.get(&t);
        let down_tick = down.ticks.get(&t);
        let up_batches = up_tick.map(|x| x.batches.as_slice()).unwrap_or(&[]);
        let down_batches = down_tick.map(|x| x.batches.as_slice()).unwrap_or(&[]);
        let max_rows = up_batches.len().max(down_batches.len()).max(1);

        for r_idx in 0..max_rows {
            let ub = up_batches.get(r_idx);
            let db = down_batches.get(r_idx);

            let up_cap_s = ub.map(|b| b.count.to_string()).unwrap_or_default();
            let down_cap_s = db.map(|b| b.count.to_string()).unwrap_or_default();
            let up_d_s = ub.map(|b| fmt_delay_opt(b.delay_ms)).unwrap_or_default();
            let down_d_s = db.map(|b| fmt_delay_opt(b.delay_ms)).unwrap_or_default();

            let up_q_s = if r_idx == 0 {
                up_tick
                    .and_then(|x| x.queue_packets)
                    .map(|q| q.to_string())
                    .unwrap_or_default()
            } else {
                String::new()
            };
            let down_q_s = if r_idx == 0 {
                down_tick
                    .and_then(|x| x.queue_packets)
                    .map(|q| q.to_string())
                    .unwrap_or_default()
            } else {
                String::new()
            };
            let comment_s = if r_idx == 0 {
                note_map
                    .get(&t)
                    .map(|s| csv_escape(s))
                    .unwrap_or_default()
            } else {
                String::new()
            };

            lines.push(format!(
                "{t},{up_cap_s},{down_cap_s},{up_d_s},{down_d_s},{up_q_s},{down_q_s},{comment_s}"
            ));
            total_rows += 1;
        }
    }

    // Final end_ms sentinel row with explicit 0 capacities.
    let end_comment = note_map
        .get(&end_ms)
        .map(|s| csv_escape(s))
        .unwrap_or_else(|| "end".to_string());
    lines.push(format!("{end_ms},0,0,,,,,{end_comment}"));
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
    };
    SynthesisOutput { csv_text, summary }
}
