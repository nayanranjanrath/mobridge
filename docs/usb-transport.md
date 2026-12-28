# 3. USB Transport Comparison & Feasibility Report

All MoBridge traffic travels over **one physical USB cable**. The protocol (`MBP/1`) runs over a Rust `Transport` trait so the transport backend can evolve from development to production without changing the session manager, drivers, or media pipelines.

> **USB-Only Enforcement:** When the user selects USB-only mode, MoBridge binds exclusively to the USB transport handle/interface. It **never** falls back to Wi-Fi, LAN, or relay connections silently.

---

## 1. Bandwidth Budget Check

Target traffic for simultaneous operation:

| Mode | Display (Win→And) | Camera (And→Win) | Audio (And→Win, 48 kHz mono) | Framing/Crypto Overhead (~10%) | Total Aggregate |
| --- | ---: | ---: | ---: | ---: | ---: |
| **Conservative Phase 0** | 720p30 (~2.0 Mbps) | 480p30 (~0.9 Mbps) | PCM (~0.77 Mbps) | ~0.37 Mbps | **~4.0 Mbps** |
| **Balanced** | 1080p30 (~4.0 Mbps) | 720p30 (~2.0 Mbps) | PCM (~0.77 Mbps) | ~0.68 Mbps | **~7.5 Mbps** |
| **High / Smooth** | 1080p60 (~8.0 Mbps) | 1080p30 (~4.5 Mbps) | Opus (~0.064 Mbps) | ~1.26 Mbps | **~13.8 Mbps** |
| **Peak Stress** | 1080p60 (~10.0 Mbps) | 1080p60 (~6.0 Mbps) | PCM (~0.77 Mbps) | ~1.68 Mbps | **~18.5 Mbps** |

**Key Insight:** Even USB 2.0 High-Speed (480 Mbps raw, typically **~200–320 Mbps** sustained bulk throughput) carries the worst-case simultaneous budget with **>10× headroom**. Therefore, **USB latency, jitter, driver reliability, OEM compatibility, and consumer setup friction**—not raw USB 3.x bandwidth—are the decisive transport criteria.

*(USB throughput on the actual TECNO Spark 10 5G cable/port remains `TBD — Measure on Device`.)*

---

## 2. Candidate Transport Comparison

| Criterion | ADB-over-USB (`adb reverse`/`forward`) | USB Tethering (NCM / RNDIS) | Android Open Accessory (AOA v2) |
| --- | --- | --- | --- |
| **Phase Role** | **Phase 0–2 (Dev & Benchmarking)** | **Primary Production Candidate** | **Alternative Production Candidate** |
| **Requires USB Debugging?** | Yes (unacceptable for final consumers) | **No** | **No** |
| **Windows Driver Requirement** | Google/OEM ADB USB driver | Built-in Windows RNDIS / USB NCM | WinUSB (via Zadig/INF or Microsoft OS 2.0 descriptors) |
| **Multi-Channel / No HoL** | Single TCP or multiple forwarded ports | **Native TCP + UDP / multiple sockets** | Single bulk IN/OUT pipe pair (must mux in user space) |
| **Bidirectional Throughput** | Good (~150–300+ Mbps typical on USB 2.0) | Very Good (~150–350+ Mbps typical on USB 2.0) | Good (~150–300 Mbps via WinUSB async bulk) |
| **USB Power / Charging** | Phone stays USB peripheral (charges) | Phone stays USB peripheral (charges) | Phone stays USB peripheral (charges) |
| **Consumer UX Friction** | High (Dev Options + USB Debug) | Medium (1 toggle: "USB tethering" in Android Settings; some OEMs block auto-enable) | **Lowest** (auto-prompt Android app launch on plug-in via AOA descriptor) |
| **OEM Compatibility Risk** | Low (very consistent) | **Medium** (RNDIS vs NCM differences, Windows metric/routing changes, VPN/firewall interference) | **Medium-High** (OEM kernel quirks, WinUSB driver binding conflicts with MTP) |
| **Windows Firewall / Routing** | Loopback only (`127.0.0.1`) | Must bind strictly to link-local/USB iface, avoid hijacking default internet route | No network stack involved at all |
| **Latency / Jitter** | Low (~1–4 ms loopback + adb daemon hop) | Low (~1–3 ms direct kernel net stack) | Very Low (~0.5–2 ms direct bulk transfers) |
| **Production Verdict** | Dev/diagnostics only | Strongest engineering fit if OEM tethering tests clean | Strongest consumer plug-and-play UX if TECNO/multi-OEM WinUSB tests pass |

---

## 3. Recommended Strategy

1. **Immediate (Phases 0–2): ADB-over-USB**
   - Use **two or four** `adb forward` / `adb reverse` local TCP ports (`CONTROL`, `AUDIO`, `CAMERA`, `DISPLAY`) during early prototyping OR single muxed port with `16 KiB` chunk interleaving to validate the exact production mux behavior early.
   - Measure **both** single-pipe muxed jitter and multi-port jitter on the TECNO Spark 10 5G.
2. **Production Evaluation Gate (Phase 2→6): Test USB Tethering AND AOA v2 on TECNO Spark 10 5G**
   - **Test A (USB Tethering):** Verify Windows 11 26300 creates an RNDIS or NCM interface automatically, confirm interface detection via IP Helper API (`GetAdaptersAddresses`), verify it does **not** override laptop internet routing, and verify Windows Firewall allows strictly link-local communication.
   - **Test B (AOA v2):** Verify the TECNO Spark 10 5G responds to AOA control requests (`51` get protocol, `52` send strings, `53` start accessory), switches PID cleanly without breaking USB charging, coexists cleanly with driver uninstallation, and sustains simultaneous full-duplex bulk IN/OUT transfers via `rusb` / WinUSB (`OVERLAPPED` async rings).
3. **Production Default:** Ship with a unified `Transport` abstraction so **AOA v2** (plug-and-play, no network routing quirks) can be primary if multi-OEM compatibility passes, with **USB Tethering** as a zero-driver built-in fallback, and **ADB-over-USB** retained strictly behind an opt-in Developer/Diagnostics mode.

---

## 4. Transport Abstraction Contract (Rust)

```rust
pub trait UsbTransport: Send + Sync {
    fn kind(&self) -> TransportKind; // Adb | UsbTethering | AoaV2
    fn is_usb_only(&self) -> bool;   // Always true when USB-only policy is active
    async fn send_frame(&self, channel: ChannelId, frame: &[u8]) -> Result<(), TransportError>;
    async fn recv_frame(&self) -> Result<(ChannelId, Bytes), TransportError>;
    fn link_stats(&self) -> TransportStats; // tx_bps, rx_bps, rtt_us, drops
    async fn close(&self) -> Result<(), TransportError>;
}
```

*Note: On Windows, the Android phone must remain clearly identified as connected over USB; charging status and USB speed (High-Speed 480 Mbps vs SuperSpeed) will be surfaced in Diagnostics once the device is probed.*
