//! Authenticated Trace Server binary.
//!
//! Usage:
//!   trace-server --listen 0.0.0.0:9527 --password "secret" --datasets-dir ../../datasets [--once]

use std::env;
use std::path::PathBuf;
use std::process;
use trace_core::engine::{run_server_blocking, ServerConfig};

fn main() {
    let mut listen_addr = "0.0.0.0:9527".to_string();
    let mut password = "copa-trace-secret".to_string();
    let mut datasets_dir = PathBuf::from("datasets");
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
            "--datasets-dir" | "--lines-dir" | "-d" => {
                i += 1;
                if i < args.len() {
                    datasets_dir = PathBuf::from(&args[i]);
                }
            }
            "--once" => {
                max_sessions = Some(1);
            }
            "--help" | "-h" => {
                println!(
                    "Usage: trace-server [--listen ADDR:PORT] [--password PWD] [--datasets-dir DIR] [--once]"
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
        "[trace-server] Listening on {} | auto-saving to {}/wireless & {}/wired",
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
