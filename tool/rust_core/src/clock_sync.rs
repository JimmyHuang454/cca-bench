//! Zero-dependency hardware monotonic clock (`CLOCK_MONOTONIC_RAW`),
//! kernel RX timestamping (`SO_TIMESTAMPNS` on Linux/Android),
//! and RFC 4330 SNTP joint offset + oscillator skew pre-calibration.
//!
//! Compensated clock formula (plan.md Stage 0):
//!   T(m) = ref_utc_us + (m - ref_mono_us) + round((m - ref_mono_us) * skew_ppm * 1e-6)
//!
//! Anchoring to `CLOCK_MONOTONIC_RAW` and freezing `(ref_utc_us, ref_mono_us, skew_ppm)`
//! before switching to the target test link eliminates OS NTP step jumps and asymmetric
//! link contamination.

use std::io;
use std::net::{SocketAddr, ToSocketAddrs, UdpSocket};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::proto::ClockSyncLevel;

/// Seconds between NTP epoch (1900-01-01) and Unix epoch (1970-01-01).
const NTP_UNIX_OFFSET_SECS: u64 = 2_208_988_800;

/// Default public NTP servers tried in order if no custom server is supplied.
pub const DEFAULT_NTP_SERVERS: &[&str] = &[
    "ntp.aliyun.com:123",
    "time.cloudflare.com:123",
    "pool.ntp.org:123",
];

// ---------------------------------------------------------------------------
// Hardware Monotonic Raw Clock + Optional Linux/Android Kernel RX Timestamps
// ---------------------------------------------------------------------------

#[cfg(unix)]
#[repr(C)]
struct CTimespec {
    tv_sec: i64,
    tv_nsec: i64,
}

#[cfg(unix)]
extern "C" {
    fn clock_gettime(clk_id: i32, tp: *mut CTimespec) -> i32;
}

/// Read hardware monotonic raw clock in microseconds (immune to OS NTP slew/steps).
pub fn monotonic_raw_us() -> u64 {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        const CLOCK_MONOTONIC_RAW: i32 = 4;
        const CLOCK_MONOTONIC: i32 = 1;
        let mut ts = CTimespec {
            tv_sec: 0,
            tv_nsec: 0,
        };
        let rc = unsafe { clock_gettime(CLOCK_MONOTONIC_RAW, &mut ts) };
        if rc == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0 {
            return (ts.tv_sec as u64) * 1_000_000 + (ts.tv_nsec as u64) / 1_000;
        }
        let rc2 = unsafe { clock_gettime(CLOCK_MONOTONIC, &mut ts) };
        if rc2 == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0 {
            return (ts.tv_sec as u64) * 1_000_000 + (ts.tv_nsec as u64) / 1_000;
        }
    }
    #[cfg(any(target_os = "macos", target_os = "ios"))]
    {
        const CLOCK_MONOTONIC_RAW: i32 = 4;
        const CLOCK_MONOTONIC: i32 = 6;
        let mut ts = CTimespec {
            tv_sec: 0,
            tv_nsec: 0,
        };
        let rc = unsafe { clock_gettime(CLOCK_MONOTONIC_RAW, &mut ts) };
        if rc == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0 {
            return (ts.tv_sec as u64) * 1_000_000 + (ts.tv_nsec as u64) / 1_000;
        }
        let rc2 = unsafe { clock_gettime(CLOCK_MONOTONIC, &mut ts) };
        if rc2 == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0 {
            return (ts.tv_sec as u64) * 1_000_000 + (ts.tv_nsec as u64) / 1_000;
        }
    }

    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    let origin = ORIGIN.get_or_init(Instant::now);
    origin.elapsed().as_micros() as u64
}

/// Read current OS wall-clock UTC time in microseconds since Unix epoch.
pub fn system_utc_us() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_micros() as u64
}

/// Best-effort enable DF (Don't Fragment) bit on an IPv4 UDP socket for PMTU probing.
pub fn set_udp_dont_fragment(sock: &UdpSocket, enable: bool) {
    #[cfg(any(target_os = "linux", target_os = "android"))]
    {
        use std::os::unix::io::AsRawFd;
        const IPPROTO_IP: i32 = 0;
        const IP_MTU_DISCOVER: i32 = 10;
        const IP_PMTUDISC_DO: i32 = 2;
        const IP_PMTUDISC_DONT: i32 = 0;
        extern "C" {
            fn setsockopt(
                fd: i32,
                level: i32,
                optname: i32,
                optval: *const std::ffi::c_void,
                optlen: u32,
            ) -> i32;
        }
        let val: i32 = if enable {
            IP_PMTUDISC_DO
        } else {
            IP_PMTUDISC_DONT
        };
        unsafe {
            let _ = setsockopt(
                sock.as_raw_fd(),
                IPPROTO_IP,
                IP_MTU_DISCOVER,
                (&val as *const i32).cast(),
                std::mem::size_of::<i32>() as u32,
            );
        }
    }
    #[cfg(target_os = "macos")]
    {
        use std::os::unix::io::AsRawFd;
        const IPPROTO_IP: i32 = 0;
        const IP_DONTFRAG: i32 = 28;
        extern "C" {
            fn setsockopt(
                fd: i32,
                level: i32,
                optname: i32,
                optval: *const std::ffi::c_void,
                optlen: u32,
            ) -> i32;
        }
        let val: i32 = if enable { 1 } else { 0 };
        unsafe {
            let _ = setsockopt(
                sock.as_raw_fd(),
                IPPROTO_IP,
                IP_DONTFRAG,
                (&val as *const i32).cast(),
                std::mem::size_of::<i32>() as u32,
            );
        }
    }
    #[cfg(not(any(target_os = "linux", target_os = "android", target_os = "macos")))]
    {
        let _ = (sock, enable);
    }
}

/// Enable `SO_TIMESTAMPNS` on Linux/Android UDP sockets so RX timestamps avoid thread wakeup jitter.
pub fn enable_kernel_rx_timestamp(sock: &UdpSocket) -> bool {
    #[cfg(all(
        any(target_os = "linux", target_os = "android"),
        target_pointer_width = "64"
    ))]
    {
        use std::os::unix::io::AsRawFd;
        const SOL_SOCKET: i32 = 1;
        const SO_TIMESTAMPNS: i32 = 35;
        extern "C" {
            fn setsockopt(
                fd: i32,
                level: i32,
                optname: i32,
                optval: *const std::ffi::c_void,
                optlen: u32,
            ) -> i32;
        }
        let val: i32 = 1;
        let rc = unsafe {
            setsockopt(
                sock.as_raw_fd(),
                SOL_SOCKET,
                SO_TIMESTAMPNS,
                (&val as *const i32).cast(),
                std::mem::size_of::<i32>() as u32,
            )
        };
        return rc == 0;
    }
    #[cfg(not(all(
        any(target_os = "linux", target_os = "android"),
        target_pointer_width = "64"
    )))]
    {
        let _ = sock;
        false
    }
}

/// Receive a datagram and return `(bytes_read, optional_src_addr, precise_monotonic_raw_us)`.
/// On 64-bit Linux/Android with `SO_TIMESTAMPNS`, subtracts OS scheduling wakeup jitter
/// `(CLOCK_REALTIME_now - SCM_TIMESTAMPNS)` from `monotonic_raw_us()` to get <20 us accuracy
/// while staying strictly in the `CLOCK_MONOTONIC_RAW` domain!
pub fn recv_udp_with_ts(
    sock: &UdpSocket,
    buf: &mut [u8],
    use_kernel_ts: bool,
    connected: bool,
) -> io::Result<(usize, Option<SocketAddr>, u64)> {
    #[cfg(all(
        any(target_os = "linux", target_os = "android"),
        target_pointer_width = "64"
    ))]
    if use_kernel_ts {
        use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};
        use std::os::unix::io::AsRawFd;

        const SOL_SOCKET: i32 = 1;
        const SCM_TIMESTAMPNS: i32 = 35;
        const AF_INET: u16 = 2;
        const AF_INET6: u16 = 10;

        #[repr(C)]
        struct IoVec {
            iov_base: *mut u8,
            iov_len: usize,
        }
        #[repr(C)]
        struct MsgHdr {
            msg_name: *mut u8,
            msg_namelen: u32,
            msg_iov: *mut IoVec,
            msg_iovlen: usize,
            msg_control: *mut u8,
            msg_controllen: usize,
            msg_flags: i32,
        }
        #[repr(C)]
        struct CMsgHdr {
            cmsg_len: usize,
            cmsg_level: i32,
            cmsg_type: i32,
        }
        extern "C" {
            fn recvmsg(fd: i32, msg: *mut MsgHdr, flags: i32) -> isize;
        }

        let mut addr_buf = [0u8; 128];
        let mut ctrl_buf = [0u8; 128];
        let mut iov = IoVec {
            iov_base: buf.as_mut_ptr(),
            iov_len: buf.len(),
        };
        let mut hdr = MsgHdr {
            msg_name: if connected {
                std::ptr::null_mut()
            } else {
                addr_buf.as_mut_ptr()
            },
            msg_namelen: if connected { 0 } else { addr_buf.len() as u32 },
            msg_iov: &mut iov,
            msg_iovlen: 1,
            msg_control: ctrl_buf.as_mut_ptr(),
            msg_controllen: ctrl_buf.len(),
            msg_flags: 0,
        };

        let n = unsafe { recvmsg(sock.as_raw_fd(), &mut hdr, 0) };
        let mono_now = monotonic_raw_us();
        let rt_now = system_utc_us();
        if n < 0 {
            return Err(io::Error::last_os_error());
        }

        // Parse optional SCM_TIMESTAMPNS control message
        let mut kernel_rt_us: Option<u64> = None;
        let mut offset = 0usize;
        let ctrl_len = hdr.msg_controllen.min(ctrl_buf.len());
        let cmsg_hdr_size = std::mem::size_of::<CMsgHdr>();
        while offset + cmsg_hdr_size <= ctrl_len {
            let cm = unsafe { &*(ctrl_buf.as_ptr().add(offset) as *const CMsgHdr) };
            if cm.cmsg_len < cmsg_hdr_size || offset + cm.cmsg_len > ctrl_len {
                break;
            }
            if cm.cmsg_level == SOL_SOCKET
                && cm.cmsg_type == SCM_TIMESTAMPNS
                && cm.cmsg_len >= cmsg_hdr_size + std::mem::size_of::<CTimespec>()
            {
                let ts = unsafe {
                    &*(ctrl_buf.as_ptr().add(offset + cmsg_hdr_size) as *const CTimespec)
                };
                if ts.tv_sec >= 0 && ts.tv_nsec >= 0 {
                    kernel_rt_us = Some((ts.tv_sec as u64) * 1_000_000 + (ts.tv_nsec as u64) / 1_000);
                }
                break;
            }
            let step = (cm.cmsg_len + 7) & !7;
            if step == 0 {
                break;
            }
            offset += step;
        }

        let precise_mono_us = if let Some(k_rt) = kernel_rt_us {
            let jitter = rt_now.saturating_sub(k_rt);
            // Sanity bound (< 50 ms) guards against concurrent OS wall-clock jumps
            if jitter < 50_000 {
                mono_now.saturating_sub(jitter)
            } else {
                mono_now
            }
        } else {
            mono_now
        };

        let src_addr = if !connected && hdr.msg_namelen >= 16 {
            let family = u16::from_ne_bytes([addr_buf[0], addr_buf[1]]);
            if family == AF_INET {
                let port = u16::from_be_bytes([addr_buf[2], addr_buf[3]]);
                let ip = Ipv4Addr::new(addr_buf[4], addr_buf[5], addr_buf[6], addr_buf[7]);
                Some(SocketAddr::new(IpAddr::V4(ip), port))
            } else if family == AF_INET6 && hdr.msg_namelen >= 28 {
                let port = u16::from_be_bytes([addr_buf[2], addr_buf[3]]);
                let mut octets = [0u8; 16];
                octets.copy_from_slice(&addr_buf[8..24]);
                Some(SocketAddr::new(IpAddr::V6(Ipv6Addr::from(octets)), port))
            } else {
                None
            }
        } else {
            None
        };

        return Ok((n as usize, src_addr, precise_mono_us));
    }

    let _ = use_kernel_ts;
    if connected {
        let n = sock.recv(buf)?;
        let ts = monotonic_raw_us();
        Ok((n, None, ts))
    } else {
        let (n, src) = sock.recv_from(buf)?;
        let ts = monotonic_raw_us();
        Ok((n, Some(src), ts))
    }
}

// ---------------------------------------------------------------------------
// Compensated Linear Clock Model & Status Snapshot
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct ClockCalibrationState {
    pub level: ClockSyncLevel,
    pub enabled: bool,
    pub running: bool,
    pub quick_mode: bool,
    pub ntp_server: String,
    pub ref_mono_us: u64,
    pub ref_utc_us: i64,
    pub skew_ppm: f64,
    pub min_rtt_ms: f64,
    pub residual_ms: f64,
    pub rounds_done: u32,
    pub total_rounds: u32,
    pub warning: String,
    pub error: String,
}

impl Default for ClockCalibrationState {
    fn default() -> Self {
        Self {
            level: ClockSyncLevel::None,
            enabled: true,
            running: false,
            quick_mode: false,
            ntp_server: DEFAULT_NTP_SERVERS[0].to_string(),
            ref_mono_us: 0,
            ref_utc_us: 0,
            skew_ppm: 0.0,
            min_rtt_ms: 0.0,
            residual_ms: 0.0,
            rounds_done: 0,
            total_rounds: 7,
            warning: String::new(),
            error: String::new(),
        }
    }
}

impl ClockCalibrationState {
    /// Active sync level considering user enable toggle.
    pub fn effective_level(&self) -> ClockSyncLevel {
        if self.enabled && self.level != ClockSyncLevel::None && self.ref_utc_us > 0 {
            self.level
        } else {
            ClockSyncLevel::None
        }
    }

    /// Seconds elapsed since the reference anchor `m_ref`.
    pub fn age_sec(&self) -> f64 {
        if self.ref_mono_us == 0 || self.level == ClockSyncLevel::None {
            return 0.0;
        }
        let now_m = monotonic_raw_us();
        now_m.saturating_sub(self.ref_mono_us) as f64 / 1_000_000.0
    }

    /// Whether calibration is older than 30 minutes (plan.md recommendation).
    pub fn is_expired(&self) -> bool {
        self.level != ClockSyncLevel::None && self.age_sec() > 1800.0
    }

    /// Conservative estimated residual clock error in milliseconds.
    pub fn estimated_error_ms(&self) -> f64 {
        if self.level == ClockSyncLevel::None {
            return 0.0;
        }
        let age = self.age_sec();
        match self.level {
            ClockSyncLevel::OffsetAndSkew => self.residual_ms.max(0.05) + age * 0.0015,
            ClockSyncLevel::OffsetOnly => self.residual_ms.max(0.20) + age * 0.030,
            ClockSyncLevel::None => 0.0,
        }
    }

    /// Convert a local `CLOCK_MONOTONIC_RAW` microsecond reading `m` into UTC microseconds
    /// using the frozen linear compensation model:
    ///   T(m) = ref_utc_us + (m - ref_mono_us) + round((m - ref_mono_us) * skew_ppm * 1e-6)
    pub fn mono_to_utc_us(&self, mono_us: u64) -> u64 {
        let delta_m = mono_us as i128 - self.ref_mono_us as i128;
        let skew_corr = if self.level == ClockSyncLevel::OffsetAndSkew {
            ((delta_m as f64) * self.skew_ppm * 1e-6).round() as i128
        } else {
            0i128
        };
        let utc = (self.ref_utc_us as i128) + delta_m + skew_corr;
        utc.max(1) as u64
    }

    /// Current compensated UTC timestamp in microseconds.
    pub fn now_utc_us(&self) -> u64 {
        self.mono_to_utc_us(monotonic_raw_us())
    }
}

// ---------------------------------------------------------------------------
// RFC 4330 SNTP Single-Packet & Multi-Round Theil-Sen Calibrator
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy)]
pub struct SntpAnchor {
    pub mono_us: u64,
    pub utc_offset_us: i64, // UTC_us - mono_us
    pub rtt_us: u64,
}

fn ntp_to_unix_us(secs: u32, frac: u32) -> Option<u64> {
    let s = secs as u64;
    if s < NTP_UNIX_OFFSET_SECS {
        return None;
    }
    let unix_secs = s - NTP_UNIX_OFFSET_SECS;
    let us = ((frac as u64) * 1_000_000) >> 32;
    Some(unix_secs * 1_000_000 + us)
}

/// Perform one SNTP round (`samples_per_round` packets, keeping the minimum-RTT anchor).
pub fn sntp_probe_round(
    server_addr: &str,
    samples_per_round: usize,
    timeout_ms: u64,
    cancel_flag: &AtomicBool,
) -> io::Result<SntpAnchor> {
    let addr = server_addr
        .to_socket_addrs()?
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "unable to resolve NTP server"))?;

    let bind = if addr.is_ipv6() {
        "[::]:0"
    } else {
        "0.0.0.0:0"
    };
    let sock = UdpSocket::bind(bind)?;
    sock.connect(addr)?;
    sock.set_read_timeout(Some(Duration::from_millis(timeout_ms.max(100))))?;
    sock.set_write_timeout(Some(Duration::from_millis(timeout_ms.max(100))))?;

    let mut best: Option<SntpAnchor> = None;
    let count = samples_per_round.clamp(1, 24);
    for i in 0..count {
        if cancel_flag.load(Ordering::Relaxed) {
            return Err(io::Error::new(io::ErrorKind::Interrupted, "cancelled"));
        }
        let mut req = [0u8; 48];
        req[0] = 0x23; // LI=0, VN=4, Mode=3 (Client)
        let m1 = monotonic_raw_us();
        // Put nonce in transmit timestamp to match response
        req[40..48].copy_from_slice(&m1.to_be_bytes());
        if sock.send(&req).is_err() {
            continue;
        }
        let mut resp = [0u8; 64];
        match sock.recv(&mut resp) {
            Ok(n) if n >= 48 => {
                let m4 = monotonic_raw_us();
                let rtt = m4.saturating_sub(m1);
                // Verify originate timestamp matches our m1 if echoed (RFC 4330)
                let orig = u64::from_be_bytes([
                    resp[24], resp[25], resp[26], resp[27], resp[28], resp[29], resp[30], resp[31],
                ]);
                if orig != 0 && orig != m1 {
                    continue;
                }
                let t2_sec = u32::from_be_bytes([resp[32], resp[33], resp[34], resp[35]]);
                let t2_frac = u32::from_be_bytes([resp[36], resp[37], resp[38], resp[39]]);
                let t3_sec = u32::from_be_bytes([resp[40], resp[41], resp[42], resp[43]]);
                let t3_frac = u32::from_be_bytes([resp[44], resp[45], resp[46], resp[47]]);
                let (Some(t2), Some(t3)) = (
                    ntp_to_unix_us(t2_sec, t2_frac),
                    ntp_to_unix_us(t3_sec, t3_frac),
                ) else {
                    continue;
                };
                // Pure network RTT excluding server hold (t3 - t2)
                let srv_hold = t3.saturating_sub(t2);
                let net_rtt = rtt.saturating_sub(srv_hold);
                let m_mid = m1 + rtt / 2;
                let t_mid = t2 + srv_hold / 2;
                let offset_us = (t_mid as i128 - m_mid as i128) as i64;
                let cand = SntpAnchor {
                    mono_us: m_mid,
                    utc_offset_us: offset_us,
                    rtt_us: net_rtt.max(1),
                };
                if best.map(|b| cand.rtt_us < b.rtt_us).unwrap_or(true) {
                    best = Some(cand);
                }
            }
            _ => {}
        }
        if i + 1 < count {
            thread::sleep(Duration::from_millis(25));
        }
    }

    best.ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::TimedOut,
            format!("NTP server {server_addr} did not respond"),
        )
    })
}

/// Pure mathematical Theil-Sen robust regression over SNTP anchors.
/// Returns `(ref_mono_us, ref_utc_us, skew_ppm, residual_ms)`.
pub fn fit_theil_sen_clock(anchors: &[SntpAnchor]) -> (u64, i64, f64, f64) {
    assert!(!anchors.is_empty());
    let last = anchors[anchors.len() - 1];
    let m_ref = last.mono_us;

    if anchors.len() < 2 {
        let ref_utc = (m_ref as i128 + last.utc_offset_us as i128) as i64;
        return (m_ref, ref_utc, 0.0, 0.0);
    }

    let mut slopes_ppm: Vec<f64> = Vec::new();
    for i in 0..anchors.len() {
        for j in (i + 1)..anchors.len() {
            let dm = (anchors[j].mono_us as i128 - anchors[i].mono_us as i128) as f64;
            if dm >= 500_000.0 {
                // >= 0.5 s baseline
                let doff = (anchors[j].utc_offset_us as i128 - anchors[i].utc_offset_us as i128) as f64;
                let ppm = (doff / dm) * 1_000_000.0;
                if ppm.is_finite() && ppm.abs() <= 1000.0 {
                    slopes_ppm.push(ppm);
                }
            }
        }
    }

    let skew_ppm = if slopes_ppm.is_empty() {
        0.0
    } else {
        slopes_ppm.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
        let mid = slopes_ppm.len() / 2;
        if slopes_ppm.len() % 2 == 1 {
            slopes_ppm[mid]
        } else {
            0.5 * (slopes_ppm[mid - 1] + slopes_ppm[mid])
        }
    };

    // Project every anchor offset to `m_ref` using median slope, then take median intercept.
    let mut projected: Vec<f64> = anchors
        .iter()
        .map(|a| {
            let dm = (m_ref as i128 - a.mono_us as i128) as f64;
            (a.utc_offset_us as f64) + dm * skew_ppm * 1e-6
        })
        .collect();
    projected.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    let ref_offset_us = if projected.len() % 2 == 1 {
        projected[projected.len() / 2]
    } else {
        0.5 * (projected[projected.len() / 2 - 1] + projected[projected.len() / 2])
    };

    let mut abs_residuals_us: Vec<f64> = anchors
        .iter()
        .map(|a| {
            let dm = (a.mono_us as i128 - m_ref as i128) as f64;
            let pred = ref_offset_us + dm * skew_ppm * 1e-6;
            (a.utc_offset_us as f64 - pred).abs()
        })
        .collect();
    abs_residuals_us.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    let mad_us = abs_residuals_us[abs_residuals_us.len() / 2];
    let ref_utc = (m_ref as i128 + ref_offset_us.round() as i128) as i64;
    (m_ref, ref_utc, skew_ppm, (mad_us / 1000.0).max(0.02))
}

// ---------------------------------------------------------------------------
// Global Client Clock Calibrator Manager (Shared by FFI & CLI)
// ---------------------------------------------------------------------------

pub struct ClockSyncManager {
    pub state: Mutex<ClockCalibrationState>,
    pub cancel_flag: Arc<AtomicBool>,
}

impl ClockSyncManager {
    fn new() -> Self {
        Self {
            state: Mutex::new(ClockCalibrationState::default()),
            cancel_flag: Arc::new(AtomicBool::new(false)),
        }
    }

    pub fn snapshot(&self) -> ClockCalibrationState {
        self.state.lock().map(|g| g.clone()).unwrap_or_default()
    }

    pub fn set_enabled(&self, enabled: bool) {
        if let Ok(mut g) = self.state.lock() {
            g.enabled = enabled;
        }
    }

    pub fn cancel(&self) {
        self.cancel_flag.store(true, Ordering::Relaxed);
        if let Ok(mut g) = self.state.lock() {
            g.running = false;
        }
    }

    /// Start async multi-round SNTP calibration:
    /// - `quick_mode = false`: standard 180 s (7 rounds every 30 s, 12 pkts/round) -> `OffsetAndSkew`
    /// - `quick_mode = true`: quick 10 s (2 rounds 5 s apart, 12 pkts/round) -> `OffsetOnly`
    pub fn start_calibration(&self, ntp_server: &str, quick_mode: bool) -> i32 {
        let servers: Vec<String> = if ntp_server.trim().is_empty() {
            DEFAULT_NTP_SERVERS.iter().map(|s| s.to_string()).collect()
        } else {
            let s = ntp_server.trim();
            let with_port = if s.contains(':') {
                s.to_string()
            } else {
                format!("{s}:123")
            };
            let mut v = vec![with_port];
            for d in DEFAULT_NTP_SERVERS {
                if v[0] != *d {
                    v.push(d.to_string());
                }
            }
            v
        };

        let total_rounds: u32 = if quick_mode { 2 } else { 7 };
        let interval_secs: u64 = if quick_mode { 5 } else { 30 };

        if let Ok(mut g) = self.state.lock() {
            if g.running {
                return -1;
            }
            g.running = true;
            g.quick_mode = quick_mode;
            g.ntp_server = servers[0].clone();
            g.rounds_done = 0;
            g.total_rounds = total_rounds;
            g.warning.clear();
            g.error.clear();
        }
        self.cancel_flag.store(false, Ordering::Relaxed);

        let cancel = Arc::clone(&self.cancel_flag);
        thread::spawn(move || {
            let mgr = global_clock_sync();
            let mut anchors: Vec<SntpAnchor> = Vec::new();
            let mut active_server = servers[0].clone();

            for round in 0..total_rounds {
                if cancel.load(Ordering::Relaxed) {
                    if let Ok(mut g) = mgr.state.lock() {
                        g.running = false;
                    }
                    return;
                }

                // Try active server first, then fallback list
                let mut round_res = sntp_probe_round(&active_server, 12, 1200, &cancel);
                if round_res.is_err() && round == 0 {
                    for cand in servers.iter().skip(1) {
                        if cancel.load(Ordering::Relaxed) {
                            break;
                        }
                        if let Ok(a) = sntp_probe_round(cand, 12, 1200, &cancel) {
                            active_server = cand.clone();
                            round_res = Ok(a);
                            break;
                        }
                    }
                }

                match round_res {
                    Ok(anchor) => {
                        anchors.push(anchor);
                        let (m_ref, utc_ref, skew_ppm, res_ms) = fit_theil_sen_clock(&anchors);
                        let min_rtt_ms = anchors
                            .iter()
                            .map(|a| a.rtt_us as f64 / 1000.0)
                            .fold(f64::INFINITY, f64::min);
                        let max_rtt_ms = anchors
                            .iter()
                            .map(|a| a.rtt_us as f64 / 1000.0)
                            .fold(0.0f64, f64::max);

                        let mut warn = String::new();
                        if min_rtt_ms > 80.0 || (max_rtt_ms - min_rtt_ms) > 25.0 || res_ms > 2.5 {
                            warn = "网络抖动偏大，建议切换稳定有线网重新校时".to_string();
                        }

                        if let Ok(mut g) = mgr.state.lock() {
                            g.ntp_server = active_server.clone();
                            g.rounds_done = round + 1;
                            g.min_rtt_ms = min_rtt_ms;
                            g.residual_ms = res_ms;
                            g.ref_mono_us = m_ref;
                            g.ref_utc_us = utc_ref;
                            g.skew_ppm = if quick_mode || anchors.len() < 2 {
                                0.0
                            } else {
                                skew_ppm
                            };
                            g.level = if !quick_mode && anchors.len() >= 2 {
                                ClockSyncLevel::OffsetAndSkew
                            } else {
                                ClockSyncLevel::OffsetOnly
                            };
                            g.enabled = true;
                            g.warning = warn;
                            g.error.clear();
                        }
                    }
                    Err(e) => {
                        if cancel.load(Ordering::Relaxed) {
                            if let Ok(mut g) = mgr.state.lock() {
                                g.running = false;
                            }
                            return;
                        }
                        if anchors.is_empty() {
                            if let Ok(mut g) = mgr.state.lock() {
                                g.running = false;
                                g.error = e.to_string();
                            }
                            return;
                        }
                    }
                }

                if round + 1 < total_rounds {
                    for _ in 0..(interval_secs * 10) {
                        if cancel.load(Ordering::Relaxed) {
                            if let Ok(mut g) = mgr.state.lock() {
                                g.running = false;
                            }
                            return;
                        }
                        thread::sleep(Duration::from_millis(100));
                    }
                }
            }

            if let Ok(mut g) = mgr.state.lock() {
                g.running = false;
            }
        });
        0
    }
}

static GLOBAL_CLOCK_SYNC: OnceLock<ClockSyncManager> = OnceLock::new();

pub fn global_clock_sync() -> &'static ClockSyncManager {
    GLOBAL_CLOCK_SYNC.get_or_init(ClockSyncManager::new)
}

/// Start background sliding-window SNTP tracker for `trace-server`.
pub fn spawn_server_ntp_tracker(ntp_server: String) {
    thread::spawn(move || {
        let cancel = AtomicBool::new(false);
        let mut anchors: Vec<SntpAnchor> = Vec::new();
        let servers: Vec<String> = if ntp_server.trim().is_empty() {
            DEFAULT_NTP_SERVERS.iter().map(|s| s.to_string()).collect()
        } else {
            let s = ntp_server.trim();
            vec![if s.contains(':') {
                s.to_string()
            } else {
                format!("{s}:123")
            }]
        };
        let mut active = servers[0].clone();

        loop {
            let mut res = sntp_probe_round(&active, 8, 1200, &cancel);
            if res.is_err() {
                for cand in &servers {
                    if let Ok(a) = sntp_probe_round(cand, 8, 1200, &cancel) {
                        active = cand.clone();
                        res = Ok(a);
                        break;
                    }
                }
            }
            if let Ok(anchor) = res {
                anchors.push(anchor);
                if anchors.len() > 24 {
                    anchors.remove(0);
                }
                let (m_ref, utc_ref, skew_ppm, res_ms) = fit_theil_sen_clock(&anchors);
                let min_rtt_ms = anchors
                    .iter()
                    .map(|a| a.rtt_us as f64 / 1000.0)
                    .fold(f64::INFINITY, f64::min);
                if let Ok(mut g) = global_clock_sync().state.lock() {
                    g.ntp_server = active.clone();
                    g.ref_mono_us = m_ref;
                    g.ref_utc_us = utc_ref;
                    g.skew_ppm = if anchors.len() >= 2 { skew_ppm } else { 0.0 };
                    g.min_rtt_ms = min_rtt_ms;
                    g.residual_ms = res_ms;
                    g.rounds_done = anchors.len() as u32;
                    g.total_rounds = anchors.len() as u32;
                    g.level = if anchors.len() >= 2 {
                        ClockSyncLevel::OffsetAndSkew
                    } else {
                        ClockSyncLevel::OffsetOnly
                    };
                    g.enabled = true;
                }
            }
            // Initial 2nd sample after 30 s to lock oscillator skew quickly, then every 120 s
            let sleep_s = if anchors.len() < 2 { 30 } else { 120 };
            thread::sleep(Duration::from_secs(sleep_s));
        }
    });
}
