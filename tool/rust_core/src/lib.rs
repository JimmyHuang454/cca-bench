//! High-precision duplex network trace collector, Lines v2 synthesizer, and C-FFI bridge for Flutter.

pub mod engine;
pub mod proto;
pub mod synthesizer;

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
        initial_note: {
            let s = cstr_to_string(initial_note);
            if s.trim().is_empty() {
                None
            } else {
                Some(s)
            }
        },
        wireless_mode: {
            let s = cstr_to_string(initial_note);
            s.contains("mode=wireless") || s.contains("duplex=radio")
        },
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

/// Push a physical context event note (e.g. "5G_SA PCI=308 RSRP=-87dBm" or "handover") during capture.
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
        "{{\"running\":{},\"finished\":{},\"elapsed_ms\":{},\"duration_ms\":{},\"up_rate_mbps\":{:.3},\"down_rate_mbps\":{:.3},\"rtt_ms\":{:.2},\"base_rtt_ms\":{:.2},\"up_pkts\":{},\"down_pkts\":{},\"saved_server_path\":\"{}\",\"csv_preview\":\"{}\",\"error\":\"{}\"}}",
        snap.running,
        snap.finished,
        snap.elapsed_ms,
        snap.duration_ms,
        snap.up_rate_mbps,
        snap.down_rate_mbps,
        snap.rtt_ms,
        snap.base_rtt_ms,
        snap.up_pkts,
        snap.down_pkts,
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

/// Free a C-string returned by `trace_client_poll_json` or `trace_client_upload_csv`.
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
    use super::proto::{ContextNote, RawPacketRecord, PKT_SATURATION_DATA};
    use super::synthesizer::synthesize_lines_v2;

    #[test]
    fn test_synthesizer_multi_batch_and_drop_slots() {
        // Construct synthetic arrivals at t=0ms, t=1ms (2 pkts @ 20ms, 1 pkt @ 30ms, plus 1 missing seq), t=2ms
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
            // At rel_ms = 1 (rx_us = 22000): 2 packets with 20ms transit, 1 packet with 30ms transit (tx_us shifted)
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
            // seq 4 missing while standing queue is low -> becomes delay = -1 drop slot!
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
            note: "5G_SA PCI=301".to_string(),
        }];
        let out = synthesize_lines_v2(&up_records, &down_records, &notes, 1000);
        assert!(out.csv_text.starts_with("time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment\n"));
        assert!(out.csv_text.contains("-1"), "Expected -1 drop slot in CSV:\n{}", out.csv_text);
        assert!(out.csv_text.ends_with("1000,0,0,,,,,end\n"));
        assert_eq!(out.summary.up_non_congestion_drops, 1);
    }

    #[test]
    fn test_hmac_sha256_and_protocol_codec_roundtrip() {
        use crate::proto::{
            hex_encode, hmac_sha256, read_frame, write_frame, RawPacketRecord, UdpProbeHeader,
            PKT_SATURATION_DATA, UDP_HEADER_BYTES, UDP_MAGIC,
        };
        use std::io::Cursor;

        // 1. Verify HMAC-SHA256 determinism & password rejection
        let nonce = b"0123456789abcdef-00000001";
        let tag_ok = hex_encode(&hmac_sha256(b"my-secret-pwd", nonce));
        let tag_bad = hex_encode(&hmac_sha256(b"wrong-pwd", nonce));
        assert_eq!(tag_ok.len(), 64);
        assert_ne!(tag_ok, tag_bad);

        // 2. Verify UdpProbeHeader encode/decode roundtrip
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
        };
        let mut buf = [0u8; UDP_HEADER_BYTES];
        hdr.encode(&mut buf);
        let decoded = UdpProbeHeader::decode(&buf).expect("valid header");
        assert_eq!(hdr, decoded);

        // 3. Verify RawPacketRecord binary codec roundtrip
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

        // 4. Verify length-prefixed TCP frame roundtrip
        let mut stream = Vec::new();
        write_frame(&mut stream, b"AUTH token dataset scenario 60000 100").unwrap();
        let mut cursor = Cursor::new(stream);
        let frame = read_frame(&mut cursor, 1024).unwrap();
        assert_eq!(&frame, b"AUTH token dataset scenario 60000 100");
    }

    #[test]
    fn test_clock_skew_removal_and_overflow_vs_channel_loss_separation() {
        use crate::proto::{ContextNote, RawPacketRecord, PKT_DRAIN_DELAY_PROBE, PKT_SATURATION_DATA};
        use crate::synthesizer::synthesize_lines_v2;

        // Simulate 4 seconds (2 cycles of 2000ms) with a +2.0 ms/sec clock drift between sender and receiver,
        // a 20 ms true base RTT (10 ms one-way), a non-congestion wireless drop at low queue (seq=2),
        // and a congestion overflow drop at peak queue (seq=50) + dynamic queue change in cycle 2.
        let mut up_recs = Vec::new();
        let base_one_way_us = 10_000u64;

        // Cycle 0 (0..2000ms): low queue at start (seq 1, seq 3 -> seq 2 dropped on wireless channel!)
        for &(seq, t_ms, qdelay_ms, ptype) in &[
            (1u32, 0u64, 0u64, PKT_SATURATION_DATA),
            // seq 2 missing at t=0ms while qdelay=0ms -> MUST be classified as non-congestion loss (-1)!
            (3, 1, 0, PKT_SATURATION_DATA),
            // At t=1ms, another packet arrives with +12ms HARQ retransmission stall
            (4, 1, 12, PKT_SATURATION_DATA),
            // Ramp up to peak standing queue (40ms bufferbloat at t=1000..1500ms)
            (10, 1000, 40, PKT_SATURATION_DATA),
            (11, 1010, 40, PKT_SATURATION_DATA),
            (12, 1020, 40, PKT_SATURATION_DATA),
            // seq 13 missing while standing qdelay == 40ms (100% of max_qd) -> congestion overflow drop, NOT -1!
            (14, 1030, 40, PKT_SATURATION_DATA),
            // Drain slot at t=1900ms: queue drains back to 0ms
            (15, 1900, 0, PKT_DRAIN_DELAY_PROBE),
            // Cycle 1 (2000..4000ms): deeper queue (80ms standing queue)
            (16, 2100, 0, PKT_SATURATION_DATA),
            (17, 2500, 80, PKT_SATURATION_DATA),
            (18, 3900, 0, PKT_DRAIN_DELAY_PROBE),
        ] {
            let tx_us = t_ms * 1000 + 1000;
            // Inject synthetic clock drift: +2000 us per second of tx_us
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
            ContextNote { time_ms: 0, note: "5G_SA_start".to_string() },
            ContextNote { time_ms: 2000, note: "handover_deeper_buffer".to_string() },
        ];
        let out = synthesize_lines_v2(&up_recs, &up_recs, &notes, 4000);

        // 1. Only seq=2 (low-queue loss) is counted as non-congestion drop; seq=13 (peak-queue overflow) is excluded!
        assert_eq!(out.summary.up_non_congestion_drops, 1);
        // 2. Clock skew is removed so base delay remains 10.0 ms
        assert!((out.summary.base_up_delay_ms - 10.0).abs() < 0.5);
        // 3. Same-millisecond multi-row batches at t=1ms (drop slot -1, normal 10ms, and HARQ 22ms)
        let t1_rows: Vec<&str> = out.csv_text.lines().filter(|l| l.starts_with("1,")).collect();
        assert!(
            t1_rows.len() >= 2,
            "Expected multiple rows at t=1ms for drop/normal/HARQ batches, got:\n{}",
            out.csv_text
        );
    }

    #[test]
    fn test_live_server_client_auth_and_auto_save() {
        use crate::engine::{handle_server_client, run_capture_client, CaptureConfig, ClientSessionHandle, LiveTelemetry};
        use std::fs;
        use std::io;
        use std::net::TcpListener;
        use std::sync::atomic::AtomicBool;
        use std::sync::{Arc, Mutex};
        use std::thread;
        use std::time::Instant;

        let listener = match TcpListener::bind("127.0.0.1:0") {
            Ok(l) => l,
            Err(e) if e.kind() == io::ErrorKind::PermissionDenied => {
                // Restricted CI/sandbox environment with socket bind disabled; skip socket test.
                return;
            }
            Err(e) => panic!("unexpected bind error: {e}"),
        };
        let tmp_dir = std::env::temp_dir().join(format!("trace_core_test_{}", std::process::id()));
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
            duration_ms: 400,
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
        handle.push_note("handover_PCI_101_to_102".to_string());

        let tel = match run_capture_client(cfg, handle) {
            Ok(t) => t,
            Err(e) if e.kind() == io::ErrorKind::PermissionDenied => return,
            Err(e) => panic!("client error: {e}"),
        };
        let saved_path = srv_thread.join().unwrap();

        assert!(saved_path.is_file(), "Server must save Lines v2 CSV automatically");
        assert!(saved_path.to_string_lossy().ends_with(".fd.csv"));
        assert_eq!(tel.saved_server_path, saved_path.to_string_lossy());
        let csv_content = fs::read_to_string(&saved_path).unwrap();
        assert!(csv_content.starts_with("time,up_cap,down_cap,up_delay,down_delay,up_queue,down_queue,comment\n"));
        assert!(csv_content.contains("Windows_Ethernet_1Gbps"));
        assert!(csv_content.trim_end().ends_with(",0,0,,,,,end"));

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
                note: "RADIO_SAMPLE tech=WIFI ssid=HomeMesh id=AP_Room_5G rssi=-50 rsrq=-3 sinr=34 tx_mbps=600 rx_mbps=866 freq=5180 bw=80 sta_cnt=2 qdisc=FIFO".to_string(),
            },
            ContextNote {
                time_ms: 500,
                note: "RADIO_SAMPLE tech=WIFI ssid=HomeMesh id=AP_Hall_24G rssi=-64 rsrq=-5 sinr=20 tx_mbps=72 rx_mbps=144 freq=2412 bw=20".to_string(),
            },
            ContextNote {
                time_ms: 1000,
                note: "RADIO_SAMPLE tech=NR_TDD id=PCI_108 rssi=-82 rsrq=-12 sinr=16 tx_mbps=48 rx_mbps=120 freq=3500 bw=100 tdd_ul=0.20".to_string(),
            },
        ];

        let out = synthesize_radio_mobility_v2(&recs, &recs, &notes, 2000);
        assert!(out.csv_text.starts_with(
            "time_ms,tech,ssid,ap_id,freq_mhz,bw_mhz,rssi_dbm,sinr_db,busy_load,bg_users,bg_mode,ap_qdisc,tdd_ul_ratio,ap_queue_pkts,sta_queue_pkts,event,comment\n"
        ));
        assert!(out.csv_text.contains("ROAM_HOLD_35MS"));
        assert!(out.csv_text.contains("HARD_HO_FLUSH"));
        assert!(out.csv_text.contains(",END,end\n"));
    }

    #[test]
    fn test_wireless_tdd_probing_eta_hd_and_17col_carry_forward() {
        use crate::proto::{
            ContextNote, RawPacketRecord, PKT_LIGHT_TRAIN, PKT_TDD_CONCURRENT, PKT_TDD_DL,
            PKT_TDD_UL,
        };
        use crate::synthesizer::synthesize_radio_mobility_v2;

        let mut up_recs = Vec::new();
        let mut down_recs = Vec::new();
        // Phase 1 DL-only saturation: 20 pkts over 100 ms (~2.4 Mbps synthetic, 10 ms queueing ramp -> ~2 pkts)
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
            let tx_us = 750_000 + (i as u64) * 2_000;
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
            let tx_us = 850_000 + (i as u64) * 5_000;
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
        // Phase 4b concurrent window: both DL & UL drop to ~42% -> eta_hd ~ 0.84
        for i in 0..8u32 {
            let tx_us = 1_750_000 + (i as u64) * 12_000;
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
        assert!(out.csv_text.contains("eta_hd="), "Expected eta_hd in comment:\n{}", out.csv_text);
        assert!(out.csv_text.contains("wake_ms="), "Expected wake_ms in comment:\n{}", out.csv_text);
        // Second row at t=1000 should carry forward unchanged columns (tech/ssid/ap_id/freq/bw empty!)
        let row_1000 = out.csv_text.lines().find(|l| l.starts_with("1000,")).unwrap();
        assert!(row_1000.starts_with("1000,,,,,,-65,22,"), "Carry-forward failed: {row_1000}");
    }
}
