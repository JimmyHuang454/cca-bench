//! CLI Trace Client (also useable on Windows/Linux/macOS or invoked by scripts).
//!
//! Usage:
//!   trace-client --server 127.0.0.1:9527 --password "secret" --dataset field_wired --scenario office_lan --duration-ms 2000

use std::env;
use std::process;
use std::sync::atomic::AtomicBool;
use std::sync::{Arc, Mutex};
use std::time::Instant;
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
                    "Usage: trace-client --server IP:PORT --password PWD --dataset DIR --scenario NAME [--duration-ms MS] [--max-rate-mbps MBPS] [--bind-ip IP] [--note TEXT]"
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
    println!(
        "[trace-client] Connecting to {} -> target datasets/{}/{}/{}.csv ({} ms)...",
        server_addr, target_cat, dataset, scenario, duration_ms
    );
    match run_capture_client(cfg, handle) {
        Ok(res) => {
            println!(
                "[trace-client] Capture finished! Up pkts: {}, Down pkts: {}, Base RTT: {:.2} ms",
                res.up_pkts, res.down_pkts, res.base_rtt_ms
            );
            println!("[trace-client] Auto-saved on server: {}", res.saved_server_path);
            println!("--- Lines v2 CSV Preview ---\n{}", res.csv_preview);
        }
        Err(err) => {
            eprintln!("[trace-client] Capture failed: {err}");
            process::exit(1);
        }
    }
}
