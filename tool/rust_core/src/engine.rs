//! Duplex pulsed-saturation probe engine, Server session handler, and Client runner.
//!
//! Architecture:
//! 1. TCP Control Channel (`server_addr`):
//!    - Server sends a 16-byte random challenge nonce.
//!    - Client responds with `AUTH <hmac_hex> <dataset> <scenario> <duration_ms> <max_rate_mbps>`.
//!    - Server verifies HMAC-SHA256(password, nonce), creates a UDP measurement session, and replies `OK <session_id> <udp_port>`.
//! 2. UDP Duplex Measurement Channel (`udp_port`):
//!    - Runs 2000 ms cycles: 1850 ms closed-loop adaptive saturation (1.25x receiver rate, capped at `max_rate_mbps`)
//!      + 150 ms micro-drain slot (64B high-priority delay probes every 2 ms) + reverse companion ACK stream.
//! 3. Auto-Synthesis & Direct Server Persistence:
//!    - Once `duration_ms` completes, Client uploads its downlink `RawPacketRecord` list and physical `ContextNote` list
//!      over the authenticated TCP control channel.
//!    - Server combines uplink + downlink records, runs `synthesize_lines_v2`, and writes
//!      `datasets/lines_v2/<dataset>/<scenario>.csv` directly on the server filesystem, returning the summary & CSV preview.

use crate::proto::{
    hex_encode, hmac_sha256, read_frame, write_frame, ContextNote, RawPacketRecord, UdpProbeHeader,
    FLAG_LIGHT_TRAIN, FLAG_TDD_CONCURRENT, FLAG_TDD_DL, FLAG_TDD_UL, MTU_UDP_PAYLOAD_BYTES,
    PKT_COMPANION_ACK, PKT_DRAIN_DELAY_PROBE, PKT_HEARTBEAT, PKT_LIGHT_TRAIN, PKT_SATURATION_DATA,
    PKT_TDD_CONCURRENT, PKT_TDD_DL, PKT_TDD_UL, SMALL_PROBE_PAYLOAD_BYTES, UDP_MAGIC,
};
use crate::synthesizer::{synthesize_lines_v2, synthesize_radio_mobility_v2, SynthesisOutput};
use std::fs;
use std::io;
use std::net::{SocketAddr, TcpListener, TcpStream, UdpSocket};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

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
    /// True = Wireless Mobility Trace (`datasets/wireless/`: zero-interference RSSI/RSRP/RSRQ/SINR/AP/queue);
    /// False = Full-Duplex Wired Slot Trace (`datasets/wired/`: simultaneous saturation).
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
    pub up_pkts: u64,
    pub down_pkts: u64,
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

fn sat_gap_ns(rate_mbps: f64) -> u64 {
    let bits_per_sec = (rate_mbps * 1_000_000.0).max(1_000_000.0);
    ((12_000_000_000.0 / bits_per_sec) as u64).clamp(500, 10_000_000)
}

fn wireless_tdd_step(
    elapsed_ms: u64,
    win_start_ms: Option<u64>,
    is_server: bool,
    target_rate_mbps: f64,
) -> (u8, u8, usize, u64) {
    if let Some(start) = win_start_ms {
        if elapsed_ms >= start && elapsed_ms < start + 2000 {
            let phase_ms = elapsed_ms - start;
            let sat_gap = sat_gap_ns(target_rate_mbps);
            return match phase_ms {
                0..=649 => {
                    if is_server {
                        (PKT_TDD_DL, FLAG_TDD_DL, MTU_UDP_PAYLOAD_BYTES, sat_gap)
                    } else {
                        (PKT_COMPANION_ACK, FLAG_TDD_DL, SMALL_PROBE_PAYLOAD_BYTES, 50_000_000)
                    }
                }
                650..=749 => (PKT_DRAIN_DELAY_PROBE, 0, SMALL_PROBE_PAYLOAD_BYTES, 4_000_000),
                750..=799 => {
                    if is_server {
                        (PKT_LIGHT_TRAIN, FLAG_LIGHT_TRAIN, 1000, 1_500_000)
                    } else {
                        (PKT_DRAIN_DELAY_PROBE, 0, SMALL_PROBE_PAYLOAD_BYTES, 4_000_000)
                    }
                }
                800..=849 => (PKT_DRAIN_DELAY_PROBE, 0, SMALL_PROBE_PAYLOAD_BYTES, 4_000_000),
                850..=1499 => {
                    if is_server {
                        (PKT_COMPANION_ACK, FLAG_TDD_UL, SMALL_PROBE_PAYLOAD_BYTES, 50_000_000)
                    } else {
                        (PKT_TDD_UL, FLAG_TDD_UL, MTU_UDP_PAYLOAD_BYTES, sat_gap)
                    }
                }
                1500..=1749 => (PKT_DRAIN_DELAY_PROBE, 0, SMALL_PROBE_PAYLOAD_BYTES, 4_000_000),
                1750..=1899 => (
                    PKT_TDD_CONCURRENT,
                    FLAG_TDD_CONCURRENT,
                    MTU_UDP_PAYLOAD_BYTES,
                    sat_gap,
                ),
                _ => (PKT_DRAIN_DELAY_PROBE, 0, SMALL_PROBE_PAYLOAD_BYTES, 4_000_000),
            };
        }
    }
    (PKT_HEARTBEAT, 0, SMALL_PROBE_PAYLOAD_BYTES, 20_000_000)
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
            return Err(io::Error::new(io::ErrorKind::InvalidData, "truncated record"));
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
    let mut notes = Vec::with_capacity(n_notes.min(10_000));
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
        let slen = u32::from_be_bytes([buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]]) as usize;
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
    //    - "UPLOAD <hmac_hex> <category> <dataset> <scenario>" (manual upload of reviewed CSV)
    //    - "AUTH <hmac_hex> <dataset> <scenario> <duration_ms> <max_rate_mbps> [mode] [save|preview]"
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
        return Err(io::Error::new(io::ErrorKind::PermissionDenied, "malformed auth"));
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

    let expected_hmac = hex_encode(&hmac_sha256(password.as_bytes(), nonce_str.as_bytes()));
    if client_hmac != expected_hmac {
        let _ = write_frame(&mut stream, b"ERR invalid_password");
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "invalid password HMAC",
        ));
    }

    // 3. Bind session UDP socket on same IP as TCP server endpoint
    let local_ip = stream.local_addr()?.ip();
    let udp_sock = UdpSocket::bind(SocketAddr::new(local_ip, 0))?;
    let udp_port = udp_sock.local_addr()?.port();
    // Short read timeout so the dedicated RX thread wakes up immediately on every packet
    // and checks stop_flag cleanly when the session ends.
    udp_sock.set_read_timeout(Some(Duration::from_millis(20)))?;

    let ok_msg = format!("OK {session_seq} {udp_port}");
    write_frame(&mut stream, ok_msg.as_bytes())?;

    // 4. Dedicated RX Thread + Dedicated TX Pacer Thread on the Server
    let origin = Instant::now();
    let stop_flag = Arc::new(AtomicBool::new(false));
    let up_records: Arc<Mutex<Vec<RawPacketRecord>>> =
        Arc::new(Mutex::new(Vec::with_capacity(131_072)));
    let peer_addr_slot: Arc<Mutex<Option<SocketAddr>>> = Arc::new(Mutex::new(None));
    let last_peer_tx_us = Arc::new(AtomicU64::new(0));
    let rx_bytes_window = Arc::new(AtomicU64::new(0));
    let server_tdd_trigger_ms = Arc::new(AtomicU64::new(0));

    // Server Dedicated RX Thread: blocks directly on kernel recv_from for minimum timestamp jitter
    let udp_rx = udp_sock.try_clone()?;
    let stop_rx = Arc::clone(&stop_flag);
    let up_rec_rx = Arc::clone(&up_records);
    let peer_slot_rx = Arc::clone(&peer_addr_slot);
    let last_peer_tx_rx = Arc::clone(&last_peer_tx_us);
    let rx_bytes_rx = Arc::clone(&rx_bytes_window);
    let srv_tdd_rx = Arc::clone(&server_tdd_trigger_ms);

    let rx_handle = thread::spawn(move || {
        let mut buf = [0u8; 2048];
        let mut local_records = Vec::with_capacity(131_072);
        while !stop_rx.load(Ordering::Relaxed)
            && origin.elapsed() < Duration::from_millis(duration_ms + 5000)
        {
            if let Ok((n, src)) = udp_rx.recv_from(&mut buf) {
                let rx_us = monotonic_us(origin);
                if let Some(hdr) = UdpProbeHeader::decode(&buf[..n]) {
                    if hdr.session_id == session_seq {
                        last_peer_tx_rx.store(hdr.tx_us, Ordering::Relaxed);
                        rx_bytes_rx.fetch_add(n as u64, Ordering::Relaxed);
                        if hdr.flags & (FLAG_TDD_DL | FLAG_TDD_UL | FLAG_TDD_CONCURRENT) != 0 {
                            let cur_ms = rx_us / 1000;
                            let prev = srv_tdd_rx.load(Ordering::Relaxed);
                            if cur_ms >= prev + 2000 {
                                srv_tdd_rx.store(cur_ms, Ordering::Relaxed);
                            }
                        }
                        if let Ok(mut p) = peer_slot_rx.lock() {
                            if p.is_none() {
                                *p = Some(src);
                            }
                        }
                        let rtt_echo_us =
                            if hdr.echo_peer_tx_us > 0 && rx_us > hdr.echo_peer_tx_us {
                                rx_us - hdr.echo_peer_tx_us
                            } else {
                                0
                            };
                        local_records.push(RawPacketRecord {
                            seq: hdr.seq,
                            pkt_type: hdr.pkt_type,
                            cycle_id: hdr.cycle_id,
                            size_bytes: n as u16,
                            tx_us: hdr.tx_us,
                            rx_us,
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

    // Server Dedicated TX Pacer Thread: paces downlink packets with sub-millisecond precision
    let udp_tx = udp_sock.try_clone()?;
    let stop_tx = Arc::clone(&stop_flag);
    let peer_slot_tx = Arc::clone(&peer_addr_slot);
    let last_peer_tx_tx = Arc::clone(&last_peer_tx_us);
    let rx_bytes_tx = Arc::clone(&rx_bytes_window);
    let srv_tdd_tx = Arc::clone(&server_tdd_trigger_ms);

    let tx_handle = thread::spawn(move || {
        let mut down_seq: u32 = 1;
        let mut window_start = Instant::now();
        let mut target_down_rate_mbps = (max_rate_mbps as f64).max(1.0);
        let mut next_down_tx = Instant::now();
        let mut tx_buf = [0u8; MTU_UDP_PAYLOAD_BYTES];
        let mut cached_peer: Option<SocketAddr> = None;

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

            let win_el = window_start.elapsed().as_secs_f64();
            if win_el >= 0.1 {
                let bytes = rx_bytes_tx.swap(0, Ordering::Relaxed);
                let obs_mbps = (bytes as f64 * 8.0) / (win_el * 1_000_000.0);
                if obs_mbps > 1.0 {
                    target_down_rate_mbps = (obs_mbps * 1.5)
                        .max(max_rate_mbps as f64)
                        .clamp(1.0, max_rate_mbps as f64);
                } else {
                    target_down_rate_mbps = (max_rate_mbps as f64).max(1.0);
                }
                window_start = Instant::now();
            }

            let elapsed_ms = origin.elapsed().as_millis() as u64;
            if elapsed_ms > duration_ms {
                break;
            }
            let cycle_id = (elapsed_ms / 2000) as u16;
            let phase_ms = elapsed_ms % 2000;
            let (pkt_type, pkt_flags, pkt_len, gap_ns) = if wireless_mode {
                let tdd_start = srv_tdd_tx.load(Ordering::Relaxed);
                wireless_tdd_step(elapsed_ms, Some(tdd_start), true, target_down_rate_mbps)
            } else if phase_ms >= 1850 {
                (PKT_DRAIN_DELAY_PROBE, 0u8, SMALL_PROBE_PAYLOAD_BYTES, 2_000_000u64)
            } else {
                (PKT_SATURATION_DATA, 0u8, MTU_UDP_PAYLOAD_BYTES, sat_gap_ns(target_down_rate_mbps))
            };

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
                let hdr = UdpProbeHeader {
                    magic: UDP_MAGIC,
                    pkt_type,
                    flags: pkt_flags,
                    session_id: session_seq,
                    seq: down_seq,
                    cycle_id,
                    payload_len: pkt_len as u16,
                    tx_us: monotonic_us(origin),
                    echo_peer_tx_us: last_peer_tx_tx.load(Ordering::Relaxed),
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

    // 6. Synthesize Wireless Mobility CSV (`datasets/wireless/.../*.hd.csv`) or Full-Duplex Wired CSV (`datasets/wired/.../*.fd.csv`)
    let synth: SynthesisOutput = if wireless_mode {
        synthesize_radio_mobility_v2(&up_recs, &down_records, &notes, duration_ms)
    } else {
        synthesize_lines_v2(&up_recs, &down_records, &notes, duration_ms)
    };
    let category = if wireless_mode { "wireless" } else { "wired" };
    let fname = trace_filename(&scenario, wireless_mode);
    let target_dir = datasets_dir.join(category).join(&dataset);
    let csv_path = target_dir.join(&fname);
    if save_to_disk {
        fs::create_dir_all(&target_dir)?;
        fs::write(&csv_path, synth.csv_text.as_bytes())?;
    }

    // 7. Send response frame back to Client with saved/preview status, summary metrics, and CSV text
    let preview_text = if save_to_disk {
        let preview_lines: Vec<&str> = synth.csv_text.lines().take(400).collect();
        preview_lines.join("\n")
    } else {
        // In preview-first mode, send full CSV so the client can review and upload it verbatim
        synth.csv_text.clone()
    };
    let status_line = if save_to_disk {
        format!("SAVED {}", csv_path.display())
    } else {
        format!("PREVIEW {category}/{dataset}/{fname}")
    };
    let response_text = format!(
        "{}\nSUMMARY duration_ms={} up_pkts={} down_pkts={} avg_up_pkts_ms={:.3} avg_down_pkts_ms={:.3} base_up_delay_ms={:.2} base_down_delay_ms={:.2} up_queue_pkts={} down_queue_pkts={} up_drops={} down_drops={} rows={}\n{}",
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
// Trace Client Implementation (Shared by CLI, Android FFI, and Windows FFI)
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
        self.telemetry.lock().map(|g| g.clone()).unwrap_or_default()
    }

    pub fn stop(&self) {
        self.stop_flag.store(true, Ordering::Relaxed);
    }
}

pub fn run_capture_client(
    cfg: CaptureConfig,
    handle: Arc<ClientSessionHandle>,
) -> io::Result<LiveTelemetry> {
    {
        if let Ok(mut t) = handle.telemetry.lock() {
            t.running = true;
            t.finished = false;
            t.duration_ms = cfg.duration_ms;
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

    // 2. Receive challenge nonce and authenticate with HMAC-SHA256
    let nonce_bytes = read_frame(&mut tcp, 1024)?;
    let hmac_hex = hex_encode(&hmac_sha256(cfg.password.as_bytes(), &nonce_bytes));
    let mode_token = if cfg.wireless_mode { "wireless" } else { "wired" };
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
        "AUTH {} {} {} {} {} {} {}",
        hmac_hex,
        sanitize_path_component(&cfg.dataset, "field"),
        sanitize_path_component(&cfg.scenario, "trace"),
        cfg.duration_ms,
        cfg.max_rate_mbps.max(1),
        mode_token,
        save_token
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
    // Dedicated RX thread uses a short blocking timeout so it wakes on the exact kernel arrival interrupt
    udp.set_read_timeout(Some(Duration::from_millis(20)))?;

    // 4. Dedicated Client RX Thread + Dedicated Client TX Pacer Thread
    let origin = Instant::now();
    let down_records_shared: Arc<Mutex<Vec<RawPacketRecord>>> =
        Arc::new(Mutex::new(Vec::with_capacity(131_072)));
    let last_server_tx_us = Arc::new(AtomicU64::new(0));
    let win_rx_bytes = Arc::new(AtomicU64::new(0));
    let down_pkts_total = Arc::new(AtomicU64::new(0));
    let latest_rtt_us = Arc::new(AtomicU64::new(20_000));
    let min_rtt_us = Arc::new(AtomicU64::new(u64::MAX));
    let rx_stop = Arc::new(AtomicBool::new(false));

    let udp_rx = udp.try_clone()?;
    let stop_flag_rx = Arc::clone(&handle.stop_flag);
    let rx_stop_clone = Arc::clone(&rx_stop);
    let down_rec_rx = Arc::clone(&down_records_shared);
    let last_srv_tx_rx = Arc::clone(&last_server_tx_us);
    let win_rx_rx = Arc::clone(&win_rx_bytes);
    let down_pkts_rx = Arc::clone(&down_pkts_total);
    let latest_rtt_rx = Arc::clone(&latest_rtt_us);
    let min_rtt_rx = Arc::clone(&min_rtt_us);
    let dur_ms = cfg.duration_ms;

    let rx_thread = thread::spawn(move || {
        let mut rx_buf = [0u8; 2048];
        let mut local_down = Vec::with_capacity(131_072);
        while !stop_flag_rx.load(Ordering::Relaxed)
            && !rx_stop_clone.load(Ordering::Relaxed)
            && origin.elapsed() < Duration::from_millis(dur_ms + 300)
        {
            if let Ok(n) = udp_rx.recv(&mut rx_buf) {
                let rx_us = monotonic_us(origin);
                if let Some(hdr) = UdpProbeHeader::decode(&rx_buf[..n]) {
                    if hdr.session_id == session_id {
                        last_srv_tx_rx.store(hdr.tx_us, Ordering::Relaxed);
                        win_rx_rx.fetch_add(n as u64, Ordering::Relaxed);
                        down_pkts_rx.fetch_add(1, Ordering::Relaxed);
                        let rtt_echo_us =
                            if hdr.echo_peer_tx_us > 0 && rx_us > hdr.echo_peer_tx_us {
                                rx_us - hdr.echo_peer_tx_us
                            } else {
                                0
                            };
                        if rtt_echo_us > 0 {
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
                            rx_us,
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

    // Dedicated Client TX Pacer Loop on current worker thread
    let mut up_seq: u32 = 1;
    let mut next_up_tx = Instant::now();
    let mut tx_buf = [0u8; MTU_UDP_PAYLOAD_BYTES];
    let mut target_up_rate_mbps = (cfg.max_rate_mbps as f64).max(1.0);
    let mut win_tx_bytes = 0u64;
    let mut win_start = Instant::now();
    let mut up_pkts_total = 0u64;
    let mut client_tdd_win_start: u64 = 0;

    while !handle.stop_flag.load(Ordering::Relaxed) {
        let elapsed_ms = origin.elapsed().as_millis() as u64;
        if elapsed_ms >= cfg.duration_ms {
            break;
        }

        let cycle_id = (elapsed_ms / 2000) as u16;
        let phase_ms = elapsed_ms % 2000;
        let (pkt_type, pkt_flags, pkt_len, gap_ns) = if cfg.wireless_mode {
            wireless_tdd_step(elapsed_ms, Some(client_tdd_win_start), false, target_up_rate_mbps)
        } else if phase_ms >= 1850 {
            (PKT_DRAIN_DELAY_PROBE, 0u8, SMALL_PROBE_PAYLOAD_BYTES, 2_000_000u64)
        } else {
            (PKT_SATURATION_DATA, 0u8, MTU_UDP_PAYLOAD_BYTES, sat_gap_ns(target_up_rate_mbps))
        };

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
                let hdr = UdpProbeHeader {
                    magic: UDP_MAGIC,
                    pkt_type,
                    flags: pkt_flags,
                    session_id,
                    seq: up_seq,
                    cycle_id,
                    payload_len: pkt_len as u16,
                    tx_us: monotonic_us(origin),
                    echo_peer_tx_us: last_server_tx_us.load(Ordering::Relaxed),
                };
                up_seq = up_seq.wrapping_add(1);
                hdr.encode(&mut tx_buf[..pkt_len]);
                let _ = udp.send(&tx_buf[..pkt_len]);
                win_tx_bytes += pkt_len as u64;
                up_pkts_total += 1;
                next_up_tx += Duration::from_nanos(gap_ns);
                sent_burst += 1;
            }
            if Instant::now() > next_up_tx + Duration::from_millis(10) {
                next_up_tx = Instant::now();
            }
        }

        // Update live telemetry & closed-loop rate every 100 ms
        let win_s = win_start.elapsed().as_secs_f64();
        if win_s >= 0.1 {
            if cfg.wireless_mode && elapsed_ms >= client_tdd_win_start + 2000 {
                if let Ok(notes_g) = handle.notes.lock() {
                    if notes_g
                        .iter()
                        .rev()
                        .take(8)
                        .any(|n| n.time_ms >= client_tdd_win_start + 2000 && n.note.contains("TRIGGER_TDD"))
                    {
                        client_tdd_win_start = elapsed_ms;
                    }
                }
            }
            let rx_b = win_rx_bytes.swap(0, Ordering::Relaxed);
            let up_mbps = (win_tx_bytes as f64 * 8.0) / (win_s * 1_000_000.0);
            let down_mbps = (rx_b as f64 * 8.0) / (win_s * 1_000_000.0);
            if down_mbps > 1.0 {
                target_up_rate_mbps = (down_mbps * 1.5)
                    .max(cfg.max_rate_mbps as f64)
                    .clamp(1.0, cfg.max_rate_mbps as f64);
            } else {
                target_up_rate_mbps = (cfg.max_rate_mbps as f64).max(1.0);
            }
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
            }
            win_tx_bytes = 0;
            win_start = Instant::now();
        }
    }

    rx_stop.store(true, Ordering::Relaxed);
    let _ = rx_thread.join();
    let down_records = down_records_shared
        .lock()
        .map(|g| g.clone())
        .unwrap_or_default();
    let final_down_pkts = down_pkts_total.load(Ordering::Relaxed);

    // 5. Upload downlink records & context notes to Server for immediate synthesis and disk save
    let notes_snapshot = handle.notes.lock().map(|g| g.clone()).unwrap_or_default();
    let payload = encode_records_and_notes(&down_records, &notes_snapshot);
    write_frame(&mut tcp, &payload)?;

    let summary_frame = read_frame(&mut tcp, 16 * 1024 * 1024)?;
    let summary_text = String::from_utf8_lossy(&summary_frame).into_owned();
    let mut saved_path = String::new();
    let mut preview_lines = Vec::new();
    for (idx, line) in summary_text.lines().enumerate() {
        if idx == 0 && line.starts_with("SAVED ") {
            saved_path = line["SAVED ".len()..].trim().to_string();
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
        sanitize_path_component(scenario, "trace")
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
