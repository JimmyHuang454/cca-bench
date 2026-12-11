//! Binary wire protocol, HMAC-SHA256 challenge-response authentication, and 36-byte UDP probe packet codec.
//! Zero external crate dependencies so compilation works offline and inside strict sandboxes.

use std::io::{self, Read, Write};

pub const UDP_MAGIC: u16 = 0x4C56; // "LV" = Lines V2
pub const PKT_SATURATION_DATA: u8 = 0x01;
pub const PKT_DRAIN_DELAY_PROBE: u8 = 0x02;
pub const PKT_COMPANION_ACK: u8 = 0x03;
pub const PKT_HEARTBEAT: u8 = 0x04;
pub const PKT_PMTU_PROBE: u8 = 0x05;
pub const PKT_INIT_FLOOR_PROBE: u8 = 0x06;
pub const PKT_TDD_DL: u8 = 0x11;
pub const PKT_TDD_UL: u8 = 0x12;
pub const PKT_LIGHT_TRAIN: u8 = 0x13;
pub const PKT_TDD_CONCURRENT: u8 = 0x14;

pub const FLAG_TDD_DL: u8 = 0x01;
pub const FLAG_TDD_UL: u8 = 0x02;
pub const FLAG_LIGHT_TRAIN: u8 = 0x04;
pub const FLAG_TDD_CONCURRENT: u8 = 0x08;
pub const FLAG_DRAIN_SYNC: u8 = 0x10;
pub const FLAG_CLOCK_SYNCED: u8 = 0x20;

/// Standard 1500-byte MTU IPv4 UDP payload size (1500 - 20 IPv4 - 8 UDP = 1472 bytes).
pub const MTU_UDP_PAYLOAD_BYTES: usize = 1472;
/// Candidate PMTU payload probes tried during Stage 1 (plan.md: 1472 -> 1464 -> 1400 -> 1200 B).
pub const PMTU_CANDIDATES: &[usize] = &[1472, 1464, 1400, 1200];
/// Small high-priority delay / companion ACK probe payload size.
pub const SMALL_PROBE_PAYLOAD_BYTES: usize = 64;
/// Fixed 36-byte binary header at the start of every UDP measurement packet (plan.md).
pub const UDP_HEADER_BYTES: usize = 36;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum ClockSyncLevel {
    #[default]
    None,
    OffsetOnly,
    OffsetAndSkew,
}

impl ClockSyncLevel {
    pub fn as_str(&self) -> &'static str {
        match self {
            ClockSyncLevel::None => "none",
            ClockSyncLevel::OffsetOnly => "offset_only",
            ClockSyncLevel::OffsetAndSkew => "offset_and_skew",
        }
    }

    pub fn from_str_token(s: &str) -> Self {
        match s.trim().to_ascii_lowercase().as_str() {
            "offset_and_skew" => ClockSyncLevel::OffsetAndSkew,
            "offset_only" => ClockSyncLevel::OffsetOnly,
            _ => ClockSyncLevel::None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct UdpProbeHeader {
    pub magic: u16,
    pub pkt_type: u8,
    pub flags: u8,
    pub session_id: u32,
    pub seq: u32,
    pub cycle_id: u16,
    pub payload_len: u16,
    pub tx_us: u64,
    pub echo_peer_tx_us: u64,
    /// Microseconds held inside peer between receiving `echo_peer_tx_us` and sending this reply.
    /// Receiver computes pure network RTT = (rx_us - echo_peer_tx_us) - echo_hold_us.
    pub echo_hold_us: u32,
}

impl UdpProbeHeader {
    pub fn encode(&self, buf: &mut [u8]) {
        assert!(buf.len() >= UDP_HEADER_BYTES);
        buf[0..2].copy_from_slice(&self.magic.to_be_bytes());
        buf[2] = self.pkt_type;
        buf[3] = self.flags;
        buf[4..8].copy_from_slice(&self.session_id.to_be_bytes());
        buf[8..12].copy_from_slice(&self.seq.to_be_bytes());
        buf[12..14].copy_from_slice(&self.cycle_id.to_be_bytes());
        buf[14..16].copy_from_slice(&self.payload_len.to_be_bytes());
        buf[16..24].copy_from_slice(&self.tx_us.to_be_bytes());
        buf[24..32].copy_from_slice(&self.echo_peer_tx_us.to_be_bytes());
        buf[32..36].copy_from_slice(&self.echo_hold_us.to_be_bytes());
    }

    pub fn decode(buf: &[u8]) -> Option<Self> {
        if buf.len() < UDP_HEADER_BYTES {
            return None;
        }
        let magic = u16::from_be_bytes([buf[0], buf[1]]);
        if magic != UDP_MAGIC {
            return None;
        }
        Some(Self {
            magic,
            pkt_type: buf[2],
            flags: buf[3],
            session_id: u32::from_be_bytes([buf[4], buf[5], buf[6], buf[7]]),
            seq: u32::from_be_bytes([buf[8], buf[9], buf[10], buf[11]]),
            cycle_id: u16::from_be_bytes([buf[12], buf[13]]),
            payload_len: u16::from_be_bytes([buf[14], buf[15]]),
            tx_us: u64::from_be_bytes([
                buf[16], buf[17], buf[18], buf[19], buf[20], buf[21], buf[22], buf[23],
            ]),
            echo_peer_tx_us: u64::from_be_bytes([
                buf[24], buf[25], buf[26], buf[27], buf[28], buf[29], buf[30], buf[31],
            ]),
            echo_hold_us: u32::from_be_bytes([buf[32], buf[33], buf[34], buf[35]]),
        })
    }
}

/// One recorded packet arrival at either receiver (Server for Uplink, Client for Downlink).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RawPacketRecord {
    pub seq: u32,
    pub pkt_type: u8,
    pub cycle_id: u16,
    pub size_bytes: u16,
    pub tx_us: u64,
    pub rx_us: u64,
    pub rtt_echo_us: u64,
}

impl RawPacketRecord {
    pub const BYTES: usize = 33;

    pub fn encode(&self, out: &mut Vec<u8>) {
        out.extend_from_slice(&self.seq.to_be_bytes());
        out.push(self.pkt_type);
        out.extend_from_slice(&self.cycle_id.to_be_bytes());
        out.extend_from_slice(&self.size_bytes.to_be_bytes());
        out.extend_from_slice(&self.tx_us.to_be_bytes());
        out.extend_from_slice(&self.rx_us.to_be_bytes());
        out.extend_from_slice(&self.rtt_echo_us.to_be_bytes());
    }

    pub fn decode(slice: &[u8]) -> Option<Self> {
        if slice.len() < Self::BYTES {
            return None;
        }
        Some(Self {
            seq: u32::from_be_bytes([slice[0], slice[1], slice[2], slice[3]]),
            pkt_type: slice[4],
            cycle_id: u16::from_be_bytes([slice[5], slice[6]]),
            size_bytes: u16::from_be_bytes([slice[7], slice[8]]),
            tx_us: u64::from_be_bytes([
                slice[9], slice[10], slice[11], slice[12], slice[13], slice[14], slice[15],
                slice[16],
            ]),
            rx_us: u64::from_be_bytes([
                slice[17], slice[18], slice[19], slice[20], slice[21], slice[22], slice[23],
                slice[24],
            ]),
            rtt_echo_us: u64::from_be_bytes([
                slice[25], slice[26], slice[27], slice[28], slice[29], slice[30], slice[31],
                slice[32],
            ]),
        })
    }
}

/// Physical context annotation event (e.g., 5G CellID handover, RSRP change, Ethernet link state).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ContextNote {
    pub time_ms: u64,
    pub note: String,
}

// ---------------------------------------------------------------------------
// Built-in FIPS 180-4 SHA-256 and RFC 2104 HMAC-SHA256 for Server Password Auth
// ---------------------------------------------------------------------------

const K256: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

pub fn sha256(data: &[u8]) -> [u8; 32] {
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let bit_len = (data.len() as u64) * 8;
    let mut padded = Vec::with_capacity(data.len() + 72);
    padded.extend_from_slice(data);
    padded.push(0x80);
    while (padded.len() % 64) != 56 {
        padded.push(0);
    }
    padded.extend_from_slice(&bit_len.to_be_bytes());

    for chunk in padded.chunks_exact(64) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                chunk[4 * i],
                chunk[4 * i + 1],
                chunk[4 * i + 2],
                chunk[4 * i + 3],
            ]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }
        let (mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh) =
            (h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let temp1 = hh
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K256[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let temp2 = s0.wrapping_add(maj);

            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(temp1);
            d = c;
            c = b;
            b = a;
            a = temp1.wrapping_add(temp2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
    }

    let mut out = [0u8; 32];
    for (i, word) in h.iter().enumerate() {
        out[4 * i..4 * i + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

pub fn hmac_sha256(key: &[u8], message: &[u8]) -> [u8; 32] {
    let mut k_block = [0u8; 64];
    if key.len() > 64 {
        let hashed = sha256(key);
        k_block[..32].copy_from_slice(&hashed);
    } else {
        k_block[..key.len()].copy_from_slice(key);
    }
    let mut o_key_pad = [0x5cu8; 64];
    let mut i_key_pad = [0x36u8; 64];
    for i in 0..64 {
        o_key_pad[i] ^= k_block[i];
        i_key_pad[i] ^= k_block[i];
    }
    let mut inner = Vec::with_capacity(64 + message.len());
    inner.extend_from_slice(&i_key_pad);
    inner.extend_from_slice(message);
    let inner_hash = sha256(&inner);

    let mut outer = Vec::with_capacity(96);
    outer.extend_from_slice(&o_key_pad);
    outer.extend_from_slice(&inner_hash);
    sha256(&outer)
}

pub fn hex_encode(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        s.push(HEX[(b >> 4) as usize] as char);
        s.push(HEX[(b & 0x0f) as usize] as char);
    }
    s
}

// ---------------------------------------------------------------------------
// Length-prefixed TCP Control Frame helper
// ---------------------------------------------------------------------------

pub fn write_frame<W: Write>(stream: &mut W, payload: &[u8]) -> io::Result<()> {
    let len = payload.len() as u32;
    stream.write_all(&len.to_be_bytes())?;
    stream.write_all(payload)?;
    stream.flush()
}

pub fn read_frame<R: Read>(stream: &mut R, max_len: usize) -> io::Result<Vec<u8>> {
    let mut len_buf = [0u8; 4];
    stream.read_exact(&mut len_buf)?;
    let len = u32::from_be_bytes(len_buf) as usize;
    if len > max_len {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("frame length {len} exceeds maximum {max_len}"),
        ));
    }
    let mut buf = vec![0u8; len];
    stream.read_exact(&mut buf)?;
    Ok(buf)
}
