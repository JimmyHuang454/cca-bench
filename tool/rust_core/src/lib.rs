//! High-precision duplex network trace collector, Lines v2 / Half-Duplex synthesizer,
//! NTP+oscillator clock calibrator, and C-FFI bridge for Flutter (Android/Desktop).

pub mod clock_sync;
pub mod engine;
pub mod proto;
pub mod synthesizer;

use crate::clock_sync::global_clock_sync;
use crate::engine::{
    run_capture_client, upload_csv_to_server, CaptureConfig, ClientSessionHandle, LiveTelemetry,
};
use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::sync::atomic::AtomicBool;
use std::sync::{Arc, Mutex, OnceLock};
use std::thread;
use std::time::Instant;

static ACTIVE_SESSION: OnceLock<Mutex<Option<Arc<ClientSessionHandle>>>> = OnceLock::new();

fn session_slot() -> &'static Mutex<Option<Arc<ClientSessionHandle>>> {
    ACTIVE_SESSION.get_or_init(|| Mutex::new(None))
}

fn cstr_to_string(ptr: *const c_char) -> String {
    if ptr.is_null() {
        return String::new();
    }
    unsafe { CStr::from_ptr(ptr).to_string_lossy().into_owned() }
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 8);
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if c.is_control() => out.push(' '),
            c => out.push(c),
        }
    }
    out
}

// ---------------------------------------------------------------------------
// Stage 0: Clock Calibration (NTP Offset + Oscillator Skew) C-FFI Exports
// ---------------------------------------------------------------------------

/// Start optional stable-network SNTP pre-calibration (`quick_mode == 0`: 180s 7-round joint
/// offset+skew; `quick_mode != 0`: 10s quick offset-only). Returns 0 on start, -1 if already running.
#[no_mangle]
pub extern "C" fn trace_clock_sync_start(ntp_server: *const c_char, quick_mode: i32) -> i32 {
    let srv = cstr_to_string(ntp_server);
    global_clock_sync().start_calibration(&srv, quick_mode != 0)
}

/// Cancel an in-progress SNTP calibration.
#[no_mangle]
pub extern "C" fn trace_clock_sync_cancel() -> i32 {
    global_clock_sync().cancel();
    0
}

/// Enable (`enabled != 0`) or disable (`enabled == 0`) applying the calibrated clock during capture.
#[no_mangle]
pub extern "C" fn trace_clock_sync_set_enabled(enabled: i32) -> i32 {
    global_clock_sync().set_enabled(enabled != 0);
    0
}

/// Poll clock calibration state as a JSON C-string (free with `trace_string_free`).
#[no_mangle]
pub extern "C" fn trace_clock_sync_poll_json() -> *mut c_char {
    let st = global_clock_sync().snapshot();
    let json = format!(
        "{{\"level\":\"{}\",\"effective_level\":\"{}\",\"enabled\":{},\"running\":{},\"quick_mode\":{},\"ntp_server\":\"{}\",\"skew_ppm\":{:.3},\"min_rtt_ms\":{:.2},\"residual_ms\":{:.3},\"age_sec\":{:.1},\"est_error_ms\":{:.3},\"expired\":{},\"rounds_done\":{},\"total_rounds\":{},\"warning\":\"{}\",\"error\":\"{}\"}}",
        st.level.as_str(),
        st.effective_level().as_str(),
        st.enabled,
        st.running,
        st.quick_mode,
        json_escape(&st.ntp_server),
        st.skew_ppm,
        st.min_rtt_ms,
        st.residual_ms,
        st.age_sec(),
        st.estimated_error_ms(),
        st.is_expired(),
        st.rounds_done,
        st.total_rounds,
        json_escape(&st.warning),
        json_escape(&st.error),
    );
    CString::new(json).unwrap_or_default().into_raw()
}

// ---------------------------------------------------------------------------
// Stage 1-3: Capture Session C-FFI Exports
// ---------------------------------------------------------------------------

/// Start an asynchronous trace collection session from Flutter (Android / Windows / macOS / Linux).
/// Returns 0 on success, -1 if a session is already running.
#[no_mangle]
pub extern "C" fn trace_client_start(
    server_addr: *const c_char,
    password: *const c_char,
    dataset: *const c_char,
    scenario: *const c_char,
    duration_ms: u64,
    max_rate_mbps: u32,
    bind_ip: *const c_char,
    initial_note: *const c_char,
) -> i32 {
    let note_str = cstr_to_string(initial_note);
    let cfg = CaptureConfig {
        server_addr: cstr_to_string(server_addr),
        password: cstr_to_string(password),
        dataset: cstr_to_string(dataset),
        scenario: cstr_to_string(scenario),
        duration_ms: duration_ms.max(500),
        max_rate_mbps: max_rate_mbps.max(1),
        bind_ip: {
            let s = cstr_to_string(bind_ip);
            if s.trim().is_empty() {
                None
            } else {
                Some(s)
            }
        },
        initial_note: if note_str.trim().is_empty() {
            None
        } else {
            Some(note_str.clone())
        },
        wireless_mode: note_str.contains("mode=wireless") || note_str.contains("duplex=radio"),
    };

    let handle = Arc::new(ClientSessionHandle {
        stop_flag: Arc::new(AtomicBool::new(false)),
        telemetry: Arc::new(Mutex::new(LiveTelemetry {
            running: true,
            finished: false,
            duration_ms: cfg.duration_ms,
            ..Default::default()
        })),
        notes: Arc::new(Mutex::new(Vec::new())),
        start_instant: Instant::now(),
    });

    if let Ok(mut slot) = session_slot().lock() {
        if let Some(ref existing) = *slot {
            if existing.snapshot().running {
                return -1;
            }
        }
        *slot = Some(Arc::clone(&handle));
    }

    thread::spawn(move || {
        if let Err(err) = run_capture_client(cfg, Arc::clone(&handle)) {
            if let Ok(mut t) = handle.telemetry.lock() {
                t.running = false;
                t.finished = true;
                t.error = err.to_string();
            }
        }
    });
    0
}

/// Push a physical context event note (e.g. `RADIO_SAMPLE ...`, `TRIGGER_TDD`, or user tag).
#[no_mangle]
pub extern "C" fn trace_client_push_note(note: *const c_char) -> i32 {
    let text = cstr_to_string(note);
    if text.trim().is_empty() {
        return -1;
    }
    if let Ok(slot) = session_slot().lock() {
        if let Some(ref h) = *slot {
            h.push_note(text);
            return 0;
        }
    }
    -1
}

/// Stop the active capture early (triggers immediate upload and server synthesis).
#[no_mangle]
pub extern "C" fn trace_client_stop() -> i32 {
    if let Ok(slot) = session_slot().lock() {
        if let Some(ref h) = *slot {
            h.stop();
            return 0;
        }
    }
    -1
}

/// Poll live telemetry as a JSON C-string. Caller must free with `trace_string_free`.
#[no_mangle]
pub extern "C" fn trace_client_poll_json() -> *mut c_char {
    let snap = if let Ok(slot) = session_slot().lock() {
        slot.as_ref().map(|h| h.snapshot()).unwrap_or_default()
    } else {
        LiveTelemetry::default()
    };

    let json = format!(
        "{{\"running\":{},\"finished\":{},\"elapsed_ms\":{},\"duration_ms\":{},\"up_rate_mbps\":{:.3},\"down_rate_mbps\":{:.3},\"rtt_ms\":{:.2},\"base_rtt_ms\":{:.2},\"base_up_delay_ms\":{:.2},\"base_down_delay_ms\":{:.2},\"up_pkts\":{},\"down_pkts\":{},\"pmtu_bytes\":{},\"phase_label\":\"{}\",\"clock_sync_mode\":\"{}\",\"clock_check_diff_ms\":{:.2},\"tdd_count\":{},\"saved_server_path\":\"{}\",\"csv_preview\":\"{}\",\"error\":\"{}\"}}",
        snap.running,
        snap.finished,
        snap.elapsed_ms,
        snap.duration_ms,
        snap.up_rate_mbps,
        snap.down_rate_mbps,
        snap.rtt_ms,
        snap.base_rtt_ms,
        snap.base_up_delay_ms,
        snap.base_down_delay_ms,
        snap.up_pkts,
        snap.down_pkts,
        snap.pmtu_bytes,
        json_escape(&snap.phase_label),
        json_escape(&snap.clock_sync_mode),
        snap.clock_check_diff_ms,
        snap.tdd_count,
        json_escape(&snap.saved_server_path),
        json_escape(&snap.csv_preview),
        json_escape(&snap.error),
    );
    CString::new(json).unwrap_or_default().into_raw()
}

/// Upload a reviewed CSV string to the Trace Server manually.
/// Returns "OK <saved_path>" or "ERR <reason>" as a C-string (free with `trace_string_free`).
#[no_mangle]
pub extern "C" fn trace_client_upload_csv(
    server_addr: *const c_char,
    password: *const c_char,
    category: *const c_char,
    dataset: *const c_char,
    scenario: *const c_char,
    csv_text: *const c_char,
) -> *mut c_char {
    let srv = cstr_to_string(server_addr);
    let pwd = cstr_to_string(password);
    let cat = cstr_to_string(category);
    let ds = cstr_to_string(dataset);
    let sc = cstr_to_string(scenario);
    let csv = cstr_to_string(csv_text);

    let msg = match upload_csv_to_server(&srv, &pwd, &cat, &ds, &sc, &csv) {
        Ok(path) => format!("OK {path}"),
        Err(err) => format!("ERR {err}"),
    };
    CString::new(msg).unwrap_or_default().into_raw()
}

/// Free a C-string returned by FFI functions.
#[no_mangle]
pub extern "C" fn trace_string_free(ptr: *mut c_char) {
    if !ptr.is_null() {
        unsafe {
            let _ = CString::from_raw(ptr);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::clock_sync::{fit_theil_sen_clock, ClockCalibrationState, SntpAnchor};
    use super::proto::{
        ClockSyncLevel, ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE,
        PKT_INIT_FLOOR_PROBE, PKT_SATURATION_DATA,
    };
    use super::synthesizer::{synthesize_lines_v2, synthesize_lines_v2_with_sync};

    #[test]
    fn test_theil_sen_clock_calibration_plan_example() {
        // Exact 7-round 180 s numerical example from plan.md (local oscillator runs 30 ppm slow):
        // Expected fitted skew ~ +29.92 ppm and 600s wait error < 0.2 ms!
        let base_mono = 1_000_000_000u64;
        let anchors = vec![
            SntpAnchor { mono_us: base_mono + 0, utc_offset_us: 120_000, rtt_us: 2100 },
            SntpAnchor { mono_us: base_mono + 30_000_000, utc_offset_us: 120_950, rtt_us: 2200 },
            SntpAnchor { mono_us: base_mono + 60_000_000, utc_offset_us: 121_820, rtt_us: 2000 },
            SntpAnchor { mono_us: base_mono + 90_000_000, utc_offset_us: 122_710, rtt_us: 2100 },
            SntpAnchor { mono_us: base_mono + 120_000_000, utc_offset_us: 123_580, rtt_us: 2100 },
            SntpAnchor { mono_us: base_mono + 150_000_000, utc_offset_us: 124_520, rtt_us: 2200 },
            SntpAnchor { mono_us: base_mono + 180_000_000, utc_offset_us: 125_410, rtt_us: 2000 },
        ];
        let (m_ref, ref_utc, skew_ppm, res_ms) = fit_theil_sen_clock(&anchors);
        assert_eq!(m_ref, base_mono + 180_000_000);
        assert!(
            (skew_ppm - 30.0).abs() < 0.5,
            "Expected ~30 ppm skew, got {skew_ppm}"
        );
        assert!(res_ms < 0.2, "Expected sub-0.2 ms residual, got {res_ms}");

        // Verify compensated UTC prediction 600 s later stays within 0.5 ms of true +18 ms drift
        let cal = ClockCalibrationState {
            level: ClockSyncLevel::OffsetAndSkew,
            enabled: true,
            ref_mono_us: m_ref,
            ref_utc_us: ref_utc,
            skew_ppm,
            ..Default::default()
        };
        let m_future = m_ref + 600_000_000;
        let true_utc_future = (m_future as i128 + 125_410 + 18_000) as u64;
        let pred_utc = cal.mono_to_utc_us(m_future);
        let err_us = (pred_utc as i128 - true_utc_future as i128).abs();
        assert!(err_us < 500, "600s extrapolation error too large: {err_us} us");
    }

    #[test]
    fn test_synthesizer_6col_multi_batch_and_drop_slots() {
        let up_records = vec![
            RawPacketRecord {
                seq: 1,
                pkt_type: PKT_SATURATION_DATA,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us: 1000,
                rx_us: 21000,
                rtt_echo_us: 40000,
            },
            RawPacketRecord {
                seq: 2,
                pkt_type: PKT_SATURATION_DATA,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us: 2000,
                rx_us: 22000,
                rtt_echo_us: 40000,
            },
            RawPacketRecord {
                seq: 3,
                pkt_type: PKT_SATURATION_DATA,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us: 2000,
                rx_us: 22100,
                rtt_echo_us: 40000,
            },
            // seq 4 missing at low queue -> delay_ms = -1
            RawPacketRecord {
                seq: 5,
                pkt_type: PKT_SATURATION_DATA,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us: 2000,
                rx_us: 22500,
                rtt_echo_us: 40000,
            },
        ];
        let down_records = up_records.clone();
        let notes = vec![ContextNote {
            time_ms: 0,
            note: "home_fiber_init".to_string(),
        }];
        let out = synthesize_lines_v2(&up_records, &down_records, &notes, 1000);
        assert!(
            out.csv_text
                .starts_with("time_ms,dir,speed,delay_ms,queue_capability,comment\n"),
            "Expected 6-column FD header, got:\n{}",
            out.csv_text
        );
        assert!(out.csv_text.contains(",-1,"), "Expected -1 drop slot:\n{}", out.csv_text);
        assert!(out.csv_text.ends_with("1000,B,0,,,end\n"));
        assert_eq!(out.summary.up_non_congestion_drops, 1);
    }

    #[test]
    fn test_asymmetric_ntp_owd_decomposition_and_policer_detection() {
        // True asymmetric link: UL = 14 ms, DL = 6 ms (RTT_min = 20 ms), UL is a bufferless Policer!
        let mut up_recs = Vec::new();
        let mut dn_recs = Vec::new();
        let mut seq_u = 1u32;
        let mut seq_d = 1u32;

        // 0..100 ms: floor probe (0% loss)
        for k in 0..10u64 {
            let t_us = k * 10_000;
            up_recs.push(RawPacketRecord {
                seq: seq_u,
                pkt_type: PKT_INIT_FLOOR_PROBE,
                cycle_id: 0,
                size_bytes: 64,
                tx_us: t_us,
                rx_us: t_us + 14_000,
                rtt_echo_us: 20_000,
            });
            dn_recs.push(RawPacketRecord {
                seq: seq_d,
                pkt_type: PKT_INIT_FLOOR_PROBE,
                cycle_id: 0,
                size_bytes: 64,
                tx_us: t_us,
                rx_us: t_us + 6_000,
                rtt_echo_us: 20_000,
            });
            seq_u += 1;
            seq_d += 1;
        }
        // Saturation phase: UL Policer drops every 3rd packet with ZERO queueing (< 1 ms)!
        for k in 0..60u64 {
            let t_us = 200_000 + k * 5_000;
            if k % 3 != 1 {
                up_recs.push(RawPacketRecord {
                    seq: seq_u,
                    pkt_type: PKT_SATURATION_DATA,
                    cycle_id: 0,
                    size_bytes: 1472,
                    tx_us: t_us,
                    rx_us: t_us + 14_200, // < 1 ms queue -> Policer!
                    rtt_echo_us: 20_200,
                });
            }
            dn_recs.push(RawPacketRecord {
                seq: seq_d,
                pkt_type: PKT_SATURATION_DATA,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us: t_us,
                rx_us: t_us + 6_000 + (k * 400), // DL has normal FIFO bufferbloat
                rtt_echo_us: 20_200,
            });
            seq_u += 1;
            seq_d += 1;
        }

        let out = synthesize_lines_v2_with_sync(&up_recs, &dn_recs, &[], 1000, true);
        assert!(
            (out.summary.base_up_delay_ms - 14.0).abs() < 0.3,
            "Expected UL 14 ms, got {}",
            out.summary.base_up_delay_ms
        );
        assert!(
            (out.summary.base_down_delay_ms - 6.0).abs() < 0.3,
            "Expected DL 6 ms, got {}",
            out.summary.base_down_delay_ms
        );
        assert_eq!(
            out.summary.est_up_queue_packets, 0,
            "Expected UL Policer queue_capability=0, got {}",
            out.summary.est_up_queue_packets
        );
        assert_eq!(
            out.summary.up_non_congestion_drops, 0,
            "Policer excess drops must NOT be written as -1 physical drops!"
        );
        assert!(out.summary.est_down_queue_packets >= 32);
    }

    #[test]
    fn test_hmac_sha256_and_36byte_protocol_codec_roundtrip() {
        use crate::proto::{
            hex_encode, hmac_sha256, read_frame, write_frame, RawPacketRecord, UdpProbeHeader,
            PKT_SATURATION_DATA, UDP_HEADER_BYTES, UDP_MAGIC,
        };
        use std::io::Cursor;

        assert_eq!(UDP_HEADER_BYTES, 36);
        let nonce = b"0123456789abcdef-00000001";
        let tag_ok = hex_encode(&hmac_sha256(b"my-secret-pwd", nonce));
        let tag_bad = hex_encode(&hmac_sha256(b"wrong-pwd", nonce));
        assert_eq!(tag_ok.len(), 64);
        assert_ne!(tag_ok, tag_bad);

        let hdr = UdpProbeHeader {
            magic: UDP_MAGIC,
            pkt_type: PKT_SATURATION_DATA,
            flags: 0x02,
            session_id: 42,
            seq: 100_001,
            cycle_id: 7,
            payload_len: 1472,
            tx_us: 123_456_789,
            echo_peer_tx_us: 123_400_000,
            echo_hold_us: 845,
        };
        let mut buf = [0u8; UDP_HEADER_BYTES];
        hdr.encode(&mut buf);
        let decoded = UdpProbeHeader::decode(&buf).expect("valid 36B header");
        assert_eq!(hdr, decoded);

        let rec = RawPacketRecord {
            seq: 99,
            pkt_type: PKT_SATURATION_DATA,
            cycle_id: 3,
            size_bytes: 1472,
            tx_us: 50_000,
            rx_us: 65_200,
            rtt_echo_us: 30_400,
        };
        let mut bytes = Vec::new();
        rec.encode(&mut bytes);
        assert_eq!(bytes.len(), RawPacketRecord::BYTES);
        let rec2 = RawPacketRecord::decode(&bytes).expect("valid record");
        assert_eq!(rec, rec2);

        let mut stream = Vec::new();
        write_frame(&mut stream, b"AUTH token dataset scenario 60000 100").unwrap();
        let mut cursor = Cursor::new(stream);
        let frame = read_frame(&mut cursor, 1024).unwrap();
        assert_eq!(&frame, b"AUTH token dataset scenario 60000 100");
    }

    #[test]
    fn test_clock_skew_removal_and_overflow_vs_channel_loss_separation() {
        let mut up_recs = Vec::new();
        let base_one_way_us = 10_000u64;

        for &(seq, t_ms, qdelay_ms, ptype) in &[
            (1u32, 0u64, 0u64, PKT_SATURATION_DATA),
            (3, 1, 0, PKT_SATURATION_DATA),
            (4, 1, 12, PKT_SATURATION_DATA),
            (10, 1000, 40, PKT_SATURATION_DATA),
            (11, 1010, 40, PKT_SATURATION_DATA),
            (12, 1020, 40, PKT_SATURATION_DATA),
            (14, 1030, 40, PKT_SATURATION_DATA),
            (15, 1900, 0, PKT_DRAIN_DELAY_PROBE),
            (16, 2100, 0, PKT_SATURATION_DATA),
            (17, 2500, 80, PKT_SATURATION_DATA),
            (18, 3900, 0, PKT_DRAIN_DELAY_PROBE),
        ] {
            let tx_us = t_ms * 1000 + 1000;
            let clock_drift_us = (tx_us * 2) / 1000;
            let rx_us = tx_us + base_one_way_us + qdelay_ms * 1000 + clock_drift_us;
            up_recs.push(RawPacketRecord {
                seq,
                pkt_type: ptype,
                cycle_id: (t_ms / 2000) as u16,
                size_bytes: 1472,
                tx_us,
                rx_us,
                rtt_echo_us: 20_000,
            });
        }

        let notes = vec![
            ContextNote {
                time_ms: 0,
                note: "wired_start".to_string(),
            },
            ContextNote {
                time_ms: 2000,
                note: "deeper_buffer".to_string(),
            },
        ];
        let out = synthesize_lines_v2(&up_recs, &up_recs, &notes, 4000);

        assert_eq!(out.summary.up_non_congestion_drops, 1);
        assert!((out.summary.base_up_delay_ms - 10.0).abs() < 0.5);
        let t1_rows: Vec<&str> = out.csv_text.lines().filter(|l| l.starts_with("1,U,")).collect();
        assert!(
            t1_rows.len() >= 2,
            "Expected multiple U rows at t=1ms for drop/normal/stall batches, got:\n{}",
            out.csv_text
        );
    }

    #[test]
    fn test_live_server_client_auth_pmtu_and_6col_auto_save() {
        use crate::engine::{
            handle_server_client, run_capture_client, CaptureConfig, ClientSessionHandle,
            LiveTelemetry,
        };
        use std::fs;
        use std::io;
        use std::net::TcpListener;
        use std::sync::atomic::AtomicBool;
        use std::sync::{Arc, Mutex};
        use std::thread;
        use std::time::Instant;

        let listener = match TcpListener::bind("127.0.0.1:0") {
            Ok(l) => l,
            Err(e) if e.kind() == io::ErrorKind::PermissionDenied => return,
            Err(e) => panic!("unexpected bind error: {e}"),
        };
        let tmp_dir =
            std::env::temp_dir().join(format!("trace_core_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp_dir);
        fs::create_dir_all(&tmp_dir).unwrap();

        let addr = listener.local_addr().unwrap();
        let server_dir = tmp_dir.clone();

        let srv_thread = thread::spawn(move || {
            let (stream, _) = listener.accept().unwrap();
            handle_server_client(stream, "test-pass-123".to_string(), server_dir, 1).unwrap()
        });

        let cfg = CaptureConfig {
            server_addr: addr.to_string(),
            password: "test-pass-123".to_string(),
            dataset: "field_test".to_string(),
            scenario: "loopback_capture".to_string(),
            duration_ms: 450,
            max_rate_mbps: 24,
            bind_ip: None,
            initial_note: Some("Windows_Ethernet_1Gbps".to_string()),
            wireless_mode: false,
        };
        let handle = Arc::new(ClientSessionHandle {
            stop_flag: Arc::new(AtomicBool::new(false)),
            telemetry: Arc::new(Mutex::new(LiveTelemetry::default())),
            notes: Arc::new(Mutex::new(Vec::new())),
            start_instant: Instant::now(),
        });
        handle.push_note("manual_event_tag".to_string());

        let tel = match run_capture_client(cfg, handle) {
            Ok(t) => t,
            Err(e) if e.kind() == io::ErrorKind::PermissionDenied => return,
            Err(e) => panic!("client error: {e}"),
        };
        let saved_path = srv_thread.join().unwrap();

        assert!(saved_path.is_file());
        assert!(saved_path.to_string_lossy().ends_with(".fd.csv"));
        assert!(tel.pmtu_bytes >= 1200 && tel.pmtu_bytes <= 1472);
        assert_eq!(tel.saved_server_path, saved_path.to_string_lossy());
        let csv_content = fs::read_to_string(&saved_path).unwrap();
        assert!(csv_content
            .starts_with("time_ms,dir,speed,delay_ms,queue_capability,comment\n"));
        assert!(csv_content.contains("Windows_Ethernet_1Gbps"));
        assert!(csv_content.trim_end().ends_with(",B,0,,,end"));

        let _ = fs::remove_dir_all(&tmp_dir);
    }

    #[test]
    fn test_radio_mobility_synthesizer_multi_user_and_handover() {
        use crate::proto::{ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE};
        use crate::synthesizer::synthesize_radio_mobility_v2;

        let recs = vec![
            RawPacketRecord {
                seq: 1,
                pkt_type: PKT_DRAIN_DELAY_PROBE,
                cycle_id: 0,
                size_bytes: 64,
                tx_us: 1000,
                rx_us: 10_000,
                rtt_echo_us: 18_000,
            },
            RawPacketRecord {
                seq: 2,
                pkt_type: PKT_DRAIN_DELAY_PROBE,
                cycle_id: 0,
                size_bytes: 64,
                tx_us: 500_000,
                rx_us: 509_000,
                rtt_echo_us: 18_000,
            },
        ];

        let notes = vec![
            ContextNote {
                time_ms: 0,
                note: "ANDROID | preset=5G_SA_outdoor | duplex=radio".to_string(),
            },
            ContextNote {
                time_ms: 0,
                note: "RADIO_SAMPLE tech=WIFI6 ssid=HomeMesh id=AP_Room_5G rssi=-50 rsrq=-3 sinr=34 tx_mbps=600 rx_mbps=866 freq=5180 bw=80 sta_cnt=2 gw_rtt=3.2 gw_p10=2.1 gw_p90=4.5 qdisc=FIFO".to_string(),
            },
            ContextNote {
                time_ms: 500,
                note: "RADIO_SAMPLE tech=WIFI5 ssid=HomeMesh id=AP_Hall_24G rssi=-64 rsrq=-5 sinr=20 tx_mbps=72 rx_mbps=144 freq=2412 bw=20 gw_rtt=5.8 gw_p10=3.0 gw_p90=11.0".to_string(),
            },
            ContextNote {
                time_ms: 1000,
                note: "RADIO_SAMPLE tech=NR_TDD id=PCI_108 rssi=-82 rsrq=-12 sinr=16 tx_mbps=48 rx_mbps=120 freq=3500 bw=100 tdd_ul=0.20 cqi=11".to_string(),
            },
        ];

        let out = synthesize_radio_mobility_v2(&recs, &recs, &notes, 2000);
        assert!(out.csv_text.starts_with(
            "time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment\n"
        ));
        assert!(out.csv_text.contains("ROAM_HOLD_35MS"));
        assert!(out.csv_text.contains("HARD_HO_FLUSH"));
        assert!(out.csv_text.contains("cqi=11"));
        assert!(out.csv_text.contains(",END,end\n"));
    }

    #[test]
    fn test_wireless_tdd_probing_eta_hd_elastic_and_17col_carry_forward() {
        use crate::proto::{
            ContextNote, RawPacketRecord, PKT_LIGHT_TRAIN, PKT_TDD_CONCURRENT, PKT_TDD_DL,
            PKT_TDD_UL,
        };
        use crate::synthesizer::synthesize_radio_mobility_v2;

        let mut up_recs = Vec::new();
        let mut down_recs = Vec::new();
        // Phase 1 DL-only saturation: ~240 Mbps (200 pkts over 10 ms)
        for i in 0..20u32 {
            let tx_us = (i as u64) * 5_000;
            let q_us = (i as u64) * 500;
            down_recs.push(RawPacketRecord {
                seq: i + 1,
                pkt_type: PKT_TDD_DL,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us,
                rx_us: tx_us + 2_000 + q_us,
                rtt_echo_us: 4_000,
            });
        }
        // Light packet train: first packet has +8 ms wake-up spike
        for i in 0..6u32 {
            let tx_us = 830_000 + (i as u64) * 2_000;
            let spike_us = if i == 0 { 8_000 } else { 0 };
            down_recs.push(RawPacketRecord {
                seq: 100 + i,
                pkt_type: PKT_LIGHT_TRAIN,
                cycle_id: 0,
                size_bytes: 1000,
                tx_us,
                rx_us: tx_us + 2_000 + spike_us,
                rtt_echo_us: 4_000,
            });
        }
        // Phase 3 UL-only saturation
        for i in 0..20u32 {
            let tx_us = 900_000 + (i as u64) * 5_000;
            let q_us = (i as u64) * 300;
            up_recs.push(RawPacketRecord {
                seq: i + 1,
                pkt_type: PKT_TDD_UL,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us,
                rx_us: tx_us + 2_000 + q_us,
                rtt_echo_us: 4_000,
            });
        }
        // Phase 4b concurrent window -> eta_hd ~ 0.84
        for i in 0..8u32 {
            let tx_us = 1_850_000 + (i as u64) * 12_000;
            down_recs.push(RawPacketRecord {
                seq: 200 + i,
                pkt_type: PKT_TDD_CONCURRENT,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us,
                rx_us: tx_us + 3_000,
                rtt_echo_us: 6_000,
            });
            up_recs.push(RawPacketRecord {
                seq: 200 + i,
                pkt_type: PKT_TDD_CONCURRENT,
                cycle_id: 0,
                size_bytes: 1472,
                tx_us,
                rx_us: tx_us + 3_000,
                rtt_echo_us: 6_000,
            });
        }

        let notes = vec![
            ContextNote {
                time_ms: 0,
                note: "RADIO_SAMPLE tech=WIFI6 ssid=HomeWiFi id=AP_1 freq=5180 bw=80 rssi=-48 sinr=34 qbss=12 sta_cnt=2 qdisc=FIFO".to_string(),
            },
            ContextNote {
                time_ms: 1000,
                note: "RADIO_SAMPLE tech=WIFI6 ssid=HomeWiFi id=AP_1 freq=5180 bw=80 rssi=-65 sinr=22 qbss=12 sta_cnt=2 qdisc=FIFO".to_string(),
            },
        ];

        let out = synthesize_radio_mobility_v2(&up_recs, &down_recs, &notes, 2000);
        assert!(out.csv_text.contains("eta_hd="), "Expected eta_hd:\n{}", out.csv_text);
        assert!(out.csv_text.contains("wake_ms="), "Expected wake_ms:\n{}", out.csv_text);
        let row_1000 = out.csv_text.lines().find(|l| l.starts_with("1000,")).unwrap();
        assert!(
            row_1000.starts_with("1000,,,,,,-65,22,"),
            "Carry-forward failed: {row_1000}"
        );
    }
}
