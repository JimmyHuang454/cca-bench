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
    ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE, PKT_LIGHT_TRAIN, PKT_SATURATION_DATA,
    PKT_TDD_CONCURRENT, PKT_TDD_DL, PKT_TDD_UL,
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
        // Check if t_act + 1 is inside a non-saturation interval:
        // - Full-duplex drain slot: phase in [1840, 2000)
        // - Half-duplex orthogonal probing: if gap spans across an orthogonal 900..1000ms drain or
        //   the opposite direction's 900ms active window (e.g. next_t - t_act >= 900 and gap <= 1250),
        //   do NOT insert an artificial 0-capacity outage so the steady capacity carries smoothly!
        let phase = (t_act + 1) % CYCLE_MS;
        let in_drain_slot = (900..1000).contains(&phase) || phase >= 1840;
        let gap_ms = next_t.saturating_sub(t_act);
        let is_orthogonal_half_cycle_pause = (850..=1250).contains(&gap_ms);
        if has_normal
            && next_t > t_act + 1
            && !in_drain_slot
            && !is_orthogonal_half_cycle_pause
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

// ---------------------------------------------------------------------------
// Radio Mobility & Shared Medium Trace Synthesizer (`mode=radio`)
// ---------------------------------------------------------------------------
//
// Collects low-overhead radio telemetry (RSSI / RSRP / RSRQ / SINR / PHY LinkSpeed /
// BSSID / PCI) + lightweight 64B UDP packet-pair heartbeats (every 20 ms) to measure:
//   - Signal propagation attenuation (`rssi` in dBm, `sinr` in dB)
//   - Multi-user shared-medium contention load (`busy_load` in 0.0..0.95) from RSRQ & micro-jitter
//   - Cell / AP handovers (`cell_or_bssid` change -> Soft RLC Hold vs. Hard Inter-RAT Flush)
//   - Full-duplex wired backhaul baseline latency (`wan_rtt_ms`)
//
// Outputs a valid `Lines v2` CSV where every event row carries structured `RADIO ...` metadata
// in the `comment` column so:
//   1. `tcp-trace-bench --profile=wifi_radio` (or `lines_v2`) can replay the trace through
//      ns-3's native 802.11ax Half-Duplex Wi-Fi MAC/PHY + competing background STAs + handover gate!
//   2. Standard `Lines v2` visualizers and tools can still inspect capacity, delay, queue, and drops!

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
    ap_qdisc: String,
    bg_mode: String,
    tdd_ul_ratio: Option<f64>,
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
    let mut ap_qdisc = String::new();
    let mut bg_mode = String::new();
    let mut tdd_ul_ratio = None;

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
                "qdisc" => ap_qdisc = v.to_uppercase(),
                "bg_mode" => bg_mode = v.to_uppercase(),
                "tdd_ul" => tdd_ul_ratio = v.parse::<f64>().ok(),
                _ => {}
            }
        }
    }

    if bw_mhz == 0 {
        bw_mhz = if tech.starts_with("WIFI") {
            if freq_mhz >= 4900 { 80 } else { 20 }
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
        ap_qdisc,
        bg_mode,
        tdd_ul_ratio,
    })
}

/// Estimate per-AP / per-band / per-cell distinct bottleneck queue capacity (in 1500B packets)
/// by combining:
/// 1. Physical technology & band buffer characteristics:
///    - 5GHz / 6GHz Wi-Fi 6/6E AP (`freq >= 4900`): high-rate modern AQM/A-MPDU buffer (~360 up / ~600 down pkts)
///    - 2.4GHz Wi-Fi 4/range-extender AP (`freq < 3000`): narrower shallow MAC queue (~120 up / ~160 down pkts)
///    - 4G LTE eNodeB (`tech == LTE`): deep RLC AM / PDCP handover buffer (~450 up / ~900 down pkts)
///    - 5G NR gNodeB (`tech == NR`): high-BDP SDAP/PDCP/RLC buffer (~600 up / ~1200 down pkts)
/// 2. Live Micro-Chirp queueing delay response (`chirp_qdelay_ms * cap_pkts_per_ms`) measured while
///    connected to this specific `id` (BSSID / PCI), plus a deterministic per-device BSSID/PCI fingerprint
///    so switching between two distinct APs reflects their distinct hardware queue depths.
#[derive(Debug, Clone, Default)]
struct TddCalibrationStats {
    dl_ref_mbps: f64,
    ul_ref_mbps: f64,
    ap_queue_pkts: Option<u32>,
    sta_queue_pkts: Option<u32>,
    eta_hd: Option<f64>,
    wake_ms: Option<f64>,
}

fn measure_tdd_phase_rate_and_q(
    recs: &[RawPacketRecord],
    delays_ms: &[f64],
    target_type: u8,
) -> (f64, Option<u32>) {
    let mut bytes_sum = 0u64;
    let mut min_rx = u64::MAX;
    let mut max_rx = 0u64;
    let mut min_d = f64::INFINITY;
    let mut max_d = 0.0f64;
    let mut count = 0u32;

    for (i, r) in recs.iter().enumerate() {
        if r.pkt_type != target_type {
            continue;
        }
        count += 1;
        bytes_sum += r.size_bytes as u64;
        min_rx = min_rx.min(r.rx_us);
        max_rx = max_rx.max(r.rx_us);
        if let Some(&d) = delays_ms.get(i) {
            min_d = min_d.min(d);
            max_d = max_d.max(d);
        }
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

fn extract_tdd_calibration(
    up_records: &[RawPacketRecord],
    up_delays: &[f64],
    down_records: &[RawPacketRecord],
    down_delays: &[f64],
) -> TddCalibrationStats {
    let (dl_ref_mbps, ap_queue_pkts) =
        measure_tdd_phase_rate_and_q(down_records, down_delays, PKT_TDD_DL);
    let (ul_ref_mbps, sta_queue_pkts) =
        measure_tdd_phase_rate_and_q(up_records, up_delays, PKT_TDD_UL);
    let (sim_dl, _) = measure_tdd_phase_rate_and_q(down_records, down_delays, PKT_TDD_CONCURRENT);
    let (sim_ul, _) = measure_tdd_phase_rate_and_q(up_records, up_delays, PKT_TDD_CONCURRENT);

    let eta_hd = if dl_ref_mbps > 0.5 && ul_ref_mbps > 0.5 && (sim_dl > 0.1 || sim_ul > 0.1) {
        Some(((sim_dl / dl_ref_mbps) + (sim_ul / ul_ref_mbps)).clamp(0.40, 2.00))
    } else {
        None
    };

    let mut train_delays: Vec<f64> = down_records
        .iter()
        .enumerate()
        .filter(|(_, r)| r.pkt_type == PKT_LIGHT_TRAIN)
        .filter_map(|(i, _)| down_delays.get(i).copied())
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

    TddCalibrationStats {
        dl_ref_mbps,
        ul_ref_mbps,
        ap_queue_pkts,
        sta_queue_pkts,
        eta_hd,
        wake_ms,
    }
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

/// Derive uncontended 802.11ax / 4G LTE / 5G NR physical capacity (in 1500B pkts/ms) from RSSI & SINR
/// when explicit OS linkSpeed is not reported or changes with distance.
fn estimate_radio_phy_pkts_per_ms(
    tech: &str,
    rssi_dbm: i32,
    sinr_db: i32,
    reported_tx_mbps: u32,
    reported_rx_mbps: u32,
) -> (u32, u32) {
    // 1 pkt/ms = 1500 bytes/ms = 12.0 Mbps
    let snr_eff = if sinr_db > -20 {
        sinr_db as f64
    } else {
        (rssi_dbm + 95) as f64
    };
    // Shannon-like practical MCS curve for 80MHz 2x2 802.11ax or 4G/5G carrier
    let model_down_mbps = if tech == "WIFI" {
        if rssi_dbm >= -55 {
            600.0
        } else if rssi_dbm >= -65 {
            420.0
        } else if rssi_dbm >= -72 {
            260.0
        } else if rssi_dbm >= -80 {
            130.0
        } else if rssi_dbm >= -86 {
            48.0
        } else {
            18.0
        }
    } else {
        // 4G LTE / 5G NR
        let base = ((snr_eff + 5.0).clamp(1.0, 35.0) / 35.0) * 360.0;
        base.clamp(12.0, 480.0)
    };
    let model_up_mbps = if tech == "WIFI" {
        (model_down_mbps * 0.85).max(12.0)
    } else {
        (model_down_mbps * 0.35).max(12.0)
    };

    let up_mbps = if reported_tx_mbps > 0 && reported_tx_mbps < 5000 {
        // Blend OS-reported PHY link speed with RSSI model
        0.6 * (reported_tx_mbps as f64) + 0.4 * model_up_mbps
    } else {
        model_up_mbps
    };
    let down_mbps = if reported_rx_mbps > 0 && reported_rx_mbps < 5000 {
        0.6 * (reported_rx_mbps as f64) + 0.4 * model_down_mbps
    } else {
        model_down_mbps
    };

    let up_pkts = ((up_mbps / 12.0).round() as u32).clamp(1, 200);
    let down_pkts = ((down_mbps / 12.0).round() as u32).clamp(1, 250);
    (up_pkts, down_pkts)
}

/// Synthesize a 17-column Half-Duplex Wireless Mobility Trace (`*.hd.csv`) from
/// lightweight heartbeats, event-triggered TDD-Probing + Light Packet Train records, and radio KPI samples.
pub fn synthesize_radio_mobility_v2(
    up_records: &[RawPacketRecord],
    down_records: &[RawPacketRecord],
    notes: &[ContextNote],
    duration_ms: u64,
) -> SynthesisOutput {
    let end_ms = duration_ms.max(100);
    let (up_delays, base_up_ms) = calibrate_one_way_delays_ms(up_records);
    let (down_delays, base_down_ms) = calibrate_one_way_delays_ms(down_records);
    let tdd_cal = extract_tdd_calibration(up_records, &up_delays, down_records, &down_delays);

    let mut radio_samples: Vec<ParsedRadioNote> = Vec::new();
    let mut user_tags: BTreeMap<u64, Vec<String>> = BTreeMap::new();
    let mut init_header_note = String::new();

    for n in notes {
        let t = n.time_ms.min(end_ms.saturating_sub(1));
        if let Some(rs) = parse_radio_sample_note(t, &n.note) {
            radio_samples.push(rs);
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
                ap_qdisc: String::new(),
                bg_mode: String::new(),
                tdd_ul_ratio: None,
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

        let jitter_load = (jitter_ms / 25.0).clamp(0.0, 0.85);
        let (busy_load, busy_src) = if rs.tech.starts_with("WIFI") {
            let obss_floor = ((rs.obss_count.min(12) as f64) * 0.025).min(0.30);
            if rs.cca_pct >= 0 {
                ((rs.cca_pct as f64 / 100.0).clamp(0.02, 0.90), "CCA")
            } else if rs.qbss_util_pct >= 0 {
                let qbss_load = (rs.qbss_util_pct as f64 / 100.0).clamp(0.0, 0.90);
                (
                    (0.6 * qbss_load + 0.4 * jitter_load)
                        .max(obss_floor)
                        .clamp(0.02, 0.90),
                    "QBSS",
                )
            } else if rs.gw_rtt_ms > 0.0 {
                let gw_load = ((rs.gw_rtt_ms - 2.0) / 20.0).clamp(0.02, 0.85);
                (gw_load.max(obss_floor).clamp(0.02, 0.90), "GW_PROBE")
            } else {
                (jitter_load.max(obss_floor).clamp(0.02, 0.90), "PROBE")
            }
        } else {
            let rsrq_load =
                ((rs.rsrq_db.abs().saturating_sub(4)) as f64 / 16.0).clamp(0.0, 0.85);
            ((0.5 * rsrq_load + 0.5 * jitter_load).clamp(0.02, 0.90), "RSRQ")
        };
        let busy_pct = (busy_load * 100.0).round() as i32;

        let (uncontended_up_pkts, uncontended_down_pkts) = estimate_radio_phy_pkts_per_ms(
            &rs.tech,
            rs.rssi_dbm,
            rs.sinr_db,
            rs.tx_mbps,
            rs.rx_mbps,
        );

        let bg_users: u32 = if rs.sta_cnt > 1 {
            (rs.sta_cnt - 1) as u32
        } else if !rs.tech.starts_with("WIFI") && tdd_cal.dl_ref_mbps > 1.0 && idx == 0 {
            let c_solo = (uncontended_down_pkts as f64) * 12.0;
            ((c_solo / tdd_cal.dl_ref_mbps) - 1.0)
                .round()
                .clamp(0.0, 16.0) as u32
        } else if busy_load >= 0.60 {
            2
        } else if busy_load >= 0.25 {
            1
        } else {
            0
        };

        let bg_mode = if !rs.bg_mode.is_empty() {
            rs.bg_mode.clone()
        } else if !rs.tech.starts_with("WIFI") || bg_users <= 2 {
            "ELASTIC".to_string()
        } else {
            "BURSTY".to_string()
        };

        let ap_qdisc = if !rs.ap_qdisc.is_empty() {
            rs.ap_qdisc.clone()
        } else if !rs.tech.starts_with("WIFI") {
            "FQ".to_string()
        } else if rs.gw_rtt_ms > 0.0 && rs.gw_rtt_ms < 8.0 && busy_load > 0.30 {
            "FQ".to_string()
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
        if idx == 0 {
            if let Some(q_ap) = tdd_cal.ap_queue_pkts {
                est_down_q = q_ap;
            }
            if let Some(q_sta) = tdd_cal.sta_queue_pkts {
                est_up_q = q_sta;
            }
            init_up_q = est_up_q;
            init_down_q = est_down_q;
        }

        let is_handover =
            idx > 0 && (rs.id != prev_id || rs.tech != prev_tech || rs.freq_mhz != prev_freq);
        let is_inter_rat = idx > 0 && rs.tech != prev_tech;
        let is_different_ssid =
            idx > 0 && rs.tech.starts_with("WIFI") && rs.ssid != prev_ssid;
        let is_band_steer = idx > 0
            && rs.tech.starts_with("WIFI")
            && !is_different_ssid
            && rs.freq_mhz != prev_freq;
        let rssi_changed = idx == 0 || rs.rssi_dbm.abs_diff(prev_rssi) >= 2;
        let sinr_changed = idx == 0 || rs.sinr_db.abs_diff(prev_sinr) >= 2;
        let busy_changed = (busy_pct - prev_busy_pct).abs() >= 8;
        let users_changed = bg_users != prev_bg_users || bg_mode != prev_bg_mode;
        let has_user_tag = user_tags.contains_key(&t);

        if idx > 0
            && !is_handover
            && !rssi_changed
            && !sinr_changed
            && !busy_changed
            && !users_changed
            && !has_user_tag
        {
            continue;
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

        let mut cmt = String::new();
        if idx == 0 {
            if !init_header_note.is_empty() {
                cmt.push_str(&init_header_note);
            }
            if !cmt.is_empty() {
                cmt.push_str(" | ");
            }
            cmt.push_str(&format!("src={busy_src}"));
            if let Some(eta) = tdd_cal.eta_hd {
                cmt.push_str(&format!("; eta_hd={eta:.2}"));
            }
            if tdd_cal.dl_ref_mbps > 0.5 {
                cmt.push_str(&format!("; dl_ref={:.0}M", tdd_cal.dl_ref_mbps));
            }
            if tdd_cal.ul_ref_mbps > 0.5 {
                cmt.push_str(&format!("; ul_ref={:.0}M", tdd_cal.ul_ref_mbps));
            }
            if let Some(wake) = tdd_cal.wake_ms {
                cmt.push_str(&format!("; wake_ms={wake:.1}"));
            }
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
        let c_tech = if idx == 0 || rs.tech != prev_tech { rs.tech.as_str() } else { "" };
        let c_ssid = if idx == 0 || rs.ssid != prev_ssid { rs.ssid.as_str() } else { "" };
        let c_id = if idx == 0 || rs.id != prev_id { rs.id.as_str() } else { "" };
        let c_freq = if idx == 0 || rs.freq_mhz != prev_freq { rs.freq_mhz.to_string() } else { String::new() };
        let c_bw = if idx == 0 || rs.bw_mhz != prev_bw { rs.bw_mhz.to_string() } else { String::new() };
        let c_rssi = if idx == 0 || rs.rssi_dbm != prev_rssi { rs.rssi_dbm.to_string() } else { String::new() };
        let c_sinr = if idx == 0 || rs.sinr_db != prev_sinr { rs.sinr_db.to_string() } else { String::new() };
        let c_busy = if idx == 0 || busy_changed { format!("{busy_load:.2}") } else { String::new() };
        let c_users = if idx == 0 || bg_users != prev_bg_users { bg_users.to_string() } else { String::new() };
        let c_mode = if idx == 0 || bg_mode != prev_bg_mode { bg_mode.as_str() } else { "" };
        let c_qdisc = if idx == 0 || ap_qdisc != prev_qdisc { ap_qdisc.as_str() } else { "" };
        let c_tdd = if idx == 0 || tdd_ul_str != prev_tdd_ul { tdd_ul_str.as_str() } else { "" };
        let c_ap_q = if idx == 0 || est_down_q != prev_ap_q { est_down_q.to_string() } else { String::new() };
        let c_sta_q = if idx == 0 || est_up_q != prev_sta_q { est_up_q.to_string() } else { String::new() };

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
    let avg_down_pkts = if tdd_cal.dl_ref_mbps > 0.5 {
        tdd_cal.dl_ref_mbps / 12.0
    } else {
        (down_cap_sum / n_samples).max(1.0)
    };
    let avg_up_pkts = if tdd_cal.ul_ref_mbps > 0.5 {
        tdd_cal.ul_ref_mbps / 12.0
    } else {
        (up_cap_sum / n_samples).max(1.0)
    };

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
    };
    SynthesisOutput {
        csv_text: lines.join("\n") + "\n",
        summary,
    }
}
