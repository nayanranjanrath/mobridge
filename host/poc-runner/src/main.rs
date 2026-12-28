//! Phase 2 Simultaneous Three-Stream USB-Only Proof of Concept Host.
//!
//! Connects STRICTLY over USB loopback (`127.0.0.1:27183` via `adb forward tcp:27183 tcp:27183`).
//! Zero Wi-Fi, zero hardcoded phone model assumptions, zero hardcoded codec names.
//!
//! Modes:
//!   - Default: streams a prerecorded Annex-B H.264 file (`tools/display-test-gen/sample_720p30.h264`)
//!   - `--live-mirror`: spawns `tools/win-desktop-mirror/desktop_mirror.exe` (DXGI Desktop Duplication)
//!     and pipes LIVE Windows desktop H.264 frames over USB Ch1 (intermediate mirroring prototype,
//!     NOT the final IddCx extended monitor!).
//!
//! Always keeps CAMERA (Ch2) and MICROPHONE (Ch3) active simultaneously.

use std::io::{Read, Write};
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant};

use bytes::Bytes;
use mobridge_media::capability::{
    select_camera_profile, select_display_profile, DeviceCapabilityReport,
};
use mobridge_media::CameraLens;
use mobridge_protocol::{
    chunk_video_au, flags, ChannelId, ControlMsgType, Frame, MAX_VIDEO_CHUNK_LEN,
};
use mobridge_transport::EncryptedUsbTransport;
use serde_json::{json, Value};

fn split_annexb_aus(data: &[u8]) -> Vec<Vec<u8>> {
    let mut starts = Vec::new();
    let mut i = 0;
    while i + 3 < data.len() {
        if data[i] == 0 && data[i + 1] == 0 {
            if data[i + 2] == 1 {
                starts.push((i, i + 3));
                i += 3;
                continue;
            } else if i + 3 < data.len() && data[i + 2] == 0 && data[i + 3] == 1 {
                starts.push((i, i + 4));
                i += 4;
                continue;
            }
        }
        i += 1;
    }
    if starts.is_empty() {
        return vec![];
    }

    let mut aus = Vec::new();
    let mut cur = Vec::new();
    for idx in 0..starts.len() {
        let (s, nal_off) = starts[idx];
        let e = if idx + 1 < starts.len() {
            starts[idx + 1].0
        } else {
            data.len()
        };
        let nal_type = data[nal_off] & 0x1F;
        cur.extend_from_slice(&data[s..e]);
        if nal_type == 1 || nal_type == 5 {
            aus.push(std::mem::take(&mut cur));
        }
    }
    if !cur.is_empty() {
        if let Some(last) = aus.last_mut() {
            last.extend_from_slice(&cur);
        }
    }
    aus
}

fn contains_idr(au: &[u8]) -> bool {
    let mut i = 0;
    while i + 4 < au.len() {
        if au[i] == 0 && au[i + 1] == 0 {
            let nal_off = if au[i + 2] == 1 {
                Some(i + 3)
            } else if au[i + 2] == 0 && au[i + 3] == 1 {
                Some(i + 4)
            } else {
                None
            };
            if let Some(off) = nal_off {
                if (au[off] & 0x1F) == 5 {
                    return true;
                }
                i = off;
                continue;
            }
        }
        i += 1;
    }
    false
}

fn spawn_live_mirror_reader(
    exe_path: &str,
    duration_s: u64,
) -> (Child, tokio::sync::mpsc::Receiver<(Vec<u8>, bool)>) {
    let mut child = Command::new(exe_path)
        .args(["1280", "720", "30", "2500", &(duration_s + 5).to_string()])
        .stdout(Stdio::piped())
        .stderr(Stdio::inherit())
        .spawn()
        .expect("failed to spawn desktop_mirror.exe");
    let mut stdout = child.stdout.take().expect("missing stdout pipe");
    let (tx, rx) = tokio::sync::mpsc::channel::<(Vec<u8>, bool)>(8);

    std::thread::spawn(move || {
        let mut len_buf = [0u8; 4];
        let mut flg_buf = [0u8; 1];
        loop {
            if stdout.read_exact(&mut len_buf).is_err() {
                break;
            }
            if stdout.read_exact(&mut flg_buf).is_err() {
                break;
            }
            let len = u32::from_le_bytes(len_buf) as usize;
            if len == 0 || len > 2 * 1024 * 1024 {
                break;
            }
            let mut au = vec![0u8; len];
            if stdout.read_exact(&mut au).is_err() {
                break;
            }
            let is_key = (flg_buf[0] & 0x01) != 0;
            // Drop stale frames if consumer lags behind (bounded latency).
            let _ = tx.try_send((au, is_key));
        }
    });

    (child, rx)
}

#[tokio::main]
async fn main() {
    let args: Vec<String> = std::env::args().collect();
    let live_mirror = args.iter().any(|a| a == "--live-mirror");
    let use_vcam = args.iter().any(|a| a == "--vcam");
    let source_path = args
        .get(1)
        .filter(|a| !a.starts_with("--"))
        .cloned()
        .unwrap_or_else(|| {
            if live_mirror {
                "tools/win-desktop-mirror/desktop_mirror.exe".into()
            } else {
                "tools/display-test-gen/sample_720p30.h264".into()
            }
        });
    let duration_s: u64 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(20);
    let port: u16 = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(27183);

    println!("=== MoBridge Phase 2 Tri-Stream USB-Only PoC ===");
    println!("Transport: ADB_USB_PROTOTYPE (127.0.0.1:{port} — zero Wi-Fi)");
    println!(
        "Display mode: {} | Duration: {duration_s}s",
        if live_mirror {
            format!("LIVE DXGI DESKTOP MIRROR ({source_path}) [INTERMEDIATE, NOT IddCx]")
        } else {
            format!("SYNTHETIC H.264 FILE ({source_path})")
        }
    );

    let file_aus = if !live_mirror {
        let raw_h264 = std::fs::read(&source_path).expect("failed to read sample H.264 file");
        let parsed = split_annexb_aus(&raw_h264);
        assert!(!parsed.is_empty(), "No H.264 access units in {source_path}");
        println!(
            "Parsed {} H.264 access units ({} bytes)",
            parsed.len(),
            raw_h264.len()
        );
        parsed
    } else {
        vec![]
    };

    let transport = std::sync::Arc::new(
        EncryptedUsbTransport::connect_loopback_handshake(port)
            .await
            .expect("failed encrypted X25519 handshake on 127.0.0.1 (did you run adb forward?)"),
    );
    println!(
        "Encrypted session active (X25519 + HKDF-SHA256 + ChaCha20-Poly1305) | SAS={}",
        transport.verification_sas()
    );

    // Dedicated cancel-safe reader task so tokio::time::timeout NEVER drops a partial AEAD packet!
    let (rx_tx, mut rx_rx) = tokio::sync::mpsc::channel::<Result<Frame, String>>(256);
    {
        let t_read = std::sync::Arc::clone(&transport);
        tokio::spawn(async move {
            loop {
                match t_read.recv_frame().await {
                    Ok(f) => {
                        if rx_tx.send(Ok(f)).await.is_err() {
                            break;
                        }
                    }
                    Err(e) => {
                        let _ = rx_tx.send(Err(e.to_string())).await;
                        break;
                    }
                }
            }
        });
    }

    let report: DeviceCapabilityReport = loop {
        let f = rx_rx
            .recv()
            .await
            .expect("reader closed before CAP_REPORT")
            .expect("failed waiting for CAP_REPORT");
        if f.header.channel == ChannelId::Control
            && f.header.msg_type == ControlMsgType::CapReport as u8
        {
            let txt = std::str::from_utf8(&f.payload).expect("CAP_REPORT not UTF-8");
            break serde_json::from_str(txt).expect("invalid CAP_REPORT JSON");
        }
    };

    println!("\n--- Live CAP_REPORT from Device ---");
    println!(
        "Model: {} | Android {} (API {})",
        report.device_model, report.android_release, report.sdk_int
    );
    println!(
        "RAM: {} MB total / {} MB free | Thermal: {} | Battery: {}% (charging={})",
        report.total_ram_mb,
        report.avail_ram_mb,
        report.thermal_status,
        report.battery_pct,
        report.battery_charging
    );

    let disp_ack = select_display_profile(&report, 1280, 720, 30, 2500);
    let cam_ack = select_camera_profile(&report, CameraLens::Rear, 800, 480, 30, 900, false);
    assert!(
        disp_ack.accepted,
        "Display unsupported: {:?}",
        disp_ack.error
    );
    assert!(cam_ack.accepted, "Camera unsupported: {:?}", cam_ack.error);
    let disp_cfg = disp_ack.actual.unwrap();
    let cam_cfg = cam_ack.actual.unwrap();

    let mut cseq = 1u32;
    for req in [
        json!({"service": "DISPLAY", "width": disp_cfg.visible_width, "height": disp_cfg.visible_height, "fps": disp_cfg.fps}),
        json!({"service": "CAMERA", "lens": "Rear", "width": cam_cfg.visible_width, "height": cam_cfg.visible_height, "fps": cam_cfg.fps, "bitrate_kbps": 900}),
        json!({"service": "MICROPHONE", "sample_rate_hz": 48000, "channels": 1}),
    ] {
        let f = Frame::new(
            ChannelId::Control,
            ControlMsgType::ServiceStart as u8,
            flags::PRIORITY,
            cseq,
            Bytes::from(serde_json::to_vec(&req).unwrap()),
        )
        .unwrap();
        cseq += 1;
        transport.send_frame(&f).await.unwrap();
    }

    let mut mirror_child_rx = if live_mirror {
        Some(spawn_live_mirror_reader(&source_path, duration_s))
    } else {
        None
    };

    // Optional live Virtual Camera feeder (`--vcam`): reassembles Ch2 H.264 AUs and pipes to mobridge_cam_host.exe
    let mut vcam_child = if use_vcam {
        let exe = "native/windows/camera-source/build/Release/mobridge_cam_host.exe";
        let child = Command::new(exe)
            .arg("--stdin-h264")
            .stdin(Stdio::piped())
            .stderr(Stdio::inherit())
            .spawn()
            .expect("failed to spawn mobridge_cam_host.exe");
        Some(child)
    } else {
        None
    };
    let mut vcam_stdin = vcam_child.as_mut().and_then(|c| c.stdin.take());
    let mut cam_reasm = std::collections::HashMap::<u32, Vec<Option<Vec<u8>>>>::new();

    let mut acks = std::collections::HashMap::<String, Value>::new();
    let mut cam_frames = 0u64;
    let mut cam_bytes = 0u64;
    let mut cam_idr_count = 0u64;
    let mut audio_packets = 0u64;
    let mut audio_bytes = 0u64;
    let mut audio_rms_sum = 0.0f64;
    let mut last_audio_at: Option<Instant> = None;
    let mut max_audio_gap_ms = 0.0f64;
    let mut last_telemetry: Option<Value> = None;
    let mut display_frames_sent = 0u64;
    let mut display_bytes_sent = 0u64;
    let mut disp_seq = 0u32;
    let mut disp_fid = 0u32;

    let start = Instant::now();
    let deadline = start + Duration::from_secs(duration_s);
    let mut next_disp_tick = start;
    let frame_period = Duration::from_micros(33_333);

    println!("\n--- Streaming all 3 pipelines concurrently over USB ---");
    while Instant::now() < deadline {
        if acks.get("DISPLAY").and_then(|v| v["accepted"].as_bool()) == Some(true) {
            if let Some((_, ref mut rx)) = mirror_child_rx {
                while let Ok((au, is_key)) = rx.try_recv() {
                    let pts_us = start.elapsed().as_micros() as u64;
                    let chunks = chunk_video_au(
                        ChannelId::Display,
                        disp_fid,
                        pts_us,
                        1280,
                        720,
                        0,
                        is_key,
                        &au,
                        &mut disp_seq,
                        MAX_VIDEO_CHUNK_LEN,
                    )
                    .unwrap();
                    disp_fid = disp_fid.wrapping_add(1);
                    for ch in &chunks {
                        if transport.send_frame(ch).await.is_err() {
                            break;
                        }
                    }
                    display_frames_sent += 1;
                    display_bytes_sent += au.len() as u64;
                }
            } else if Instant::now() >= next_disp_tick {
                let au = &file_aus[(display_frames_sent as usize) % file_aus.len()];
                let is_key = contains_idr(au);
                let pts_us = start.elapsed().as_micros() as u64;
                let chunks = chunk_video_au(
                    ChannelId::Display,
                    disp_fid,
                    pts_us,
                    1280,
                    720,
                    0,
                    is_key,
                    au,
                    &mut disp_seq,
                    MAX_VIDEO_CHUNK_LEN,
                )
                .unwrap();
                disp_fid = disp_fid.wrapping_add(1);
                for ch in &chunks {
                    transport.send_frame(ch).await.unwrap();
                }
                display_frames_sent += 1;
                display_bytes_sent += au.len() as u64;
                next_disp_tick += frame_period;
            }
        }

        match tokio::time::timeout(Duration::from_millis(8), rx_rx.recv()).await {
            Ok(Some(Ok(frame))) => match frame.header.channel {
                ChannelId::Control
                    if frame.header.msg_type == ControlMsgType::ServiceState as u8 =>
                {
                    if let Ok(v) = serde_json::from_slice::<Value>(&frame.payload) {
                        let svc = v["service"].as_str().unwrap_or("?").to_string();
                        println!("  [NEGOTIATED ACK] {svc}: {v}");
                        acks.insert(svc, v);
                    }
                }
                ChannelId::Camera => {
                    let body = if frame.payload.len() >= 22 {
                        &frame.payload[22..]
                    } else {
                        &[]
                    };
                    cam_bytes += body.len() as u64;
                    if vcam_stdin.is_some() && frame.payload.len() >= 22 {
                        let fid = u32::from_le_bytes(frame.payload[0..4].try_into().unwrap());
                        let fidx =
                            u16::from_le_bytes(frame.payload[18..20].try_into().unwrap()) as usize;
                        let fcnt = u16::from_le_bytes(frame.payload[20..22].try_into().unwrap())
                            .max(1) as usize;
                        if cam_reasm.len() > 4 {
                            cam_reasm.clear();
                        }
                        let slots = cam_reasm.entry(fid).or_insert_with(|| vec![None; fcnt]);
                        if fidx < slots.len() {
                            slots[fidx] = Some(body.to_vec());
                        }
                        if slots.iter().all(|s| s.is_some()) {
                            let mut au = Vec::new();
                            for part in slots.drain(..) {
                                au.extend_from_slice(&part.unwrap());
                            }
                            cam_reasm.remove(&fid);
                            if let Some(ref mut w) = vcam_stdin {
                                let flg: u8 = if frame.header.flags & flags::KEYFRAME != 0 {
                                    1
                                } else {
                                    0
                                };
                                let len_le = (au.len() as u32).to_le_bytes();
                                let _ = w.write_all(&len_le);
                                let _ = w.write_all(&[flg]);
                                let _ = w.write_all(&au);
                                let _ = w.flush();
                            }
                        }
                    }
                    if frame.header.flags & flags::END_OF_FRAME != 0 {
                        cam_frames += 1;
                    }
                    if frame.header.flags & flags::KEYFRAME != 0
                        && frame.header.flags & flags::END_OF_FRAME != 0
                    {
                        cam_idr_count += 1;
                    }
                }
                ChannelId::Audio => {
                    let now = Instant::now();
                    if let Some(prev) = last_audio_at {
                        let gap = now.duration_since(prev).as_secs_f64() * 1000.0;
                        if gap > max_audio_gap_ms {
                            max_audio_gap_ms = gap;
                        }
                    }
                    last_audio_at = Some(now);
                    audio_packets += 1;
                    if frame.payload.len() > 16 {
                        let pcm = &frame.payload[16..];
                        audio_bytes += pcm.len() as u64;
                        let mut sq = 0.0f64;
                        let samples = pcm.len() / 2;
                        for s in 0..samples {
                            let val =
                                i16::from_le_bytes([pcm[s * 2], pcm[s * 2 + 1]]) as f64 / 32768.0;
                            sq += val * val;
                        }
                        if samples > 0 {
                            audio_rms_sum += (sq / samples as f64).sqrt();
                        }
                    }
                }
                ChannelId::Telemetry => {
                    if let Ok(v) = serde_json::from_slice::<Value>(&frame.payload) {
                        println!("  [TEL] thermal={} batt={}% ram_free={}MB disp_dec={} cam_enc={} mic_pkts={}",
                            v["thermal_status"], v["battery_pct"], v["avail_ram_mb"],
                            v["display_frames_decoded"], v["camera_frames_encoded"], v["audio_packets_sent"]);
                        last_telemetry = Some(v);
                    }
                }
                _ => {}
            },
            Ok(Some(Err(e))) => {
                eprintln!("Transport error: {e}");
                break;
            }
            Ok(None) => {
                eprintln!("Reader channel closed");
                break;
            }
            Err(_) => {}
        }
    }

    if let Some((mut child, _)) = mirror_child_rx {
        let _ = child.kill();
        let _ = child.wait();
    }
    drop(vcam_stdin);
    if let Some(mut child) = vcam_child {
        let _ = child.wait();
    }

    let stop_frame = Frame::new(
        ChannelId::Control,
        ControlMsgType::ServiceStop as u8,
        flags::PRIORITY,
        cseq,
        Bytes::from_static(br#"{"service":"ALL"}"#),
    )
    .unwrap();
    let _ = transport.send_frame(&stop_frame).await;

    let elapsed = start.elapsed().as_secs_f64();
    let phone_disp_dec = last_telemetry
        .as_ref()
        .and_then(|v| v["display_frames_decoded"].as_u64())
        .unwrap_or(0);
    let avg_rms = if audio_packets > 0 {
        audio_rms_sum / audio_packets as f64
    } else {
        0.0
    };

    println!("\n=== PHASE 2 LIVE TRI-STREAM RESULTS ({elapsed:.1}s, USB-ONLY) ===");
    println!("1. DISPLAY (Win->And): sent={display_frames_sent} frames ({:.1} FPS, {:.0} kbps) | phone_hw_decoded={phone_disp_dec} frames",
        display_frames_sent as f64 / elapsed, (display_bytes_sent as f64 * 8.0) / (elapsed * 1000.0));
    println!("2. CAMERA  (And->Win): recv={cam_frames} frames ({:.1} FPS, {:.0} kbps, idrs={cam_idr_count})",
        cam_frames as f64 / elapsed, (cam_bytes as f64 * 8.0) / (elapsed * 1000.0));
    println!("3. AUDIO   (And->Win): recv={audio_packets} pkts ({:.0} kbps, avg_rms={avg_rms:.5}, max_gap={max_audio_gap_ms:.1} ms)",
        (audio_bytes as f64 * 8.0) / (elapsed * 1000.0));
    let stats = transport.stats();
    println!(
        "Link totals: tx={:.2} MB rx={:.2} MB",
        stats.tx_bytes as f64 / 1e6,
        stats.rx_bytes as f64 / 1e6
    );

    let all_ok = phone_disp_dec > 0 && cam_frames > 0 && audio_packets > 0;
    println!(
        "RESULT: {}",
        if all_ok {
            "PASS — ALL THREE STREAMS ACTIVE SIMULTANEOUSLY OVER USB"
        } else {
            "FAIL — NOT ALL THREE STREAMS CONFIRMED"
        }
    );
    if !all_ok {
        std::process::exit(1);
    }
}
