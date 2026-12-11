//! Authenticated Trace Server binary.
//!
//! Usage:
//!   trace-server --listen 0.0.0.0:9527 --password "secret" --datasets-dir ../../datasets [--ntp-server ntp.aliyun.com:123 | --no-ntp] [--once]

use std::env;
use std::path::PathBuf;
use std::process;
use trace_core::clock_sync::{spawn_server_ntp_tracker, DEFAULT_NTP_SERVERS};
use trace_core::engine::{run_server_blocking, ServerConfig};

fn main() {
    let mut listen_addr = "0.0.0.0:9527".to_string();
    let mut password = "copa-trace-secret".to_string();
    let mut datasets_dir = PathBuf::from("datasets");
    let mut max_sessions: Option<usize> = None;
    let mut ntp_server = DEFAULT_NTP_SERVERS[0].to_string();
    let mut enable_ntp = true;

    let args: Vec<String> = env::args().skip(1).collect();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--listen" | "-l" => {
                i += 1;
                if i < args.len() {
                    listen_addr = args[i].clone();
                }
            }
            "--password" | "-p" => {
                i += 1;
                if i < args.len() {
                    password = args[i].clone();
                }
            }
            "--datasets-dir" | "--lines-dir" | "-d" => {
                i += 1;
                if i < args.len() {
                    datasets_dir = PathBuf::from(&args[i]);
                }
            }
            "--ntp-server" => {
                i += 1;
                if i < args.len() {
                    ntp_server = args[i].clone();
                }
            }
            "--no-ntp" => {
                enable_ntp = false;
            }
            "--once" => {
                max_sessions = Some(1);
            }
            "--help" | "-h" => {
                println!(
                    "Usage: trace-server [--listen ADDR:PORT] [--password PWD] [--datasets-dir DIR] [--ntp-server HOST:123] [--no-ntp] [--once]"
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

    if enable_ntp && max_sessions != Some(1) {
        println!("[trace-server] Starting background SNTP clock tracker ({ntp_server})");
        spawn_server_ntp_tracker(ntp_server);
    }

    println!(
        "[trace-server] Listening on {} | auto-saving to {}/wireless (*.hd.csv) & {}/wired (*.fd.csv)",
        listen_addr,
        datasets_dir.display(),
        datasets_dir.display()
    );
    let cfg = ServerConfig {
        listen_addr,
        password,
        datasets_dir,
    };
    if let Err(err) = run_server_blocking(cfg, max_sessions) {
        eprintln!("[trace-server] Error: {err}");
        process::exit(1);
    }
}
