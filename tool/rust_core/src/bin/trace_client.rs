//! CLI Trace Client (also usable on Windows/Linux/macOS or invoked by scripts).
//!
//! Usage:
//!   trace-client --server 127.0.0.1:9527 --password "secret" --dataset field_wired --scenario office_lan --duration-ms 2000

use std::env;
use std::process;
use std::sync::atomic::AtomicBool;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use trace_core::clock_sync::global_clock_sync;
use trace_core::engine::{run_capture_client, CaptureConfig, ClientSessionHandle, LiveTelemetry};

fn main() {
    let mut server_addr = "127.0.0.1:9527".to_string();
    let mut password = "copa-trace-secret".to_string();
    let mut dataset = "field".to_string();
    let mut scenario = "live_capture".to_string();
    let mut duration_ms = 2000u64;
    let mut max_rate_mbps = 48u32;
    let mut bind_ip: Option<String> = None;
    let mut initial_note: Option<String> = Some("cli_capture".to_string());
    let mut wireless_mode = false;
    let mut ntp_sync = false;
    let mut quick_ntp = false;
    let mut ntp_server = String::new();

    let args: Vec<String> = env::args().skip(1).collect();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--wireless" => {
                wireless_mode = true;
            }
            "--wired" => {
                wireless_mode = false;
            }
            "--ntp-sync" => {
                ntp_sync = true;
            }
            "--quick-ntp" => {
                ntp_sync = true;
                quick_ntp = true;
            }
            "--ntp-server" => {
                i += 1;
                if i < args.len() {
                    ntp_server = args[i].clone();
                }
            }
            "--server" | "-s" => {
                i += 1;
                if i < args.len() {
                    server_addr = args[i].clone();
                }
            }
            "--password" | "-p" => {
                i += 1;
                if i < args.len() {
                    password = args[i].clone();
                }
            }
            "--dataset" | "-d" => {
                i += 1;
                if i < args.len() {
                    dataset = args[i].clone();
                }
            }
            "--scenario" | "-n" => {
                i += 1;
                if i < args.len() {
                    scenario = args[i].clone();
                }
            }
            "--duration-ms" | "-t" => {
                i += 1;
                if i < args.len() {
                    duration_ms = args[i].parse().unwrap_or(2000);
                }
            }
            "--max-rate-mbps" | "-r" => {
                i += 1;
                if i < args.len() {
                    max_rate_mbps = args[i].parse().unwrap_or(48);
                }
            }
            "--bind-ip" | "-b" => {
                i += 1;
                if i < args.len() {
                    bind_ip = Some(args[i].clone());
                }
            }
            "--note" => {
                i += 1;
                if i < args.len() {
                    initial_note = Some(args[i].clone());
                }
            }
            "--help" | "-h" => {
                println!(
                    "Usage: trace-client --server IP:PORT --password PWD --dataset DIR --scenario NAME [--wireless|--wired] [--duration-ms MS] [--max-rate-mbps MBPS] [--bind-ip IP] [--note TEXT] [--ntp-sync|--quick-ntp] [--ntp-server HOST:123]"
                );
                return;
            }
            other => {
                eprintln!("Unknown argument: {other}");
                process::exit(2);
            }
        }
        i += 1;
    }

    if ntp_sync {
        println!(
            "[trace-client] Running {} SNTP clock pre-calibration...",
            if quick_ntp { "quick (10s)" } else { "standard (180s)" }
        );
        global_clock_sync().start_calibration(&ntp_server, quick_ntp);
        while global_clock_sync().snapshot().running {
            let st = global_clock_sync().snapshot();
            println!(
                "[trace-client] NTP round {}/{} | min_rtt={:.2} ms | skew={:+.2} ppm",
                st.rounds_done, st.total_rounds, st.min_rtt_ms, st.skew_ppm
            );
            thread::sleep(Duration::from_secs(2));
        }
        let st = global_clock_sync().snapshot();
        if !st.error.is_empty() {
            eprintln!("[trace-client] NTP calibration warning: {}", st.error);
        } else {
            println!(
                "[trace-client] Clock calibrated: level={} skew={:+.2} ppm min_rtt={:.2} ms",
                st.level.as_str(),
                st.skew_ppm,
                st.min_rtt_ms
            );
        }
    }

    let cfg = CaptureConfig {
        server_addr: server_addr.clone(),
        password,
        dataset: dataset.clone(),
        scenario: scenario.clone(),
        duration_ms,
        max_rate_mbps,
        bind_ip,
        initial_note,
        wireless_mode,
    };
    let handle = Arc::new(ClientSessionHandle {
        stop_flag: Arc::new(AtomicBool::new(false)),
        telemetry: Arc::new(Mutex::new(LiveTelemetry::default())),
        notes: Arc::new(Mutex::new(Vec::new())),
        start_instant: Instant::now(),
    });

    let target_cat = if wireless_mode { "wireless" } else { "wired" };
    let ext = if wireless_mode { "hd.csv" } else { "fd.csv" };
    println!(
        "[trace-client] Connecting to {} -> target datasets/{}/{}/{}.{} ({} ms)...",
        server_addr, target_cat, dataset, scenario, ext, duration_ms
    );
    match run_capture_client(cfg, handle) {
        Ok(res) => {
            println!(
                "[trace-client] Capture finished! Up pkts: {}, Down pkts: {}, PMTU: {} B, Base RTT: {:.2} ms (U:{:.2} / D:{:.2} ms)",
                res.up_pkts, res.down_pkts, res.pmtu_bytes, res.base_rtt_ms, res.base_up_delay_ms, res.base_down_delay_ms
            );
            println!(
                "[trace-client] Auto-saved on server: {}",
                res.saved_server_path
            );
            println!("--- Synthesized CSV Preview ---\n{}", res.csv_preview);
        }
        Err(err) => {
            eprintln!("[trace-client] Capture failed: {err}");
            process::exit(1);
        }
    }
}
