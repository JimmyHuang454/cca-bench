//! Authenticated Trace Server binary.
//!
//! Usage:
//!   trace-server --listen 0.0.0.0:9527 --password "secret" --lines-dir ../../datasets/lines_v2 [--once]

use std::env;
use std::path::PathBuf;
use std::process;
use trace_core::engine::{run_server_blocking, ServerConfig};

fn main() {
    let mut listen_addr = "0.0.0.0:9527".to_string();
    let mut password = "copa-trace-secret".to_string();
    let mut lines_v2_dir = PathBuf::from("datasets/lines_v2");
    let mut max_sessions: Option<usize> = None;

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
            "--lines-dir" | "-d" => {
                i += 1;
                if i < args.len() {
                    lines_v2_dir = PathBuf::from(&args[i]);
                }
            }
            "--once" => {
                max_sessions = Some(1);
            }
            "--help" | "-h" => {
                println!(
                    "Usage: trace-server [--listen ADDR:PORT] [--password PWD] [--lines-dir DIR] [--once]"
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

    println!(
        "[trace-server] Listening on {} | auto-saving Lines v2 CSVs to {}",
        listen_addr,
        lines_v2_dir.display()
    );
    let cfg = ServerConfig {
        listen_addr,
        password,
        lines_v2_dir,
    };
    if let Err(err) = run_server_blocking(cfg, max_sessions) {
        eprintln!("[trace-server] Error: {err}");
        process::exit(1);
    }
}
