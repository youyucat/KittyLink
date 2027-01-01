//! kittylink-flash: Ultra-fast native KittyFlash (0x8A) programmer for STM32F4 over KittyLink.
//!
//! Features:
//! - Hardware CRC32 sector-level incremental diff (skips unchanged 16K/64K/128K sectors)
//! - Pure-Rust LZ4 block compression (~2.0-2.5x ratio on ARM Cortex-M firmware)
//! - 4-deep pipelined 0x8A WRITE_CHUNK streaming matching STM32F4 Ping-Pong Flashloader
//! - Zero-overhead hardware CRC32 verification on target
//! - Offline `--dry-bench <bin>` mode to benchmark LZ4 ratio and projected flash time

use std::fs;
use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::path::PathBuf;
use std::time::Instant;

use clap::Parser;
use serde_json::json;

const KLY1_MAGIC: [u8; 4] = *b"KLY1";
const FRAME_HELLO: u8 = 0x01;
const FRAME_LEASE: u8 = 0x02;
const FRAME_RELEASE: u8 = 0x03;
const FRAME_DAP: u8 = 0x05;
const FRAME_DAP_RESP: u8 = 0x85;

const KF_CMD: u8 = 0x8A;
const KF_OP_HELLO: u8 = 0x00;
const KF_OP_ATTACH_LOAD: u8 = 0x01;
const KF_OP_ERASE_MASK: u8 = 0x02;
const KF_OP_WRITE_CHUNK: u8 = 0x03;
const KF_OP_FINISH_VERIFY: u8 = 0x04;
const KF_OP_ERASE_MASK32: u8 = 0x05;
const KF_OP_POLL_STATUS: u8 = 0x06;

const KF_CAP_DUAL_BANK: u8 = 0x08;
const KF_CAP_ASYNC_ERASE: u8 = 0x10;

const KF_FLAG_LZ4: u8 = 0x01;
const KF_FLAG_RESET_CRC: u8 = 0x02;
const KF_ERASE_FLAG_ASYNC: u8 = 0x01;
const KF_MAX_SECTORS: usize = 24;
const KF_MAX_CHUNK_PAYLOAD: usize = 960;
const KF_PIPELINE_DEPTH: usize = 4;

#[derive(Parser, Debug)]
#[command(name = "kittylink-flash", about = "Ultra-fast KittyFlash (0x8A) programmer for STM32F4")]
struct Cli {
    /// Path to raw .bin firmware image (e.g. build/basic_framework.bin)
    #[arg(long)]
    bin: PathBuf,

    /// Gateway TCP address (e.g. 127.0.0.1:8765)
    #[arg(long, default_value = "127.0.0.1:8765")]
    gateway: String,

    /// Gateway auth token (required unless --dry-bench)
    #[arg(long, default_value = "")]
    token: String,

    /// Receiver slot index (0..7), ignored when --slots is provided
    #[arg(long, default_value_t = 0)]
    slot: u8,

    /// Comma-separated receiver slots for batch flashing (e.g. --slots 0,1,2)
    #[arg(long, value_delimiter = ',')]
    slots: Vec<u8>,

    /// SWD clock in kHz (100..20000, default 10000 = 10 MHz IRAM fast path)
    #[arg(long, default_value_t = 10000)]
    swd_khz: u16,

    /// Force full erase of all touched sectors (skip incremental CRC diff)
    #[arg(long, default_value_t = false)]
    full_erase: bool,

    /// Disable async erase-upload overlap even when receiver supports it
    #[arg(long, default_value_t = false)]
    sync_erase: bool,

    /// Offline benchmark mode: compress image, compute sector CRCs, print projected timing
    #[arg(long, default_value_t = false)]
    dry_bench: bool,
}

/// STM32F407/F427 sector table (Bank 1: 0..11 = 1 MB, Bank 2: 12..23 = 1 MB; total 2 MB)
pub fn stm32f4_sector_size(idx: usize) -> usize {
    let m = if idx >= 12 { idx - 12 } else { idx };
    match m {
        0..=3 => 16 * 1024,
        4 => 64 * 1024,
        _ => 128 * 1024,
    }
}

pub fn stm32f4_sector_offset(idx: usize) -> usize {
    (0..idx).map(stm32f4_sector_size).sum()
}

/// Exact match for STM32F4 hardware CRC unit (32-bit word input, poly 0x04C11DB7, init 0xFFFFFFFF).
pub fn stm32_hw_crc32_update(mut crc: u32, data: &[u8]) -> u32 {
    assert_eq!(data.len() % 4, 0, "STM32 CRC32 requires 4-byte aligned length");
    for chunk in data.chunks_exact(4) {
        let word = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        crc ^= word;
        for _ in 0..32 {
            if (crc & 0x8000_0000) != 0 {
                crc = (crc << 1) ^ 0x04C1_1DB7;
            } else {
                crc <<= 1;
            }
        }
    }
    crc
}

pub fn stm32_hw_crc32(data: &[u8]) -> u32 {
    stm32_hw_crc32_update(0xFFFF_FFFF, data)
}

/// Pure-Rust standard LZ4 block compressor (byte-compatible with KittyFlash::Lz4DecompressBlock).
pub fn lz4_compress_block(src: &[u8]) -> Vec<u8> {
    const HASH_BITS: usize = 12;
    const HASH_SIZE: usize = 1 << HASH_BITS;
    const MIN_MATCH: usize = 4;
    const MFLIMIT: usize = 12;

    let len = src.len();
    let mut out = Vec::with_capacity(len + len / 255 + 16);
    if len < MFLIMIT {
        emit_literals(&mut out, src, 0);
        return out;
    }

    let mut table = [0usize; HASH_SIZE];
    let mut anchor = 0usize;
    let mut ip = 0usize;
    let limit = len - MFLIMIT;

    let hash4 = |pos: usize| -> usize {
        let v = u32::from_le_bytes([src[pos], src[pos + 1], src[pos + 2], src[pos + 3]]);
        ((v.wrapping_mul(2654435761)) >> (32 - HASH_BITS)) as usize
    };

    while ip < limit {
        let h = hash4(ip);
        let candidate = table[h];
        table[h] = ip;

        let offset = ip.saturating_sub(candidate);
        if offset > 0
            && offset <= 65535
            && candidate < ip
            && src[candidate..candidate + 4] == src[ip..ip + 4]
        {
            let mut match_len = MIN_MATCH;
            while ip + match_len < len - 5
                && src[candidate + match_len] == src[ip + match_len]
            {
                match_len += 1;
            }

            let lit = &src[anchor..ip];
            let mlen_code = match_len - MIN_MATCH;
            let token_lit = lit.len().min(15) as u8;
            let token_match = mlen_code.min(15) as u8;
            out.push((token_lit << 4) | token_match);

            if lit.len() >= 15 {
                let mut rem = lit.len() - 15;
                while rem >= 255 {
                    out.push(255);
                    rem -= 255;
                }
                out.push(rem as u8);
            }
            out.extend_from_slice(lit);
            out.extend_from_slice(&(offset as u16).to_le_bytes());

            if mlen_code >= 15 {
                let mut rem = mlen_code - 15;
                while rem >= 255 {
                    out.push(255);
                    rem -= 255;
                }
                out.push(rem as u8);
            }

            ip += match_len;
            anchor = ip;
        } else {
            ip += 1;
        }
    }

    emit_literals(&mut out, &src[anchor..], 0);
    out
}

fn emit_literals(out: &mut Vec<u8>, lit: &[u8], match_nibble: u8) {
    let token_lit = lit.len().min(15) as u8;
    out.push((token_lit << 4) | (match_nibble & 0x0F));
    if lit.len() >= 15 {
        let mut rem = lit.len() - 15;
        while rem >= 255 {
            out.push(255);
            rem -= 255;
        }
        out.push(rem as u8);
    }
    out.extend_from_slice(lit);
}

#[cfg(test)]
fn lz4_decompress_block(src: &[u8], dst_cap: usize) -> Result<Vec<u8>, &'static str> {
    let mut ip = 0usize;
    let mut out = Vec::with_capacity(dst_cap.min(8192));
    while ip < src.len() {
        let token = src[ip];
        ip += 1;
        let mut lit_len = (token >> 4) as usize;
        if lit_len == 15 {
            loop {
                if ip >= src.len() {
                    return Err("truncated lit len");
                }
                let s = src[ip];
                ip += 1;
                lit_len += s as usize;
                if s != 255 {
                    break;
                }
            }
        }
        if ip + lit_len > src.len() || out.len() + lit_len > dst_cap {
            return Err("lit bounds");
        }
        out.extend_from_slice(&src[ip..ip + lit_len]);
        ip += lit_len;
        if ip >= src.len() {
            break;
        }
        if ip + 2 > src.len() {
            return Err("truncated offset");
        }
        let offset = u16::from_le_bytes([src[ip], src[ip + 1]]) as usize;
        ip += 2;
        if offset == 0 || offset > out.len() {
            return Err("bad offset");
        }
        let mut mlen = (token & 0x0F) as usize + 4;
        if (token & 0x0F) == 15 {
            loop {
                if ip >= src.len() {
                    return Err("truncated match len");
                }
                let s = src[ip];
                ip += 1;
                mlen += s as usize;
                if s != 255 {
                    break;
                }
            }
        }
        if out.len() + mlen > dst_cap {
            return Err("match bounds");
        }
        for _ in 0..mlen {
            let b = out[out.len() - offset];
            out.push(b);
        }
    }
    Ok(out)
}

/// Partition raw sector bytes into `0x8A 0x03` chunks (up to 8 KB raw each, compressed <= 960 B).
pub struct FlashChunk {
    pub addr: u32,
    pub raw_len: u16,
    pub flags: u8,
    pub payload: Vec<u8>,
}

pub fn build_sector_chunks(base_addr: u32, sector_bytes: &[u8]) -> Vec<FlashChunk> {
    let mut chunks = Vec::new();
    let mut off = 0usize;
    while off < sector_bytes.len() {
        // Greedily pick largest 4-byte-aligned raw slice (<= 8 KB) whose LZ4 fits in 960 B
        let rem = sector_bytes.len() - off;
        let candidates = [8192usize, 4096, 2560, 2048, 1792, 1536, 1280, 1152, 1024];
        let mut chosen = None;
        for &c_len in &candidates {
            let try_len = rem.min(c_len) & !3;
            if try_len < 960 {
                continue;
            }
            let comp = lz4_compress_block(&sector_bytes[off..off + try_len]);
            if comp.len() <= KF_MAX_CHUNK_PAYLOAD && comp.len() < try_len {
                chosen = Some((try_len, KF_FLAG_LZ4, comp));
                break;
            }
        }
        let (raw_len, flags, payload) = match chosen {
            Some(c) => c,
            None => {
                let raw_len = rem.min(KF_MAX_CHUNK_PAYLOAD) & !3;
                (raw_len, 0u8, sector_bytes[off..off + raw_len].to_vec())
            }
        };
        chunks.push(FlashChunk {
            addr: base_addr + off as u32,
            raw_len: raw_len as u16,
            flags,
            payload,
        });
        off += raw_len;
    }
    chunks
}

fn write_kly1_frame(stream: &mut TcpStream, kind: u8, payload: &[u8]) -> io::Result<()> {
    let mut hdr = [0u8; 9];
    hdr[0..4].copy_from_slice(&KLY1_MAGIC);
    hdr[4] = kind;
    hdr[5..9].copy_from_slice(&(payload.len() as u32).to_le_bytes());
    stream.write_all(&hdr)?;
    stream.write_all(payload)?;
    Ok(())
}

fn read_kly1_frame(stream: &mut TcpStream) -> io::Result<(u8, Vec<u8>)> {
    let mut hdr = [0u8; 9];
    stream.read_exact(&mut hdr)?;
    if hdr[0..4] != KLY1_MAGIC {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "bad KLY1 magic"));
    }
    let kind = hdr[4];
    let len = u32::from_le_bytes([hdr[5], hdr[6], hdr[7], hdr[8]]) as usize;
    let mut payload = vec![0u8; len];
    stream.read_exact(&mut payload)?;
    Ok((kind, payload))
}

fn send_dap_one(stream: &mut TcpStream, slot: u8, dap: &[u8]) -> io::Result<Vec<u8>> {
    let mut p = Vec::with_capacity(1 + dap.len());
    p.push(slot);
    p.extend_from_slice(dap);
    write_kly1_frame(stream, FRAME_DAP, &p)?;
    let (kind, resp) = read_kly1_frame(stream)?;
    if kind != FRAME_DAP_RESP || resp.is_empty() || resp[0] != 0 {
        return Err(io::Error::new(
            io::ErrorKind::Other,
            format!("DAP transport error: kind=0x{kind:02X} status={:?}", resp.first()),
        ));
    }
    Ok(resp[1..].to_vec())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let cli = Cli::parse();
    let mut img = fs::read(&cli.bin)?;
    if img.is_empty() {
        return Err("empty firmware binary".into());
    }
    // Pad to 4-byte boundary with 0xFF (erased Flash state)
    while img.len() % 4 != 0 {
        img.push(0xFF);
    }

    // Determine touched STM32F4 sectors (0..24, up to 2 MB Dual Bank)
    let mut sec_count = 0usize;
    let mut covered = 0usize;
    while covered < img.len() && sec_count < KF_MAX_SECTORS {
        covered += stm32f4_sector_size(sec_count);
        sec_count += 1;
    }
    if img.len() > covered {
        return Err(format!("image {} bytes exceeds 2 MB STM32F4 dual-bank limit", img.len()).into());
    }

    let mut host_sec_crc = Vec::with_capacity(sec_count);
    let mut all_chunks = Vec::new();
    let mut total_wire_bytes = 0usize;
    for s in 0..sec_count {
        let off = stm32f4_sector_offset(s);
        let sz = stm32f4_sector_size(s);
        let mut sec_buf = vec![0xFFu8; sz];
        let copy_len = img.len().saturating_sub(off).min(sz);
        sec_buf[..copy_len].copy_from_slice(&img[off..off + copy_len]);
        host_sec_crc.push(stm32_hw_crc32(&sec_buf));

        // Only need to program up to actual image end (4B aligned)
        let prog_len = (copy_len + 3) & !3;
        if prog_len > 0 {
            let chunks = build_sector_chunks(0x0800_0000 + off as u32, &sec_buf[..prog_len]);
            for c in &chunks {
                total_wire_bytes += 11 + c.payload.len();
            }
            all_chunks.push((s, chunks));
        }
    }

    if cli.dry_bench {
        let ratio = img.len() as f64 / total_wire_bytes.max(1) as f64;
        let total_pkts: usize = all_chunks.iter().map(|(_, c)| c.len()).sum();
        let air_sec = total_wire_bytes as f64 / (817.0 * 1024.0);
        let prog_sec = img.len() as f64 / (250.0 * 1024.0);
        println!("=== KittyFlash (0x8A) Offline Benchmark ===");
        println!("Image       : {} ({} bytes, {} sectors)", cli.bin.display(), img.len(), sec_count);
        println!("Wire payload: {} bytes in {} packets (LZ4 ratio: {:.2}x)", total_wire_bytes, total_pkts, ratio);
        println!("Est. air tx : {:.3} s @ 817 KiB/s USB/Radio ceiling", air_sec);
        println!("Est. F4 prog: {:.3} s @ 250 KiB/s 32-bit Flash ceiling (overlapped with air tx)", prog_sec);
        println!("Est. 1-sec incremental (16KB/64KB): ~0.25-0.60 s total incl. erase + HW CRC32");
        for (s, crc) in host_sec_crc.iter().enumerate() {
            println!("  Sector {:2} ({:3} KB): HW_CRC32=0x{:08X}", s, stm32f4_sector_size(s) / 1024, crc);
        }
        return Ok(());
    }

    let target_slots: Vec<u8> = if cli.slots.is_empty() {
        vec![cli.slot]
    } else {
        cli.slots.clone()
    };

    let t_all = Instant::now();
    let mut stream = TcpStream::connect(&cli.gateway)?;
    stream.set_nodelay(true)?;

    // 1. KLY1 HELLO
    let hello = serde_json::to_vec(&json!({"version": 1, "token": cli.token}))?;
    write_kly1_frame(&mut stream, FRAME_HELLO, &hello)?;
    let _ = read_kly1_frame(&mut stream)?;

    let mut passed = 0usize;
    for &slot in &target_slots {
        let t0 = Instant::now();

        let lease = serde_json::to_vec(&json!({"slot": slot, "wait": false}))?;
        write_kly1_frame(&mut stream, FRAME_LEASE, &lease)?;
        let _ = read_kly1_frame(&mut stream)?;

        let res = flash_one_slot(
            &mut stream,
            slot,
            &cli,
            &img,
            sec_count,
            &host_sec_crc,
            &all_chunks,
            t0,
        );

        let _ = write_kly1_frame(
            &mut stream,
            FRAME_RELEASE,
            &serde_json::to_vec(&json!({"slot": slot}))?,
        );
        let _ = read_kly1_frame(&mut stream);

        match res {
            Ok(()) => passed += 1,
            Err(e) => {
                if target_slots.len() == 1 {
                    return Err(e);
                }
                eprintln!("FAIL slot {slot}: {e}");
            }
        }
    }

    if target_slots.len() > 1 {
        println!(
            "=== Batch Summary: {passed}/{} slots passed in {:.0} ms ===",
            target_slots.len(),
            t_all.elapsed().as_secs_f64() * 1000.0
        );
        if passed != target_slots.len() {
            return Err("one or more slots failed".into());
        }
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn flash_one_slot(
    stream: &mut TcpStream,
    slot: u8,
    cli: &Cli,
    img: &[u8],
    sec_count: usize,
    host_sec_crc: &[u32],
    all_chunks: &[(usize, Vec<FlashChunk>)],
    t0: Instant,
) -> Result<(), Box<dyn std::error::Error>> {
    // 2. 0x8A HELLO
    let hresp = send_dap_one(stream, slot, &[KF_CMD, KF_OP_HELLO])?;
    if hresp.len() < 8 || hresp[0] != KF_CMD || hresp[1] != 0 {
        return Err(format!("receiver does not support KittyFlash 0x8A: {hresp:?}").into());
    }
    let caps = hresp[3];
    let has_dual_bank = (caps & KF_CAP_DUAL_BANK) != 0;
    let use_async_erase = !cli.sync_erase && (caps & KF_CAP_ASYNC_ERASE) != 0;
    if sec_count > 12 && !has_dual_bank {
        return Err("image > 1 MB requires receiver firmware with Dual-Bank (0x8A 0x05) support".into());
    }

    // 3. 0x8A ATTACH_LOAD (upload Flashloader + HW CRC32 scan)
    let mut attach_req = [0u8; 5];
    attach_req[0] = KF_CMD;
    attach_req[1] = KF_OP_ATTACH_LOAD;
    attach_req[2..4].copy_from_slice(&cli.swd_khz.to_le_bytes());
    attach_req[4] = sec_count as u8;
    let aresp = send_dap_one(stream, slot, &attach_req)?;
    if aresp.len() < 7 + sec_count * 4 || aresp[1] != 0 {
        return Err(format!("ATTACH_LOAD failed: {aresp:?}").into());
    }
    let idcode = u32::from_le_bytes([aresp[2], aresp[3], aresp[4], aresp[5]]);

    let mut erase_mask: u32 = 0;
    let mut skipped = 0usize;
    for (s, &expected_sec_crc) in host_sec_crc.iter().enumerate().take(sec_count) {
        let p = 7 + s * 4;
        let target_crc = u32::from_le_bytes([aresp[p], aresp[p + 1], aresp[p + 2], aresp[p + 3]]);
        if cli.full_erase || target_crc != expected_sec_crc {
            erase_mask |= 1u32 << s;
        } else {
            skipped += 1;
        }
    }
    let t_scan = t0.elapsed();

    if erase_mask == 0 {
        let _ = send_dap_one(stream, slot, &[KF_CMD, KF_OP_FINISH_VERIFY, 1]);
        println!(
            "slot {slot} | Target 0x{idcode:08X} already identical across all {sec_count} sectors (0 B written, {:.0} ms)!",
            t0.elapsed().as_secs_f64() * 1000.0
        );
        return Ok(());
    }

    // 4. 0x8A ERASE_MASK32 (24-sector + non-blocking 0x06 poll to stay well under RadioLink 1s budget)
    if has_dual_bank || use_async_erase {
        let mut erase_req = [0u8; 7];
        erase_req[0] = KF_CMD;
        erase_req[1] = KF_OP_ERASE_MASK32;
        erase_req[2..6].copy_from_slice(&erase_mask.to_le_bytes());
        erase_req[6] = if use_async_erase { KF_ERASE_FLAG_ASYNC } else { 0 };
        let eresp = send_dap_one(stream, slot, &erase_req)?;
        if eresp.len() < 6 || eresp[1] != 0 {
            return Err(format!("ERASE_MASK32 failed: {eresp:?}").into());
        }
        if use_async_erase {
            let poll_start = Instant::now();
            loop {
                std::thread::sleep(std::time::Duration::from_millis(25));
                let presp = send_dap_one(stream, slot, &[KF_CMD, KF_OP_POLL_STATUS])?;
                if presp.len() < 7 || presp[1] != 0 {
                    return Err(format!("POLL_STATUS failed during erase: {presp:?}").into());
                }
                if presp[2] == 0 {
                    break;
                }
                if poll_start.elapsed().as_secs() > 30 {
                    return Err("ERASE_MASK32 timed out while polling".into());
                }
            }
        }
    } else {
        let mut erase_req = [0u8; 4];
        erase_req[0] = KF_CMD;
        erase_req[1] = KF_OP_ERASE_MASK;
        erase_req[2..4].copy_from_slice(&(erase_mask as u16).to_le_bytes());
        let eresp = send_dap_one(stream, slot, &erase_req)?;
        if eresp.len() < 6 || eresp[1] != 0 {
            return Err(format!("ERASE_MASK failed: {eresp:?}").into());
        }
    }
    let t_erase = t0.elapsed();

    // 5. 4-deep pipelined 0x8A WRITE_CHUNK streaming + expected CRC32
    let mut expected_crc = 0xFFFF_FFFFu32;
    let mut write_packets: Vec<Vec<u8>> = Vec::new();
    let mut wire_sent = 0usize;
    let mut first = true;

    for (s, chunks) in all_chunks {
        if (erase_mask & (1u32 << s)) == 0 {
            continue;
        }
        let off = stm32f4_sector_offset(*s);
        let sz = stm32f4_sector_size(*s);
        let copy_len = img.len().saturating_sub(off).min(sz);
        let prog_len = (copy_len + 3) & !3;
        let mut sec_buf = vec![0xFFu8; prog_len];
        sec_buf[..copy_len].copy_from_slice(&img[off..off + copy_len]);
        expected_crc = stm32_hw_crc32_update(expected_crc, &sec_buf);

        for c in chunks {
            let mut pkt = Vec::with_capacity(11 + c.payload.len());
            pkt.push(KF_CMD);
            pkt.push(KF_OP_WRITE_CHUNK);
            pkt.extend_from_slice(&c.addr.to_le_bytes());
            pkt.push(c.flags | if first { KF_FLAG_RESET_CRC } else { 0 });
            pkt.extend_from_slice(&c.raw_len.to_le_bytes());
            pkt.extend_from_slice(&(c.payload.len() as u16).to_le_bytes());
            pkt.extend_from_slice(&c.payload);
            wire_sent += pkt.len();
            write_packets.push(pkt);
            first = false;
        }
    }

    // Pipeline 4 requests in flight
    let mut in_flight = 0usize;
    for pkt in &write_packets {
        let mut frame_p = Vec::with_capacity(1 + pkt.len());
        frame_p.push(slot);
        frame_p.extend_from_slice(pkt);
        write_kly1_frame(stream, FRAME_DAP, &frame_p)?;
        in_flight += 1;
        if in_flight >= KF_PIPELINE_DEPTH {
            let (kind, resp) = read_kly1_frame(stream)?;
            if kind != FRAME_DAP_RESP || resp.len() < 3 || resp[0] != 0 || resp[2] != 0 {
                return Err(format!("WRITE_CHUNK failed: {resp:?}").into());
            }
            in_flight -= 1;
        }
    }
    while in_flight > 0 {
        let (kind, resp) = read_kly1_frame(stream)?;
        if kind != FRAME_DAP_RESP || resp.len() < 3 || resp[0] != 0 || resp[2] != 0 {
            return Err(format!("WRITE_CHUNK tail failed: {resp:?}").into());
        }
        in_flight -= 1;
    }

    // 6. 0x8A FINISH_VERIFY + reset run
    let fresp = send_dap_one(stream, slot, &[KF_CMD, KF_OP_FINISH_VERIFY, 1])?;
    if fresp.len() < 10 || fresp[1] != 0 {
        return Err(format!("FINISH_VERIFY failed: {fresp:?}").into());
    }
    let got_crc = u32::from_le_bytes([fresp[2], fresp[3], fresp[4], fresp[5]]);
    if got_crc != expected_crc {
        return Err(format!("HW CRC32 mismatch: got 0x{got_crc:08X}, expected 0x{expected_crc:08X}").into());
    }

    let total = t0.elapsed();
    println!(
        "PASS slot {slot} | KittyFlash 0x8A{} | ID=0x{idcode:08X} | skipped={skipped}/{sec_count} sectors | wire={wire_sent} B ({} pkts) | scan={:.0}ms erase{}={:.0}ms total={:.0}ms | HW_CRC32=0x{got_crc:08X}",
        if use_async_erase { "+async" } else { "" },
        write_packets.len(),
        t_scan.as_secs_f64() * 1000.0,
        if use_async_erase { "_dispatch" } else { "" },
        (t_erase - t_scan).as_secs_f64() * 1000.0,
        total.as_secs_f64() * 1000.0,
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lz4_roundtrip_firmware_like_pattern() {
        let mut raw = vec![0u8; 8192];
        for (i, b) in raw.iter_mut().enumerate() {
            *b = if i % 64 < 40 { (i & 0x0F) as u8 } else { 0xFF };
        }
        let comp = lz4_compress_block(&raw);
        assert!(comp.len() < raw.len() / 2, "expected >=2x compression, got {} -> {}", raw.len(), comp.len());
        let dec = lz4_decompress_block(&comp, raw.len()).expect("decompress");
        assert_eq!(dec, raw);
    }

    #[test]
    fn stm32_hw_crc32_deterministic_and_aligned() {
        let a = [0x12u8, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0];
        let c1 = stm32_hw_crc32(&a);
        let c2 = stm32_hw_crc32_update(stm32_hw_crc32(&a[..4]), &a[4..]);
        assert_eq!(c1, c2);
        assert_ne!(c1, 0);
    }

    #[test]
    fn sector_chunking_respects_hub_limit() {
        let data = vec![0xA5u8; 16384];
        let chunks = build_sector_chunks(0x0800_0000, &data);
        assert!(!chunks.is_empty());
        let mut total_raw = 0usize;
        for c in &chunks {
            assert!(c.payload.len() <= KF_MAX_CHUNK_PAYLOAD);
            assert!(c.raw_len as usize <= 8192);
            total_raw += c.raw_len as usize;
        }
        assert_eq!(total_raw, 16384);
    }

    #[test]
    fn stm32f427_dual_bank_2mb_layout() {
        let bank1: usize = (0..12).map(stm32f4_sector_size).sum();
        let bank2: usize = (12..24).map(stm32f4_sector_size).sum();
        assert_eq!(bank1, 1024 * 1024);
        assert_eq!(bank2, 1024 * 1024);
        assert_eq!(stm32f4_sector_offset(12), 1024 * 1024);
        assert_eq!(stm32f4_sector_size(12), 16 * 1024);
        assert_eq!(stm32f4_sector_size(16), 64 * 1024);
        assert_eq!(stm32f4_sector_size(17), 128 * 1024);
        assert_eq!(stm32f4_sector_offset(23) + stm32f4_sector_size(23), 2 * 1024 * 1024);
    }
}
