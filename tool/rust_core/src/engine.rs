//! 4-Stage Full-Duplex & Half-Duplex Network Probe Engine (Server & Client).
//!
//! Architecture (plan.md):
//! - Stage 0 (Optional, Client/Server): Stable-network NTP offset + oscillator skew pre-calibration
//!   anchored to `CLOCK_MONOTONIC_RAW` (`clock_sync.rs`).
//! - Stage 1 (TCP Control + Lightweight PMTU): HMAC-SHA256 challenge auth carrying `clock_sync`
//!   level (`none` / `offset_only` / `offset_and_skew`), followed by a ~10-40 ms DF-bit PMTU probe
//!   testing `1472 -> 1464 -> 1400 -> 1200 B` to lock `L_wire`.
//! - Stage 2 (UDP Measurement):
//!   * Wired Full-Duplex (`*.fd.csv`): 200 ms initial zero-load floor probe -> 50 ms two-stage
//!     adaptive saturation -> bidirectional synchronized adaptive early-stop micro-drain;
//!     36-byte header with `echo_hold_us` and Linux/Android `SO_TIMESTAMPNS` kernel RX timestamps.
//!   * Wireless Half-Duplex (`*.hd.csv`): Mode B 2000 ms 4-phase TDD-Probing + Light Packet Train
//!     at `t = 0` and on every `TRIGGER_TDD` event (AP/tech/bw handover or RSSI/busy jump),
//!     interleaved with 95% zero-interference Mode A (64 B / 20 ms heartbeats + OS radio KPIs).
//! - Stage 3 (Upload & Synthesis): Client uploads 33-byte downlink arrival logs + context notes;
//!   Server runs 5-step de-aliasing synthesis (`*.fd.csv` 6-col or `*.hd.csv` 17-col).

use crate::clock_sync::{
    enable_kernel_rx_timestamp, global_clock_sync, monotonic_raw_us, recv_udp_with_ts,
    set_udp_dont_fragment, ClockCalibrationState,
};
use crate::proto::{
    hex_encode, hmac_sha256, read_frame, write_frame, ClockSyncLevel, ContextNote, RawPacketRecord,
    UdpProbeHeader, FLAG_CLOCK_SYNCED, FLAG_DRAIN_SYNC, FLAG_LIGHT_TRAIN, FLAG_TDD_CONCURRENT,
    FLAG_TDD_DL, FLAG_TDD_UL, MTU_UDP_PAYLOAD_BYTES, PKT_COMPANION_ACK, PKT_DRAIN_DELAY_PROBE,
    PKT_HEARTBEAT, PKT_INIT_FLOOR_PROBE, PKT_LIGHT_TRAIN, PKT_PMTU_PROBE, PKT_SATURATION_DATA,
    PKT_TDD_CONCURRENT, PKT_TDD_DL, PKT_TDD_UL, PMTU_CANDIDATES, SMALL_PROBE_PAYLOAD_BYTES,
    UDP_MAGIC,
};
use crate::synthesizer::{
    synthesize_lines_v2_with_sync, synthesize_radio_mobility_v2, SynthesisOutput,
};
use std::fs;
use std::io;
use std::net::{SocketAddr, TcpListener, TcpStream, UdpSocket};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU16, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// Helper mapping `CLOCK_MONOTONIC_RAW` readings to session timestamps:
/// - If both client and server have calibrated clocks, emits frozen compensated UTC us;
/// - Otherwise emits monotonic raw us relative to `origin_mono_us`.
#[derive(Debug, Clone)]
struct SessionClock {
    origin_mono_us: u64,
    use_utc_sync: bool,
    cal: ClockCalibrationState,
}

impl SessionClock {
    fn new(use_utc_sync: bool, cal: ClockCalibrationState) -> Self {
        Self {
            origin_mono_us: monotonic_raw_us(),
            use_utc_sync: use_utc_sync && cal.effective_level() != ClockSyncLevel::None,
            cal,
        }
    }

    fn from_mono_us(&self, mono_us: u64) -> u64 {
        if self.use_utc_sync {
            self.cal.mono_to_utc_us(mono_us)
        } else {
            mono_us.saturating_sub(self.origin_mono_us)
        }
    }

    fn now_us(&self) -> u64 {
        self.from_mono_us(monotonic_raw_us())
    }
}

pub fn monotonic_us(origin: Instant) -> u64 {
    origin.elapsed().as_micros() as u64
}

#[derive(Debug, Clone)]
pub struct CaptureConfig {
    pub server_addr: String,
    pub password: String,
    pub dataset: String,
    pub scenario: String,
    pub duration_ms: u64,
    pub max_rate_mbps: u32,
    pub bind_ip: Option<String>,
    pub initial_note: Option<String>,
    /// True = Half-Duplex Wireless Trace (`datasets/wireless/.../*.hd.csv`);
    /// False = Full-Duplex Wired Trace (`datasets/wired/.../*.fd.csv`).
    pub wireless_mode: bool,
}

#[derive(Debug, Clone, Default)]
pub struct LiveTelemetry {
    pub running: bool,
    pub finished: bool,
    pub elapsed_ms: u64,
    pub duration_ms: u64,
    pub up_rate_mbps: f64,
    pub down_rate_mbps: f64,
    pub rtt_ms: f64,
    pub base_rtt_ms: f64,
    pub base_up_delay_ms: f64,
    pub base_down_delay_ms: f64,
    pub up_pkts: u64,
    pub down_pkts: u64,
    pub pmtu_bytes: u16,
    pub phase_label: String,
    pub clock_sync_mode: String,
    pub clock_check_diff_ms: f64,
    pub tdd_count: u32,
    pub saved_server_path: String,
    pub csv_preview: String,
    pub error: String,
}

fn trace_filename(scenario: &str, wireless_mode: bool) -> String {
    if wireless_mode {
        if scenario.ends_with(".hd") {
            format!("{scenario}.csv")
        } else {
            format!("{scenario}.hd.csv")
        }
    } else if scenario.ends_with(".fd") {
        format!("{scenario}.csv")
    } else {
        format!("{scenario}.fd.csv")
    }
}

fn sat_gap_ns(rate_mbps: f64, payload_bytes: usize) -> u64 {
    let bits_per_sec = (rate_mbps * 1_000_000.0).max(1_000_000.0);
    let wire_bits = ((payload_bytes + 28) as f64) * 8.0;
    ((wire_bits * 1_000_000_000.0 / bits_per_sec) as u64).clamp(500, 10_000_000)
}

/// Wireless 2000 ms 4-phase TDD-Probing + Light Packet Train state machine (plan.md).
/// Returns `(pkt_type, flags, pkt_len, gap_ns, phase_name)`.
fn wireless_tdd_step(
    elapsed_ms: u64,
    win_start_ms: Option<u64>,
    is_server: bool,
    target_rate_mbps: f64,
    l_wire: usize,
) -> (u8, u8, usize, u64, &'static str) {
    if let Some(start) = win_start_ms {
        if elapsed_ms >= start && elapsed_ms < start + 2000 {
            let phase_ms = elapsed_ms - start;
            let sat_gap = sat_gap_ns(target_rate_mbps, l_wire);
            return match phase_ms {
                // Phase 1 (0..700 ms): DL-only saturation + UL 50 ms lightweight feedback
                0..=699 => {
                    if is_server {
                        (PKT_TDD_DL, FLAG_TDD_DL, l_wire, sat_gap, "TDD_P1_DL")
                    } else {
                        (
                            PKT_COMPANION_ACK,
                            FLAG_TDD_DL,
                            SMALL_PROBE_PAYLOAD_BYTES,
                            50_000_000,
                            "TDD_P1_DL",
                        )
                    }
                }
                // Phase 2a (700..830 ms): Micro-drain
                700..=829 => (
                    PKT_DRAIN_DELAY_PROBE,
                    0,
                    SMALL_PROBE_PAYLOAD_BYTES,
                    4_000_000,
                    "TDD_P2_DRAIN",
                ),
                // Phase 2b (830..900 ms): Light Packet Train (35-45 pkts) to detect PSM/DRX wake-up
                830..=899 => {
                    if is_server {
                        (
                            PKT_LIGHT_TRAIN,
                            FLAG_LIGHT_TRAIN,
                            1000.min(l_wire),
                            1_500_000,
                            "TDD_P2_TRAIN",
                        )
                    } else {
                        (
                            PKT_DRAIN_DELAY_PROBE,
                            0,
                            SMALL_PROBE_PAYLOAD_BYTES,
                            4_000_000,
                            "TDD_P2_TRAIN",
                        )
                    }
                }
                // Phase 3 (900..1600 ms): UL-only saturation + DL 50 ms lightweight feedback
                900..=1599 => {
                    if is_server {
                        (
                            PKT_COMPANION_ACK,
                            FLAG_TDD_UL,
                            SMALL_PROBE_PAYLOAD_BYTES,
                            50_000_000,
                            "TDD_P3_UL",
                        )
                    } else {
                        (PKT_TDD_UL, FLAG_TDD_UL, l_wire, sat_gap, "TDD_P3_UL")
                    }
                }
                // Phase 4a (1600..1850 ms): Micro-drain
                1600..=1849 => (
                    PKT_DRAIN_DELAY_PROBE,
                    0,
                    SMALL_PROBE_PAYLOAD_BYTES,
                    4_000_000,
                    "TDD_P4_DRAIN",
                ),
                // Phase 4b (1850..2000 ms): 150 ms bidirectional concurrent window -> eta_hd
                _ => (
                    PKT_TDD_CONCURRENT,
                    FLAG_TDD_CONCURRENT,
                    l_wire,
                    sat_gap,
                    "TDD_P4_CONC",
                ),
            };
        }
    }
    (
        PKT_HEARTBEAT,
        0,
        SMALL_PROBE_PAYLOAD_BYTES,
        20_000_000,
        "MODE_A_MOBILITY",
    )
}

fn sanitize_path_component(raw: &str, fallback: &str) -> String {
    let cleaned: String = raw
        .trim()
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '_' || c == '-' {
                c
            } else {
                '_'
            }
        })
        .collect();
    if cleaned.is_empty() {
        fallback.to_string()
    } else {
        cleaned
    }
}

fn encode_records_and_notes(records: &[RawPacketRecord], notes: &[ContextNote]) -> Vec<u8> {
    let mut out = Vec::with_capacity(8 + records.len() * RawPacketRecord::BYTES + notes.len() * 32);
    out.extend_from_slice(&(records.len() as u32).to_be_bytes());
    for r in records {
        r.encode(&mut out);
    }
    out.extend_from_slice(&(notes.len() as u32).to_be_bytes());
    for n in notes {
        out.extend_from_slice(&n.time_ms.to_be_bytes());
        let bytes = n.note.as_bytes();
        out.extend_from_slice(&(bytes.len() as u32).to_be_bytes());
        out.extend_from_slice(bytes);
    }
    out
}

fn decode_records_and_notes(buf: &[u8]) -> io::Result<(Vec<RawPacketRecord>, Vec<ContextNote>)> {
    if buf.len() < 4 {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "short buffer"));
    }
    let n_rec = u32::from_be_bytes([buf[0], buf[1], buf[2], buf[3]]) as usize;
    let mut pos = 4;
    let mut records = Vec::with_capacity(n_rec.min(500_000));
    for _ in 0..n_rec {
        if pos + RawPacketRecord::BYTES > buf.len() {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "truncated record",
            ));
        }
        if let Some(r) = RawPacketRecord::decode(&buf[pos..pos + RawPacketRecord::BYTES]) {
            records.push(r);
        }
        pos += RawPacketRecord::BYTES;
    }
    if pos + 4 > buf.len() {
        return Ok((records, Vec::new()));
    }
    let n_notes = u32::from_be_bytes([buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]]) as usize;
    pos += 4;
    let mut notes = Vec::with_capacity(n_notes.min(20_000));
    for _ in 0..n_notes {
        if pos + 12 > buf.len() {
            break;
        }
        let time_ms = u64::from_be_bytes([
            buf[pos],
            buf[pos + 1],
            buf[pos + 2],
            buf[pos + 3],
            buf[pos + 4],
            buf[pos + 5],
            buf[pos + 6],
            buf[pos + 7],
        ]);
        pos += 8;
        let slen =
            u32::from_be_bytes([buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]]) as usize;
        pos += 4;
        if pos + slen > buf.len() {
            break;
        }
        let note = String::from_utf8_lossy(&buf[pos..pos + slen]).into_owned();
        pos += slen;
        notes.push(ContextNote { time_ms, note });
    }
    Ok((records, notes))
}

/// Lightweight Stage-1 PMTU probe (`1472 -> 1464 -> 1400 -> 1200 B` with DF bit).
/// Runs in ~2-40 ms before Stage 2 begins and returns the largest unfragmented UDP payload `L_wire`.
fn run_client_pmtu_probe(udp: &UdpSocket, session_id: u32, clock: &SessionClock) -> usize {
    set_udp_dont_fragment(udp, true);
    let _ = udp.set_read_timeout(Some(Duration::from_millis(8)));
    let mut tx_buf = [0u8; MTU_UDP_PAYLOAD_BYTES];
    let mut rx_buf = [0u8; 2048];
    let mut best_len: Option<usize> = None;

    for (idx, &cand_len) in PMTU_CANDIDATES.iter().enumerate() {
        let hdr = UdpProbeHeader {
            magic: UDP_MAGIC,
            pkt_type: PKT_PMTU_PROBE,
            flags: 0,
            session_id,
            seq: idx as u32 + 1,
            cycle_id: 0,
            payload_len: cand_len as u16,
            tx_us: clock.now_us(),
            echo_peer_tx_us: 0,
            echo_hold_us: 0,
        };
        hdr.encode(&mut tx_buf[..cand_len]);
        if udp.send(&tx_buf[..cand_len]).is_err() {
            // Immediate EMSGSIZE from kernel DF check -> try smaller candidate!
            continue;
        }
        let deadline = Instant::now() + Duration::from_millis(12);
        while Instant::now() < deadline {
            match udp.recv(&mut rx_buf) {
                Ok(n) if n >= 36 => {
                    if let Some(resp) = UdpProbeHeader::decode(&rx_buf[..n]) {
                        if resp.session_id == session_id && resp.pkt_type == PKT_PMTU_PROBE {
                            let echoed = resp.payload_len as usize;
                            if echoed >= 1200 && echoed <= MTU_UDP_PAYLOAD_BYTES {
                                best_len = Some(best_len.map_or(echoed, |b| b.max(echoed)));
                                if echoed == cand_len {
                                    set_udp_dont_fragment(udp, false);
                                    let _ = udp.set_read_timeout(Some(Duration::from_millis(20)));
                                    return echoed;
                                }
                            }
                        }
                    }
                }
                _ => break,
            }
        }
    }

    set_udp_dont_fragment(udp, false);
    let _ = udp.set_read_timeout(Some(Duration::from_millis(20)));
    best_len.unwrap_or(1464)
}

// ---------------------------------------------------------------------------
// Trace Server Implementation
// ---------------------------------------------------------------------------

pub struct ServerConfig {
    pub listen_addr: String,
    pub password: String,
    /// Root datasets directory (saves to `<datasets_dir>/wireless/...` or `<datasets_dir>/wired/...`).
    pub datasets_dir: PathBuf,
}

pub fn handle_server_client(
    mut stream: TcpStream,
    password: String,
    datasets_dir: PathBuf,
    session_seq: u32,
) -> io::Result<PathBuf> {
    stream.set_nodelay(true)?;
    stream.set_read_timeout(Some(Duration::from_secs(300)))?;
    stream.set_write_timeout(Some(Duration::from_secs(60)))?;

    // 1. Issue 16-byte challenge nonce
    let now_ns = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let nonce_str = format!("{now_ns:016x}-{session_seq:08x}");
    write_frame(&mut stream, nonce_str.as_bytes())?;

    // 2. Read command:
    //    - "UPLOAD <hmac_hex> <category> <dataset> <scenario>"
    //    - "AUTH <hmac_hex> <dataset> <scenario> <duration_ms> <max_rate_mbps> [mode] [save|preview] [clock_sync]"
    let auth_frame = read_frame(&mut stream, 4096)?;
    let auth_text = String::from_utf8_lossy(&auth_frame);
    let parts: Vec<&str> = auth_text.split_whitespace().collect();

    if parts.len() >= 5 && parts[0] == "UPLOAD" {
        let client_hmac = parts[1];
        let expected_hmac = hex_encode(&hmac_sha256(password.as_bytes(), nonce_str.as_bytes()));
        if client_hmac != expected_hmac {
            let _ = write_frame(&mut stream, b"ERR invalid_password");
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "invalid password HMAC",
            ));
        }
        let category = if parts[2] == "wireless" {
            "wireless"
        } else {
            "wired"
        };
        let dataset = sanitize_path_component(parts[3], "field");
        let scenario = sanitize_path_component(parts[4], "capture");
        let csv_bytes = read_frame(&mut stream, 64 * 1024 * 1024)?;
        let target_dir = datasets_dir.join(category).join(&dataset);
        fs::create_dir_all(&target_dir)?;
        let csv_path = target_dir.join(trace_filename(&scenario, category == "wireless"));
        fs::write(&csv_path, &csv_bytes)?;
        let resp = format!("SAVED {}", csv_path.display());
        write_frame(&mut stream, resp.as_bytes())?;
        return Ok(csv_path);
    }

    if parts.len() < 6 || parts[0] != "AUTH" {
        let _ = write_frame(&mut stream, b"ERR malformed_auth");
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "malformed auth",
        ));
    }

    let client_hmac = parts[1];
    let dataset = sanitize_path_component(parts[2], "field");
    let scenario = sanitize_path_component(parts[3], "capture");
    let duration_ms: u64 = parts[4].parse().unwrap_or(10_000).clamp(200, 600_000);
    let max_rate_mbps: u32 = parts[5].parse().unwrap_or(48).clamp(1, 2000);
    let mode_tok = parts.get(6).copied().unwrap_or("wired");
    let wireless_mode = mode_tok == "wireless" || mode_tok == "radio";
    let save_mode_tok = parts.get(7).copied().unwrap_or("save");
    let save_to_disk = save_mode_tok != "preview";
    let client_clock_sync = parts
        .get(8)
        .map(|s| ClockSyncLevel::from_str_token(s))
        .unwrap_or(ClockSyncLevel::None);

    let expected_hmac = hex_encode(&hmac_sha256(password.as_bytes(), nonce_str.as_bytes()));
    if client_hmac != expected_hmac {
        let _ = write_frame(&mut stream, b"ERR invalid_password");
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "invalid password HMAC",
        ));
    }

    let srv_cal = global_clock_sync().snapshot();
    let srv_clock_sync = srv_cal.effective_level();
    let both_clock_synced =
        client_clock_sync != ClockSyncLevel::None && srv_clock_sync != ClockSyncLevel::None;

    // 3. Bind session UDP socket on same IP as TCP server endpoint
    let local_ip = stream.local_addr()?.ip();
    let udp_sock = UdpSocket::bind(SocketAddr::new(local_ip, 0))?;
    let udp_port = udp_sock.local_addr()?.port();
    udp_sock.set_read_timeout(Some(Duration::from_millis(20)))?;
    let use_kernel_ts = enable_kernel_rx_timestamp(&udp_sock);

    let ok_msg = format!(
        "OK {session_seq} {udp_port} {}",
        srv_clock_sync.as_str()
    );
    write_frame(&mut stream, ok_msg.as_bytes())?;

    // 4. Dedicated RX Thread + Dedicated TX Pacer Thread on the Server
    let origin = Instant::now();
    let session_clock = Arc::new(SessionClock::new(both_clock_synced, srv_cal));
    let stop_flag = Arc::new(AtomicBool::new(false));
    let up_records: Arc<Mutex<Vec<RawPacketRecord>>> =
        Arc::new(Mutex::new(Vec::with_capacity(131_072)));
    let peer_addr_slot: Arc<Mutex<Option<SocketAddr>>> = Arc::new(Mutex::new(None));
    let last_peer_tx_us = Arc::new(AtomicU64::new(0));
    let last_peer_rx_us = Arc::new(AtomicU64::new(0));
    let rx_bytes_window = Arc::new(AtomicU64::new(0));
    let rx_loss_window = Arc::new(AtomicU64::new(0));
    let latest_rtt_us = Arc::new(AtomicU64::new(20_000));
    let min_rtt_us = Arc::new(AtomicU64::new(u64::MAX));
    let peer_in_drain = Arc::new(AtomicBool::new(false));
    let negotiated_l_wire = Arc::new(AtomicU16::new(MTU_UDP_PAYLOAD_BYTES as u16));
    let server_tdd_trigger_ms = Arc::new(AtomicU64::new(0));

    // Server Dedicated RX Thread
    let udp_rx = udp_sock.try_clone()?;
    let stop_rx = Arc::clone(&stop_flag);
    let up_rec_rx = Arc::clone(&up_records);
    let peer_slot_rx = Arc::clone(&peer_addr_slot);
    let last_peer_tx_rx = Arc::clone(&last_peer_tx_us);
    let last_peer_rx_rx = Arc::clone(&last_peer_rx_us);
    let rx_bytes_rx = Arc::clone(&rx_bytes_window);
    let rx_loss_rx = Arc::clone(&rx_loss_window);
    let latest_rtt_rx = Arc::clone(&latest_rtt_us);
    let min_rtt_rx = Arc::clone(&min_rtt_us);
    let peer_drain_rx = Arc::clone(&peer_in_drain);
    let l_wire_rx = Arc::clone(&negotiated_l_wire);
    let srv_tdd_rx = Arc::clone(&server_tdd_trigger_ms);
    let clock_rx = Arc::clone(&session_clock);

    let rx_handle = thread::spawn(move || {
        let mut buf = [0u8; 2048];
        let mut local_records = Vec::with_capacity(131_072);
        let mut prev_up_seq: Option<u32> = None;

        while !stop_rx.load(Ordering::Relaxed)
            && origin.elapsed() < Duration::from_millis(duration_ms + 5000)
        {
            if let Ok((n, Some(src), rx_mono_us)) =
                recv_udp_with_ts(&udp_rx, &mut buf, use_kernel_ts, false)
            {
                let rx_ts_us = clock_rx.from_mono_us(rx_mono_us);
                if let Some(hdr) = UdpProbeHeader::decode(&buf[..n]) {
                    if hdr.session_id == session_seq {
                        if let Ok(mut p) = peer_slot_rx.lock() {
                            if p.is_none() {
                                *p = Some(src);
                            }
                        }

                        // Echo Stage-1 PMTU probe immediately and record negotiated L_wire
                        if hdr.pkt_type == PKT_PMTU_PROBE {
                            let mut echo_hdr = hdr;
                            echo_hdr.tx_us = clock_rx.now_us();
                            echo_hdr.echo_peer_tx_us = hdr.tx_us;
                            echo_hdr.echo_hold_us = 0;
                            let echo_len = n.min(MTU_UDP_PAYLOAD_BYTES);
                            echo_hdr.payload_len = echo_len as u16;
                            echo_hdr.encode(&mut buf[..echo_len]);
                            let _ = udp_rx.send_to(&buf[..echo_len], src);
                            if echo_len >= 1200 && echo_len <= MTU_UDP_PAYLOAD_BYTES {
                                l_wire_rx.store(echo_len as u16, Ordering::Relaxed);
                            }
                            continue;
                        }

                        if (hdr.payload_len as usize) >= 1200
                            && (hdr.payload_len as usize) <= MTU_UDP_PAYLOAD_BYTES
                        {
                            l_wire_rx.store(hdr.payload_len, Ordering::Relaxed);
                        }

                        last_peer_tx_rx.store(hdr.tx_us, Ordering::Relaxed);
                        last_peer_rx_rx.store(rx_ts_us, Ordering::Relaxed);
                        rx_bytes_rx.fetch_add(n as u64, Ordering::Relaxed);
                        peer_drain_rx.store(
                            (hdr.flags & FLAG_DRAIN_SYNC) != 0,
                            Ordering::Relaxed,
                        );

                        if let Some(ps) = prev_up_seq {
                            if hdr.seq > ps + 1 {
                                rx_loss_rx.fetch_add((hdr.seq - ps - 1) as u64, Ordering::Relaxed);
                            }
                        }
                        prev_up_seq = Some(hdr.seq);

                        // Synchronize wireless TDD re-calibration windows on client FLAG_TDD_DL
                        if wireless_mode && (hdr.flags & FLAG_TDD_DL) != 0 {
                            let cur_ms = origin.elapsed().as_millis() as u64;
                            let prev = srv_tdd_rx.load(Ordering::Relaxed);
                            if cur_ms >= prev + 2000 {
                                srv_tdd_rx.store(cur_ms, Ordering::Relaxed);
                            }
                        }

                        let raw_span = if hdr.echo_peer_tx_us > 0 && rx_ts_us > hdr.echo_peer_tx_us {
                            rx_ts_us - hdr.echo_peer_tx_us
                        } else {
                            0
                        };
                        let rtt_echo_us = if raw_span > hdr.echo_hold_us as u64 {
                            raw_span - hdr.echo_hold_us as u64
                        } else {
                            0
                        };
                        if rtt_echo_us > 0 && rtt_echo_us < 5_000_000 {
                            latest_rtt_rx.store(rtt_echo_us, Ordering::Relaxed);
                            let mut cur_min = min_rtt_rx.load(Ordering::Relaxed);
                            while rtt_echo_us < cur_min {
                                match min_rtt_rx.compare_exchange_weak(
                                    cur_min,
                                    rtt_echo_us,
                                    Ordering::Relaxed,
                                    Ordering::Relaxed,
                                ) {
                                    Ok(_) => break,
                                    Err(actual) => cur_min = actual,
                                }
                            }
                        }

                        local_records.push(RawPacketRecord {
                            seq: hdr.seq,
                            pkt_type: hdr.pkt_type,
                            cycle_id: hdr.cycle_id,
                            size_bytes: n as u16,
                            tx_us: hdr.tx_us,
                            rx_us: rx_ts_us,
                            rtt_echo_us,
                        });
                    }
                }
            }
        }
        if let Ok(mut guard) = up_rec_rx.lock() {
            *guard = local_records;
        }
    });

    // Server Dedicated TX Pacer Thread
    let udp_tx = udp_sock.try_clone()?;
    let stop_tx = Arc::clone(&stop_flag);
    let peer_slot_tx = Arc::clone(&peer_addr_slot);
    let last_peer_tx_tx = Arc::clone(&last_peer_tx_us);
    let last_peer_rx_tx = Arc::clone(&last_peer_rx_us);
    let rx_bytes_tx = Arc::clone(&rx_bytes_window);
    let rx_loss_tx = Arc::clone(&rx_loss_window);
    let latest_rtt_tx = Arc::clone(&latest_rtt_us);
    let min_rtt_tx = Arc::clone(&min_rtt_us);
    let peer_drain_tx = Arc::clone(&peer_in_drain);
    let l_wire_tx = Arc::clone(&negotiated_l_wire);
    let srv_tdd_tx = Arc::clone(&server_tdd_trigger_ms);
    let clock_tx = Arc::clone(&session_clock);

    let tx_handle = thread::spawn(move || {
        let mut down_seq: u32 = 1;
        let mut window_start = Instant::now();
        let max_rate = (max_rate_mbps as f64).max(1.0);
        let mut target_down_rate_mbps = if duration_ms <= 800 {
            max_rate
        } else {
            max_rate.min(24.0).max(4.0)
        };
        let mut consec_clean_50ms = 0u32;
        let mut prev_win_rtt_ms = 0.0f64;
        let mut cur_cycle_peak_qd_ms = 0.0f64;
        let mut prev_cycle_peak_qd_ms = 100.0f64;
        let mut last_cycle_id: u16 = 0;
        let mut drain_floor_since: Option<Instant> = None;
        let mut drain_entered_at: Option<Instant> = None;
        let mut early_exited_cycle: Option<u16> = None;

        let mut next_down_tx = Instant::now();
        let mut tx_buf = [0u8; MTU_UDP_PAYLOAD_BYTES];
        let mut cached_peer: Option<SocketAddr> = None;
        let floor_end_ms = if duration_ms >= 1500 {
            200u64
        } else {
            (duration_ms / 5).min(80)
        };

        while !stop_tx.load(Ordering::Relaxed)
            && origin.elapsed() < Duration::from_millis(duration_ms + 500)
        {
            if cached_peer.is_none() {
                if let Ok(g) = peer_slot_tx.lock() {
                    cached_peer = *g;
                }
                if cached_peer.is_none() {
                    thread::sleep(Duration::from_millis(1));
                    next_down_tx = Instant::now();
                    continue;
                }
            }
            let client_udp = cached_peer.unwrap();

            // 50 ms two-stage fast adaptive saturation controller (plan.md)
            let win_el = window_start.elapsed().as_secs_f64();
            if win_el >= 0.05 {
                let bytes = rx_bytes_tx.swap(0, Ordering::Relaxed);
                let losses = rx_loss_tx.swap(0, Ordering::Relaxed);
                let obs_mbps = (bytes as f64 * 8.0) / (win_el * 1_000_000.0);
                let cur_rtt_ms = (latest_rtt_tx.load(Ordering::Relaxed) as f64) / 1000.0;
                let base_rtt_raw = min_rtt_tx.load(Ordering::Relaxed);
                let base_rtt_ms = if base_rtt_raw != u64::MAX {
                    (base_rtt_raw as f64) / 1000.0
                } else {
                    cur_rtt_ms
                };
                let qd_ms = (cur_rtt_ms - base_rtt_ms).max(0.0);
                cur_cycle_peak_qd_ms = cur_cycle_peak_qd_ms.max(qd_ms);

                let queue_rising = qd_ms > 3.0 && cur_rtt_ms > prev_win_rtt_ms + 1.0;
                if losses == 0 && !queue_rising {
                    consec_clean_50ms = consec_clean_50ms.saturating_add(1);
                    if consec_clean_50ms >= 2 {
                        // Two consecutive clean 50 ms windows -> 1.75x ramp up
                        target_down_rate_mbps = (target_down_rate_mbps * 1.75)
                            .max(obs_mbps * 1.25)
                            .clamp(1.0, max_rate);
                        consec_clean_50ms = 0;
                    }
                } else {
                    consec_clean_50ms = 0;
                    if obs_mbps > 1.0 {
                        target_down_rate_mbps = (obs_mbps * 1.20).clamp(1.0, max_rate);
                    } else {
                        target_down_rate_mbps = max_rate;
                    }
                }
                prev_win_rtt_ms = cur_rtt_ms;
                window_start = Instant::now();
            }

            let elapsed_ms = origin.elapsed().as_millis() as u64;
            if elapsed_ms > duration_ms {
                break;
            }
            let l_wire = (l_wire_tx.load(Ordering::Relaxed) as usize)
                .clamp(1200, MTU_UDP_PAYLOAD_BYTES);
            let cycle_id = (elapsed_ms / 2000) as u16;
            if cycle_id != last_cycle_id {
                prev_cycle_peak_qd_ms = cur_cycle_peak_qd_ms.max(40.0);
                cur_cycle_peak_qd_ms = 0.0;
                drain_floor_since = None;
                drain_entered_at = None;
                last_cycle_id = cycle_id;
            }

            let phase_ms = elapsed_ms % 2000;
            let (pkt_type, mut pkt_flags, pkt_len, gap_ns) = if wireless_mode {
                let tdd_start = srv_tdd_tx.load(Ordering::Relaxed);
                let (pt, pf, pl, gn, _) = wireless_tdd_step(
                    elapsed_ms,
                    Some(tdd_start),
                    true,
                    target_down_rate_mbps,
                    l_wire,
                );
                (pt, pf, pl, gn)
            } else if elapsed_ms < floor_end_ms {
                (
                    PKT_INIT_FLOOR_PROBE,
                    0u8,
                    SMALL_PROBE_PAYLOAD_BYTES,
                    2_000_000u64,
                )
            } else {
                let drain_max_ms = (1.5 * prev_cycle_peak_qd_ms).clamp(150.0, 800.0) as u64;
                let drain_start_ms = 2000u64.saturating_sub(drain_max_ms);
                let in_scheduled_drain =
                    phase_ms >= drain_start_ms && early_exited_cycle != Some(cycle_id);
                let should_drain = in_scheduled_drain || peer_drain_tx.load(Ordering::Relaxed);

                if should_drain {
                    let entered = *drain_entered_at.get_or_insert_with(Instant::now);
                    let cur_rtt_ms = (latest_rtt_tx.load(Ordering::Relaxed) as f64) / 1000.0;
                    let base_rtt_raw = min_rtt_tx.load(Ordering::Relaxed);
                    let base_rtt_ms = if base_rtt_raw != u64::MAX {
                        (base_rtt_raw as f64) / 1000.0
                    } else {
                        cur_rtt_ms
                    };
                    if cur_rtt_ms <= base_rtt_ms + 1.5 {
                        let since = *drain_floor_since.get_or_insert_with(Instant::now);
                        if entered.elapsed() >= Duration::from_millis(50)
                            && since.elapsed() >= Duration::from_millis(30)
                            && !peer_drain_tx.load(Ordering::Relaxed)
                        {
                            early_exited_cycle = Some(cycle_id);
                        }
                    } else {
                        drain_floor_since = None;
                    }
                    (
                        PKT_DRAIN_DELAY_PROBE,
                        FLAG_DRAIN_SYNC,
                        SMALL_PROBE_PAYLOAD_BYTES,
                        2_000_000u64,
                    )
                } else {
                    drain_entered_at = None;
                    drain_floor_since = None;
                    (
                        PKT_SATURATION_DATA,
                        0u8,
                        l_wire,
                        sat_gap_ns(target_down_rate_mbps, l_wire),
                    )
                }
            };
            if both_clock_synced {
                pkt_flags |= FLAG_CLOCK_SYNCED;
            }

            let now = Instant::now();
            if now < next_down_tx {
                let wait = next_down_tx - now;
                if wait > Duration::from_micros(250) {
                    thread::sleep(wait - Duration::from_micros(100));
                } else {
                    std::hint::spin_loop();
                }
                continue;
            }

            let mut sent_burst = 0;
            while Instant::now() >= next_down_tx && sent_burst < 32 {
                let tx_ts_us = clock_tx.now_us();
                let peer_rx = last_peer_rx_tx.load(Ordering::Relaxed);
                let hold_us = if peer_rx > 0 && tx_ts_us >= peer_rx {
                    (tx_ts_us - peer_rx).min(u32::MAX as u64) as u32
                } else {
                    0
                };
                let hdr = UdpProbeHeader {
                    magic: UDP_MAGIC,
                    pkt_type,
                    flags: pkt_flags,
                    session_id: session_seq,
                    seq: down_seq,
                    cycle_id,
                    payload_len: pkt_len as u16,
                    tx_us: tx_ts_us,
                    echo_peer_tx_us: last_peer_tx_tx.load(Ordering::Relaxed),
                    echo_hold_us: hold_us,
                };
                down_seq = down_seq.wrapping_add(1);
                hdr.encode(&mut tx_buf[..pkt_len]);
                let _ = udp_tx.send_to(&tx_buf[..pkt_len], client_udp);
                next_down_tx += Duration::from_nanos(gap_ns);
                sent_burst += 1;
            }
            if Instant::now() > next_down_tx + Duration::from_millis(10) {
                next_down_tx = Instant::now();
            }
        }
    });

    // 5. Wait for Client to upload its downlink records & physical context notes
    let upload_frame = read_frame(&mut stream, 64 * 1024 * 1024)?;
    stop_flag.store(true, Ordering::Relaxed);
    let _ = tx_handle.join();
    let _ = rx_handle.join();

    let (down_records, notes) = decode_records_and_notes(&upload_frame)?;
    let up_recs = up_records.lock().map(|g| g.clone()).unwrap_or_default();

    // 6. Synthesize Wireless Mobility CSV (`*.hd.csv`) or Full-Duplex Wired CSV (`*.fd.csv`)
    let synth: SynthesisOutput = if wireless_mode {
        synthesize_radio_mobility_v2(&up_recs, &down_records, &notes, duration_ms)
    } else {
        synthesize_lines_v2_with_sync(
            &up_recs,
            &down_records,
            &notes,
            duration_ms,
            both_clock_synced,
        )
    };
    let category = if wireless_mode { "wireless" } else { "wired" };
    let fname = trace_filename(&scenario, wireless_mode);
    let target_dir = datasets_dir.join(category).join(&dataset);
    let csv_path = target_dir.join(&fname);
    if save_to_disk {
        fs::create_dir_all(&target_dir)?;
        fs::write(&csv_path, synth.csv_text.as_bytes())?;
    }

    // 7. Send response frame back to Client
    let preview_text = if save_to_disk {
        let preview_lines: Vec<&str> = synth.csv_text.lines().take(400).collect();
        preview_lines.join("\n")
    } else {
        synth.csv_text.clone()
    };
    let status_line = if save_to_disk {
        format!("SAVED {}", csv_path.display())
    } else {
        format!("PREVIEW {category}/{dataset}/{fname}")
    };
    let response_text = format!(
        "{}\nSUMMARY duration_ms={} up_pkts={} down_pkts={} avg_up_pkts_ms={:.3} avg_down_pkts_ms={:.3} base_up_delay_ms={:.2} base_down_delay_ms={:.2} up_queue_pkts={} down_queue_pkts={} up_drops={} down_drops={} rows={} clock_diff_ms={:.2}\n{}",
        status_line,
        synth.summary.duration_ms,
        up_recs.len(),
        down_records.len(),
        synth.summary.avg_up_pkts_per_ms,
        synth.summary.avg_down_pkts_per_ms,
        synth.summary.base_up_delay_ms,
        synth.summary.base_down_delay_ms,
        synth.summary.est_up_queue_packets,
        synth.summary.est_down_queue_packets,
        synth.summary.up_non_congestion_drops,
        synth.summary.down_non_congestion_drops,
        synth.summary.total_csv_rows,
        synth.summary.clock_self_check_diff_ms,
        preview_text
    );
    write_frame(&mut stream, response_text.as_bytes())?;
    Ok(csv_path)
}

pub fn run_server_blocking(cfg: ServerConfig, max_sessions: Option<usize>) -> io::Result<()> {
    let listener = TcpListener::bind(&cfg.listen_addr)?;
    fs::create_dir_all(cfg.datasets_dir.join("wireless"))?;
    fs::create_dir_all(cfg.datasets_dir.join("wired"))?;
    let mut count = 0usize;
    for incoming in listener.incoming() {
        let stream = incoming?;
        count += 1;
        let pwd = cfg.password.clone();
        let dir = cfg.datasets_dir.clone();
        let seq = count as u32;
        if max_sessions == Some(1) {
            handle_server_client(stream, pwd, dir, seq)?;
            break;
        } else {
            thread::spawn(move || {
                let _ = handle_server_client(stream, pwd, dir, seq);
            });
            if let Some(limit) = max_sessions {
                if count >= limit {
                    break;
                }
            }
        }
    }
    Ok(())
}

// ---------------------------------------------------------------------------
// Trace Client Implementation (Shared by CLI, Android FFI, and Desktop FFI)
// ---------------------------------------------------------------------------

pub struct ClientSessionHandle {
    pub stop_flag: Arc<AtomicBool>,
    pub telemetry: Arc<Mutex<LiveTelemetry>>,
    pub notes: Arc<Mutex<Vec<ContextNote>>>,
    pub start_instant: Instant,
}

impl ClientSessionHandle {
    pub fn push_note(&self, note: String) {
        let t_ms = self.start_instant.elapsed().as_millis() as u64;
        if let Ok(mut guard) = self.notes.lock() {
            guard.push(ContextNote { time_ms: t_ms, note });
        }
    }

    pub fn snapshot(&self) -> LiveTelemetry {
        self.telemetry
            .lock()
            .map(|g| g.clone())
            .unwrap_or_default()
    }

    pub fn stop(&self) {
        self.stop_flag.store(true, Ordering::Relaxed);
    }
}

pub fn run_capture_client(
    cfg: CaptureConfig,
    handle: Arc<ClientSessionHandle>,
) -> io::Result<LiveTelemetry> {
    let client_cal = global_clock_sync().snapshot();
    let client_sync_level = client_cal.effective_level();

    {
        if let Ok(mut t) = handle.telemetry.lock() {
            t.running = true;
            t.finished = false;
            t.duration_ms = cfg.duration_ms;
            t.clock_sync_mode = client_sync_level.as_str().to_string();
            t.pmtu_bytes = MTU_UDP_PAYLOAD_BYTES as u16;
            t.phase_label = if cfg.wireless_mode {
                "TDD_P1_DL".to_string()
            } else {
                "FLOOR_PROBE".to_string()
            };
            t.tdd_count = if cfg.wireless_mode { 1 } else { 0 };
            t.error.clear();
        }
    }
    if let Some(ref init_note) = cfg.initial_note {
        if !init_note.trim().is_empty() {
            if let Ok(mut g) = handle.notes.lock() {
                g.push(ContextNote {
                    time_ms: 0,
                    note: init_note.trim().to_string(),
                });
            }
        }
    }

    // 1. Connect TCP Control Channel to Server
    let mut tcp = TcpStream::connect(&cfg.server_addr)?;
    tcp.set_nodelay(true)?;
    tcp.set_read_timeout(Some(Duration::from_secs(120)))?;
    tcp.set_write_timeout(Some(Duration::from_secs(60)))?;

    // 2. Receive challenge nonce and authenticate with HMAC-SHA256 + clock_sync status
    let nonce_bytes = read_frame(&mut tcp, 1024)?;
    let hmac_hex = hex_encode(&hmac_sha256(cfg.password.as_bytes(), &nonce_bytes));
    let mode_token = if cfg.wireless_mode {
        "wireless"
    } else {
        "wired"
    };
    let save_token = if cfg
        .initial_note
        .as_deref()
        .unwrap_or("")
        .contains("save=manual")
    {
        "preview"
    } else {
        "save"
    };
    let auth_cmd = format!(
        "AUTH {} {} {} {} {} {} {} {}",
        hmac_hex,
        sanitize_path_component(&cfg.dataset, "field"),
        sanitize_path_component(&cfg.scenario, "trace"),
        cfg.duration_ms,
        cfg.max_rate_mbps.max(1),
        mode_token,
        save_token,
        client_sync_level.as_str()
    );
    write_frame(&mut tcp, auth_cmd.as_bytes())?;

    let resp_bytes = read_frame(&mut tcp, 1024)?;
    let resp_str = String::from_utf8_lossy(&resp_bytes);
    let rparts: Vec<&str> = resp_str.split_whitespace().collect();
    if rparts.len() < 3 || rparts[0] != "OK" {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("server rejected authentication: {resp_str}"),
        ));
    }
    let session_id: u32 = rparts[1].parse().unwrap_or(1);
    let udp_port: u16 = rparts[2].parse().unwrap_or(0);
    let server_sync_level = rparts
        .get(3)
        .map(|s| ClockSyncLevel::from_str_token(s))
        .unwrap_or(ClockSyncLevel::None);
    let both_clock_synced =
        client_sync_level != ClockSyncLevel::None && server_sync_level != ClockSyncLevel::None;

    let server_ip = tcp.peer_addr()?.ip();
    let server_udp_addr = SocketAddr::new(server_ip, udp_port);

    // 3. Bind local UDP socket (optionally pinned to specific wired/wireless interface IP)
    let bind_addr = match cfg.bind_ip {
        Some(ref ip_s) if !ip_s.trim().is_empty() => format!("{}:0", ip_s.trim()),
        _ => {
            if server_ip.is_ipv6() {
                "[::]:0".to_string()
            } else {
                "0.0.0.0:0".to_string()
            }
        }
    };
    let udp = UdpSocket::bind(&bind_addr)?;
    udp.connect(server_udp_addr)?;
    let use_kernel_ts = enable_kernel_rx_timestamp(&udp);

    let session_clock = Arc::new(SessionClock::new(both_clock_synced, client_cal));

    // Stage 1b: Lightweight ~10-40 ms PMTU probe (1472 -> 1464 -> 1400 -> 1200 B)
    let l_wire = run_client_pmtu_probe(&udp, session_id, &session_clock);
    if let Ok(mut t) = handle.telemetry.lock() {
        t.pmtu_bytes = l_wire as u16;
        t.clock_sync_mode = if both_clock_synced {
            client_sync_level.as_str().to_string()
        } else {
            "none".to_string()
        };
    }

    udp.set_read_timeout(Some(Duration::from_millis(20)))?;

    // 4. Dedicated Client RX Thread + Dedicated Client TX Pacer Loop
    let origin = Instant::now();
    let down_records_shared: Arc<Mutex<Vec<RawPacketRecord>>> =
        Arc::new(Mutex::new(Vec::with_capacity(131_072)));
    let last_server_tx_us = Arc::new(AtomicU64::new(0));
    let last_server_rx_us = Arc::new(AtomicU64::new(0));
    let win_rx_bytes = Arc::new(AtomicU64::new(0));
    let win_rx_losses = Arc::new(AtomicU64::new(0));
    let down_pkts_total = Arc::new(AtomicU64::new(0));
    let latest_rtt_us = Arc::new(AtomicU64::new(20_000));
    let min_rtt_us = Arc::new(AtomicU64::new(u64::MAX));
    let peer_in_drain = Arc::new(AtomicBool::new(false));
    let rx_stop = Arc::new(AtomicBool::new(false));

    let udp_rx = udp.try_clone()?;
    let stop_flag_rx = Arc::clone(&handle.stop_flag);
    let rx_stop_clone = Arc::clone(&rx_stop);
    let down_rec_rx = Arc::clone(&down_records_shared);
    let last_srv_tx_rx = Arc::clone(&last_server_tx_us);
    let last_srv_rx_rx = Arc::clone(&last_server_rx_us);
    let win_rx_rx = Arc::clone(&win_rx_bytes);
    let win_loss_rx = Arc::clone(&win_rx_losses);
    let down_pkts_rx = Arc::clone(&down_pkts_total);
    let latest_rtt_rx = Arc::clone(&latest_rtt_us);
    let min_rtt_rx = Arc::clone(&min_rtt_us);
    let peer_drain_rx = Arc::clone(&peer_in_drain);
    let clock_rx = Arc::clone(&session_clock);
    let dur_ms = cfg.duration_ms;

    let rx_thread = thread::spawn(move || {
        let mut rx_buf = [0u8; 2048];
        let mut local_down = Vec::with_capacity(131_072);
        let mut prev_down_seq: Option<u32> = None;

        while !stop_flag_rx.load(Ordering::Relaxed)
            && !rx_stop_clone.load(Ordering::Relaxed)
            && origin.elapsed() < Duration::from_millis(dur_ms + 300)
        {
            if let Ok((n, _, rx_mono_us)) =
                recv_udp_with_ts(&udp_rx, &mut rx_buf, use_kernel_ts, true)
            {
                let rx_ts_us = clock_rx.from_mono_us(rx_mono_us);
                if let Some(hdr) = UdpProbeHeader::decode(&rx_buf[..n]) {
                    if hdr.session_id == session_id && hdr.pkt_type != PKT_PMTU_PROBE {
                        last_srv_tx_rx.store(hdr.tx_us, Ordering::Relaxed);
                        last_srv_rx_rx.store(rx_ts_us, Ordering::Relaxed);
                        win_rx_rx.fetch_add(n as u64, Ordering::Relaxed);
                        down_pkts_rx.fetch_add(1, Ordering::Relaxed);
                        peer_drain_rx
                            .store((hdr.flags & FLAG_DRAIN_SYNC) != 0, Ordering::Relaxed);

                        if let Some(ps) = prev_down_seq {
                            if hdr.seq > ps + 1 {
                                win_loss_rx
                                    .fetch_add((hdr.seq - ps - 1) as u64, Ordering::Relaxed);
                            }
                        }
                        prev_down_seq = Some(hdr.seq);

                        let raw_span = if hdr.echo_peer_tx_us > 0 && rx_ts_us > hdr.echo_peer_tx_us {
                            rx_ts_us - hdr.echo_peer_tx_us
                        } else {
                            0
                        };
                        let rtt_echo_us = if raw_span > hdr.echo_hold_us as u64 {
                            raw_span - hdr.echo_hold_us as u64
                        } else {
                            0
                        };
                        if rtt_echo_us > 0 && rtt_echo_us < 5_000_000 {
                            latest_rtt_rx.store(rtt_echo_us, Ordering::Relaxed);
                            let mut cur_min = min_rtt_rx.load(Ordering::Relaxed);
                            while rtt_echo_us < cur_min {
                                match min_rtt_rx.compare_exchange_weak(
                                    cur_min,
                                    rtt_echo_us,
                                    Ordering::Relaxed,
                                    Ordering::Relaxed,
                                ) {
                                    Ok(_) => break,
                                    Err(actual) => cur_min = actual,
                                }
                            }
                        }

                        local_down.push(RawPacketRecord {
                            seq: hdr.seq,
                            pkt_type: hdr.pkt_type,
                            cycle_id: hdr.cycle_id,
                            size_bytes: n as u16,
                            tx_us: hdr.tx_us,
                            rx_us: rx_ts_us,
                            rtt_echo_us,
                        });
                    }
                }
            }
        }
        if let Ok(mut guard) = down_rec_rx.lock() {
            *guard = local_down;
        }
    });

    // Dedicated Client TX Pacer Loop
    let mut up_seq: u32 = 1;
    let mut next_up_tx = Instant::now();
    let mut tx_buf = [0u8; MTU_UDP_PAYLOAD_BYTES];
    let max_rate = (cfg.max_rate_mbps as f64).max(1.0);
    let mut target_up_rate_mbps = if cfg.duration_ms <= 800 {
        max_rate
    } else {
        max_rate.min(24.0).max(4.0)
    };
    let mut consec_clean_50ms = 0u32;
    let mut prev_win_rtt_ms = 0.0f64;
    let mut cur_cycle_peak_qd_ms = 0.0f64;
    let mut prev_cycle_peak_qd_ms = 100.0f64;
    let mut last_cycle_id: u16 = 0;
    let mut drain_floor_since: Option<Instant> = None;
    let mut drain_entered_at: Option<Instant> = None;
    let mut early_exited_cycle: Option<u16> = None;

    let mut win_start = Instant::now();
    let mut ui_start = Instant::now();
    let mut ui_tx_bytes = 0u64;
    let mut ui_rx_bytes = 0u64;
    let mut up_pkts_total = 0u64;
    let mut client_tdd_win_start: u64 = 0;
    let tdd_count = AtomicU32::new(if cfg.wireless_mode { 1 } else { 0 });
    let floor_end_ms = if cfg.duration_ms >= 1500 {
        200u64
    } else {
        (cfg.duration_ms / 5).min(80)
    };

    while !handle.stop_flag.load(Ordering::Relaxed) {
        let elapsed_ms = origin.elapsed().as_millis() as u64;
        if elapsed_ms >= cfg.duration_ms {
            break;
        }

        let cycle_id = (elapsed_ms / 2000) as u16;
        if cycle_id != last_cycle_id {
            prev_cycle_peak_qd_ms = cur_cycle_peak_qd_ms.max(40.0);
            cur_cycle_peak_qd_ms = 0.0;
            drain_floor_since = None;
            drain_entered_at = None;
            last_cycle_id = cycle_id;
        }

        let phase_ms = elapsed_ms % 2000;
        let (pkt_type, mut pkt_flags, pkt_len, gap_ns, cur_phase_name) = if cfg.wireless_mode {
            wireless_tdd_step(
                elapsed_ms,
                Some(client_tdd_win_start),
                false,
                target_up_rate_mbps,
                l_wire,
            )
        } else if elapsed_ms < floor_end_ms {
            (
                PKT_INIT_FLOOR_PROBE,
                0u8,
                SMALL_PROBE_PAYLOAD_BYTES,
                2_000_000u64,
                "FLOOR_PROBE",
            )
        } else {
            let drain_max_ms = (1.5 * prev_cycle_peak_qd_ms).clamp(150.0, 800.0) as u64;
            let drain_start_ms = 2000u64.saturating_sub(drain_max_ms);
            let in_scheduled_drain =
                phase_ms >= drain_start_ms && early_exited_cycle != Some(cycle_id);
            let should_drain = in_scheduled_drain || peer_in_drain.load(Ordering::Relaxed);

            if should_drain {
                let entered = *drain_entered_at.get_or_insert_with(Instant::now);
                let cur_rtt_ms = (latest_rtt_us.load(Ordering::Relaxed) as f64) / 1000.0;
                let base_rtt_raw = min_rtt_us.load(Ordering::Relaxed);
                let base_rtt_ms = if base_rtt_raw != u64::MAX {
                    (base_rtt_raw as f64) / 1000.0
                } else {
                    cur_rtt_ms
                };
                if cur_rtt_ms <= base_rtt_ms + 1.5 {
                    let since = *drain_floor_since.get_or_insert_with(Instant::now);
                    if entered.elapsed() >= Duration::from_millis(50)
                        && since.elapsed() >= Duration::from_millis(30)
                        && !peer_in_drain.load(Ordering::Relaxed)
                    {
                        early_exited_cycle = Some(cycle_id);
                    }
                } else {
                    drain_floor_since = None;
                }
                (
                    PKT_DRAIN_DELAY_PROBE,
                    FLAG_DRAIN_SYNC,
                    SMALL_PROBE_PAYLOAD_BYTES,
                    2_000_000u64,
                    "MICRO_DRAIN",
                )
            } else {
                drain_entered_at = None;
                drain_floor_since = None;
                (
                    PKT_SATURATION_DATA,
                    0u8,
                    l_wire,
                    sat_gap_ns(target_up_rate_mbps, l_wire),
                    "SATURATION",
                )
            }
        };
        if both_clock_synced {
            pkt_flags |= FLAG_CLOCK_SYNCED;
        }

        let now = Instant::now();
        if now < next_up_tx {
            let wait = next_up_tx - now;
            if wait > Duration::from_micros(250) {
                thread::sleep(wait - Duration::from_micros(100));
            } else {
                std::hint::spin_loop();
            }
        } else {
            let mut sent_burst = 0;
            while Instant::now() >= next_up_tx && sent_burst < 32 {
                let tx_ts_us = session_clock.now_us();
                let srv_rx = last_server_rx_us.load(Ordering::Relaxed);
                let hold_us = if srv_rx > 0 && tx_ts_us >= srv_rx {
                    (tx_ts_us - srv_rx).min(u32::MAX as u64) as u32
                } else {
                    0
                };
                let hdr = UdpProbeHeader {
                    magic: UDP_MAGIC,
                    pkt_type,
                    flags: pkt_flags,
                    session_id,
                    seq: up_seq,
                    cycle_id,
                    payload_len: pkt_len as u16,
                    tx_us: tx_ts_us,
                    echo_peer_tx_us: last_server_tx_us.load(Ordering::Relaxed),
                    echo_hold_us: hold_us,
                };
                up_seq = up_seq.wrapping_add(1);
                hdr.encode(&mut tx_buf[..pkt_len]);
                let _ = udp.send(&tx_buf[..pkt_len]);
                ui_tx_bytes += pkt_len as u64;
                up_pkts_total += 1;
                next_up_tx += Duration::from_nanos(gap_ns);
                sent_burst += 1;
            }
            if Instant::now() > next_up_tx + Duration::from_millis(10) {
                next_up_tx = Instant::now();
            }
        }

        // 50 ms adaptive saturation feedback step (plan.md)
        let win_s = win_start.elapsed().as_secs_f64();
        if win_s >= 0.05 {
            if cfg.wireless_mode && elapsed_ms >= client_tdd_win_start + 2500 {
                if let Ok(notes_g) = handle.notes.lock() {
                    if notes_g.iter().rev().take(12).any(|n| {
                        n.time_ms >= client_tdd_win_start + 2500
                            && n.note.contains("TRIGGER_TDD")
                    }) {
                        client_tdd_win_start = elapsed_ms;
                        tdd_count.fetch_add(1, Ordering::Relaxed);
                    }
                }
            }
            let rx_b = win_rx_bytes.swap(0, Ordering::Relaxed);
            let rx_l = win_rx_losses.swap(0, Ordering::Relaxed);
            ui_rx_bytes += rx_b;
            let down_50_mbps = (rx_b as f64 * 8.0) / (win_s * 1_000_000.0);
            let cur_rtt_ms = (latest_rtt_us.load(Ordering::Relaxed) as f64) / 1000.0;
            let raw_min_us = min_rtt_us.load(Ordering::Relaxed);
            let cur_base_ms = if raw_min_us != u64::MAX {
                (raw_min_us as f64) / 1000.0
            } else {
                cur_rtt_ms
            };
            let qd_ms = (cur_rtt_ms - cur_base_ms).max(0.0);
            cur_cycle_peak_qd_ms = cur_cycle_peak_qd_ms.max(qd_ms);

            let queue_rising = qd_ms > 3.0 && cur_rtt_ms > prev_win_rtt_ms + 1.0;
            if rx_l == 0 && !queue_rising {
                consec_clean_50ms = consec_clean_50ms.saturating_add(1);
                if consec_clean_50ms >= 2 {
                    target_up_rate_mbps = (target_up_rate_mbps * 1.75)
                        .max(down_50_mbps * 1.25)
                        .clamp(1.0, max_rate);
                    consec_clean_50ms = 0;
                }
            } else {
                consec_clean_50ms = 0;
                if down_50_mbps > 1.0 {
                    target_up_rate_mbps = (down_50_mbps * 1.20).clamp(1.0, max_rate);
                } else {
                    target_up_rate_mbps = max_rate;
                }
            }
            prev_win_rtt_ms = cur_rtt_ms;
            win_start = Instant::now();
        }

        // 100 ms UI live telemetry refresh
        let ui_s = ui_start.elapsed().as_secs_f64();
        if ui_s >= 0.1 {
            let up_mbps = (ui_tx_bytes as f64 * 8.0) / (ui_s * 1_000_000.0);
            let down_mbps = (ui_rx_bytes as f64 * 8.0) / (ui_s * 1_000_000.0);
            let cur_rtt_ms = (latest_rtt_us.load(Ordering::Relaxed) as f64) / 1000.0;
            let raw_min_us = min_rtt_us.load(Ordering::Relaxed);
            let cur_base_ms = if raw_min_us != u64::MAX {
                (raw_min_us as f64) / 1000.0
            } else {
                20.0
            };
            if let Ok(mut t) = handle.telemetry.lock() {
                t.elapsed_ms = elapsed_ms;
                t.up_rate_mbps = up_mbps;
                t.down_rate_mbps = down_mbps;
                t.rtt_ms = cur_rtt_ms;
                t.base_rtt_ms = cur_base_ms;
                t.up_pkts = up_pkts_total;
                t.down_pkts = down_pkts_total.load(Ordering::Relaxed);
                t.phase_label = cur_phase_name.to_string();
                t.tdd_count = tdd_count.load(Ordering::Relaxed);
            }
            ui_tx_bytes = 0;
            ui_rx_bytes = 0;
            ui_start = Instant::now();
        }
    }

    rx_stop.store(true, Ordering::Relaxed);
    let _ = rx_thread.join();
    let down_records = down_records_shared
        .lock()
        .map(|g| g.clone())
        .unwrap_or_default();
    let final_down_pkts = down_pkts_total.load(Ordering::Relaxed);

    // 5. Upload downlink records & context notes to Server for immediate synthesis
    let notes_snapshot = handle
        .notes
        .lock()
        .map(|g| g.clone())
        .unwrap_or_default();
    let payload = encode_records_and_notes(&down_records, &notes_snapshot);
    write_frame(&mut tcp, &payload)?;

    let summary_frame = read_frame(&mut tcp, 16 * 1024 * 1024)?;
    let summary_text = String::from_utf8_lossy(&summary_frame).into_owned();
    let mut saved_path = String::new();
    let mut base_up_ms = 0.0f64;
    let mut base_down_ms = 0.0f64;
    let mut clock_diff_ms = 0.0f64;
    let mut preview_lines = Vec::new();
    for (idx, line) in summary_text.lines().enumerate() {
        if idx == 0 && line.starts_with("SAVED ") {
            saved_path = line["SAVED ".len()..].trim().to_string();
        } else if idx == 1 && line.starts_with("SUMMARY ") {
            for tok in line.split_whitespace().skip(1) {
                if let Some((k, v)) = tok.split_once('=') {
                    match k {
                        "base_up_delay_ms" => base_up_ms = v.parse().unwrap_or(0.0),
                        "base_down_delay_ms" => base_down_ms = v.parse().unwrap_or(0.0),
                        "clock_diff_ms" => clock_diff_ms = v.parse().unwrap_or(0.0),
                        _ => {}
                    }
                }
            }
        } else if idx >= 2 {
            preview_lines.push(line);
        }
    }

    let mut final_tel = handle.snapshot();
    final_tel.running = false;
    final_tel.finished = true;
    final_tel.elapsed_ms = cfg.duration_ms;
    final_tel.up_pkts = up_pkts_total;
    final_tel.down_pkts = final_down_pkts;
    final_tel.base_up_delay_ms = base_up_ms;
    final_tel.base_down_delay_ms = base_down_ms;
    final_tel.clock_check_diff_ms = clock_diff_ms;
    final_tel.tdd_count = tdd_count.load(Ordering::Relaxed);
    final_tel.saved_server_path = saved_path;
    final_tel.csv_preview = preview_lines.join("\n");
    if let Ok(mut guard) = handle.telemetry.lock() {
        *guard = final_tel.clone();
    }
    Ok(final_tel)
}

/// Upload a previously previewed/reviewed CSV to the authenticated Trace Server for disk persistence.
pub fn upload_csv_to_server(
    server_addr: &str,
    password: &str,
    category: &str,
    dataset: &str,
    scenario: &str,
    csv_text: &str,
) -> io::Result<String> {
    let mut tcp = TcpStream::connect(server_addr)?;
    tcp.set_nodelay(true)?;
    tcp.set_read_timeout(Some(Duration::from_secs(60)))?;
    tcp.set_write_timeout(Some(Duration::from_secs(60)))?;

    let nonce_bytes = read_frame(&mut tcp, 1024)?;
    let hmac_hex = hex_encode(&hmac_sha256(password.as_bytes(), &nonce_bytes));
    let cat = if category == "wireless" {
        "wireless"
    } else {
        "wired"
    };
    let cmd = format!(
        "UPLOAD {} {} {} {}",
        hmac_hex,
        cat,
        sanitize_path_component(dataset, "field"),
        sanitize_path_component(scenario, "capture")
    );
    write_frame(&mut tcp, cmd.as_bytes())?;
    write_frame(&mut tcp, csv_text.as_bytes())?;

    let resp_bytes = read_frame(&mut tcp, 4096)?;
    let resp_str = String::from_utf8_lossy(&resp_bytes).into_owned();
    if let Some(path) = resp_str.strip_prefix("SAVED ") {
        Ok(path.trim().to_string())
    } else {
        Err(io::Error::other(format!("server upload failed: {resp_str}")))
    }
}

pub static NEXT_SESSION_ID: AtomicU64 = AtomicU64::new(1);
